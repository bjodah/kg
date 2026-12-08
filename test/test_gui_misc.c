/* test_gui_misc.c -- gui/base64.c, gui/pointer.c, gui/config.c and
 * gui/child.c: the small portable pieces that need no kg to test. */

#include "../gui/child.h"
#include "../gui/config.h"
#include "../gui/pointer.h"
#include "../src/base64.h"
#include "test.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void roundtrip(const char *text, const char *encoded)
{
	size_t n = strlen(text);
	char enc[64];
	unsigned char dec[64];

	CHECK(kg_b64_encode((const unsigned char *)text, n, enc)
	    == strlen(encoded));
	enc[strlen(encoded)] = '\0';
	CHECK(strcmp(enc, encoded) == 0);
	CHECK(kg_b64_decode(encoded, strlen(encoded), dec) == (long)n);
	CHECK(memcmp(dec, text, n) == 0);
}

static void test_base64(void)
{
	unsigned char out[16];

	roundtrip("", "");
	roundtrip("f", "Zg==");
	roundtrip("fo", "Zm8=");
	roundtrip("foo", "Zm9v");
	roundtrip("foobar", "Zm9vYmFy");
	CHECK(kg_b64_decode("Zg=", 3, out) == -1); /* not whole quads */
	CHECK(kg_b64_decode("Z===", 4, out) == -1);
	CHECK(kg_b64_decode("Zg==Zg==", 8, out) == -1); /* padding mid-stream */
	CHECK(kg_b64_decode("Zm9!", 4, out) == -1);
	CHECK(kg_b64_decode("Zm8x", 4, out) == 3);
	CHECK(kg_b64_decode("Zh=a", 4, out) == -1);
}

static void test_pointer(void)
{
	int col, row;
	char out[GUI_MOUSE_BYTES_MAX];

	gui_mouse_cell(0, 0, 10, 20, 24, 80, &col, &row);
	CHECK(col == 1 && row == 1);
	gui_mouse_cell(95, 41, 10, 20, 24, 80, &col, &row);
	CHECK(col == 10 && row == 3);
	gui_mouse_cell(99999, 99999, 10, 20, 24, 80, &col, &row);
	CHECK(col == 80 && row == 24);
	gui_mouse_cell(-5, -5, 10, 20, 24, 80, &col, &row);
	CHECK(col == 1 && row == 1);
	gui_mouse_cell(5, 5, 0, 0, 24, 80, &col, &row);
	CHECK(col == 1 && row == 1);
	CHECK(gui_mouse_encode(GUI_MOUSE_PRESS, GUI_MOUSE_LEFT, 0, 3, 2, out)
	    > 0);
	CHECK(strcmp(out, "\x1b[<0;3;2M") == 0);
	gui_mouse_encode(
	    GUI_MOUSE_RELEASE, GUI_MOUSE_RIGHT, 1 | 2 | 4, 12, 7, out);
	CHECK(strcmp(out, "\x1b[<30;12;7m") == 0);
	gui_mouse_encode(GUI_MOUSE_MOTION, GUI_MOUSE_LEFT, 0, 1, 1, out);
	CHECK(strcmp(out, "\x1b[<32;1;1M") == 0);
	gui_mouse_encode(GUI_MOUSE_MOTION, -1, 0, 1, 1, out);
	CHECK(strcmp(out, "\x1b[<35;1;1M") == 0);
	gui_mouse_encode(GUI_MOUSE_PRESS, GUI_MOUSE_WHEEL_DOWN, 0, 4, 5, out);
	CHECK(strcmp(out, "\x1b[<65;4;5M") == 0);
	/* Truncated output must return 0 rather than a length past the buffer.
	 */
	CHECK(gui_mouse_encode(
		  GUI_MOUSE_PRESS, 1000000000, 0, -1000000000, -1000000000, out)
	    == 0);
}

static void test_config(void)
{
	struct gui_config c;
	char err[128];

	gui_config_defaults(&c);
	CHECK(strcmp(c.font, "Monospace") == 0 && c.font_size == 12);
	CHECK(gui_config_parse_line(&c, "# comment\n", err, sizeof(err)) == 0);
	CHECK(gui_config_parse_line(&c, "   \n", err, sizeof(err)) == 0);
	CHECK(gui_config_parse_line(
		  &c, "font = DejaVu Sans Mono\n", err, sizeof(err))
	    == 0);
	CHECK(strcmp(c.font, "DejaVu Sans Mono") == 0);
	CHECK(
	    gui_config_parse_line(&c, "font_size=13.5", err, sizeof(err)) == 0);
	CHECK(c.font_size == 13.5);
	CHECK(
	    gui_config_parse_line(&c, "background = #102030", err, sizeof(err))
	    == 0);
	CHECK(c.background == 0x102030);
	CHECK(gui_config_parse_line(&c, "color15 = #ffffff", err, sizeof(err))
	    == 0);
	CHECK(c.palette[15] == 0xffffff);
	CHECK(
	    gui_config_parse_line(&c, "font_size = 2", err, sizeof(err)) == -1);
	CHECK(strstr(err, "font_size") != NULL && c.font_size == 13.5);
	CHECK(
	    gui_config_parse_line(&c, "cursor = red", err, sizeof(err)) == -1);
	CHECK(gui_config_parse_line(&c, "color16 = #000000", err, sizeof(err))
	    == -1);
	CHECK(gui_config_parse_line(&c, "frobnicate = 1", err, sizeof(err))
	    == -1);
	CHECK(strstr(err, "unknown setting") != NULL);
	CHECK(gui_config_parse_line(&c, "no equals", err, sizeof(err)) == -1);
	CHECK(gui_config_parse_line(&c, "font_size = nan", err, sizeof(err))
	    == -1);
	CHECK(
	    gui_config_parse_line(&c, "background = #0x1234", err, sizeof(err))
	    == -1);
	CHECK(gui_config_parse_line(&c, "font = ", err, sizeof(err)) == -1);
	CHECK(strstr(err, "bad value") != NULL);
}

static int warnings;
static void count_warning(const char *message)
{
	(void)message;
	warnings++;
}

static void test_config_load(void)
{
	struct gui_config c;
	char path[256], home[256];
	FILE *fp;

	snprintf(path, sizeof(path), "/tmp/kg-gui-conf-%d", (int)getpid());
	fp = fopen(path, "w");
	CHECK(fp != NULL);
	if (!fp) {
		return;
	}
	fputs("font_size = 9\nbogus\ncolor1 = #010203\n", fp);
	fclose(fp);
	gui_config_defaults(&c);
	CHECK(gui_config_load(&c, path, count_warning) == 1 && warnings == 1);
	CHECK(c.font_size == 9 && c.palette[1] == 0x010203);
	unlink(path);
	CHECK(gui_config_load(&c, path, NULL) == 0); /* missing: not an error */
	setenv("XDG_CONFIG_HOME", "/xdg", 1);
	gui_config_path(home, sizeof(home));
	CHECK(strcmp(home, "/xdg/kg/gui.conf") == 0);
	setenv("XDG_CONFIG_HOME", "relative", 1);
	setenv("HOME", "/h", 1);
	gui_config_path(home, sizeof(home));
	CHECK(strcmp(home, "/h/.config/kg/gui.conf") == 0);
}

/* A stand-in "kg" that ignores -G and its arguments: cat on stdin, a word
 * on stderr first, then the status it was asked for. */
static void write_fake_kg(const char *path)
{
	FILE *fp = fopen(path, "w");

	CHECK(fp != NULL);
	if (!fp) {
		return;
	}
	fputs("#!/bin/sh\necho \"hello $TERM\" >&2\ncat\nexit 3\n", fp);
	fclose(fp);
	chmod(path, 0755);
}

static void test_child(void)
{
	struct gui_child c;
	char path[256], buf[256], desc[64], big[200000];
	size_t got = 0, sent = 0;
	int spins = 0;

	snprintf(path, sizeof(path), "/tmp/kg-gui-fake-%d", (int)getpid());
	write_fake_kg(path);
	unsetenv("TERM");
	CHECK(gui_child_spawn(&c, path, NULL) == 0);
	/* 200 KB through a 64 KB pipe and back: the queue and the
	 * non-blocking reads must carry it without a deadlock. */
	CHECK(gui_child_write(&c, "", 0) == 0);
	memset(big, 'z', sizeof(big));
	CHECK(gui_child_write(&c, big, sizeof(big)) == 0);
	while (got < sizeof(big) && spins++ < 5000) {
		ssize_t n = gui_child_read(&c, buf, sizeof(buf));

		if (n > 0) {
			got += (size_t)n;
		} else if (n < 0) {
			break;
		} else {
			(void)gui_child_flush(&c);
			usleep(1000);
		}
	}
	CHECK(got == sizeof(big));
	/* Oversize queue buffer is released once fully flushed. */
	CHECK(gui_child_flush(&c) == 0 && c.queue_cap == 0);
	(void)sent;
	close(c.in_fd);
	c.in_fd = -1;
	CHECK(gui_child_reap(&c, true));
	CHECK(WEXITSTATUS(c.status) == 3);
	gui_child_pump_stderr(&c);
	CHECK(strstr(c.err_tail, "hello xterm-256color") != NULL);
	gui_child_describe_exit(&c, desc, sizeof(desc));
	CHECK(strcmp(desc, "kg exited with status 3") == 0);
	gui_child_close(&c);
	unlink(path);
	/* A kg that cannot be found is an error, not a hang. */
	CHECK(gui_child_spawn(&c, "/nonexistent/kg", NULL) == -1);
}

static void test_find_kg(void)
{
	char out[256];

	setenv("KG_GUI_KG", "/somewhere/kg", 1);
	gui_child_find_kg(out, sizeof(out));
	CHECK(strcmp(out, "/somewhere/kg") == 0);
	unsetenv("KG_GUI_KG");
	gui_child_find_kg(out, sizeof(out));
	CHECK(out[0] != '\0');
}

int main(void)
{
	RUN(test_base64);
	RUN(test_pointer);
	RUN(test_config);
	RUN(test_config_load);
	RUN(test_child);
	RUN(test_find_kg);
	return test_summary();
}
