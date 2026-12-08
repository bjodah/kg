#ifndef KG_GUI_POINTER_H
#define KG_GUI_POINTER_H

/* pointer.h -- pixels to cells, and SGR 1006 reports.
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>

enum gui_mouse_button {
	GUI_MOUSE_LEFT = 0,
	GUI_MOUSE_MIDDLE = 1,
	GUI_MOUSE_RIGHT = 2,
	GUI_MOUSE_WHEEL_UP = 64,
	GUI_MOUSE_WHEEL_DOWN = 65,
	GUI_MOUSE_WHEEL_LEFT = 66,
	GUI_MOUSE_WHEEL_RIGHT = 67,
};

enum gui_mouse_event {
	GUI_MOUSE_PRESS,
	GUI_MOUSE_RELEASE,
	GUI_MOUSE_MOTION, /* with a button held: `button` says which */
};

#define GUI_MOUSE_BYTES_MAX 32

/* The 1-based cell under pixel (px, py), clamped into the grid.  A cell
 * size of zero or less, or an empty grid, yields cell 1,1. */
void gui_mouse_cell(double px, double py, double cell_w, double cell_h,
    int rows, int cols, int *col, int *row);

/* "ESC [ < b ; col ; row M|m" for an event, with modifiers from enum
 * gui_mod (src/keys.h's bits: 1 shift, 2 ctrl, 4 alt).  Returns the byte
 * count written to `out` (GUI_MOUSE_BYTES_MAX). */
size_t gui_mouse_encode(enum gui_mouse_event event, int button, unsigned mods,
    int col, int row, char *out);

#endif /* KG_GUI_POINTER_H */
