/* test_gui_vtgrid.c -- gui/vtgrid.c on hand-written byte streams.  What
 * real kg output does to it is test_frontend.c's business. */

#include "../gui/vtgrid.h"
#include "test.h"
#include <stdlib.h>
#include <string.h>

static struct vt_grid g;

static void fresh(int rows, int cols)
{
	vt_grid_free(&g);
	CHECK(vt_grid_init(&g, rows, cols) == 0);
}

static void feed(const char *s) { vt_grid_feed(&g, s, strlen(s)); }

static int row_is(int row, const char *want)
{
	char buf[256];

	vt_grid_row_text(&g, row, buf, sizeof(buf));
	if (strcmp(buf, want) != 0) {
		fprintf(stderr, "       row %d is \"%s\", want \"%s\"\n", row,
		    buf, want);
		return 0;
	}
	return 1;
}

static void test_cup_text_and_clamp(void)
{
	fresh(3, 5);
	feed("\x1b[2;3Hab");
	CHECK(row_is(1, "  ab"));
	CHECK(g.cx == 4 && g.cy == 1);
	/* Past the right edge the cursor stays and the last cell is
	 * overwritten. */
	feed("cdef");
	CHECK(row_is(1, "  abf"));
	CHECK(g.cx == 4);
	feed("\x1b[99;99Hz");
	CHECK(row_is(2, "    z"));
	feed("\x1b[Hq");
	CHECK(row_is(0, "q"));
	CHECK(g.unknown == 0);
}

static void test_erase(void)
{
	fresh(3, 6);
	feed("\x1b[1;1Habcdef\x1b[2;1Hghijkl\x1b[1;3H\x1b[0K");
	CHECK(row_is(0, "ab"));
	feed("\x1b[2;3H\x1b[K");
	CHECK(row_is(1, "gh"));
	feed("\x1b[2;3H\x1b[1K");
	CHECK(row_is(1, ""));
	feed("\x1b[1;1Habcdef\x1b[2;1Hghijkl\x1b[2;2H\x1b[0J");
	CHECK(row_is(0, "abcdef") && row_is(1, "g"));
	feed("\x1b[2J");
	CHECK(row_is(0, "") && row_is(1, "") && row_is(2, ""));
	CHECK(g.unknown == 0);
}

static void test_sgr(void)
{
	const struct vt_cell *c;

	fresh(2, 10);
	feed("\x1b[1;1H\x1b[1;31ma\x1b[22;4mb\x1b[24;7;2mc\x1b[0md\x1b["
	     "96me\x1b[39mf");
	c = vt_grid_cell(&g, 0, 0);
	CHECK(c->fg == 2 && c->attrs == VT_BOLD);
	c = vt_grid_cell(&g, 0, 1);
	CHECK(c->fg == 2 && c->attrs == VT_UNDERLINE);
	c = vt_grid_cell(&g, 0, 2);
	CHECK(c->attrs == (VT_REVERSE | VT_DIM));
	c = vt_grid_cell(&g, 0, 3);
	CHECK(c->fg == 0 && c->attrs == 0);
	c = vt_grid_cell(&g, 0, 4);
	CHECK(c->fg == 15); /* 96 is palette index 14, stored +1 */
	c = vt_grid_cell(&g, 0, 5);
	CHECK(c->fg == 0);
	feed("\x1b[1m\x1b[m!");
	CHECK(vt_grid_cell(&g, 0, 6)->attrs == 0);
	CHECK(g.unknown == 0);
	feed("\x1b[38;5;200mx");
	CHECK(g.unknown > 0); /* 38, 5, 200 are not understood, and counted */
}

static void test_wide_and_combining(void)
{
	const struct vt_cell *c;

	fresh(2, 6);
	feed("\x1b[1;1H\xe4\xb8\xad"
	     "x"); /* U+4E2D is two cells wide */
	c = vt_grid_cell(&g, 0, 0);
	CHECK(c->wide == VT_WIDE_HEAD && c->len == 3);
	CHECK(vt_grid_cell(&g, 0, 1)->wide == VT_WIDE_TAIL);
	CHECK(vt_grid_cell(&g, 0, 2)->text[0] == 'x');
	CHECK(row_is(0,
	    "\xe4\xb8\xad"
	    "x"));
	/* Overwriting the tail blanks the head, and the other way round. */
	feed("\x1b[1;2Hy");
	CHECK(vt_grid_cell(&g, 0, 0)->len == 0
	    && vt_grid_cell(&g, 0, 1)->text[0] == 'y');
	feed("\x1b[1;1H\xe4\xb8\xad");
	feed("\x1b[1;1Hz");
	CHECK(vt_grid_cell(&g, 0, 1)->len == 0
	    && vt_grid_cell(&g, 0, 1)->wide == 0);
	/* A combining acute joins the letter before it. */
	feed("\x1b[2;1He\xcc\x81"
	     "f");
	c = vt_grid_cell(&g, 1, 0);
	CHECK(c->len == 3 && memcmp(c->text, "e\xcc\x81", 3) == 0);
	CHECK(vt_grid_cell(&g, 1, 1)->text[0] == 'f');
	CHECK(g.unknown == 0);
}

static void test_split_feed_matches_whole(void)
{
	static const char stream[]
	    = "\x1b[?25l\x1b[1;1H\x1b[7mhi \xe4\xb8\xad\x1b[0m"
	      "\x1b[2;1H\x1b[0K\x1b]2;title\x07\x1b[?25h";
	struct vt_grid h;
	size_t i;
	char a[64], b[64];

	fresh(3, 12);
	vt_grid_feed(&g, stream, sizeof(stream) - 1);
	CHECK(vt_grid_init(&h, 3, 12) == 0);
	for (i = 0; i < sizeof(stream) - 1; i++) {
		vt_grid_feed(&h, stream + i, 1);
	}
	vt_grid_row_text(&g, 0, a, sizeof(a));
	vt_grid_row_text(&h, 0, b, sizeof(b));
	CHECK(strcmp(a, b) == 0 && strcmp(h.title, "title") == 0);
	CHECK(h.frames == 1 && !h.in_frame && h.unknown == 0);
	vt_grid_free(&h);
}

static void test_frames_and_modes(void)
{
	fresh(2, 4);
	feed("\x1b[?25l");
	CHECK(g.in_frame && !g.cursor_visible);
	feed("\x1b[?25h");
	CHECK(!g.in_frame && g.cursor_visible && g.frames == 1);
	feed("\x1b[?2026h");
	CHECK(g.in_frame);
	feed("\x1b[?2026l");
	CHECK(!g.in_frame && g.frames == 2);
	feed("\x1b[?1000;1002;1006h\x1b[?2004h");
	CHECK(g.mouse_on && g.paste_on);
	feed("\x1b[?1000;1002;1006l\x1b[?2004l");
	CHECK(!g.mouse_on && !g.paste_on);
	feed("\x1b[?1049h");
	CHECK(g.alt_screen);
	CHECK(g.unknown == 0);
	feed("\x1b[?9999h\x1b[5n\x1b"
	     "c\x07\x01");
	CHECK(g.unknown == 3 + 1); /* ?9999, CSI n, ESC c, ^A (BEL is silent) */
}

static void test_osc_title_and_clipboard(void)
{
	unsigned char *clip;
	size_t len;

	fresh(2, 4);
	feed("\x1b]2;one\x07");
	CHECK(strcmp(g.title, "one") == 0 && g.title_changed);
	g.title_changed = false;
	feed("\x1b]2;two\x1b\\");
	CHECK(strcmp(g.title, "two") == 0 && g.title_changed);
	feed("\x1b]52;c;aGVsbG8=\x1b\\");
	clip = vt_grid_take_clipboard(&g, &len);
	CHECK(clip && len == 5 && memcmp(clip, "hello", 5) == 0);
	free(clip);
	CHECK(vt_grid_take_clipboard(&g, &len) == NULL);
	feed("\x1b]52;c;?\x07"); /* a query is ignored, not an error */
	CHECK(g.unknown == 0 && g.clip == NULL);
	feed("\x1b]52;c;!!!!\x07");
	CHECK(g.unknown == 1 && g.clip == NULL);
	feed("\x1b]999;x\x07");
	CHECK(g.unknown == 2);
	CHECK(row_is(0, "")); /* none of it drew anything */
}

static void test_oversize_osc_is_dropped(void)
{
	size_t n = VT_OSC_MAX + 4096, i;
	char *big = malloc(n);

	CHECK(big != NULL);
	if (!big) {
		return;
	}
	fresh(2, 4);
	feed("\x1b]52;c;");
	memset(big, 'A', n);
	for (i = 0; i < n; i += 4096) {
		vt_grid_feed(&g, big + i, 4096);
	}
	feed("\x07");
	CHECK(g.clip == NULL && g.unknown == 1);
	feed("ok");
	CHECK(row_is(0, "ok")); /* and the stream recovered */
	free(big);
}

static void test_resize_and_dirty(void)
{
	fresh(2, 4);
	CHECK(vt_grid_any_dirty(&g));
	vt_grid_clear_dirty(&g);
	CHECK(!vt_grid_any_dirty(&g));
	feed("\x1b[2;1Hx");
	CHECK(!g.dirty[0] && g.dirty[1]);
	CHECK(vt_grid_resize(&g, 5, 7) == 0 && g.rows == 5 && g.cols == 7);
	CHECK(vt_grid_any_dirty(&g) && row_is(1, ""));
	CHECK(vt_grid_resize(&g, 0, 7) == -1 && g.rows == 5);
	CHECK(
	    vt_grid_cell(&g, 5, 0) == NULL && vt_grid_cell(&g, 0, -1) == NULL);
}

static void test_invalid_utf8_is_replaced(void)
{
	const struct vt_cell *c;

	fresh(2, 8);
	feed("\xff"
	     "a\xe4\xb8"
	     "b");
	CHECK(row_is(0,
	    "\xef\xbf\xbd"
	    "a\xef\xbf\xbd"
	    "b"));
	/* Overlong NUL / C1 controls must not sneak into cell clusters. */
	fresh(2, 8);
	feed("\x1b[1;1Hx\xe0\x80\x80\xf0\x80\x80\x80\xc2\x9b");
	c = vt_grid_cell(&g, 0, 0);
	CHECK(c->len == 1 && c->text[0] == 'x');
	CHECK(row_is(0, "x\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"));
	/* Incomplete UTF-8 flushes before a control byte. */
	fresh(2, 8);
	feed("a\xe4\xb8\nb");
	CHECK(row_is(0, "a\xef\xbf\xbd"));
	CHECK(vt_grid_cell(&g, 1, 2)->text[0] == 'b');
}

static void test_csi_omitted_first_param_and_recovery(void)
{
	const struct vt_cell *c;

	fresh(4, 8);
	/* Leading ';' must default param 0 to 0 (row 1), not reuse the
	 * previous CSI's param 0 (row 3). */
	feed("\x1b[3;4H\x1b[;2Hx");
	CHECK(row_is(0, " x") && row_is(2, ""));
	/* Same for SGR: ESC[31m followed by ESC[;1m resets fg via 0. */
	feed("\x1b[31m\x1b[;1my");
	c = vt_grid_cell(&g, 0, 2);
	CHECK(c->fg == 0 && c->attrs == VT_BOLD);
	/* ESC inside a broken CSI starts the next escape sequence instead of
	 * printing its body onto the grid. */
	feed("\x1b[1\x1b[2;1Hz");
	CHECK(row_is(1, "z") && g.unknown == 1);
	/* ED 0 must not dirty untouched rows above the cursor. */
	vt_grid_clear_dirty(&g);
	feed("\x1b[3;1H\x1b[0J");
	CHECK(!g.dirty[0] && !g.dirty[1] && g.dirty[2] && g.dirty[3]);
}

int main(void)
{
	RUN(test_cup_text_and_clamp);
	RUN(test_erase);
	RUN(test_sgr);
	RUN(test_wide_and_combining);
	RUN(test_split_feed_matches_whole);
	RUN(test_frames_and_modes);
	RUN(test_osc_title_and_clipboard);
	RUN(test_oversize_osc_is_dropped);
	RUN(test_resize_and_dirty);
	RUN(test_invalid_utf8_is_replaced);
	RUN(test_csi_omitted_first_param_and_recovery);
	vt_grid_free(&g);
	return test_summary();
}
