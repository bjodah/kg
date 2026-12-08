/* test_tty.c — unit tests for tty signal handling */

#include "../gui/keys.h"
#include "../src/def.h"
#include "../src/frontend.h"
#include "../src/keyevent.h"
#include "test.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* kg -G hands kg-gui's clipboard strings to the frontend; this suite
 * records what it was given instead.  Strong, beating test.c's weak one. */
static char osc_seen[64];
static size_t osc_seen_len;
static int osc_seen_count;
void kg_frontend_osc_in(const char *payload, size_t len)
{
	osc_seen_count++;
	osc_seen_len = len;
	snprintf(osc_seen, sizeof(osc_seen), "%.*s", (int)(len < 63 ? len : 63),
	    payload);
}

/* Stubs for tty.c dependencies */
void win_reflow(void) { }
void editor_refresh_screen(void) { }
int autorevert_poll(void) { return 0; }
int macro_next_key(struct key_event *out)
{
	(void)out;
	return 0;
}
void macro_on_key(struct key_event key) { (void)key; }

/* tty_write() writes through write_all(), so this binary links fileio.o
 * for the real loop rather than reimplementing it; these are the prompt
 * and dired entry points fileio.c reaches for and nothing here calls. */
int dired_fill_current(const char *dir)
{
	(void)dir;
	return 0;
}
int editor_confirm_yn(int fd, const char *fmt, ...)
{
	(void)fd;
	(void)fmt;
	return 0;
}
void editor_prompt_prefill_dir(char *buf, int bufsize)
{
	(void)bufsize;
	buf[0] = '\0';
}
enum minibuf_result editor_read_line_path(
    int fd, const char *prompt, char *buf, int bufsize)
{
	(void)fd;
	(void)prompt;
	(void)bufsize;
	buf[0] = '\0';
	return MINIBUF_CANCELLED;
}
/* Reached from fileio.o, which flushes a completed save back into the
 * buffer table; this suite has no buffer table. */

static void test_sigwinch_handling(void)
{
	/* pending_resize is static in tty.c, but we can call handle_sig_winch
	 * and verify that editor_process_pending_signals() detects it and
	 * returns 1. */

	/* First, ensure calling it without signal returns 0 */
	CHECK(editor_process_pending_signals() == 0);

	/* Coalesced signals still request one resize, and the handler does not
	 * disturb errno in the interrupted code. */
	errno = EBUSY;
	handle_sig_winch(SIGWINCH);
	CHECK(errno == EBUSY);
	handle_sig_winch(SIGWINCH);

	/* editor_process_pending_signals() should now detect it and return 1 */
	CHECK(editor_process_pending_signals() == 1);

	/* And subsequent calls should return 0 again */
	CHECK(editor_process_pending_signals() == 0);
}

/* The main loop skips redraws while editor_input_flood() reports a
 * paste-sized input queue, so a large paste costs a handful of
 * refreshes instead of one per byte.  A lone queued byte (ordinary
 * typing) must not suppress the redraw. */
static void test_input_flood_detects_paste_sized_queue(void)
{
	int fds[2];
	char burst[128];
	char byte = 'x';

	memset(burst, 'x', sizeof(burst));
	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	CHECK(editor_input_flood(fds[0]) == 0);
	CHECK(write(fds[1], &byte, 1) == 1);
	CHECK(editor_input_flood(fds[0]) == 0);
	CHECK(write(fds[1], burst, sizeof(burst)) == sizeof(burst));
	CHECK(editor_input_flood(fds[0]) == 1);
	close(fds[0]);
	close(fds[1]);
}

/* Mocks for the write syscall behind write_all(), in the shape
 * test_buffer.c's test_write_all uses. */
static int mock_eintr_count;
static int mock_short_count;
static size_t mock_written;

static ssize_t mock_write_retryable(int fd, const void *buf, size_t count)
{
	(void)fd;
	(void)buf;
	if (mock_eintr_count > 0) {
		mock_eintr_count--;
		errno = EINTR;
		return -1;
	}
	if (mock_short_count > 0 && count > 2) {
		mock_short_count--;
		mock_written += 2;
		return 2;
	}
	mock_written += count;
	return (ssize_t)count;
}

static ssize_t mock_write_error(int fd, const void *buf, size_t count)
{
	(void)fd;
	(void)buf;
	(void)count;
	errno = EACCES;
	return -1;
}

static ssize_t mock_write_zero(int fd, const void *buf, size_t count)
{
	(void)fd;
	(void)buf;
	(void)count;
	return 0;
}

static char mock_sink[128];
static size_t mock_sink_len;

static ssize_t mock_write_capture(int fd, const void *buf, size_t count)
{
	(void)fd;
	if (mock_sink_len + count < sizeof(mock_sink)) {
		memcpy(mock_sink + mock_sink_len, buf, count);
		mock_sink_len += count;
	}
	return (ssize_t)count;
}

/* A frame that stops half-written leaves the screen lying about the
 * buffer, so tty_write() reports only "all of it went out" or "the
 * terminal is gone". */
static void test_tty_write_completes_or_reports_loss(void)
{
	const char frame[] = "\x1b[H\x1b[2Jhello";
	size_t len = sizeof(frame) - 1;

	mock_eintr_count = 3;
	mock_short_count = 2;
	mock_written = 0;
	editor_write_fn = mock_write_retryable;
	CHECK(tty_write(frame, len) == 0);
	CHECK(mock_written == len); /* every byte, retries included */
	CHECK(mock_eintr_count == 0);
	CHECK(mock_short_count == 0);

	editor_write_fn = mock_write_error;
	CHECK(tty_write(frame, len) == -1);

	/* A write(2) that reports zero bytes on a non-empty buffer is not
	 * progress; retrying it forever would hang the editor. */
	editor_write_fn = mock_write_zero;
	CHECK(tty_write(frame, len) == -1);

	/* Nothing to write is nothing to fail at. */
	CHECK(tty_write(frame, 0) == 0);

	editor_write_fn = write;
}

/* The frame that shut the editor down may have died between the
 * "hide cursor" every frame starts with and the "show cursor" it ends
 * with, or in the middle of a coloured row.  The exit path is the last
 * chance to hand the terminal back the way it was found. */
static void test_at_exit_hands_the_terminal_back(void)
{
	mock_sink_len = 0;
	editor.rawmode = 0;
	editor.screen_painted = 1;
	editor_write_fn = mock_write_capture;
	editor_at_exit();
	editor_write_fn = write;

	mock_sink[mock_sink_len] = '\0';
	CHECK(strstr(mock_sink, "\x1b[?25h") != NULL); /* cursor visible */
	CHECK(strstr(mock_sink, "\x1b[0m") != NULL); /* attributes closed */
}

/* The other side of the same coin.  Raw mode is entered before the first
 * frame is painted (src/main.c), so kg can exit having drawn nothing --
 * the one startup error path does exactly that, printing to stderr.  A
 * screen kg never wrote on is not kg's to clear, and the "\x1b[2J" would
 * take the message with it. */
static void test_at_exit_leaves_an_unpainted_screen_alone(void)
{
	mock_sink_len = 0;
	editor.rawmode = 0;
	editor.screen_painted = 0;
	editor_write_fn = mock_write_capture;
	editor_at_exit();
	editor_write_fn = write;

	CHECK(mock_sink_len == 0);
}

/* Without a TERM worth consulting there is no alternate screen to ask
 * for: unset, empty, "dumb" and "unknown" all refuse, whatever stdout
 * happens to be.  (A usable TERM with stdout on a tty is the live path,
 * exercised by hand in tmux rather than asserted here, where stdout is
 * a pipe.) */
static void test_alt_screen_needs_a_real_term(void)
{
	char *saved = getenv("TERM") ? strdup(getenv("TERM")) : NULL;

	setenv("TERM", "dumb", 1);
	CHECK(kg_alt_screen_wanted() == 0);
	setenv("TERM", "unknown", 1);
	CHECK(kg_alt_screen_wanted() == 0);
	setenv("TERM", "", 1);
	CHECK(kg_alt_screen_wanted() == 0);
	unsetenv("TERM");
	CHECK(kg_alt_screen_wanted() == 0);

	if (saved) {
		setenv("TERM", saved, 1);
		free(saved);
	} else {
		unsetenv("TERM");
	}
}

/* Asking for nothing writes nothing: with TERM=dumb the enter and the
 * leave are both no-ops, so a dumb terminal never sees the DEC 1049
 * it would print as garbage. */
static void test_alt_screen_dumb_term_writes_nothing(void)
{
	char *saved = getenv("TERM") ? strdup(getenv("TERM")) : NULL;

	setenv("TERM", "dumb", 1);
	mock_sink_len = 0;
	editor_write_fn = mock_write_capture;
	kg_alt_screen_start();
	CHECK(kg_alt_screen_active() == 0);
	CHECK(mock_sink_len == 0);
	kg_alt_screen_stop();
	CHECK(mock_sink_len == 0);
	editor_write_fn = write;

	if (saved) {
		setenv("TERM", saved, 1);
		free(saved);
	} else {
		unsetenv("TERM");
	}
}

/* Stopping what was never started writes nothing either: the OFF
 * sequence only ever answers a matching ON. */
static void test_alt_screen_stop_without_start_writes_nothing(void)
{
	mock_sink_len = 0;
	editor_write_fn = mock_write_capture;
	kg_alt_screen_stop();
	editor_write_fn = write;

	CHECK(mock_sink_len == 0);
	CHECK(kg_alt_screen_active() == 0);
}

/* The DSR reply arrives on the wire and is as trustworthy as anything
 * else the terminal sends -- a paste can forge one.  It is accepted only
 * in its exact shape. */
static void test_cursor_report_parses_exact_shape_only(void)
{
	int r = -1, c = -1;

	CHECK(kg_parse_cursor_report("\x1b[24;80R", &r, &c) == 0);
	CHECK(r == 24 && c == 80);
	CHECK(kg_parse_cursor_report("\x1b[1;1R", &r, &c) == 0);
	CHECK(r == 1 && c == 1);

	/* Zero is a valid parse; kg_normalize_window_size() is what rules
	 * on whether a size is usable. */
	CHECK(kg_parse_cursor_report("\x1b[0;0R", &r, &c) == 0);
	CHECK(r == 0 && c == 0);

	/* A sign, a missing field, a missing terminator, trailing bytes,
	 * the wrong introducer, or nothing at all: all refused.  sscanf
	 * accepted the first four. */
	CHECK(kg_parse_cursor_report("\x1b[-1;80R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[;80R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[24;R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[24R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[24;80", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[24;80Rjunk", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b[24; 80R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b]24;80R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("24;80R", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("", &r, &c) == -1);
	CHECK(kg_parse_cursor_report("\x1b", &r, &c) == -1);

	/* A digit run long enough to overflow int saturates instead, which
	 * kg_normalize_window_size() then throws out. */
	CHECK(kg_parse_cursor_report("\x1b[99999999999;80R", &r, &c) == 0);
	CHECK(r > KG_MAX_ROWS && c == 80);
}

/* Layout code never receives a zero, a negative, or an absurd size. */
static void test_window_size_normalises_or_refuses(void)
{
	int r = 0, c = 0;

	CHECK(kg_normalize_window_size(24, 80, &r, &c) == 1);
	CHECK(r == 24 && c == 80);

	/* Too small clamps up: the layout stays consistent and needs no
	 * separate "terminal too small" path. */
	CHECK(kg_normalize_window_size(1, 1, &r, &c) == 1);
	CHECK(r == KG_MIN_ROWS && c == KG_MIN_COLS);
	CHECK(kg_normalize_window_size(2, 5, &r, &c) == 1);
	CHECK(r == KG_MIN_ROWS && c == KG_MIN_COLS);
	CHECK(kg_normalize_window_size(KG_MIN_ROWS, KG_MIN_COLS, &r, &c) == 1);
	CHECK(r == KG_MIN_ROWS && c == KG_MIN_COLS);

	/* Nonsense is refused, so the caller retries or keeps what it had. */
	CHECK(kg_normalize_window_size(0, 80, &r, &c) == 0);
	CHECK(kg_normalize_window_size(24, 0, &r, &c) == 0);
	CHECK(kg_normalize_window_size(-1, 80, &r, &c) == 0);
	CHECK(kg_normalize_window_size(24, -80, &r, &c) == 0);
	CHECK(kg_normalize_window_size(KG_MAX_ROWS + 1, 80, &r, &c) == 0);
	CHECK(kg_normalize_window_size(24, KG_MAX_COLS + 1, &r, &c) == 0);
	CHECK(kg_normalize_window_size(INT_MAX, INT_MAX, &r, &c) == 0);

	/* A refusal leaves the out-parameters alone. */
	CHECK(r == KG_MIN_ROWS && c == KG_MIN_COLS);
}

/* A malformed UTF-8 lead is dropped, but the byte that proved it
 * malformed is the user's next keystroke and used to be dropped with it:
 * typing a corrupt lead and then "A" lost the A.
 *
 * The write end of the pipe stays open throughout: read_key_byte() reads
 * nread == 0 as a VTIME timeout and loops, so an EOF here would hang.
 * Every test writes exactly the bytes it consumes. */
static void test_malformed_utf8_keeps_the_following_key(void)
{
	int fds[2];
	char seq[4];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;

	/* "E2 41 42": the three-byte lead is promised two continuation
	 * bytes and gets an 'A'.  The 'A' comes back once, and the 'B'
	 * behind it is still queued -- so it came back exactly once. */
	CHECK(write(fds[1], "AB", 2) == 2);
	CHECK(editor_read_utf8_seq(fds[0], 0xE2, seq) == 0);
	CHECK(KEY_IS(editor_read_key(fds[0]), 'A', 0));
	CHECK(KEY_IS(editor_read_key(fds[0]), 'B', 0));

	/* The rescued byte need not be printable. */
	CHECK(write(fds[1], "\x07", 1) == 1);
	CHECK(editor_read_utf8_seq(fds[0], 0xE2, seq) == 0);
	CHECK(KEY_IS(editor_read_key(fds[0]), 'g', KEY_MOD_CTRL));

	/* Two malformed leads back to back: the second lead is itself the
	 * byte rescued from the first. */
	CHECK(write(fds[1], "\xe3\x41", 2) == 2);
	CHECK(editor_read_utf8_seq(fds[0], 0xE2, seq) == 0);
	CHECK(KEY_IS(editor_read_key(fds[0]), 0xE3, 0));
	CHECK(editor_read_utf8_seq(fds[0], 0xE3, seq) == 0);
	CHECK(KEY_IS(editor_read_key(fds[0]), 'A', 0));

	/* A truncated four-byte lead followed by a whole two-byte glyph:
	 * the glyph survives intact. */
	CHECK(write(fds[1], "\xc3\xa9z", 3) == 3);
	CHECK(editor_read_utf8_seq(fds[0], 0xF0, seq) == 0);
	CHECK(KEY_IS(editor_read_key(fds[0]), 0xC3, 0));
	CHECK(editor_read_utf8_seq(fds[0], 0xC3, seq) == 2);
	CHECK(seq[0] == '\xc3' && seq[1] == '\xa9');
	CHECK(KEY_IS(editor_read_key(fds[0]), 'z', 0));

	/* A lone continuation byte starts nothing, so nothing is read and
	 * nothing is owed back. */
	CHECK(editor_read_utf8_seq(fds[0], 0x80, seq) == 0);
	CHECK(write(fds[1], "y", 1) == 1);
	CHECK(KEY_IS(editor_read_key(fds[0]), 'y', 0));

	close(fds[0]);
	close(fds[1]);
}

static struct key_event decode_escape(const char *bytes, size_t len)
{
	struct key_event got = { -1, 0 };
	int fds[2];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return got;
	}
	running = 1;
	CHECK(write(fds[1], bytes, len) == (ssize_t)len);
	close(fds[1]);
	got = editor_read_key(fds[0]);
	close(fds[0]);
	return got;
}

static void check_escape(const char *label, const char *bytes, size_t len,
    int32_t base, uint8_t mods)
{
	struct key_event got = decode_escape(bytes, len);

	CHECKF(KEY_IS(got, base, mods),
	    "%s: got base=%d mods=%u, want base=%d mods=%u", label, got.base,
	    got.mods, base, mods);
}

#define CHECK_ESCAPE(bytes_, base_, mods_)                                     \
	check_escape((bytes_), (bytes_), sizeof(bytes_) - 1, (base_), (mods_))

/* Characterizes both the old spellings and the generic CSI decoder's new
 * surface.  Every F-key form is explicit so gaps or a shifted table cannot
 * accidentally pass via a representative sample. */
static void test_escape_sequences_decode_to_key_events(void)
{
	static const struct {
		const char *bytes;
		size_t len;
		struct key_event want;
	} cases[] = {
		{ "\x1b[C", 3, { KEY_BASE_RIGHT, 0 } },
		{ "\x1b[1;5D", 6, { KEY_BASE_LEFT, KEY_MOD_CTRL } },
		{ "\x1b[1;2C", 6, { KEY_BASE_RIGHT, KEY_MOD_SHIFT } },
		{ "\x1b"
		  "f",
		    2, { 'f', KEY_MOD_META } },
		{ "\x1b"
		  "5",
		    2, { '5', KEY_MOD_META } },
		{ "\x1b\x13", 2, { 's', KEY_MOD_CTRL | KEY_MOD_META } },
		{ "\x1b[13~", 5, { KEY_BASE_F3, 0 } },
		{ "\x1b[2~", 4, { KEY_BASE_INSERT, 0 } },
		{ "\x1b[5~", 4, { KEY_BASE_PRIOR, 0 } },
		{ "\x1bOH", 3, { KEY_BASE_HOME, 0 } },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		check_escape(cases[i].bytes, cases[i].bytes, cases[i].len,
		    cases[i].want.base, cases[i].want.mods);
	}

	CHECK_ESCAPE("\x1b", KEY_BASE_ESC, 0); /* lone-ESC timeout/EOF */
	CHECK_ESCAPE("\x1bOP", KEY_BASE_F1, 0);
	CHECK_ESCAPE("\x1bOQ", KEY_BASE_F2, 0);
	CHECK_ESCAPE("\x1bOR", KEY_BASE_F3, 0);
	CHECK_ESCAPE("\x1bOS", KEY_BASE_F4, 0);
	CHECK_ESCAPE("\x1b[11~", KEY_BASE_F1, 0);
	CHECK_ESCAPE("\x1b[12~", KEY_BASE_F2, 0);
	CHECK_ESCAPE("\x1b[13~", KEY_BASE_F3, 0);
	CHECK_ESCAPE("\x1b[14~", KEY_BASE_F4, 0);
	CHECK_ESCAPE("\x1b[15~", KEY_BASE_F5, 0);
	CHECK_ESCAPE("\x1b[15;5~", KEY_BASE_F5, KEY_MOD_CTRL);
	CHECK_ESCAPE("\x1b[17~", KEY_BASE_F6, 0);
	CHECK_ESCAPE("\x1b[18~", KEY_BASE_F7, 0);
	CHECK_ESCAPE("\x1b[19~", KEY_BASE_F8, 0);
	CHECK_ESCAPE("\x1b[20~", KEY_BASE_F9, 0);
	CHECK_ESCAPE("\x1b[21~", KEY_BASE_F10, 0);
	CHECK_ESCAPE("\x1b[23~", KEY_BASE_F11, 0);
	CHECK_ESCAPE("\x1b[24~", KEY_BASE_F12, 0);
	CHECK_ESCAPE("\x1b[1;5P", KEY_BASE_F1, KEY_MOD_CTRL);
}

static void test_every_xterm_modifier_bit_combination(void)
{
	static const uint8_t expected[] = {
		KEY_MOD_SHIFT,
		KEY_MOD_META,
		KEY_MOD_SHIFT | KEY_MOD_META,
		KEY_MOD_CTRL,
		KEY_MOD_SHIFT | KEY_MOD_CTRL,
		KEY_MOD_META | KEY_MOD_CTRL,
		KEY_MOD_SHIFT | KEY_MOD_META | KEY_MOD_CTRL,
	};
	unsigned value;

	for (value = 2; value <= 8; value++) {
		char f5[16], arrow[16], ss3[16], csi_f1[16];

		snprintf(f5, sizeof(f5), "\x1b[15;%u~", value);
		snprintf(arrow, sizeof(arrow), "\x1b[1;%uA", value);
		snprintf(ss3, sizeof(ss3), "\x1bO1;%uP", value);
		snprintf(csi_f1, sizeof(csi_f1), "\x1b[1;%uP", value);
		check_escape(
		    f5, f5, strlen(f5), KEY_BASE_F5, expected[value - 2]);
		check_escape(arrow, arrow, strlen(arrow), KEY_BASE_UP,
		    expected[value - 2]);
		check_escape(
		    ss3, ss3, strlen(ss3), KEY_BASE_F1, expected[value - 2]);
		check_escape(csi_f1, csi_f1, strlen(csi_f1), KEY_BASE_F1,
		    expected[value - 2]);
	}

	/* An omitted first field is the ECMA default of 1 in this form. */
	CHECK_ESCAPE("\x1b[;3D", KEY_BASE_LEFT, KEY_MOD_META);
	/* The old CUA spellings now travel through the same generic path. */
	CHECK_ESCAPE("\x1b[2;2~", KEY_BASE_INSERT, KEY_MOD_SHIFT);
	CHECK_ESCAPE("\x1b[2;5~", KEY_BASE_INSERT, KEY_MOD_CTRL);
	CHECK_ESCAPE("\x1b[3;2~", KEY_BASE_DELETE, KEY_MOD_SHIFT);
}

static void check_invalid_then_key(
    const char *label, const char *bytes, size_t len, int32_t next_base)
{
	struct key_event first, next;
	int fds[2];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], bytes, len) == (ssize_t)len);
	close(fds[1]);
	first = editor_read_key(fds[0]);
	next = editor_read_key(fds[0]);
	CHECKF(KEY_IS(first, KEY_BASE_ESC, 0),
	    "%s: malformed sequence decoded as base=%d mods=%u", label,
	    first.base, first.mods);
	CHECKF(KEY_IS(next, next_base, 0), "%s: next key is base=%d mods=%u",
	    label, next.base, next.mods);
	close(fds[0]);
}

static void test_invalid_escape_sequences_are_bounded(void)
{
	static const char capped[] = "\x1b[0000000000000000000000x";
	static const char *const invalid[] = {
		"\x1b[15;0~", /* explicit modifier values are 2..8 */
		"\x1b[15;1~",
		"\x1b[15;9~",
		"\x1b[15;~", /* no empty modifier */
		"\x1b[;5~", /* tilde form needs a keycode */
		"\x1bO;5S", /* omitted defaults belong to CSI, not SS3 */
		"\x1b[0;5A", /* cursor default is omitted or 1 */
		"\x1b[1A", /* not a keyboard modifier form */
	};
	size_t i;

	for (i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
		CHECKF(KEY_IS(decode_escape(invalid[i], strlen(invalid[i])),
			   KEY_BASE_ESC, 0),
		    "%s was accepted", invalid[i]);
	}
	/* 16 and 22 are holes in the xterm function-key numbering. */
	check_invalid_then_key("F-key gap 16", "\x1b[16~x", 6, 'x');
	check_invalid_then_key("F-key gap 22", "\x1b[22~x", 6, 'x');
	/* An unknown final belongs to the unsupported sequence; only the byte
	 * after it is an ordinary key. */
	check_invalid_then_key("unknown final", "\x1b[1zx", 5, 'x');
	/* CSI and SS3 share collection syntax, not key-code families. */
	check_invalid_then_key("SS3 tilde", "\x1bO15~x", 6, 'x');
	check_invalid_then_key("bare CSI P", "\x1b[Px", 4, 'x');
	check_invalid_then_key("default CSI P", "\x1b[;5Px", 6, 'x');
	/* Once parameter grammar is invalid, consume through its final byte;
	 * only the ordinary key after that complete malformed CSI survives. */
	check_invalid_then_key("colon subparameter", "\x1b[1:2Ax", 7, 'x');
	check_invalid_then_key("private parameter", "\x1b[?1Ax", 6, 'x');
	check_invalid_then_key("intermediate byte", "\x1b[1 Ax", 6, 'x');
	check_invalid_then_key("excess parameter", "\x1b[1;2;3;4Ax", 11, 'x');
	check_invalid_then_key(
	    "numeric overflow", "\x1b[42949672960~x", 15, 'x');
	/* ESC + '[' + twenty-two zeroes exactly fills the fixed 24-byte cap;
	 * the collector must not probe and consume byte 25. */
	check_invalid_then_key(
	    "fixed sequence cap", capped, sizeof(capped) - 1, 'x');
}

/* Two whole key events out of one byte string, for the sequences whose
 * point is that they decode to a PAIR. */
static void check_two_keys(const char *label, const char *bytes, size_t len,
    struct key_event want_first, struct key_event want_next)
{
	struct key_event first, next;
	int fds[2];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], bytes, len) == (ssize_t)len);
	close(fds[1]);
	first = editor_read_key(fds[0]);
	next = editor_read_key(fds[0]);
	CHECKF(key_event_equal(first, want_first),
	    "%s: first is base=%d mods=%u, want base=%d mods=%u", label,
	    first.base, first.mods, want_first.base, want_first.mods);
	CHECKF(key_event_equal(next, want_next),
	    "%s: next is base=%d mods=%u, want base=%d mods=%u", label,
	    next.base, next.mods, want_next.base, want_next.mods);
	close(fds[0]);
}

/* ESC and then a key that is itself an escape sequence.  kg's ESC is a
 * keymap prefix, so this has to be the same two events a slower ESC
 * produces -- and not what it used to be, which was one ESC and the rest
 * of the second sequence spilled into the buffer as text. */
static void test_esc_before_an_escape_sequence_is_two_keys(void)
{
	const struct key_event esc = { KEY_BASE_ESC, 0 };

	check_two_keys("ESC SS3 F1", "\x1b\x1bOP", 4, esc,
	    (struct key_event) { KEY_BASE_F1, 0 });
	check_two_keys("ESC CSI F5", "\x1b\x1b[15~", 6, esc,
	    (struct key_event) { KEY_BASE_F5, 0 });
	check_two_keys("ESC CSI C-F5", "\x1b\x1b[15;5~", 8, esc,
	    (struct key_event) { KEY_BASE_F5, KEY_MOD_CTRL });
	check_two_keys("ESC left", "\x1b\x1b[D", 4, esc,
	    (struct key_event) { KEY_BASE_LEFT, 0 });
	/* ESC ESC is two ESCs now; the second one used to be swallowed. */
	check_two_keys("ESC ESC", "\x1b\x1b", 2, esc, esc);
	/* And the byte after a pushed-back ESC is that ESC's own key, which
	 * is what makes the second ESC a prefix rather than a lost press. */
	check_two_keys("ESC ESC f",
	    "\x1b\x1b"
	    "f",
	    3, esc, (struct key_event) { 'f', KEY_MOD_META });
}

static void test_incomplete_escape_keeps_later_input(void)
{
	struct key_event first, next;
	int fds[2], flags;

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	flags = fcntl(fds[0], F_GETFL);
	CHECK(flags >= 0);
	CHECK(fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) == 0);
	running = 1;
	CHECK(write(fds[1], "\x1b[15", 4) == 4);
	first = editor_read_key(fds[0]);
	CHECK(KEY_IS(first, KEY_BASE_ESC, 0));
	CHECK(write(fds[1], "x", 1) == 1);
	next = editor_read_key(fds[0]);
	CHECK(KEY_IS(next, 'x', 0));
	close(fds[0]);
	close(fds[1]);
}

/* ---- kg -G: gui/keys.c against the real decoder, and the frontend's own
 * escape handling.  These run last: kg_frontend_enable() is one-way. ---- */

static const struct {
	enum gui_named named;
	int32_t base;
} named_bases[] = {
	{ GUI_KEY_UP, KEY_BASE_UP },
	{ GUI_KEY_DOWN, KEY_BASE_DOWN },
	{ GUI_KEY_LEFT, KEY_BASE_LEFT },
	{ GUI_KEY_RIGHT, KEY_BASE_RIGHT },
	{ GUI_KEY_HOME, KEY_BASE_HOME },
	{ GUI_KEY_END, KEY_BASE_END },
	{ GUI_KEY_PAGE_UP, KEY_BASE_PRIOR },
	{ GUI_KEY_PAGE_DOWN, KEY_BASE_NEXT },
	{ GUI_KEY_INSERT, KEY_BASE_INSERT },
	{ GUI_KEY_DELETE, KEY_BASE_DELETE },
};

static uint8_t expected_mods(unsigned mods)
{
	return (uint8_t)(((mods & GUI_MOD_SHIFT) ? KEY_MOD_SHIFT : 0)
	    | ((mods & GUI_MOD_CTRL) ? KEY_MOD_CTRL : 0)
	    | ((mods & GUI_MOD_ALT) ? KEY_MOD_META : 0));
}

static void check_gui_key(struct gui_key key, int32_t base, uint8_t mods)
{
	char bytes[GUI_KEY_BYTES_MAX];
	size_t n = gui_key_encode(&key, bytes);
	struct key_event got;

	CHECKF(n > 0, "named %d unicode %u mods %u encodes to nothing",
	    key.named, key.unicode, key.mods);
	if (n == 0) {
		return;
	}
	got = decode_escape(bytes, n);
	CHECKF(KEY_IS(got, base, mods),
	    "named %d unicode %u mods %u: got base %d mods %d, want %d/%d",
	    key.named, key.unicode, key.mods, got.base, got.mods, base, mods);
}

static void test_gui_keys_round_trip_every_named_key(void)
{
	size_t i;
	unsigned mods;

	for (i = 0; i < sizeof(named_bases) / sizeof(*named_bases); i++) {
		for (mods = 0; mods < 8; mods++) {
			check_gui_key(
			    (struct gui_key) { named_bases[i].named, 0, mods },
			    named_bases[i].base, expected_mods(mods));
		}
	}
	for (i = 0; i < 12; i++) {
		for (mods = 0; mods < 8; mods++) {
			check_gui_key(
			    (struct gui_key) { GUI_KEY_F1 + i, 0, mods },
			    KEY_BASE_F1 + (int32_t)i, expected_mods(mods));
		}
	}
}

static void test_gui_keys_round_trip_plain_and_meta_keys(void)
{
	static const char meta[] = "fbdghvwqtyxuclmaerzpn%@;:^!|<>{}\\ -.?,/$";
	size_t i;
	char c;

	check_gui_key(
	    (struct gui_key) { GUI_KEY_RETURN, 0, 0 }, KEY_BASE_RET, 0);
	check_gui_key((struct gui_key) { GUI_KEY_TAB, 0, 0 }, KEY_BASE_TAB, 0);
	check_gui_key(
	    (struct gui_key) { GUI_KEY_BACKSPACE, 0, 0 }, KEY_BASE_DEL, 0);
	check_gui_key(
	    (struct gui_key) { GUI_KEY_ESCAPE, 0, 0 }, KEY_BASE_ESC, 0);
	check_gui_key((struct gui_key) { GUI_KEY_BACKSPACE, 0, GUI_MOD_ALT },
	    KEY_BASE_DEL, KEY_MOD_META);
	check_gui_key((struct gui_key) { GUI_KEY_RETURN, 0, GUI_MOD_ALT },
	    KEY_BASE_RET, KEY_MOD_META);
	check_gui_key((struct gui_key) { GUI_KEY_TAB, 0, GUI_MOD_ALT },
	    KEY_BASE_TAB, KEY_MOD_META);
	for (c = 'a'; c <= 'z'; c++) {
		/* C-i and C-m are the Tab and Return bytes, named in kg. */
		check_gui_key((struct gui_key) { GUI_KEY_NONE, (uint32_t)c,
				  GUI_MOD_CTRL },
		    c == 'i'	   ? KEY_BASE_TAB
			: c == 'm' ? KEY_BASE_RET
				   : c,
		    c == 'i' || c == 'm' ? 0 : KEY_MOD_CTRL);
	}
	for (i = 0; i < sizeof(meta) - 1; i++) {
		check_gui_key((struct gui_key) { GUI_KEY_NONE,
				  (uint32_t)meta[i], GUI_MOD_ALT },
		    meta[i], KEY_MOD_META);
	}
	for (c = '0'; c <= '9'; c++) {
		check_gui_key(
		    (struct gui_key) { GUI_KEY_NONE, (uint32_t)c, GUI_MOD_ALT },
		    c, KEY_MOD_META);
	}
	check_gui_key((struct gui_key) { GUI_KEY_NONE, 'a', 0 }, 'a', 0);
	/* Shift is already in the scalar: Alt+Shift+5 is ESC %. */
	check_gui_key(
	    (struct gui_key) { GUI_KEY_NONE, '%', GUI_MOD_ALT | GUI_MOD_SHIFT },
	    '%', KEY_MOD_META);
}

static void test_gui_keys_refuse_what_a_terminal_cannot_send(void)
{
	char out[GUI_KEY_BYTES_MAX];
	static const struct gui_key none[] = {
		{ GUI_KEY_NONE, 'x', GUI_MOD_CTRL | GUI_MOD_SHIFT }, /* C-S-x */
		{ GUI_KEY_NONE, ';', GUI_MOD_CTRL }, /* C-; */
		{ GUI_KEY_NONE, '.', GUI_MOD_CTRL }, /* C-. */
		{ GUI_KEY_RETURN, 0, GUI_MOD_CTRL }, /* C-RET */
		{ GUI_KEY_TAB, 0, GUI_MOD_SHIFT }, /* S-TAB is CSI Z */
		{ GUI_KEY_BACKSPACE, 0, GUI_MOD_CTRL }, /* would be C-h */
		{ GUI_KEY_NONE, '[', GUI_MOD_ALT }, /* bare ESC [ is CSI */
		{ GUI_KEY_NONE, 'O', GUI_MOD_ALT }, /* bare ESC O is SS3 */
		{ GUI_KEY_NONE, ']', GUI_MOD_ALT }, /* bare ESC ] is OSC */
		{ GUI_KEY_NONE, 0, 0 },
		{ GUI_KEY_NONE, 0x1b, 0 },
		{ GUI_KEY_NONE, 0xD800, 0 },
		{ GUI_KEY_NONE, 0xDFFF, 0 },
	};
	size_t i;

	for (i = 0; i < sizeof(none) / sizeof(*none); i++) {
		CHECKF(gui_key_encode(&none[i], out) == 0,
		    "entry %zu was encoded", i);
	}
	/* A character beyond ASCII is UTF-8, and Alt puts ESC in front. */
	CHECK(gui_key_encode(&(struct gui_key) { GUI_KEY_NONE, 0x4E2D, 0 }, out)
	    == 3);
	CHECK(gui_key_encode(
		  &(struct gui_key) { GUI_KEY_NONE, 0x1F600, GUI_MOD_ALT }, out)
	    == 5);
}

/* Reading from a pipe whose writer is still open: a bare ESC has no
 * VTIME to end it, so the frontend's own timeout has to. */
static void test_frontend_bare_esc_times_out(void)
{
	struct key_event got;
	int fds[2];
	time_t start = time(NULL);

	kg_frontend_enable();
	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], "\x1b", 1) == 1);
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, KEY_BASE_ESC, 0));
	CHECK(time(NULL) - start < 3);
	/* ... and the key after it is its own key, not merged in. */
	CHECK(write(fds[1], "a", 1) == 1);
	CHECK(KEY_IS(editor_read_key(fds[0]), 'a', 0));
	close(fds[0]);
	close(fds[1]);
}

static void test_frontend_eof_is_c_g_and_stops(void)
{
	struct key_event got;
	int fds[2];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	close(fds[1]);
	got = editor_read_key(fds[0]);
	CHECK(!running);
	CHECK(KEY_IS(got, 'g', KEY_MOD_CTRL));
	close(fds[0]);
}

static void test_frontend_size_report_is_not_a_key(void)
{
	static const char stream[] = "\x1b[8;31;99tq";
	struct key_event got;
	int fds[2];

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], stream, sizeof(stream) - 1) > 0);
	close(fds[1]);
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, 'q', 0)); /* the report was swallowed */
	CHECK(win_total_rows == 31 && win_total_cols == 99);
	close(fds[0]);
	/* Absurd and malformed reports change nothing and cost no key. */
	CHECK(KEY_IS(decode_escape("\x1b[8;99999;80tq", 15), 'q', 0));
	CHECK(win_total_rows == 31);
	CHECK(KEY_IS(decode_escape("\x1b[8;5tq", 8), KEY_BASE_ESC, 0));
}

static void test_frontend_osc_52_reaches_the_frontend(void)
{
	static const char bel[] = "\x1b]52;c;aGk=\x07z";
	static const char st[] = "\x1b]52;c;aGk=\x1b\\z";
	struct key_event got;
	int fds[2];

	osc_seen_count = 0;
	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], bel, sizeof(bel) - 1) > 0);
	CHECK(write(fds[1], st, sizeof(st) - 1) > 0);
	close(fds[1]);
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, 'z', 0));
	CHECK(osc_seen_count == 1 && osc_seen_len == 9
	    && strcmp(osc_seen, "52;c;aGk=") == 0);
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, 'z', 0));
	CHECK(osc_seen_count == 2);
	close(fds[0]);
}

static void test_frontend_oversize_osc_is_dropped_whole(void)
{
	size_t n = 11 * 1024 * 1024 + 100, i;
	char *buf = malloc(n + 16);
	struct key_event got;
	int fds[2];
	pid_t writer;

	if (!buf) {
		CHECK(!"malloc failed");
		return;
	}
	memcpy(buf, "\x1b]52;c;", 7);
	for (i = 7; i < n; i++) {
		buf[i] = 'A';
	}
	memcpy(buf + n, "\x07z", 2);
	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		free(buf);
		return;
	}
	writer = fork();
	if (writer == 0) {
		close(fds[0]);
		for (i = 0; i < n + 2; i += 65536) {
			size_t chunk = n + 2 - i < 65536 ? n + 2 - i : 65536;

			if (write(fds[1], buf + i, chunk) < 0) {
				break;
			}
		}
		_exit(0);
	}
	close(fds[1]);
	running = 1;
	osc_seen_count = 0;
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, 'z', 0)); /* the tail was consumed, not typed */
	CHECK(osc_seen_count == 0); /* and nothing was handed over */
	close(fds[0]);
	waitpid(writer, NULL, 0);
	free(buf);
}

/* An OSC cut off by EOF or aborted by ESC + non-'\' is discarded rather
 * than handed to the clipboard as a truncated payload. */
static void test_frontend_unterminated_osc_is_dropped(void)
{
	static const char aborted[] = "\x1b]52;c;aGk=\x1bx";
	static const char eof_osc[] = "\x1b]52;c;aGk=";
	struct key_event got;
	int fds[2];

	osc_seen_count = 0;
	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], aborted, sizeof(aborted) - 1) > 0);
	close(fds[1]);
	got = editor_read_key(fds[0]);
	CHECK(KEY_IS(got, 'x', 0));
	CHECK(osc_seen_count == 0);
	close(fds[0]);

	if (pipe(fds) != 0) {
		CHECK(!"pipe failed");
		return;
	}
	running = 1;
	CHECK(write(fds[1], eof_osc, sizeof(eof_osc) - 1) > 0);
	close(fds[1]);
	got = editor_read_key(fds[0]);
	CHECK(!running && KEY_IS(got, 'g', KEY_MOD_CTRL));
	CHECK(osc_seen_count == 0);
	close(fds[0]);
}

int main(void)
{
	RUN(test_sigwinch_handling);
	RUN(test_input_flood_detects_paste_sized_queue);
	RUN(test_tty_write_completes_or_reports_loss);
	RUN(test_at_exit_hands_the_terminal_back);
	RUN(test_at_exit_leaves_an_unpainted_screen_alone);
	RUN(test_alt_screen_needs_a_real_term);
	RUN(test_alt_screen_dumb_term_writes_nothing);
	RUN(test_alt_screen_stop_without_start_writes_nothing);
	RUN(test_cursor_report_parses_exact_shape_only);
	RUN(test_window_size_normalises_or_refuses);
	RUN(test_malformed_utf8_keeps_the_following_key);
	RUN(test_escape_sequences_decode_to_key_events);
	RUN(test_every_xterm_modifier_bit_combination);
	RUN(test_invalid_escape_sequences_are_bounded);
	RUN(test_esc_before_an_escape_sequence_is_two_keys);
	RUN(test_incomplete_escape_keeps_later_input);
	RUN(test_gui_keys_round_trip_every_named_key);
	RUN(test_gui_keys_round_trip_plain_and_meta_keys);
	RUN(test_gui_keys_refuse_what_a_terminal_cannot_send);
	RUN(test_frontend_bare_esc_times_out);
	RUN(test_frontend_eof_is_c_g_and_stops);
	RUN(test_frontend_size_report_is_not_a_key);
	RUN(test_frontend_osc_52_reaches_the_frontend);
	RUN(test_frontend_oversize_osc_is_dropped_whole);
	RUN(test_frontend_unterminated_osc_is_dropped);
	return test_summary();
}
