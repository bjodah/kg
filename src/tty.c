/* tty.c - Low level terminal handling */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#ifdef _WIN32
#include "platform.h"
#else
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#endif

#include "async.h"
#include "compile.h"
#include "def.h"
#include "frontend.h"
#include "frontend_sync.h"
#include "keyevent.h"
#include "mouse.h"
#include "paste.h"
#include "perf.h"
#include "process_table.h"
#include "tty.h"
#include "winmgr.h"

#ifndef _WIN32
static struct termios orig_termios; /* In order to restore at exit.*/
#endif
static unsigned char *pending_input;
static size_t pending_input_len;
static size_t pending_input_off;
static size_t pending_input_cap;
#ifndef _WIN32
static volatile sig_atomic_t pending_resize;
#endif

/* Alternate screen (DEC 1049): the terminal keeps kg's frames on a
 * separate buffer and restores whatever was there before -- a directory
 * listing, the shell prompt -- when kg leaves it.  Without it kg paints
 * over the shell's screen and the exit path's "\x1b[2J" then takes both
 * the editor and what it covered.  A terminal that knows none of it
 * ignores the sequence, and one without a TERM worth consulting
 * (unset, empty, "dumb", "unknown" -- the xterm-mouse-mode heuristic)
 * is never asked. */
#define KG_ALT_SCREEN_ON "\x1b[?1049h"
#define KG_ALT_SCREEN_OFF "\x1b[?1049l"

static int alt_screen_active;

/* The xterm-mouse-mode heuristic (src/mouse.h's kg_mouse_term_reports),
 * spelled out here rather than called: test_tty links tty.o against
 * test/stubs.c instead of src/mouse.c, so naming that function would
 * break the unit link for a two-line predicate. */
static int alt_screen_term_ok(void)
{
	const char *term = getenv("TERM");

	return term && term[0] != '\0' && strcmp(term, "dumb") != 0
	    && strcmp(term, "unknown") != 0;
}

int kg_alt_screen_wanted(void)
{
#ifdef KG_FUZZ
	return 0;
#elif defined(_WIN32)
	return 0;
#else
	return alt_screen_term_ok() && isatty(STDOUT_FILENO);
#endif
}

int kg_alt_screen_active(void) { return alt_screen_active; }

void kg_alt_screen_start(void)
{
	if (alt_screen_active || !kg_alt_screen_wanted()) {
		return;
	}
	(void)tty_write(KG_ALT_SCREEN_ON, sizeof(KG_ALT_SCREEN_ON) - 1);
	alt_screen_active = 1;
}

void kg_alt_screen_stop(void)
{
	if (!alt_screen_active) {
		return;
	}
	(void)tty_write(KG_ALT_SCREEN_OFF, sizeof(KG_ALT_SCREEN_OFF) - 1);
	alt_screen_active = 0;
}

/* One key handed back to the reader, delivered before anything else and
 * never recorded into a keyboard macro again -- it was recorded when it
 * was first read.  A single slot is enough: the only producer is
 * editor_read_utf8_seq(), which over-reads at most one byte and returns
 * immediately, and every consumer drains the slot before another read
 * can reach the producer. */
static int unread_key_slot = -1;

static void unread_key(int key) { unread_key_slot = key; }

/* One byte handed back to the BYTE reader, delivered ahead of the
 * terminal and ahead of anything else pending.  The only producer is
 * parse_escape()'s ESC-before-another-escape-sequence case, which reads
 * one byte, pushes it straight back and returns, so a single slot is
 * enough: every reader drains it before another read can reach that
 * producer again. */
static int pushback_byte_slot = -1;

static void pushback_input_byte(unsigned char byte)
{
	pushback_byte_slot = (int)byte;
}

/* ESC followed by one of these bytes is that Meta combination: the base
 * a plain, unmodified press of the same byte would carry, plus whatever
 * modifier on top of Meta the two Ctrl-letter rows need.  Named bases
 * (KEY_BASE_DEL, KEY_BASE_RET) are for the terminal's own idea of
 * Backspace and Enter, which is a raw byte, not the "DEL"/"RET" key
 * kg's own decoder never emits from a bare press.  Field order is base
 * first (not the byte-first order the row initializers below read in):
 * int32_t base first keeps the struct's padding to what its alignment
 * needs, instead of the 6 stray bytes a leading char costs it. */
struct meta_key {
	int32_t base;
	char byte;
	uint8_t extra_mods;
};

static const struct meta_key meta_keys[] = {
	{ 'f', 'f', 0 },
	{ 'b', 'b', 0 },
	{ 'd', 'd', 0 },
	{ 'g', 'g', 0 },
	{ 'h', 'h', 0 },
	{ 'v', 'v', 0 },
	{ 'w', 'w', 0 },
	{ 'q', 'q', 0 },
	{ 't', 't', 0 },
	{ 'y', 'y', 0 },
	{ KEY_BASE_DEL, '\x7f', 0 },
	{ KEY_BASE_DEL, '\b', 0 },
	{ '%', '%', 0 },
	{ '@', '@', 0 },
	{ ';', ';', 0 },
	{ ':', ':', 0 },
	{ 'x', 'x', 0 },
	{ '^', '^', 0 },
	{ 'u', 'u', 0 },
	{ 'l', 'l', 0 },
	{ 'c', 'c', 0 },
	{ '!', '!', 0 },
	{ '|', '|', 0 },
	{ '<', '<', 0 },
	{ '>', '>', 0 },
	{ '{', '{', 0 },
	{ '}', '}', 0 },
	{ 'm', 'm', 0 },
	{ 'a', 'a', 0 },
	{ 'e', 'e', 0 },
	{ 'r', 'r', 0 },
	{ '\\', '\\', 0 },
	{ ' ', ' ', 0 },
	{ 'z', 'z', 0 },
	{ 'p', 'p', 0 },
	{ 'n', 'n', 0 },
	/* M-- is Emacs' negative-argument.  Without this row ESC '-' fell
	 * through to the multi-byte branch below and read a *second* byte --
	 * the ESC of whatever key followed -- so `M-- M-x` swallowed the
	 * M-x.  07D added M-- to the argument accumulator but nothing ever
	 * produced the event for it to accumulate. */
	{ '-', '-', 0 },
	/* M-. is xref-find-definitions.  This table is an allow-list, not a
	 * default: a byte missing from it falls through to the multi-byte
	 * branch below, which reads a second byte and so swallows the key
	 * after it -- the same failure the M-- row above was added for. */
	{ '.', '.', 0 },
	/* M-? is xref-find-references, and needs the same row for the same
	 * reason M-. does: without it ESC ? reads a second byte and swallows
	 * whatever key was typed next. */
	{ '?', '?', 0 },
	/* M-, is xref-go-back, and is the third of the same set. */
	{ ',', ',', 0 },
	/* M-/ is dabbrev-expand, and is the fourth. */
	{ '/', '/', 0 },
	/* M-$ is spell-correct, and is the fifth of the same set: without
	 * it ESC $ reads a second byte and swallows whatever key was typed
	 * next, for M-.'s reason above. */
	{ '$', '$', 0 },
	/* ESC TAB is completion-at-point, and is the sixth.  The base is
	 * KEY_BASE_TAB rather than 'i' with Ctrl on top, because that is
	 * what a bare 0x09 already decodes to (keyevent.c's byte_keys):
	 * a terminal sends C-M-i and M-TAB as the same two bytes, so kg
	 * has one spelling for them and it is M-TAB. */
	{ KEY_BASE_TAB, '\t', 0 },
	{ KEY_BASE_RET, '\r', 0 },
	{ KEY_BASE_RET, '\n', 0 },
	{ 's', '\x13', KEY_MOD_CTRL }, /* ESC C-s */
	{ 'r', '\x12', KEY_MOD_CTRL }, /* ESC C-r */
};

/* The key_event a Meta-prefixed byte stands for, or a zero base when
 * `byte` starts no Meta combination kg knows. */
static struct key_event lookup_meta_key(char byte)
{
	size_t i;

	for (i = 0; i < sizeof(meta_keys) / sizeof(meta_keys[0]); i++) {
		if (meta_keys[i].byte == byte) {
			return (struct key_event) { meta_keys[i].base,
				(uint8_t)(KEY_MOD_META
				    | meta_keys[i].extra_mods) };
		}
	}
	return (struct key_event) { 0, 0 };
}

/* Hand the line discipline back; kg -G never took one. */
static void restore_terminal_mode(int fd)
{
	if (kg_frontend_active()) {
		return;
	}
#ifdef _WIN32
	kg_console_disable();
#else
	tcsetattr(fd, TCSAFLUSH, &orig_termios);
#endif
}

static void clear_osc_report(void);

void disable_raw_mode(int fd)
{
	free(pending_input);
	pending_input = NULL;
	pending_input_len = 0;
	pending_input_off = 0;
	pending_input_cap = 0;
	unread_key_slot = -1;
	pushback_byte_slot = -1;
	clear_osc_report();
	/* Give the terminal its mouse back before its line discipline: the
	 * request is kg's, so kg takes it back on every way out of raw mode
	 * -- exit(), and the C-z suspend that comes straight back through
	 * enable_raw_mode() below.  Idempotent, so the paths that reach
	 * here twice cost one comparison. */
	kg_mouse_stop();
	kg_bracketed_paste_stop();
	/* Before the line discipline is handed back: the OFF request is
	 * plain output either way, and leaving the alternate buffer is
	 * what hands the shell's own screen back. */
	kg_alt_screen_stop();
#ifdef KG_FUZZ
	(void)fd;
	editor.rawmode = 0;
	return;
#endif
	/* Don't even check the return value as it's too late. */
	if (editor.rawmode) {
		restore_terminal_mode(fd);
		editor.rawmode = 0;
	}
}

#ifndef KG_FUZZ
static int reserve_pending_input(void)
{
	unsigned char *new_input;
	size_t new_cap;

	if (pending_input_len < pending_input_cap) {
		return 1;
	}
	if (pending_input_off > 0) {
		memmove(pending_input, pending_input + pending_input_off,
		    pending_input_len - pending_input_off);
		pending_input_len -= pending_input_off;
		pending_input_off = 0;
		if (pending_input_len < pending_input_cap) {
			return 1;
		}
	}
	if (pending_input_cap > SIZE_MAX / 2) {
		return 0;
	}
	new_cap = pending_input_cap ? pending_input_cap * 2 : 64;
	new_input = realloc(pending_input, new_cap);
	if (!new_input) {
		return 0;
	}
	pending_input = new_input;
	pending_input_cap = new_cap;
	return 1;
}
#endif

/* Set while parse_escape() runs in frontend mode: a pipe has no VTIME, so
 * every byte after the ESC waits for at most the window a terminal's
 * VMIN=0/VTIME=1 read gives, and a lull ends the sequence as bare ESC. */
static bool escape_timed;
/* Bytes poll() has already promised while escape_timed: one wait per
 * batch rather than per byte, so an 8 MiB OSC 52 or paste does not cost
 * two system calls a byte. */
static int timed_ready;

static int read_one_byte(int fd, unsigned char *byte)
{
	int nread;

	do {
		nread = (int)read(fd, byte, 1);
	} while (escape_timed && nread < 0 && errno == EINTR);
	return nread;
}

/* The read(2) under read_input_byte().  Under kg -G a pipe has no VTIME,
 * so inside an escape sequence this waits at most the terminal's window
 * and answers 0 on a lull; outside one, a zero read is end of input and
 * is reported as a failed read (-1, not EINTR), which read_key_byte()
 * takes as the end of the session whether or not the loop is idling --
 * a prompt (idle == 0) would otherwise spin on it forever. */
static int read_fd_byte(int fd, unsigned char *byte)
{
	int nread;

	if (escape_timed && timed_ready == 0) {
		timed_ready
		    = kg_frontend_bytes_ready(fd, KG_FRONTEND_ESC_WAIT_MS);
		if (timed_ready == 0) {
			return 0;
		}
	}
	if (escape_timed) {
		timed_ready--;
	}
	nread = read_one_byte(fd, byte);
	if (nread == 0 && kg_frontend_active() && !escape_timed) {
		errno = EPIPE;
		return -1;
	}
	return nread;
}

static int read_input_byte(int fd, unsigned char *byte)
{
	if (pushback_byte_slot >= 0) {
		*byte = (unsigned char)pushback_byte_slot;
		pushback_byte_slot = -1;
		return 1;
	}
	if (fd == STDIN_FILENO && pending_input_off < pending_input_len) {
		*byte = pending_input[pending_input_off++];
		if (pending_input_off == pending_input_len) {
			free(pending_input);
			pending_input = NULL;
			pending_input_len = 0;
			pending_input_off = 0;
			pending_input_cap = 0;
		}
		return 1;
	}
	return read_fd_byte(fd, byte);
}

/* More queued input than a burst of keystrokes could produce — i.e. a
 * paste is in flight.  Escape sequences and type-ahead stay well below
 * this, so ordinary typing still gets a redraw per key. */
#define INPUT_FLOOD_THRESHOLD 64

/* Is a paste flooding stdin?  The main loop skips the screen refresh
 * while this holds so a large paste is consumed at insert speed: a full
 * redraw per pasted byte writes megabytes of frames nobody sees, and can
 * block forever against a paster that only starts reading our output
 * after it has finished writing the paste. */
int editor_input_flood(int fd)
{
	int queued = 0;

#ifdef _WIN32
	(void)fd;
	queued = 0;
#else
	if (ioctl(fd, FIONREAD, &queued) == -1) {
		queued = 0;
	}
#endif
	if (fd == STDIN_FILENO) {
		queued += (int)(pending_input_len - pending_input_off);
	}
	return queued > INPUT_FLOOD_THRESHOLD;
}

/* Poll for C-g while Fe is evaluating.  Other raw bytes are retained and
 * replayed through the ordinary key decoder after evaluation returns. */
int editor_check_quit_pending(void)
{
#ifdef KG_FUZZ
	return 0;
#else
	struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
	unsigned char byte;
	int checked = 0;

	while (
	    checked++ < 64 && poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
		if (!reserve_pending_input()) {
			return 0;
		}
		if (read(STDIN_FILENO, &byte, 1) != 1) {
			return 0;
		}
		if (byte == CTRL_G) {
			return 1;
		}
		pending_input[pending_input_len++] = byte;
		pfd.revents = 0;
	}
	return 0;
#endif
}

/* Put a whole frame on the terminal.  Returns 0 once every byte is out
 * and -1 when the terminal is gone.  A single write(2) is allowed to
 * stop short -- a signal lands mid-frame, or the pty's buffer fills
 * because whatever is reading us is slow -- and half a frame is a screen
 * that lies about the buffer, so this retries through write_all() rather
 * than discarding the result.  Callers that cannot repaint answer -1 by
 * shutting down; they cannot report it, since reporting needs a frame. */
int tty_write(const void *buf, size_t n)
{
#ifdef KG_FUZZ
	(void)buf;
	(void)n;
	return 0;
#else
	return write_all(STDOUT_FILENO, buf, n) < 0 ? -1 : 0;
#endif
}

/* Called at exit to avoid remaining in raw mode. */
void editor_at_exit(void)
{
#ifdef KG_FUZZ
	return;
#endif
	/* Hand the terminal back the way it was found.  A frame can stop
	 * half-written now that tty_write() reports a short write instead of
	 * discarding it, and editor_refresh_screen() answers by shutting
	 * down -- so the attributes that frame would have closed itself may
	 * still be open: the cursor hidden by the "\x1b[?25l" every frame
	 * starts with, and whatever colour or reverse video the row it died
	 * on had set.
	 *
	 * All four are a painted frame's to undo, and raw mode is entered
	 * before the first one is painted (src/main.c), so an exit inside
	 * that window has nothing here to undo -- and clearing then would
	 * take the terminal the user was looking at, along with whatever kg
	 * printed on it on its way out. */
	if (editor.screen_painted) {
		(void)tty_write("\x1b[0m", 4); /* Close any open attribute */
		(void)tty_write("\x1b[?25h", 6); /* Show the cursor */
		/* With the alternate screen the terminal restores the
		 * shell's screen itself on the way out (kg_alt_screen_stop()
		 * below, via disable_raw_mode()); clearing here would wipe
		 * the alternate buffer for nothing.  Without it the old
		 * clear is what leaves a usable prompt behind. */
		if (!kg_alt_screen_active()) {
			(void)tty_write("\x1b[2J", 4); /* Clear entire screen */
			(void)tty_write("\x1b[H", 3); /* Move cursor home */
		}
	}

	disable_raw_mode(STDIN_FILENO);
}

#ifndef KG_FUZZ
/* "Raw mode" under kg -G: stdin and stdout are pipes, so there is no line
 * discipline to change and no console mode to set -- only the requests a
 * terminal would be asked for.  They are made unconditionally: a
 * desktop-launched kg-gui has no $TERM for the usual gates to consult. */
static int enter_frontend_raw_mode(void)
{
	if (editor.rawmode) {
		return 0;
	}
	atexit(editor_at_exit);
	editor.rawmode = 1;
	kg_mouse_start();
	kg_bracketed_paste_start();
	return 0;
}
#endif

/* Raw mode: 1960 magic shit. */
int enable_raw_mode(int fd)
{
#ifdef KG_FUZZ
	(void)fd;
	editor.rawmode = 1;
	return 0;
#else
	if (kg_frontend_active()) {
		return enter_frontend_raw_mode();
	}
#ifdef _WIN32
	(void)fd;
	if (editor.rawmode) {
		return 0;
	}
	if (kg_console_enable() != 0) {
		errno = ENOTTY;
		return -1;
	}
	atexit(editor_at_exit);
	editor.rawmode = 1;
	kg_mouse_start();
	return 0;
#else
	struct termios raw;

	if (editor.rawmode) {
		return 0; /* Already enabled. */
	}
	if (!isatty(STDIN_FILENO)) {
		goto fatal;
	}
	atexit(editor_at_exit);
	if (tcgetattr(fd, &orig_termios) == -1) {
		goto fatal;
	}

	raw = orig_termios; /* modify the original mode */
	/* input modes: no break, no CR to NL, no parity check, no strip char,
	 * no start/stop output control. */
	raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
	/* output modes - disable post processing */
	raw.c_oflag &= ~(OPOST);
	/* control modes - set 8 bit chars */
	raw.c_cflag |= (CS8);
	/* local modes - choing off, canonical off, no extended functions,
	 * no signal chars (^Z,^C) */
	raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
	/* control chars - set return condition: min number of bytes and timer.
	 */
	raw.c_cc[VMIN] = 0; /* Return each byte, or zero for timeout. */
	raw.c_cc[VTIME] = 1; /* 100 ms timeout (unit is tens of second). */

	/* TCSADRAIN, not TCSAFLUSH: FLUSH discards input already queued in
	 * the pty, so a key typed before kg finishes starting -- type-ahead
	 * over a slow ssh link, or a test harness racing a sanitizer build
	 * -- silently vanishes, and a multi-byte sequence straddling the
	 * flush is beheaded (its tail then self-inserts).  Emacs keeps
	 * type-ahead; so do we. */
	if (tcsetattr(fd, TCSADRAIN, &raw) < 0) {
		goto fatal;
	}
	editor.rawmode = 1;
	/* The one place raw mode is entered, so the one place the
	 * alternate screen is asked for -- and the mouse and paste
	 * requests after it, so they go to the alternate buffer:
	 * startup, and every C-z resume. */
	kg_alt_screen_start();
	kg_mouse_start();
	kg_bracketed_paste_start();
	return 0;

fatal:
	errno = ENOTTY;
	return -1;
#endif
#endif
}

/* Bare ESC: nothing more arrived, or what did arrive names nothing kg
 * decodes.  A named base with no modifier, same as a deliberate press
 * of the Escape key. */
static struct key_event bare_esc(void)
{
	return (struct key_event) { KEY_BASE_ESC, 0 };
}

/* An SGR mouse report, "CSI < b ; x ; y M" (press) or "... m" (release);
 * the "CSI <" is already consumed.  The parameters are read here rather
 * than in src/mouse.c because the input queue's reader is private to
 * this file.
 *
 * Whatever the report says, and whether or not the mode is on, every
 * byte of it is consumed before returning: a mouse report must never
 * reach a buffer as text.  A byte that belongs to no report (or a report
 * longer than any terminal sends) ends the attempt as a bare ESC, the
 * same answer every other unrecognised escape sequence gets.  The event
 * handed back is acted on only by the main loop's keypress step; every
 * other key reader treats it as a key it has no binding for. */
static struct key_event parse_mouse_escape(int fd)
{
	char params[KG_MOUSE_PARAMS_MAX];
	size_t n = 0;
	unsigned char c;

	while (n < sizeof(params) - 1) {
		if (read_input_byte(fd, &c) != 1) {
			return bare_esc();
		}
		if (c == 'M' || c == 'm') {
			params[n] = '\0';
			kg_mouse_record(params, (char)c);
			return (struct key_event) { KEY_BASE_MOUSE, 0 };
		}
		if ((c < '0' || c > '9') && c != ';') {
			return bare_esc();
		}
		params[n++] = (char)c;
	}
	return bare_esc();
}

static int paste_buf_append(
    char **buf, size_t *len, size_t *cap, const char *s, size_t slen)
{
	if (slen == 0) {
		return 1;
	}
	if (*len + slen + 1 > *cap) {
		size_t new_cap = *cap ? *cap * 2 : 256;
		while (*len + slen + 1 > new_cap) {
			if (new_cap > SIZE_MAX / 2) {
				return 0;
			}
			new_cap *= 2;
		}
		char *new_buf = realloc(*buf, new_cap);
		if (!new_buf) {
			return 0;
		}
		*buf = new_buf;
		*cap = new_cap;
	}
	memcpy(*buf + *len, s, slen);
	*len += slen;
	(*buf)[*len] = '\0';
	return 1;
}

static size_t normalize_paste_newlines(char *buf, size_t len)
{
	size_t r = 0, w = 0;

	if (!buf) {
		return 0;
	}
	while (r < len) {
		if (buf[r] == '\r') {
			buf[w++] = '\n';
			r++;
			if (r < len && buf[r] == '\n') {
				r++;
			}
		} else {
			buf[w++] = buf[r++];
		}
	}
	buf[w] = '\0';
	return w;
}

/* Consume bracketed paste payload from fd until \x1b[201~ is encountered. */
static struct key_event parse_bracketed_paste(int fd)
{
	char *buf = NULL;
	size_t len = 0, cap = 0;
	int state = 0;
	unsigned char c;

	while (running) {
		if (read_input_byte(fd, &c) != 1) {
			break;
		}
		if (state == 0) {
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		} else if (state == 1) {
			if (c == '[') {
				state = 2;
				continue;
			}
			if (!paste_buf_append(&buf, &len, &cap, "\x1b", 1)) {
				break;
			}
			state = 0;
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		} else if (state == 2) {
			if (c == '2') {
				state = 3;
				continue;
			}
			if (!paste_buf_append(&buf, &len, &cap, "\x1b[", 2)) {
				break;
			}
			state = 0;
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		} else if (state == 3) {
			if (c == '0') {
				state = 4;
				continue;
			}
			if (!paste_buf_append(&buf, &len, &cap, "\x1b[2", 3)) {
				break;
			}
			state = 0;
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		} else if (state == 4) {
			if (c == '1') {
				state = 5;
				continue;
			}
			if (!paste_buf_append(&buf, &len, &cap, "\x1b[20", 4)) {
				break;
			}
			state = 0;
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		} else if (state == 5) {
			if (c == '~') {
				break;
			}
			if (!paste_buf_append(
				&buf, &len, &cap, "\x1b[201", 5)) {
				break;
			}
			state = 0;
			if (c == 0x1b) {
				state = 1;
				continue;
			}
		}
		char ch = (char)c;
		if (!paste_buf_append(&buf, &len, &cap, &ch, 1)) {
			break;
		}
	}
	len = normalize_paste_newlines(buf, len);
	kg_bracketed_paste_record(buf, len);
	return (struct key_event) { KEY_BASE_PASTE, 0 };
}

/* The longest key sequence accepted below is ESC [ 24 ; 8 ~ (7 bytes); the
 * longest report is kg -G's ESC [ 8 ; 10000 ; 10000 t (17).  Twenty-four
 * is a margin for terminal variants while still putting a hard bound on
 * hostile or truncated input.  The collector stops at the bound without
 * reading the byte after it, so a following key stays queued. */
#define KEY_ESCAPE_BYTES_MAX 24
#define KEY_ESCAPE_PARAM_MAX 3

struct escape_params {
	unsigned value[KEY_ESCAPE_PARAM_MAX];
	unsigned present;
	unsigned count;
};

struct terminal_key {
	unsigned code;
	int32_t base;
};

static const struct terminal_key final_keys[] = {
	{ 'A', KEY_BASE_UP },
	{ 'B', KEY_BASE_DOWN },
	{ 'C', KEY_BASE_RIGHT },
	{ 'D', KEY_BASE_LEFT },
	{ 'H', KEY_BASE_HOME },
	{ 'F', KEY_BASE_END },
	{ 'P', KEY_BASE_F1 },
	{ 'Q', KEY_BASE_F2 },
	{ 'R', KEY_BASE_F3 },
	{ 'S', KEY_BASE_F4 },
};

static const struct terminal_key tilde_keys[] = {
	{ 1, KEY_BASE_HOME },
	{ 2, KEY_BASE_INSERT },
	{ 3, KEY_BASE_DELETE },
	{ 4, KEY_BASE_END },
	{ 5, KEY_BASE_PRIOR },
	{ 6, KEY_BASE_NEXT },
	{ 7, KEY_BASE_HOME },
	{ 8, KEY_BASE_END },
	{ 11, KEY_BASE_F1 },
	{ 12, KEY_BASE_F2 },
	{ 13, KEY_BASE_F3 },
	{ 14, KEY_BASE_F4 },
	{ 15, KEY_BASE_F5 },
	{ 17, KEY_BASE_F6 },
	{ 18, KEY_BASE_F7 },
	{ 19, KEY_BASE_F8 },
	{ 20, KEY_BASE_F9 },
	{ 21, KEY_BASE_F10 },
	{ 23, KEY_BASE_F11 },
	{ 24, KEY_BASE_F12 },
};

static int32_t terminal_key_lookup(
    const struct terminal_key *keys, size_t count, unsigned code)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (keys[i].code == code) {
			return keys[i].base;
		}
	}
	return 0;
}

static int escape_param_digit(struct escape_params *params, unsigned digit)
{
	unsigned i;

	if (params->count == 0) {
		params->count = 1;
	}
	i = params->count - 1;
	if (params->value[i] > (UINT_MAX - digit) / 10) {
		return 0;
	}
	params->value[i] = params->value[i] * 10 + digit;
	params->present |= 1U << i;
	return 1;
}

static int escape_param_separator(struct escape_params *params)
{
	if (params->count == 0) {
		params->count = 1;
	}
	if (params->count >= KEY_ESCAPE_PARAM_MAX) {
		return 0;
	}
	params->count++;
	return 1;
}

static int escape_param_byte(struct escape_params *params, unsigned char c)
{
	if (c >= '0' && c <= '9') {
		return escape_param_digit(params, c - '0');
	}
	if (c == ';') {
		return escape_param_separator(params);
	}
	return 0;
}

/* Collect numeric CSI/SS3 parameters.  `used` includes ESC, the introducer
 * and `first`.  A final byte belongs to this sequence even when kg does not
 * implement it.  Once parameter grammar is invalid, consume through that
 * final within the fixed cap; the byte after the final stays queued. */
static int read_escape_params(int fd, unsigned char first, unsigned used,
    struct escape_params *params, unsigned char *final_byte)
{
	unsigned char c = first;
	int valid = 1;

	for (;;) {
		if (c >= 0x40 && c <= 0x7e) {
			*final_byte = c;
			return valid;
		}
		if (valid && !escape_param_byte(params, c)) {
			valid = 0;
		}
		if (used >= KEY_ESCAPE_BYTES_MAX
		    || read_input_byte(fd, &c) != 1) {
			return 0;
		}
		used++;
	}
}

/* xterm encodes Shift/Meta/Ctrl in bits 0/1/2 of modifier-1.  key_event's
 * bits deliberately have a different order, so translate rather than cast. */
static int xterm_modifier(unsigned value, uint8_t *mods)
{
	unsigned bits;

	if (value < 2 || value > 8) {
		return 0;
	}
	bits = value - 1;
	*mods = (uint8_t)(((bits & 1) ? KEY_MOD_SHIFT : 0)
	    | ((bits & 2) ? KEY_MOD_META : 0)
	    | ((bits & 4) ? KEY_MOD_CTRL : 0));
	return 1;
}

static int final_key_mods(const struct escape_params *params, int allow_bare,
    int allow_default, uint8_t *mods)
{
	if (params->count == 0) {
		if (!allow_bare) {
			return 0;
		}
		*mods = 0;
		return 1;
	}
	if (params->count != 2 || !(params->present & 2)
	    || (!allow_default && !(params->present & 1))
	    || ((params->present & 1) && params->value[0] != 1)) {
		return 0;
	}
	return xterm_modifier(params->value[1], mods);
}

static struct key_event decode_final_key(unsigned char final_byte,
    const struct escape_params *params, int allow_bare, int allow_default)
{
	int32_t base;
	uint8_t mods;

	base = terminal_key_lookup(
	    final_keys, sizeof(final_keys) / sizeof(*final_keys), final_byte);
	if (!base
	    || !final_key_mods(params, allow_bare, allow_default, &mods)) {
		return bare_esc();
	}
	return (struct key_event) { base, mods };
}

static struct key_event decode_tilde_key(const struct escape_params *params)
{
	int32_t base;
	uint8_t mods = 0;

	if ((params->present & 1) == 0 || params->count < 1) {
		return bare_esc();
	}
	base = terminal_key_lookup(tilde_keys,
	    sizeof(tilde_keys) / sizeof(*tilde_keys), params->value[0]);
	if (!base || params->count > 2) {
		return bare_esc();
	}
	if (params->count == 2
	    && (!(params->present & 2)
		|| !xterm_modifier(params->value[1], &mods))) {
		return bare_esc();
	}
	return (struct key_event) { base, mods };
}

static struct key_event decode_csi_key(
    unsigned char final_byte, const struct escape_params *params)
{
	int function_final;

	if (final_byte == '~') {
		return decode_tilde_key(params);
	}
	function_final = final_byte >= 'P' && final_byte <= 'S';
	return decode_final_key(
	    final_byte, params, !function_final, !function_final);
}

static struct key_event decode_ss3_key(
    unsigned char final_byte, const struct escape_params *params)
{
	if (final_byte == '~') {
		return bare_esc();
	}
	return decode_final_key(final_byte, params, 1, 0);
}

/* A size report from kg-gui, "CSI 8 ; rows ; cols t" (xterm's reply to
 * CSI 18 t), parked here for the reader to apply: it is not a key, so it
 * must never reach a macro or a prompt as one. */
static struct {
	int rows;
	int cols;
	bool pending;
} size_report;

static bool note_size_report(const struct escape_params *params)
{
	unsigned rows = params->value[1];
	unsigned cols = params->value[2];

	if (!kg_frontend_active() || params->count != 3 || params->value[0] != 8
	    || (params->present & 6) != 6) {
		return false;
	}
	size_report.rows = (int)(rows > KG_MAX_ROWS ? KG_MAX_ROWS + 1 : rows);
	size_report.cols = (int)(cols > KG_MAX_COLS ? KG_MAX_COLS + 1 : cols);
	size_report.pending = true;
	return true;
}

static void apply_window_size(int rows, int cols);

/* An OSC string from kg-gui (the clipboard), parked like the size report
 * for the same reason.  `len` counts the bytes between the introducer and
 * the terminator. */
static struct {
	char *data; /* NULL for a string dropped as oversize */
	size_t len;
	bool pending;
} osc_report;

static void clear_osc_report(void)
{
	free(osc_report.data);
	osc_report.data = NULL;
	osc_report.len = 0;
	osc_report.pending = false;
}

/* Hand a parked OSC string to the frontend and free it.  True when there
 * was one. */
static bool take_osc_report(void)
{
	if (!osc_report.pending) {
		return false;
	}
	if (osc_report.data) {
		kg_frontend_osc_in(osc_report.data, osc_report.len);
	}
	clear_osc_report();
	return true;
}

/* Collect an OSC body up to BEL or ESC \.  True only when properly
 * terminated and within KG_FRONTEND_OSC_MAX; an incomplete, aborted or
 * oversized string is discarded rather than handed to the clipboard. */
static bool collect_osc(int fd, char **buf, size_t *len)
{
	size_t cap = 0;
	bool overflow = false, terminated = false;
	unsigned char c;

	while (read_input_byte(fd, &c) == 1) {
		if (c == CTRL_G) {
			terminated = true;
			break;
		}
		if (c == ESC) {
			if (read_input_byte(fd, &c) == 1) {
				if (c == '\\') {
					terminated = true;
				} else {
					pushback_input_byte(c);
				}
			}
			break;
		}
		overflow = overflow || *len >= KG_FRONTEND_OSC_MAX
		    || !paste_buf_append(buf, len, &cap, (char *)&c, 1);
	}
	return terminated && !overflow;
}

/* ESC ] already consumed: collect the string up to BEL or ESC \.  Past
 * KG_FRONTEND_OSC_MAX the rest is read and dropped, so an oversized
 * string cannot leave its tail behind to be typed into a buffer. */
static struct key_event parse_osc(int fd)
{
	size_t len = 0;
	char *buf = NULL;

	if (!collect_osc(fd, &buf, &len)) {
		free(buf);
		buf = NULL;
		len = 0;
	}
	free(osc_report.data);
	osc_report.data = buf;
	osc_report.len = len;
	osc_report.pending = true;
	return bare_esc();
}

/* Apply a parked size report.  True when there was one. */
static bool take_size_report(void)
{
	if (!size_report.pending) {
		return false;
	}
	size_report.pending = false;
	apply_window_size(size_report.rows, size_report.cols);
	return true;
}

/* The CSI sequences that are not keys: the bracketed paste start, whose
 * payload is read here, and kg -G's size report, parked for the reader
 * and answered as bare ESC.  True when `final_byte` and `params` were
 * one of them, with the event to hand back in *event. */
static bool csi_report(int fd, unsigned char final_byte,
    const struct escape_params *params, struct key_event *event)
{
	if (final_byte == '~' && params->count == 1
	    && params->value[0] == 200) {
		*event = parse_bracketed_paste(fd);
		return true;
	}
	if (final_byte == 't' && note_size_report(params)) {
		*event = bare_esc();
		return true;
	}
	return false;
}

static struct key_event parse_numeric_escape(
    int fd, unsigned char first, unsigned used, int ss3)
{
	struct escape_params params = { 0 };
	struct key_event report;
	unsigned char final_byte;

	if (!read_escape_params(fd, first, used, &params, &final_byte)) {
		return bare_esc();
	}
	if (!ss3 && csi_report(fd, final_byte, &params, &report)) {
		return report;
	}
	if (ss3) {
		return decode_ss3_key(final_byte, &params);
	}
	return decode_csi_key(final_byte, &params);
}

static struct key_event parse_csi(int fd)
{
	unsigned char first;

	if (read_input_byte(fd, &first) != 1) {
		return bare_esc();
	}
	if (first == '<') {
		return parse_mouse_escape(fd);
	}
	return parse_numeric_escape(fd, first, 3, 0);
}

/* ESC O: SS3 Home/End/F1-F4, including the parameterized modifier form
 * emitted by terminals that use SS3 rather than CSI for modified F-keys. */
static struct key_event parse_ss3(int fd)
{
	unsigned char first;

	if (read_input_byte(fd, &first) != 1) {
		return bare_esc();
	}
	return parse_numeric_escape(fd, first, 3, 1);
}

/* Decode an escape sequence (ESC byte already consumed) into a key_event. */
static struct key_event parse_escape_untimed(int fd)
{
	unsigned char first;
	struct key_event event;

	if (read_input_byte(fd, &first) != 1) {
		return bare_esc();
	}

	/* Meta+key: ESC followed by a single character */
	event = lookup_meta_key((char)first);
	if (event.base) {
		return event;
	}
	if (first >= '0' && first <= '9') {
		return (struct key_event) { '0' + (first - '0'), KEY_MOD_META };
	}
	/* ESC and then a key that is itself an escape sequence: ESC <f1>
	 * typed fast enough that both arrived inside the escape window, and
	 * the ESC ESC <sequence> some terminals send for Meta on a named
	 * key.  kg's ESC is a keymap PREFIX, so the answer has to be the
	 * same two events a slower ESC already produces -- a bare ESC now,
	 * the named key next -- and not what this used to do, which was to
	 * swallow the second sequence's introducer and leave the rest of it
	 * to land in the buffer as the text "[11~".  The ESC just read goes
	 * back at the head of the queue for the next reader to decode. */
	if (first == ESC) {
		pushback_input_byte(first);
		return bare_esc();
	}
	if (first == '[') {
		return parse_csi(fd);
	}
	if (first == ']' && kg_frontend_active()) {
		return parse_osc(fd);
	}
	if (first == 'O') {
		return parse_ss3(fd);
	}
	return bare_esc();
}

static struct key_event parse_escape(int fd)
{
	struct key_event event;

	escape_timed = kg_frontend_active();
	timed_ready = 0;
	event = parse_escape_untimed(fd);
	escape_timed = false;
	timed_ready = 0;
	return event;
}

enum kg_idle_wake kg_idle_wait(
    int fd, const int *extra, int count, int timeout_ms)
{
	struct pollfd pfd[1 + KG_ASYNC_WAIT_FDS_MAX];
	int nfds = 1;
	int rc;
	int i;

	KG_PERF_INC(KG_PERF_IDLE_WAIT);
	pfd[0].fd = fd;
	pfd[0].events = POLLIN;
	pfd[0].revents = 0;
	for (i = 0; i < count && nfds < (int)(sizeof(pfd) / sizeof(pfd[0]));
	    i++) {
		pfd[nfds].fd = extra[i];
		pfd[nfds].events = POLLIN;
		pfd[nfds].revents = 0;
		nfds++;
	}
	rc = poll(pfd, (unsigned long)nfds, timeout_ms);
	if (rc < 0) {
		/* Anything other than a signal is a poll kg cannot make;
		 * reported as the tick, so the editor keeps running its
		 * pollers rather than spinning on an error it cannot fix. */
		return (errno == EINTR) ? KG_IDLE_SIGNAL : KG_IDLE_TICK;
	}
	if (rc == 0) {
		KG_PERF_INC(KG_PERF_IDLE_TICK);
		return KG_IDLE_TICK;
	}
	if (pfd[0].revents & POLLIN) {
		return KG_IDLE_KEY;
	}
	if (pfd[0].revents) {
		return KG_IDLE_HANGUP;
	}
	KG_PERF_INC(KG_PERF_IDLE_FD_WAKE);
	return KG_IDLE_FD;
}

/* A monotonic clock in milliseconds, for the tick deadline below.  Monotonic
 * and not the wall clock, for the reason src/lsp_client.c gives about its
 * own deadlines: a clock that can be stepped is one an NTP correction can
 * move the next tick a day into the future. */
static long long idle_now_ms(void)
{
#ifdef _WIN32
	return (long long)GetTickCount64();
#else
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (long long)ts.tv_sec * 1000 + (long long)(ts.tv_nsec / 1000000);
#endif
}

/* Everything the editor does between keystrokes, once per tick.  This is
 * the block that used to hang off the 100 ms read timeout, and it still
 * runs at exactly that cadence -- KG_IDLE_FD only ever gets the editor's
 * asynchronous subsystems polled sooner, never these. */
static void idle_tick_work(void)
{
	int changed = 0;

	changed |= autorevert_poll();
	changed |= compilation_poll();
	compilation_start_pending_restart();
	compilation_deliver_completion();
	/* Not part of `changed`: this only moves bytes fd -> queue and
	 * publishes events, so there is nothing here yet for a repaint to
	 * show -- the drain that would change the screen runs from a safe
	 * point, never from this idle loop. */
	kg_process_table_poll();
	/* Part of `changed`, unlike the line above: a protocol response may
	 * move point or the echo area from here, the way compilation_poll()
	 * may, so the frame it changed has to be repainted while the editor
	 * is still waiting for a key. */
	changed |= editor_async_poll();
	if (changed) {
		editor_refresh_screen();
	}
}

/* The main loop's wait: the terminal, every asynchronous subsystem's
 * descriptors, and whatever is left of the current tick.
 *
 * The tick is a DEADLINE rather than a duration, and exactly one place
 * moves it.  That is what keeps the pollers in idle_tick_work() at 100 ms
 * however often a chatty subsystem wakes the editor in between -- a wait
 * a descriptor ended early leaves the deadline where it was, so the tick
 * still lands when it would have landed. */
static enum kg_idle_wake idle_wait_polled(int fd)
{
	static long long next_tick;
	int fds[KG_ASYNC_WAIT_FDS_MAX];
	enum kg_idle_wake wake;
	long long now = idle_now_ms();
	int count;

	if (now < next_tick) {
		count = editor_async_wait_fds(fds, KG_ASYNC_WAIT_FDS_MAX);
		/* The destination is exactly the seam's bound, so the only
		 * -1 left would be a subsystem breaking its contract, and
		 * kg_idle_wait() would answer a negative count by waiting on
		 * the keyboard alone -- every asynchronous descriptor gone
		 * from the wait, no error anywhere, just an editor that has
		 * become slow.  It is asserted rather than tolerated. */
		assert(count >= 0);
		wake = kg_idle_wait(fd, fds, count, (int)(next_tick - now));
		if (wake != KG_IDLE_TICK) {
			return wake;
		}
		now = idle_now_ms();
	}
	next_tick = now + KG_IDLE_TICK_MS;
	return KG_IDLE_TICK;
}

static enum kg_idle_wake idle_wait(int fd)
{
#ifdef _WIN32
	/* A console handle is not something kg_poll() speaks to, so a console
	 * keeps the wait it always had: the read below blocks with the
	 * console's own timeout, and a read that comes back empty is its
	 * tick.  Under kg -G stdin is a pipe, which kg_poll() does speak
	 * to, and the loop above paces it as it does on POSIX. */
	if (!kg_frontend_active()) {
		(void)fd;
		return KG_IDLE_KEY;
	}
#endif
	return idle_wait_polled(fd);
}

/* Whether a byte is already queued for this reader, in which case there is
 * nothing to wait for.  Type-ahead read out of the terminal by the C-g
 * check lives there (reserve_pending_input()), and poll() knows nothing
 * about it. */
static int input_queued(int fd)
{
	if (pushback_byte_slot >= 0) {
		return 1;
	}
	return fd == STDIN_FILENO && pending_input_off < pending_input_len;
}

/* What the reader does next once a wait has ended. */
enum idle_next {
	IDLE_NEXT_READ, /* the terminal has a byte; go and get it */
	IDLE_NEXT_WAIT, /* whatever woke us is handled; wait again */
	IDLE_NEXT_STOP, /* the input stream is gone */
};

/* Act on why the wait ended.  Everything here is work the editor used to
 * do on the 100 ms read timeout, sorted by which of them the wait actually
 * woke for -- which is the whole of what the poll bought. */
static enum idle_next idle_dispatch(enum kg_idle_wake wake)
{
	switch (wake) {
	case KG_IDLE_KEY:
		return IDLE_NEXT_READ;
	case KG_IDLE_FD:
		/* An asynchronous subsystem, and only one of those: the pollers
		 * in idle_tick_work() keep their own cadence. */
		if (editor_async_poll()) {
			editor_refresh_screen();
		}
		break;
	case KG_IDLE_TICK:
		idle_tick_work();
		break;
	case KG_IDLE_SIGNAL:
		if (editor_process_pending_signals() == 1) {
			editor_refresh_screen();
		}
		break;
	case KG_IDLE_HANGUP:
		return IDLE_NEXT_STOP;
	}
	return IDLE_NEXT_WAIT;
}

/* Wait until this reader has a byte to read, doing whatever else the idle
 * loop owes anybody meanwhile.  A prompt's reader (`idle` off) waits in
 * the read() below instead, as it always has: a minibuffer must not be
 * redrawn, or silently reverted, under the user.  Returns 0 only when the
 * input stream is gone. */
static int wait_for_input(int fd, int idle)
{
	enum idle_next next = IDLE_NEXT_READ;

#ifdef KG_FUZZ
	/* The fuzz harness's input is a nonblocking pipe it holds both ends
	 * of, which poll(2) calls neither readable nor hung up once it is
	 * empty -- the wait would tick forever on input the harness has no
	 * more of.  The readers' old contract already ends the session on
	 * the EAGAIN that pipe returns, so the fuzz build goes straight to
	 * the read, exactly as it did when the read's timeout was the wait. */
	(void)fd;
	(void)idle;
	return 1;
#endif
	while (idle && !input_queued(fd)) {
		next = idle_dispatch(idle_wait(fd));
		if (next != IDLE_NEXT_WAIT) {
			break;
		}
	}
	return next != IDLE_NEXT_STOP;
}

/* Block until one input byte arrives, servicing signals and the idle
 * polls meanwhile.  `idle` selects the main-loop wait (the tick's pollers,
 * plus every asynchronous descriptor) over the plain one used by
 * minibuffer prompts, which reads the terminal and nothing else.  Returns
 * the byte, or -1 once the input stream is gone and the editor is shutting
 * down. */
static int read_key_byte(int fd, int idle)
{
	unsigned char c;
	int nread;

	while (1) {
		if (!wait_for_input(fd, idle)) {
			break;
		}
		nread = read_input_byte(fd, &c);
		if (nread > 0) {
			return c;
		}
		if (nread == 0) {
			if (idle) {
#ifdef _WIN32
				idle_tick_work(); /* the console's timeout */
				continue;
#else
				/* The wait said the terminal had a byte and
				 * it had none, which for a descriptor
				 * poll(2) called readable means end of
				 * input.  Polling it again would spin at
				 * full speed, so this ends the session the
				 * way an unreadable terminal does. */
				break;
#endif
			}
			compilation_poll();
			continue;
		}
		if (errno != EINTR) {
			break;
		}
		if (editor_process_pending_signals() == 1) {
			editor_refresh_screen();
		}
	}
	running = 0;
	return -1;
}

/* The byte reader and decoder of read_key_common(), looped so a size
 * report or clipboard string from kg-gui (neither is a key) is applied
 * and the read continues -- a macro or a prompt never sees them. */
static struct key_event read_decoded_event(int fd, int idle, int decode_escapes)
{
	struct key_event event;
	int c;

	for (;;) {
		c = read_key_byte(fd, idle);
		if (c < 0) {
			/* The GUI is gone and `running` is off, but a prompt
			 * loop only looks at what it reads: C-g is the one
			 * key every one of them answers by returning. */
			return kg_frontend_active()
			    ? key_event_from_byte(CTRL_G)
			    : (struct key_event) { 0, 0 };
		}
		if (decode_escapes && c == ESC) {
			event = parse_escape(fd);
			if (take_size_report()) {
				/* Not a key: resize and keep reading, so a
				 * macro or a prompt never sees it. */
				editor_refresh_screen();
				continue;
			}
			if (take_osc_report()) {
				continue; /* the clipboard, likewise */
			}
		} else if (decode_escapes) {
			event = key_event_from_byte(c);
		} else {
			event = (struct key_event) { c, 0 };
		}
		return event;
	}
}

/* Body shared by the three readers below: replay macro keys, read one
 * byte, optionally decode it (a bare byte through key_event_from_byte(),
 * an escape sequence through parse_escape()), and record the result for
 * a macro in progress.
 *
 * `decode_escapes` off is editor_read_raw_byte()'s case: the event
 * handed back is the byte itself, base equal to the byte and no
 * modifier, because nothing downstream wants it decoded -- quoted-insert
 * inserts exactly the byte typed, and a UTF-8 continuation byte is not a
 * key at all.  A byte recovered from the unread slot or a macro in
 * replay is a byte that was itself read by one of the three readers, so
 * it is decoded (or not) the same way here as it would have been the
 * first time; the macro queue holds whichever shape its reader already
 * produced, and is returned as-is. */
static struct key_event read_key_common(int fd, int idle, int decode_escapes)
{
	struct key_event event;

	if (unread_key_slot >= 0) {
		int raw = unread_key_slot;

		unread_key_slot = -1;
		return decode_escapes ? key_event_from_byte(raw)
				      : (struct key_event) { raw, 0 };
	}
	if (macro_next_key(&event)) {
		return event;
	}

	event = read_decoded_event(fd, idle, decode_escapes);
	macro_on_key(event);
	return event;
}

/* Read a key from the terminal in raw mode, decoding escape sequences.
 * During macro replay returns pre-recorded keys; during recording saves
 * every key so the full sequence (including sub-prompt characters) is
 * captured in one place. */
struct key_event editor_read_key(int fd) { return read_key_common(fd, 0, 1); }

/* Read a single byte from the terminal without decoding escape sequences.
 * Used by quoted-insert so that an ESC, an arrow-key prefix, or any other
 * byte the user is trying to embed literally ends up in the buffer as
 * itself rather than being interpreted as the start of a meta key. */
int editor_read_raw_byte(int fd) { return (int)read_key_common(fd, 0, 0).base; }

/* Collect the UTF-8 sequence a terminal sends for one multi-byte
 * character: `lead` is the byte already read, the continuation bytes are
 * read here.  `seq` must hold 4 bytes.  Returns the sequence length, or 0
 * when `lead` starts nothing (ASCII or a byte no sequence begins with) or
 * the promised continuation bytes never arrived — callers drop the input
 * rather than store half a character. */
int editor_read_utf8_seq(int fd, int lead, char *seq)
{
	int need, i;

	if (lead > 0xFF) {
		return 0; /* one of the >0xFF soft key codes */
	}
	need = utf8_lead_extra((unsigned char)lead);
	if (need == 0) {
		return 0; /* ASCII, or a byte no sequence starts with */
	}
	seq[0] = (char)lead;
	for (i = 1; i <= need; i++) {
		int b = editor_read_raw_byte(fd);

		if (!running) {
			return 0;
		}
		if (!utf8_is_cont((unsigned char)b)) {
			/* The promised continuation never came, so the lead
			 * is dropped -- but the byte that ended the sequence
			 * is a keystroke in its own right and used to be
			 * swallowed with it: typing a corrupt lead and then
			 * "A" lost the A.  Hand it back to the reader. */
			unread_key(b);
			return 0;
		}
		seq[i] = (char)b;
	}
	return need + 1;
}

/* Top-level main-loop variant of editor_read_key: while waiting for the
 * next key, run the auto-revert poll on every 100 ms read timeout so
 * external file changes are noticed without requiring a keystroke.
 * Minibuffer prompts and y/n confirmations call the plain editor_read_key
 * instead so they aren't redrawn (or silently reverted) under the user. */
struct key_event editor_read_key_idle(int fd)
{
	return read_key_common(fd, 1, 1);
}

/* One numeric field of a terminal report: at least one decimal digit and
 * nothing else.  The running value stops growing well below INT_MAX, so
 * a long digit run saturates instead of overflowing; what it saturates
 * to is far past any real terminal, and kg_normalize_window_size()
 * throws it out. */
static int parse_report_field(const char **p, int *out)
{
	const char *s = *p;
	int v = 0;

	if (*s < '0' || *s > '9') {
		return -1;
	}
	while (*s >= '0' && *s <= '9') {
		if (v <= KG_MAX_ROWS) {
			v = v * 10 + (*s - '0');
		}
		s++;
	}
	*p = s;
	*out = v;
	return 0;
}

/* Parse a DSR cursor-position report, exactly "ESC [ <rows> ; <cols> R":
 * decimal digits only in both fields, no sign, no other parameter bytes,
 * nothing after the R.  Returns 0 with *rows and *cols set, else -1.
 *
 * sscanf("%d;%d") accepted a leading '-', ignored whatever followed the
 * numbers, and had undefined behaviour on a digit run that overflows
 * int.  The reply comes from the terminal, which is not a trusted source
 * of any of that: a stray paste can forge one. */
int kg_parse_cursor_report(const char *buf, int *rows, int *cols)
{
	const char *p = buf;

	if (p[0] != ESC || p[1] != '[') {
		return -1;
	}
	p += 2;
	if (parse_report_field(&p, rows) != 0 || *p++ != ';') {
		return -1;
	}
	if (parse_report_field(&p, cols) != 0 || *p++ != 'R') {
		return -1;
	}
	return *p == '\0' ? 0 : -1;
}

/* 1 with a usable size in the two out-parameters, 0 when the probe
 * result is not a plausible terminal size at all.
 *
 * Below the minimum the size is clamped up rather than refused: clamping
 * keeps win_reflow()'s row total consistent and needs no separate
 * "terminal too small" render path.  Above the maximum it is refused --
 * the frame buffer's arithmetic is int (display.c), so rows * cols has
 * to stay far from INT_MAX, and a terminal that large does not exist. */
int kg_normalize_window_size(int rows, int cols, int *out_rows, int *out_cols)
{
	if (rows <= 0 || cols <= 0 || rows > KG_MAX_ROWS
	    || cols > KG_MAX_COLS) {
		return 0;
	}
	*out_rows = rows < KG_MIN_ROWS ? KG_MIN_ROWS : rows;
	*out_cols = cols < KG_MIN_COLS ? KG_MIN_COLS : cols;
	return 1;
}

/* Use the ESC [6n escape sequence to query the horizontal cursor position
 * and return it. On error -1 is returned, on success the position of the
 * cursor is stored at *rows and *cols and 0 is returned. */
int get_cursor_position(int ifd, int ofd, int *rows, int *cols)
{
#ifdef KG_FUZZ
	(void)ifd;
	(void)ofd;
	*rows = win_total_rows ? win_total_rows : 24;
	*cols = win_total_cols ? win_total_cols : 80;
	return 0;
#elif defined(_WIN32)
	(void)ifd;
	return kg_console_window_size(ofd, rows, cols);
#else
	unsigned int i = 0;
	char buf[32];

	if (!isatty(ifd) || !isatty(ofd)) {
		return -1;
	}

	/* Report cursor location */
	if (write(ofd, "\x1b[6n", 4) != 4) {
		return -1;
	}

	/* Read the response: ESC [ rows ; cols R */
	while (i < sizeof(buf) - 1) {
		ssize_t nread = read(ifd, buf + i, 1);
		if (nread == -1) {
			if (errno == EINTR) {
				if (editor_process_pending_signals() == 1) {
					editor_refresh_screen();
				}
				continue;
			}
			break;
		}
		if (nread == 0) {
			break;
		}
		i++;
		if (buf[i - 1] == 'R') {
			break;
		}
	}
	buf[i] = '\0';

	return kg_parse_cursor_report(buf, rows, cols);
#endif
}

/* Try to get the number of columns in the current terminal. If the ioctl()
 * call fails the function will try to query the terminal itself.
 * Returns 0 on success, -1 on error. */
int get_window_size(int ifd, int ofd, int *rows, int *cols)
{
#ifdef KG_FUZZ
	(void)ifd;
	(void)ofd;
	*rows = 24;
	*cols = 80;
	return 0;
#elif defined(_WIN32)
	(void)ifd;
	if (kg_console_window_size(ofd, rows, cols) != 0
	    || !kg_normalize_window_size(*rows, *cols, rows, cols)) {
		return -1;
	}
	return 0;
#else
	struct winsize ws;

	if (ioctl(ofd, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0
	    || ws.ws_row == 0) {
		/* ioctl() failed. Try to query the terminal itself. */
		int orig_row, orig_col, retval;

		/* Get the initial position so we can restore it later. */
		retval = get_cursor_position(ifd, ofd, &orig_row, &orig_col);
		if (retval == -1) {
			goto failed;
		}

		/* Go to right/bottom margin and get position. */
		if (write(ofd, "\x1b[999C\x1b[999B", 12) != 12) {
			goto failed;
		}
		retval = get_cursor_position(ifd, ofd, rows, cols);
		if (retval == -1) {
			goto failed;
		}

		/* Restore position. */
		char seq[32];
		snprintf(seq, 32, "\x1b[%d;%dH", orig_row, orig_col);
		if (write(ofd, seq, strlen(seq)) == -1) {
			/* Can't recover... */
		}
	} else {
		*cols = ws.ws_col;
		*rows = ws.ws_row;
	}
	/* Neither source is trusted: the ioctl reports whatever the kernel
	 * was last told, and the DSR reply comes off the wire.  An
	 * implausible answer is an error, so the caller's retry loop gets
	 * another go rather than laying out to it. */
	if (!kg_normalize_window_size(*rows, *cols, rows, cols)) {
		goto failed;
	}
	return 0;

failed:
	return -1;
#endif
}

/* Adopt a new terminal size: the windows reflow to it, or, when
 * win_init() has not run yet, the single viewport takes it directly
 * (two rows go to the status and echo lines). */
static void apply_window_size(int rows, int cols)
{
	/* Last gate before the layout: whatever route the numbers took to
	 * get here, nothing below this line sees a zero, a negative or an
	 * absurd dimension. */
	if (!kg_normalize_window_size(rows, cols, &rows, &cols)) {
		return;
	}
	win_total_rows = rows;
	win_total_cols = cols;
	if (win_count > 0) {
		win_reflow();
	} else {
		wcur()->h = rows - 2;
		wcur()->w = cols;
	}
}

/* Probe terminal dimensions using ANSI escape sequences, bypassing ioctl.
 * Necessary on serial consoles where SIGWINCH is never delivered and
 * TIOCGWINSZ may return stale host-side values.
 * Saves and restores cursor position around the probe. */
void probe_window_size(void)
{
	if (kg_frontend_active()) {
		return;
	}
#ifdef KG_FUZZ
	win_total_rows = 24;
	win_total_cols = 80;
	wcur()->h = 22;
	wcur()->w = 80;
	return;
#elif defined(_WIN32)
	update_window_size();
	return;
#else
	int new_rows, new_cols, orig_row, orig_col;
	char seq[32];

	if (get_cursor_position(
		STDIN_FILENO, STDOUT_FILENO, &orig_row, &orig_col)
	    == -1) {
		return;
	}

	/* Drive cursor to the bottom-right corner, then read back position. */
	if (write(STDOUT_FILENO, "\x1b[999B\x1b[999C", 12) != 12) {
		goto restore;
	}
	if (get_cursor_position(
		STDIN_FILENO, STDOUT_FILENO, &new_rows, &new_cols)
	    == -1) {
		goto restore;
	}

	if (new_rows != win_total_rows || new_cols != win_total_cols) {
		apply_window_size(new_rows, new_cols);
	}

restore:
	snprintf(seq, sizeof(seq), "\x1b[%d;%dH", orig_row, orig_col);
	(void)tty_write(seq, strlen(seq));
#endif
}

/* Seed 24x80 only before the first size arrives: a stray SIGWINCH from a
 * parent terminal must never reset a resized kg-gui frame back to 24x80. */
static void frontend_seed_size(void)
{
	if (win_total_rows == 0) {
		apply_window_size(24, 80);
	}
}

void update_window_size(void)
{
	if (kg_frontend_active()) {
		frontend_seed_size();
		return;
	}
#ifdef KG_FUZZ
	apply_window_size(24, 80);
	return;
#elif defined(_WIN32)
	int rows, cols;

	if (get_window_size(STDIN_FILENO, STDOUT_FILENO, &rows, &cols) == 0) {
		apply_window_size(rows, cols);
	}
	return;
#else
	const int max_attempts = 3;
	int new_rows, new_cols;
	int attempts = 0;

	/* Try to get window size with retry logic */
	while (attempts < max_attempts) {
		if (get_window_size(
			STDIN_FILENO, STDOUT_FILENO, &new_rows, &new_cols)
		    == 0) {
			apply_window_size(new_rows, new_cols);
			return;
		}

		attempts++;
		if (attempts < max_attempts) {
			/* Brief delay before retry (10ms) */
			usleep(10000);
		}
	}

	/* If all attempts failed, keep current dimensions and warn user */
	editor_set_status_message("Warning: failed updating window size");
#endif
}

void handle_sig_winch(int unused __attribute__((unused)))
{
#ifdef KG_FUZZ
	(void)unused;
	update_window_size();
	return;
#elif defined(_WIN32)
	(void)unused;
	update_window_size();
#else
	int saved_errno = errno;
	pending_resize = 1;
	errno = saved_errno;
#endif
}

int editor_process_pending_signals(void)
{
#ifdef _WIN32
	return 0;
#else
	if (pending_resize) {
		pending_resize = 0;
		update_window_size();
		return 1;
	}
	return 0;
#endif
}

/* Suspend the editor (C-z): restore terminal, stop the process, then
 * re-enable raw mode and redraw when resumed with fg. */
void editor_suspend(void)
{
	if (kg_frontend_active()) {
		editor_set_status_message(
		    "Cannot suspend: this is a GUI frame");
		return;
	}
#ifdef KG_FUZZ
	return;
#elif defined(_WIN32)
	return;
#else
	int had_alt = kg_alt_screen_active();

	disable_raw_mode(STDIN_FILENO);
	/* Leaving the alternate screen already restored the shell's
	 * screen; only a session painted straight onto it needs the
	 * clear that used to be unconditional here. */
	if (!had_alt) {
		(void)tty_write("\x1b[2J\x1b[H", 7); /* clear, cursor home */
	}
	raise(SIGTSTP);
	/* Execution resumes here when the shell sends SIGCONT (fg). */
	enable_raw_mode(STDIN_FILENO);
	update_window_size();
	editor_refresh_screen();
#endif
}

void editor_frontend_await_size(int fd)
{
	unsigned char byte;

	if (!kg_frontend_active()
	    || kg_frontend_bytes_ready(fd, KG_FRONTEND_SIZE_WAIT_MS) == 0
	    || read_input_byte(fd, &byte) != 1) {
		return;
	}
	if (byte != ESC) {
		pushback_input_byte(byte);
		return;
	}
	/* Whatever follows the ESC is decoded like any other escape; only a
	 * size report is acted on here, anything else is a key typed before
	 * the first frame and is dropped as bare ESC would be. */
	(void)parse_escape(fd);
	(void)take_size_report();
	(void)take_osc_report();
}
