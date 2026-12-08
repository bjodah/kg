/* pointer.c -- see pointer.h. */

#include "pointer.h"

#include <stdio.h>

static int clamp_cell(double pixel, double cell, int count)
{
	double q;

	if (cell <= 0 || count <= 0 || pixel < 0) {
		return 1;
	}
	q = pixel / cell;
	return q >= count ? count : (int)q + 1;
}

void gui_mouse_cell(double px, double py, double cell_w, double cell_h,
    int rows, int cols, int *col, int *row)
{
	*col = clamp_cell(px, cell_w, cols);
	*row = clamp_cell(py, cell_h, rows);
}

static size_t bounded_len(int n)
{
	return n > 0 && n < GUI_MOUSE_BYTES_MAX ? (size_t)n : 0;
}

size_t gui_mouse_encode(enum gui_mouse_event event, int button, unsigned mods,
    int col, int row, char *out)
{
	int code = button < 0 ? 3 : button;
	int n;

	code += (mods & 1) ? 4 : 0; /* shift */
	code += (mods & 4) ? 8 : 0; /* alt: xterm's meta */
	code += (mods & 2) ? 16 : 0; /* ctrl */
	code += event == GUI_MOUSE_MOTION ? 32 : 0;
	n = snprintf(out, GUI_MOUSE_BYTES_MAX, "\x1b[<%d;%d;%d%c", code, col,
	    row, event == GUI_MOUSE_RELEASE ? 'm' : 'M');
	return bounded_len(n);
}
