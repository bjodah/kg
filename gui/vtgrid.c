/* vtgrid.c -- see vtgrid.h. */

#include "vtgrid.h"

#include <stdlib.h>
#include <string.h>

#include "base64.h"
#include "def.h"

#define ESC_BYTE 0x1b
#define BEL_BYTE 0x07
#define CP_REPLACEMENT 0xFFFD
#define PARAM_CAP 65535U

static struct vt_cell *cell_at(struct vt_grid *g, int row, int col)
{
	return &g->cells[(size_t)row * (size_t)g->cols + (size_t)col];
}

static void blank(struct vt_cell *c) { memset(c, 0, sizeof(*c)); }

static void mark_dirty(struct vt_grid *g, int row) { g->dirty[row] = 1; }

static void mark_all_dirty(struct vt_grid *g)
{
	memset(g->dirty, 1, (size_t)g->rows);
}

static void reset_pen(struct vt_grid *g)
{
	g->fg = 0;
	g->attrs = 0;
}

static void reset_state(struct vt_grid *g)
{
	g->state = VT_GROUND;
	g->nparams = 0;
	g->private_mode = false;
	g->csi_bad = false;
	g->pending_need = 0;
	g->osc_len = 0;
	g->osc_overflow = false;
}

int vt_grid_resize(struct vt_grid *g, int rows, int cols)
{
	struct vt_cell *cells;
	uint8_t *dirty;

	if (rows <= 0 || cols <= 0
	    || (size_t)rows > SIZE_MAX / (size_t)cols / sizeof(*cells)) {
		return -1;
	}
	cells = calloc((size_t)rows * (size_t)cols, sizeof(*cells));
	dirty = malloc((size_t)rows);
	if (!cells || !dirty) {
		free(cells);
		free(dirty);
		return -1;
	}
	free(g->cells);
	free(g->dirty);
	g->cells = cells;
	g->dirty = dirty;
	g->rows = rows;
	g->cols = cols;
	g->cx = g->cy = g->last_x = g->last_y = 0;
	mark_all_dirty(g);
	return 0;
}

int vt_grid_init(struct vt_grid *g, int rows, int cols)
{
	memset(g, 0, sizeof(*g));
	g->cursor_visible = true;
	if (vt_grid_resize(g, rows, cols) != 0) {
		return -1;
	}
	return 0;
}

void vt_grid_free(struct vt_grid *g)
{
	free(g->cells);
	free(g->dirty);
	free(g->osc);
	free(g->clip);
	memset(g, 0, sizeof(*g));
}

const struct vt_cell *vt_grid_cell(const struct vt_grid *g, int row, int col)
{
	if (row < 0 || row >= g->rows || col < 0 || col >= g->cols) {
		return NULL;
	}
	return &g->cells[(size_t)row * (size_t)g->cols + (size_t)col];
}

size_t vt_grid_row_text(const struct vt_grid *g, int row, char *out, size_t cap)
{
	size_t n = 0, keep = 0;
	int col;

	if (cap == 0) {
		return 0;
	}
	for (col = 0; col < g->cols && row >= 0 && row < g->rows; col++) {
		const struct vt_cell *c = vt_grid_cell(g, row, col);
		size_t len = c->wide == VT_WIDE_TAIL ? 0 : c->len;

		if (n + (len ? len : 1) >= cap) {
			break;
		}
		if (len) {
			memcpy(out + n, c->text, len);
			n += len;
			keep = n;
		} else if (c->wide != VT_WIDE_TAIL) {
			out[n++] = ' ';
		}
	}
	out[keep] = '\0';
	return keep;
}

bool vt_grid_any_dirty(const struct vt_grid *g)
{
	int row;

	for (row = 0; row < g->rows; row++) {
		if (g->dirty[row]) {
			return true;
		}
	}
	return false;
}

void vt_grid_clear_dirty(struct vt_grid *g)
{
	memset(g->dirty, 0, (size_t)g->rows);
}

unsigned char *vt_grid_take_clipboard(struct vt_grid *g, size_t *len)
{
	unsigned char *clip = g->clip;

	*len = g->clip_len;
	g->clip = NULL;
	g->clip_len = 0;
	return clip;
}

/* ---- drawing ----------------------------------------------------------- */

/* Blank the partner of a wide glyph half before `c` at (row, col) is
 * overwritten, so no orphaned half is left drawing. */
static void clear_partner(struct vt_grid *g, int row, int col)
{
	struct vt_cell *c = cell_at(g, row, col);

	if (c->wide == VT_WIDE_HEAD && col + 1 < g->cols) {
		blank(cell_at(g, row, col + 1));
	} else if (c->wide == VT_WIDE_TAIL && col > 0) {
		blank(cell_at(g, row, col - 1));
	}
}

static void fill_cell(struct vt_grid *g, struct vt_cell *c, uint8_t wide)
{
	c->fg = g->fg;
	c->attrs = g->attrs;
	c->wide = wide;
}

static size_t utf8_put(uint32_t cp, char *out)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

/* A glyph of `width` 1 or 2 at the cursor.  The cursor advances by the
 * width but clamps at the last column: kg never relies on auto-wrap. */
static void put_glyph(struct vt_grid *g, uint32_t cp, int width)
{
	struct vt_cell *c;

	if (width == 2 && g->cx + 1 >= g->cols) {
		width = 1; /* does not fit: kg never sends it; draw nothing wide
			    */
		cp = ' ';
	}
	clear_partner(g, g->cy, g->cx);
	if (width == 2) {
		clear_partner(g, g->cy, g->cx + 1);
	}
	c = cell_at(g, g->cy, g->cx);
	blank(c);
	c->len = (uint8_t)utf8_put(cp, c->text);
	fill_cell(g, c, width == 2 ? VT_WIDE_HEAD : VT_NARROW);
	if (width == 2) {
		c = cell_at(g, g->cy, g->cx + 1);
		blank(c);
		fill_cell(g, c, VT_WIDE_TAIL);
	}
	g->last_x = g->cx;
	g->last_y = g->cy;
	g->cx = g->cx + width < g->cols ? g->cx + width : g->cols - 1;
	mark_dirty(g, g->cy);
}

/* A combining mark joins the last glyph drawn; one that does not fit in
 * the cluster is dropped. */
static void put_combining(struct vt_grid *g, uint32_t cp)
{
	struct vt_cell *c = cell_at(g, g->last_y, g->last_x);
	char tmp[4] = { 0 };
	size_t n;

	if (c->len == 0) {
		return;
	}
	n = utf8_put(cp, tmp);
	if (c->len + n <= VT_CLUSTER_MAX) {
		memcpy(c->text + c->len, tmp, n);
		c->len = (uint8_t)(c->len + n);
		mark_dirty(g, g->last_y);
	}
}

static bool valid_scalar(uint32_t cp)
{
	return cp >= 0x20 && cp != 0x7F && !(cp >= 0x80 && cp <= 0x9F)
	    && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
}

static void print_cp(struct vt_grid *g, uint32_t cp)
{
	int width;

	if (!valid_scalar(cp)) {
		cp = CP_REPLACEMENT;
	}
	width = kg_codepoint_width(cp);
	if (width <= 0) {
		put_combining(g, cp);
	} else {
		put_glyph(g, cp, width > 2 ? 2 : width);
	}
}

/* ---- UTF-8 ------------------------------------------------------------- */

static void flush_utf8(struct vt_grid *g)
{
	if (g->pending_need > 0) {
		g->pending_need = 0;
		print_cp(g, CP_REPLACEMENT);
	}
}

static void utf8_lead(struct vt_grid *g, unsigned char b)
{
	if (b < 0x80) {
		print_cp(g, b);
	} else if (b >= 0xF0 && b <= 0xF4) {
		g->pending_cp = b & 0x07;
		g->pending_min = 0x10000;
		g->pending_need = 3;
	} else if (b >= 0xE0 && b < 0xF0) {
		g->pending_cp = b & 0x0F;
		g->pending_min = 0x800;
		g->pending_need = 2;
	} else if (b >= 0xC2 && b < 0xE0) {
		g->pending_cp = b & 0x1F;
		g->pending_min = 0x80;
		g->pending_need = 1;
	} else {
		print_cp(g, CP_REPLACEMENT);
	}
}

static void utf8_byte(struct vt_grid *g, unsigned char b)
{
	if (g->pending_need > 0) {
		if ((b & 0xC0) == 0x80) {
			g->pending_cp = (g->pending_cp << 6) | (b & 0x3F);
			if (--g->pending_need == 0) {
				print_cp(g,
				    g->pending_cp < g->pending_min
					? CP_REPLACEMENT
					: g->pending_cp);
			}
			return;
		}
		flush_utf8(g);
	}
	utf8_lead(g, b);
}

/* ---- erase and cursor -------------------------------------------------- */

static void erase_cells(struct vt_grid *g, int row, int from, int to)
{
	int col;

	for (col = from; col < to; col++) {
		clear_partner(g, row, col);
		blank(cell_at(g, row, col));
	}
	mark_dirty(g, row);
}

/* EL: 0 = cursor to end, 1 = start to cursor, 2 = whole line. */
static void erase_line(struct vt_grid *g, unsigned mode)
{
	if (mode == 0) {
		erase_cells(g, g->cy, g->cx, g->cols);
	} else if (mode == 1) {
		erase_cells(g, g->cy, 0, g->cx + 1);
	} else if (mode == 2) {
		erase_cells(g, g->cy, 0, g->cols);
	} else {
		g->unknown++;
	}
}

/* The columns of `row` that ED `mode` erases, as [from, to). */
static void display_span(
    const struct vt_grid *g, int row, unsigned mode, int *from, int *to)
{
	int rel = row < g->cy ? -1 : row > g->cy;

	*from = 0;
	*to = g->cols;
	if ((mode == 0 && rel < 0) || (mode == 1 && rel > 0)) {
		*to = 0; /* wholly before or after the cursor row: untouched */
	} else if (mode == 0 && rel == 0) {
		*from = g->cx;
	} else if (mode == 1 && rel == 0) {
		*to = g->cx + 1;
	}
}

static void erase_span(struct vt_grid *g, int row, int from, int to)
{
	if (from < to) {
		erase_cells(g, row, from, to);
	}
}

/* ED: 0 = cursor to end, 1 = start to cursor, 2 = everything. */
static void erase_display(struct vt_grid *g, unsigned mode)
{
	int row, from, to;

	if (mode > 2) {
		g->unknown++;
		return;
	}
	for (row = 0; row < g->rows; row++) {
		display_span(g, row, mode, &from, &to);
		erase_span(g, row, from, to);
	}
}

static unsigned param(const struct vt_grid *g, int i, unsigned fallback)
{
	return i < g->nparams ? g->params[i] : fallback;
}

static int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static void cursor_position(struct vt_grid *g)
{
	unsigned row = param(g, 0, 1), col = param(g, 1, 1);

	g->cy = clamp((int)(row ? row : 1) - 1, 0, g->rows - 1);
	g->cx = clamp((int)(col ? col : 1) - 1, 0, g->cols - 1);
	g->last_x = g->cx;
	g->last_y = g->cy;
}

/* ---- SGR --------------------------------------------------------------- */

static void sgr_one(struct vt_grid *g, unsigned p)
{
	if (p == 0) {
		reset_pen(g);
	} else if (p == 1) {
		g->attrs |= VT_BOLD;
	} else if (p == 2) {
		g->attrs |= VT_DIM;
	} else if (p == 4) {
		g->attrs |= VT_UNDERLINE;
	} else if (p == 7) {
		g->attrs |= VT_REVERSE;
	} else if (p == 22) {
		g->attrs &= (uint8_t)~(VT_BOLD | VT_DIM);
	} else if (p == 24) {
		g->attrs &= (uint8_t)~VT_UNDERLINE;
	} else if (p == 27) {
		g->attrs &= (uint8_t)~VT_REVERSE;
	} else if (p == 39) {
		g->fg = 0;
	} else if (p >= 30 && p <= 37) {
		g->fg = (uint8_t)(p - 30 + 1);
	} else if (p >= 90 && p <= 97) {
		g->fg = (uint8_t)(p - 90 + 8 + 1);
	} else {
		g->unknown++;
	}
}

static void sgr(struct vt_grid *g)
{
	int i;

	if (g->nparams == 0) {
		reset_pen(g);
	}
	for (i = 0; i < g->nparams; i++) {
		sgr_one(g, g->params[i]);
	}
}

/* ---- modes ------------------------------------------------------------- */

static void end_frame(struct vt_grid *g)
{
	if (g->in_frame) {
		g->in_frame = false;
		g->frames++;
	}
}

/* ?25 and ?2026 bracket a frame: kg hides the cursor first and shows it
 * last, and a synchronized-output peer says the same with ?2026. */
static void frame_mode(struct vt_grid *g, unsigned mode, bool set)
{
	if (mode == 25) {
		g->cursor_visible = set;
		if (set) {
			end_frame(g);
		} else {
			g->in_frame = true;
		}
	} else if (set) {
		g->in_frame = true;
	} else {
		end_frame(g);
	}
}

static void decset_one(struct vt_grid *g, unsigned mode, bool set)
{
	if (mode == 25 || mode == 2026) {
		frame_mode(g, mode, set);
	} else if (mode == 1000 || mode == 1002) {
		g->mouse_on = set;
	} else if (mode == 1006) {
		return; /* SGR encoding: the only one this GUI sends */
	} else if (mode == 1049) {
		g->alt_screen = set;
	} else if (mode == 2004) {
		g->paste_on = set;
	} else {
		g->unknown++;
	}
}

static void decset(struct vt_grid *g, bool set)
{
	int i;

	for (i = 0; i < g->nparams; i++) {
		decset_one(g, g->params[i], set);
	}
}

/* ---- CSI --------------------------------------------------------------- */

/* True when the final byte named something this parser knows. */
static bool csi_known(struct vt_grid *g, unsigned char final)
{
	if (g->private_mode) {
		if (final != 'h' && final != 'l') {
			return false;
		}
		decset(g, final == 'h');
	} else if (final == 'H' || final == 'f') {
		cursor_position(g);
	} else if (final == 'K') {
		erase_line(g, param(g, 0, 0));
	} else if (final == 'J') {
		erase_display(g, param(g, 0, 0));
	} else if (final == 'm') {
		sgr(g);
	} else {
		return false;
	}
	return true;
}

static void csi_dispatch(struct vt_grid *g, unsigned char final)
{
	if (g->csi_bad || !csi_known(g, final)) {
		g->unknown++;
	}
}

/* Parameter bytes: digits and ';' build the list, '?' opens private mode,
 * anything else (':' sub-parameters, '<', '=', '>') or an overlong list
 * poisons the sequence, which is then counted once at its final. */
static void csi_param_byte(struct vt_grid *g, unsigned char b)
{
	if (b == '?' && g->nparams == 0 && !g->private_mode) {
		g->private_mode = true;
	} else if (b == ';') {
		if (g->nparams == 0) {
			g->params[g->nparams++] = 0;
		}
		if (g->nparams >= VT_PARAMS_MAX) {
			g->csi_bad = true;
		} else {
			g->params[g->nparams++] = 0;
		}
	} else if (b >= '0' && b <= '9') {
		if (g->nparams == 0) {
			g->params[g->nparams++] = 0;
		}
		g->params[g->nparams - 1]
		    = g->params[g->nparams - 1] * 10 + (b - '0');
		if (g->params[g->nparams - 1] > PARAM_CAP) {
			g->params[g->nparams - 1] = PARAM_CAP;
		}
	} else {
		g->csi_bad = true;
	}
}

static void csi_abort(struct vt_grid *g, unsigned char b)
{
	g->unknown++;
	reset_state(g);
	if (b == ESC_BYTE) {
		g->state = VT_ESC;
	}
}

static void csi_byte(struct vt_grid *g, unsigned char b)
{
	if (b >= 0x40 && b <= 0x7e) {
		csi_dispatch(g, b);
		reset_state(g);
	} else if (b >= 0x30 && b <= 0x3f) {
		csi_param_byte(g, b);
	} else if (b >= 0x20 && b <= 0x2f) {
		g->csi_bad = true; /* intermediate bytes: nothing kg sends */
	} else {
		csi_abort(g, b);
	}
}

/* ---- OSC --------------------------------------------------------------- */

static void osc_append(struct vt_grid *g, unsigned char b)
{
	char *grown;
	size_t cap;

	if (g->osc_overflow) {
		return;
	}
	if (g->osc_len >= VT_OSC_MAX) {
		g->osc_overflow = true;
		return;
	}
	if (g->osc_len == g->osc_cap) {
		cap = g->osc_cap ? g->osc_cap * 2 : 256;
		grown = realloc(g->osc, cap);
		if (!grown) {
			g->osc_overflow = true;
			return;
		}
		g->osc = grown;
		g->osc_cap = cap;
	}
	g->osc[g->osc_len++] = (char)b;
}

static void osc_title(struct vt_grid *g, const char *text, size_t len)
{
	if (len >= sizeof(g->title)) {
		len = sizeof(g->title) - 1;
		while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80) {
			len--; /* do not cut a character in half */
		}
	}
	memcpy(g->title, text, len);
	g->title[len] = '\0';
	g->title_changed = true;
}

/* "52;c;<base64>" (any selection letters): keep the decoded bytes for the
 * toolkit.  A "?" query is a request to read the clipboard, which this
 * GUI never answers: ignored, not an error. */
static void osc_clipboard(struct vt_grid *g, const char *body, size_t len)
{
	const char *data = memchr(body, ';', len);
	unsigned char *bytes;
	long n;

	if (!data || (len - (size_t)(data - body) == 2 && data[1] == '?')) {
		return;
	}
	data++;
	len -= (size_t)(data - body);
	bytes = malloc(len / 4 * 3 + 3);
	if (!bytes) {
		return;
	}
	n = kg_b64_decode(data, len, bytes);
	if (n < 0) {
		free(bytes);
		g->unknown++;
		return;
	}
	free(g->clip);
	g->clip = bytes;
	g->clip_len = (size_t)n;
}

static bool osc_known(struct vt_grid *g)
{
	const char *p = g->osc;
	size_t n = g->osc_len;

	if (n >= 2 && p[0] == '2' && p[1] == ';') {
		osc_title(g, p + 2, n - 2);
	} else if (n >= 3 && memcmp(p, "52;", 3) == 0) {
		osc_clipboard(g, p + 3, n - 3);
	} else {
		return false;
	}
	return true;
}

static void osc_dispatch(struct vt_grid *g)
{
	if (g->osc_overflow || !osc_known(g)) {
		g->unknown++;
	}
}

/* Release an oversize OSC accumulator (after a multi-megabyte OSC 52)
 * while keeping normal title-sized buffers allocation-free. */
static void osc_shrink(struct vt_grid *g)
{
	if (g->osc_cap > 65536) {
		free(g->osc);
		g->osc = NULL;
		g->osc_cap = 0;
	}
}

static void osc_done(struct vt_grid *g)
{
	osc_dispatch(g);
	reset_state(g);
	osc_shrink(g);
}

/* ---- the state machine ------------------------------------------------- */

static void control_byte(struct vt_grid *g, unsigned char b)
{
	if (b == '\r') {
		g->cx = 0;
	} else if (b == '\n') {
		g->cy = clamp(g->cy + 1, 0, g->rows - 1);
	} else if (b == '\b') {
		g->cx = clamp(g->cx - 1, 0, g->cols - 1);
	} else if (b != BEL_BYTE) {
		g->unknown++;
	}
}

static void ground_byte(struct vt_grid *g, unsigned char b)
{
	if (b == ESC_BYTE) {
		flush_utf8(g);
		g->state = VT_ESC;
	} else if (b < 0x20 || b == 0x7f) {
		flush_utf8(g);
		control_byte(g, b);
	} else {
		utf8_byte(g, b);
	}
}

static void esc_byte(struct vt_grid *g, unsigned char b)
{
	if (b == '[') {
		g->state = VT_CSI;
		g->nparams = 0;
		g->private_mode = false;
		g->csi_bad = false;
	} else if (b == ']') {
		g->state = VT_OSC;
		g->osc_len = 0;
		g->osc_overflow = false;
	} else {
		g->unknown++;
		g->state = VT_GROUND;
	}
}

static void osc_byte(struct vt_grid *g, unsigned char b)
{
	if (b == BEL_BYTE) {
		osc_done(g);
	} else if (b == ESC_BYTE) {
		g->state = VT_OSC_ESC;
	} else {
		osc_append(g, b);
	}
}

static void osc_esc_byte(struct vt_grid *g, unsigned char b)
{
	if (b == '\\') {
		osc_done(g);
	} else {
		g->unknown++; /* an ESC inside an OSC that is not ST */
		reset_state(g);
		esc_byte(g, b);
	}
}

static void feed_byte(struct vt_grid *g, unsigned char b)
{
	switch (g->state) {
	case VT_GROUND:
		ground_byte(g, b);
		break;
	case VT_ESC:
		esc_byte(g, b);
		break;
	case VT_CSI:
		csi_byte(g, b);
		break;
	case VT_OSC:
		osc_byte(g, b);
		break;
	case VT_OSC_ESC:
		osc_esc_byte(g, b);
		break;
	}
}

void vt_grid_feed(struct vt_grid *g, const char *buf, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		feed_byte(g, (unsigned char)buf[i]);
	}
}
