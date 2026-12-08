#ifndef KG_GUI_VTGRID_H
#define KG_GUI_VTGRID_H

/* vtgrid.h -- a cell grid fed by the byte stream `kg -G` writes.
 *
 * kg-gui's whole idea of a terminal: it understands exactly the
 * sequences src/display.c and friends emit (CUP, EL, ED, SGR, DECSET,
 * OSC 2 and 52) and counts everything else in `unknown` instead of
 * guessing, so test/test_frontend.c can assert the count is zero for real
 * kg output and drift is caught the day it happens.  Pure C, no toolkit,
 * no allocation per frame: the parser is linear in the input.
 *
 * Widths come from src/width.c (kg_codepoint_width()), so kg and the GUI
 * cannot disagree about a wide or combining glyph.
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>
#include <stdint.h>

/* One cell holds a base scalar and its combining marks inline; marks that
 * do not fit are dropped. */
#define VT_CLUSTER_MAX 12

enum vt_attr {
	VT_BOLD = 1,
	VT_DIM = 2,
	VT_UNDERLINE = 4,
	VT_REVERSE = 8,
};

enum vt_wide {
	VT_NARROW = 0,
	VT_WIDE_HEAD = 1, /* left half; the next cell is its VT_WIDE_TAIL */
	VT_WIDE_TAIL = 2, /* right half; draws nothing itself */
};

/* fg is 0 for the default colour, else palette index + 1 (1..16). */
struct vt_cell {
	char
	    text[VT_CLUSTER_MAX]; /* UTF-8, not NUL-terminated; len 0 = blank */
	uint8_t len;
	uint8_t fg;
	uint8_t attrs;
	uint8_t wide;
};

#define VT_PARAMS_MAX 16
#define VT_TITLE_MAX 256

/* Longest OSC string kept: base64 of kg's 8 MiB kill-ring entry. */
#define VT_OSC_MAX ((size_t)11 * 1024 * 1024)

enum vt_state {
	VT_GROUND,
	VT_ESC,
	VT_CSI,
	VT_OSC,
	VT_OSC_ESC,
};

struct vt_grid {
	int rows, cols;
	struct vt_cell *cells; /* rows * cols, row-major */
	uint8_t *dirty; /* one flag per row */

	int cx, cy; /* 0-based cursor, clamped, never wraps */
	int last_x, last_y; /* the last glyph drawn, for combining marks */
	bool cursor_visible; /* ?25 */
	bool in_frame; /* ?25l seen, ?25h (or ?2026l) not yet */
	bool mouse_on; /* ?1000 / ?1002 */
	bool paste_on; /* ?2004 */
	bool alt_screen; /* ?1049 */

	uint8_t fg, attrs; /* the pen */

	enum vt_state state;
	unsigned params[VT_PARAMS_MAX];
	int nparams;
	bool private_mode; /* CSI ? */
	bool csi_bad; /* intermediate bytes, too many parameters */
	uint32_t pending_cp; /* UTF-8 in progress */
	uint32_t pending_min; /* lowest non-overlong scalar for pending_need */
	int pending_need;

	char *osc; /* OSC accumulator */
	size_t osc_len, osc_cap;
	bool osc_overflow;

	char title[VT_TITLE_MAX];
	bool title_changed;
	unsigned char *clip; /* decoded OSC 52, until taken */
	size_t clip_len;

	unsigned long unknown; /* sequences and bytes understood by nothing */
	unsigned long frames; /* frames completed (?25h / ?2026l) */
};

/* 0 on success, -1 on allocation failure or a non-positive size. */
int vt_grid_init(struct vt_grid *g, int rows, int cols);
void vt_grid_free(struct vt_grid *g);

/* Resize to rows x cols, blanking the grid (kg repaints in full after the
 * size report).  0 on success, -1 on failure with the grid unchanged. */
int vt_grid_resize(struct vt_grid *g, int rows, int cols);

/* Feed bytes exactly as they came off the pipe, in any split. */
void vt_grid_feed(struct vt_grid *g, const char *buf, size_t n);

/* NULL out of range. */
const struct vt_cell *vt_grid_cell(const struct vt_grid *g, int row, int col);

/* Row `row` as UTF-8 with trailing blanks trimmed, for tests and the
 * accessible-text paths; returns the length, NUL-terminated within `cap`. */
size_t vt_grid_row_text(
    const struct vt_grid *g, int row, char *out, size_t cap);

/* Dirty-row bookkeeping for the toolkit. */
bool vt_grid_any_dirty(const struct vt_grid *g);
void vt_grid_clear_dirty(struct vt_grid *g);

/* The clipboard text the last OSC 52 delivered, or NULL.  The caller owns
 * the result and frees it. */
unsigned char *vt_grid_take_clipboard(struct vt_grid *g, size_t *len);

#endif /* KG_GUI_VTGRID_H */
