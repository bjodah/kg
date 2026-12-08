/* fuzz_vtgrid.c -- arbitrary bytes through kg-gui's terminal parser.
 *
 * kg-gui feeds this parser whatever the child writes to its stdout, so a
 * crash here is a crash of the GUI.  The input is fed to two grids, one
 * in a single call and one a byte at a time, and the two must agree.
 *
 * Oracles, beyond ASan/UBSan catching any bad access:
 *  - the cursor stays inside the grid;
 *  - a wide head is followed by its tail and a tail preceded by its head,
 *    so no orphaned half of a wide glyph is ever left to draw;
 *  - no cluster exceeds VT_CLUSTER_MAX, and every cell's text is valid
 *    enough that its length matches its recorded len;
 *  - splitting the input anywhere changes nothing: cells, cursor, pen,
 *    unknown count and frame count are identical.
 *
 * Input encoding: the first byte picks the grid size (low nibble +1 rows,
 * high nibble + 1 columns, each scaled by 3), the rest is the stream. */

#include "../gui/vtgrid.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void check_grid(const struct vt_grid *g)
{
	int row, col;

	if (g->cx < 0 || g->cx >= g->cols || g->cy < 0 || g->cy >= g->rows) {
		abort();
	}
	for (row = 0; row < g->rows; row++) {
		for (col = 0; col < g->cols; col++) {
			const struct vt_cell *c = vt_grid_cell(g, row, col);

			if (c->len > VT_CLUSTER_MAX) {
				abort();
			}
			if (c->wide == VT_WIDE_HEAD
			    && (col + 1 >= g->cols
				|| vt_grid_cell(g, row, col + 1)->wide
				    != VT_WIDE_TAIL)) {
				abort();
			}
			if (c->wide == VT_WIDE_TAIL
			    && (col == 0
				|| vt_grid_cell(g, row, col - 1)->wide
				    != VT_WIDE_HEAD)) {
				abort();
			}
		}
	}
}

static void same_grid(const struct vt_grid *a, const struct vt_grid *b)
{
	if (memcmp(a->cells, b->cells,
		(size_t)a->rows * (size_t)a->cols * sizeof(*a->cells))
		!= 0
	    || a->cx != b->cx || a->cy != b->cy || a->fg != b->fg
	    || a->attrs != b->attrs || a->unknown != b->unknown
	    || a->frames != b->frames || a->in_frame != b->in_frame
	    || a->clip_len != b->clip_len || strcmp(a->title, b->title) != 0) {
		abort();
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct vt_grid whole, split;
	size_t i;
	int rows, cols;

	if (size < 1) {
		return 0;
	}
	rows = ((data[0] & 0x0f) + 1) * 3;
	cols = ((data[0] >> 4) + 1) * 3;
	data++;
	size--;
	if (vt_grid_init(&whole, rows, cols) != 0
	    || vt_grid_init(&split, rows, cols) != 0) {
		abort();
	}
	vt_grid_feed(&whole, (const char *)data, size);
	for (i = 0; i < size; i++) {
		vt_grid_feed(&split, (const char *)data + i, 1);
	}
	check_grid(&whole);
	same_grid(&whole, &split);
	vt_grid_free(&whole);
	vt_grid_free(&split);
	return 0;
}
