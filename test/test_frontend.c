/* test_frontend.c -- `src/kg -G` end to end over pipes, with gui/vtgrid
 * as the screen: what kg-gui sees, headless.  Every case that drives the
 * editor also asserts the grid's `unknown` counter is zero, so a new
 * sequence kg learns to emit is noticed here the day it lands.
 *
 * The real editor is spawned (the Makefile makes this binary depend on
 * src/kg), which is also what exercises the src/frontend*.c paths for the
 * coverage ratchet.  KG_TEST_TIME_SCALE stretches the waits. */

#include "../gui/child.h"
#include "../gui/pointer.h"
#include "../gui/vtgrid.h"
#include "test.h"
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct session {
	struct gui_child child;
	struct vt_grid grid;
	char *raw; /* every byte kg wrote */
	size_t raw_len, raw_cap;
};

static double time_scale(void)
{
	const char *text = getenv("KG_TEST_TIME_SCALE");
	double v = text ? atof(text) : 1.0;

	return v >= 1.0 ? v : 1.0;
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void keep_raw(struct session *s, const char *buf, size_t n)
{
	if (s->raw_len + n + 1 > s->raw_cap) {
		char *grown = realloc(s->raw, (s->raw_len + n + 1) * 2);

		if (!grown) {
			abort();
		}
		s->raw = grown;
		s->raw_cap = (s->raw_len + n + 1) * 2;
	}
	memcpy(s->raw + s->raw_len, buf, n);
	s->raw_len += n;
	s->raw[s->raw_len] = '\0';
}

/* Read until kg has been quiet for `quiet_ms` (or `limit_ms` passes, or it
 * hangs up), feeding the grid.  Returns false at end of file. */
static bool pump(struct session *s, int quiet_ms, int limit_ms)
{
	long long start = now_ms(), last = start;
	char buf[4096];

	quiet_ms = (int)(quiet_ms * time_scale());
	limit_ms = (int)(limit_ms * time_scale());
	for (;;) {
		struct pollfd pfd[2] = { { s->child.out_fd, POLLIN, 0 },
			{ s->child.in_fd, POLLOUT, 0 } };
		ssize_t n;

		(void)gui_child_flush(&s->child);
		if (poll(pfd, 1, 20) > 0) {
			n = gui_child_read(&s->child, buf, sizeof(buf));
			if (n < 0) {
				return false;
			}
			if (n > 0) {
				vt_grid_feed(&s->grid, buf, (size_t)n);
				keep_raw(s, buf, (size_t)n);
				last = now_ms();
			}
		}
		if (now_ms() - last >= quiet_ms
		    || now_ms() - start >= limit_ms) {
			return true;
		}
	}
}

static void send(struct session *s, const char *bytes)
{
	gui_child_write(&s->child, bytes, strlen(bytes));
	pump(s, 120, 4000);
}

static void send_size(struct session *s, int rows, int cols)
{
	char buf[48];

	snprintf(buf, sizeof(buf), "\x1b[8;%d;%dt", rows, cols);
	send(s, buf);
	vt_grid_resize(&s->grid, rows, cols);
	/* kg repaints in full after a size report; the grid was blanked, so
	 * make it. */
	send(s, "\x0c"); /* C-l */
}

/* NULL: no init file, since the box's own is not ours.  A case that wants
 * one points this at a directory and passes it through $XDG_CONFIG_HOME. */
static const char *init_dir;

static bool start(struct session *s, int rows, int cols, char *const *args)
{
	char *argv[8] = { (char *)"-Q", NULL };
	char buf[48];
	size_t n = 1;

	memset(s, 0, sizeof(*s));
	if (init_dir) {
		n = 0;
		setenv("XDG_CONFIG_HOME", init_dir, 1);
	}
	while (args && *args && n < 7) {
		argv[n++] = *args++;
	}
	argv[n] = NULL;
	if (gui_child_spawn(&s->child, "src/kg", argv) != 0
	    || vt_grid_init(&s->grid, rows, cols) != 0) {
		return false;
	}
	snprintf(buf, sizeof(buf), "\x1b[8;%d;%dt", rows, cols);
	gui_child_write(&s->child, buf, strlen(buf));
	pump(s, 300, 6000);
	return true;
}

static void finish(struct session *s)
{
	int spins = 0;

	close(s->child.in_fd);
	s->child.in_fd = -1;
	while (!gui_child_reap(&s->child, false) && spins++ < 300) {
		char buf[4096];

		(void)gui_child_read(&s->child, buf, sizeof(buf));
		usleep(10000);
	}
	gui_child_close(&s->child);
	vt_grid_free(&s->grid);
	free(s->raw);
}

static bool grid_has(struct session *s, const char *text)
{
	char row[512];
	int r;

	for (r = 0; r < s->grid.rows; r++) {
		vt_grid_row_text(&s->grid, r, row, sizeof(row));
		if (strstr(row, text)) {
			return true;
		}
	}
	return false;
}

static int count_in_raw(const struct session *s, const char *needle)
{
	const char *p = s->raw ? s->raw : "";
	int n = 0;

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += strlen(needle);
	}
	return n;
}

static void dump_screen(struct session *s)
{
	char row[512];
	int r;

	for (r = 0; r < s->grid.rows; r++) {
		vt_grid_row_text(&s->grid, r, row, sizeof(row));
		fprintf(stderr, "       |%s\n", row);
	}
}

#define CHECK_SCREEN(s, cond)                                                  \
	do {                                                                   \
		bool ok_ = (cond);                                             \
		CHECK(ok_);                                                    \
		if (!ok_) {                                                    \
			dump_screen(s);                                        \
		}                                                              \
	} while (0)

static void test_size_handshake_and_typing(void)
{
	struct session s;
	char row[256];

	CHECK(start(&s, 12, 50, NULL));
	/* The size came in band: the mode line is on row 11 - 1, the echo
	 * area on the last. */
	CHECK_SCREEN(&s, s.grid.rows == 12);
	vt_grid_row_text(&s.grid, 10, row, sizeof(row));
	CHECK_SCREEN(&s, strstr(row, "*scratch*") != NULL);
	CHECK(s.grid.mouse_on && s.grid.paste_on && !s.grid.alt_screen);
	send(&s, "hello");
	CHECK_SCREEN(&s, grid_has(&s, "hello"));
	CHECK(s.grid.unknown == 0);
	CHECK(s.grid.frames > 1 && !s.grid.in_frame);
	finish(&s);
}

static void test_resize_in_band(void)
{
	struct session s;
	char row[256];

	CHECK(start(&s, 12, 50, NULL));
	send(&s, "abc");
	send_size(&s, 8, 30);
	vt_grid_row_text(&s.grid, 6, row, sizeof(row));
	CHECK_SCREEN(&s, strstr(row, "*scratch*") != NULL);
	CHECK_SCREEN(&s, grid_has(&s, "abc"));
	/* A stray SIGWINCH or C-l must never reset a resized GUI frame back
	 * to the 24x80 fallback. */
	kill(s.child.pid, SIGWINCH);
	send(&s, "\x0c");
	vt_grid_row_text(&s.grid, 6, row, sizeof(row));
	CHECK_SCREEN(&s, strstr(row, "*scratch*") != NULL);
	/* A resize in the middle of a prompt neither cancels it nor lands in
	 * the buffer as text. */
	send(&s, "\x18\x62"); /* C-x b */
	send(&s, "\x1b[8;9;40t");
	vt_grid_resize(&s.grid, 9, 40);
	send(&s, "\x0c");
	CHECK_SCREEN(&s, grid_has(&s, "Buffer:"));
	send(&s, "\x07"); /* C-g */
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_prompt_eof_exits(void)
{
	struct session s;
	int spins = 0;

	CHECK(start(&s, 10, 40, NULL));
	send(
	    &s, "\x18\x06"); /* C-x C-f: a prompt, which reads with idle == 0 */
	CHECK_SCREEN(&s, grid_has(&s, "Open file:"));
	close(s.child.in_fd);
	s.child.in_fd = -1;
	while (!gui_child_reap(&s.child, false) && spins++ < 300) {
		if (pump(&s, 10, 20)) {
			continue;
		}
		usleep(10000);
	}
	/* Without the EOF rule this spins at 100% CPU forever. */
	CHECK(s.child.exited);
	finish(&s);
}

static void test_bare_esc_does_not_hang_or_merge(void)
{
	struct session s;

	CHECK(start(&s, 10, 40, NULL));
	send(&s, "ab");
	send(&s, "\x1b"); /* bare ESC, nothing after it for a while */
	pump(&s, 300, 2000);
	send(&s, "\x07"); /* C-g cancels the pending ESC prefix */
	send(&s, "c");
	CHECK_SCREEN(&s, grid_has(&s, "abc"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_clipboard_out_is_debounced(void)
{
	struct session s;

	CHECK(start(&s, 12, 50, NULL));
	send(&s, "abc");
	send(&s, "\x01\x0b"); /* C-a C-k */
	CHECK(count_in_raw(&s, "\x1b]52;c;YWJj\x1b\\") == 1);
	/* A single C-u 100 C-k over many lines is one command: one payload. */
	send(&s, "\x1b[200~l1\nl2\nl3\nl4\nl5\n\x1b[201~");
	send(&s, "\x1b<");
	CHECK(count_in_raw(&s, "\x1b]52;c;") == 1);
	send(&s,
	    "\x15"
	    "100\x0b");
	CHECK_SCREEN(&s, count_in_raw(&s, "\x1b]52;c;") == 2);
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_clipboard_in_yanks_without_echo(void)
{
	struct session s;
	char osc[128];
	unsigned char *clip;
	size_t len;
	int before;

	CHECK(start(&s, 12, 50, NULL));
	snprintf(
	    osc, sizeof(osc), "\x1b]52;c;%s\x1b\\", "cGFzdGVk"); /* "pasted" */
	send(&s, osc);
	before = count_in_raw(&s, "\x1b]52;c;");
	send(&s, "\x19"); /* C-y */
	CHECK_SCREEN(&s, grid_has(&s, "pasted"));
	/* What the GUI just put there must not come straight back out. */
	CHECK(count_in_raw(&s, "\x1b]52;c;") == before);
	clip = vt_grid_take_clipboard(&s.grid, &len);
	CHECK(clip == NULL);
	free(clip);
	/* A bad payload is ignored, not inserted. */
	send(&s, "\x1b]52;c;@@@@\x1b\\");
	send(&s, "\x19");
	CHECK_SCREEN(&s, grid_has(&s, "pastedpasted"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_clipboard_reaches_prompt(void)
{
	struct session s;

	CHECK(start(&s, 12, 50, NULL));
	send(&s, "\x1b]52;c;eHl6\x1b\\"); /* "xyz" */
	send(&s, "\x13"); /* C-s: isearch, a prompt-like reader */
	send(&s, "\x19"); /* C-y in isearch yanks the kill ring */
	CHECK_SCREEN(&s, grid_has(&s, "xyz"));
	send(&s, "\x07\x07");
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static bool kg_has_lisp(void)
{
	FILE *fp = popen("src/kg -V", "r");
	char line[128] = "";

	if (fp) {
		(void)fgets(line, sizeof(line), fp);
		pclose(fp);
	}
	return strstr(line, "+lisp") != NULL;
}

static void write_init(const char *dir, const char *text)
{
	char path[256];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/kg", dir);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/kg/init.el", dir);
	fp = fopen(path, "w");
	CHECK(fp != NULL);
	if (fp) {
		fputs(text, fp);
		fclose(fp);
	}
}

/* (setq kg-gui-inhibit-clipboard t) in the init file keeps the clipboard
 * to the GUI's own business in both directions.  Needs Lisp to set it. */
static void test_clipboard_inhibit_variable(void)
{
	struct session s;
	char dir[64];

	if (!kg_has_lisp()) {
		return;
	}
	snprintf(dir, sizeof(dir), "/tmp/kg-frontend-%d", (int)getpid());
	mkdir(dir, 0755);
	write_init(dir, "(setq kg-gui-inhibit-clipboard t)\n");
	init_dir = dir;
	CHECK(start(&s, 12, 50, NULL));
	send(&s, "abc");
	send(&s, "\x01\x0b"); /* C-a C-k kills "abc" ... */
	CHECK(count_in_raw(&s, "\x1b]52;c;") == 0); /* ... silently */
	send(&s, "\x1b]52;c;eHl6\x1b\\"); /* and "xyz" is not taken in */
	send(&s, "\x19");
	CHECK_SCREEN(&s, grid_has(&s, "abc") && !grid_has(&s, "xyz"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
	init_dir = NULL;
	unsetenv("XDG_CONFIG_HOME");
	{
		char cmd[128];

		snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
		(void)system(cmd);
	}
}

static void test_title_follows_buffer(void)
{
	struct session s;

	CHECK(start(&s, 12, 50, NULL));
	CHECK(count_in_raw(&s, "\x1b]2;*scratch*\x1b\\") == 1);
	send(&s, "hello");
	send(&s,
	    "\x18"
	    "bnotes\r");
	CHECK(count_in_raw(&s, "\x1b]2;notes\x1b\\") == 1);
	CHECK(count_in_raw(&s, "\x1b]2;*scratch*\x1b\\") == 1);
	CHECK(strcmp(s.grid.title, "notes") == 0);
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_mouse_click_moves_point(void)
{
	struct session s;
	char seq[GUI_MOUSE_BYTES_MAX];

	CHECK(start(&s, 12, 50, NULL));
	send(&s, "hello world");
	CHECK(s.grid.mouse_on);
	gui_mouse_encode(GUI_MOUSE_PRESS, GUI_MOUSE_LEFT, 0, 3, 1, seq);
	send(&s, seq);
	gui_mouse_encode(GUI_MOUSE_RELEASE, GUI_MOUSE_LEFT, 0, 3, 1, seq);
	send(&s, seq);
	send(&s, "X");
	CHECK_SCREEN(&s, grid_has(&s, "heXllo world"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_suspend_is_refused(void)
{
	struct session s;

	CHECK(start(&s, 12, 50, NULL));
	send(&s, "\x1a"); /* C-z */
	CHECK_SCREEN(&s, grid_has(&s, "Cannot suspend"));
	send(&s, "ok");
	CHECK_SCREEN(&s, grid_has(&s, "ok"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

/* The sequences the plan promises the grid understands, from the screens
 * most likely to introduce a new one: the completion popup, a bold echo
 * message, a mode line and C-l. */
static void test_real_frames_have_no_unknown_sequences(void)
{
	struct session s;

	CHECK(start(&s, 24, 80, NULL));
	send(&s,
	    "int main(void)\n{\n\treturn 0; /* \xe4\xb8\xad \xc3\xa9 */\n}\n");
	send(&s,
	    "\x1b"
	    "x");
	send(&s, "goto");
	CHECK_SCREEN(&s, grid_has(&s, "goto-line"));
	send(&s, "\x07");
	send(&s, "\x0c");
	send(&s, "\x18\x32"); /* C-x 2: a second window and mode line */
	send(&s,
	    "\x18\x62"
	    "*Messages*\r");
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

static void test_command_line_files_and_flags(void)
{
	struct session s;
	char *args[] = { (char *)"-R", (char *)"/etc/hostname", NULL };

	CHECK(start(&s, 10, 60, args));
	CHECK_SCREEN(&s, grid_has(&s, "hostname"));
	CHECK(s.grid.unknown == 0);
	finish(&s);
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	RUN(test_size_handshake_and_typing);
	RUN(test_resize_in_band);
	RUN(test_prompt_eof_exits);
	RUN(test_bare_esc_does_not_hang_or_merge);
	RUN(test_clipboard_out_is_debounced);
	RUN(test_clipboard_in_yanks_without_echo);
	RUN(test_clipboard_reaches_prompt);
	RUN(test_clipboard_inhibit_variable);
	RUN(test_title_follows_buffer);
	RUN(test_mouse_click_moves_point);
	RUN(test_suspend_is_refused);
	RUN(test_real_frames_have_no_unknown_sequences);
	RUN(test_command_line_files_and_flags);
	return test_summary();
}
