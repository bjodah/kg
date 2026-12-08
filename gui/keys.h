#ifndef KG_GUI_KEYS_H
#define KG_GUI_KEYS_H

/* keys.h -- toolkit-neutral key events to the bytes an xterm sends.
 *
 * The first version of the GUI has exactly the terminal's chord set, so
 * what comes out here is what src/tty.c's decoder reads: the Ctrl-letter
 * bytes, ESC-prefixed Meta (Meta is Alt), and the CSI/SS3 forms with
 * xterm's modifier parameter.  Chords xterm cannot express (C-S-x, C-;,
 * C-RET, Super-*) yield nothing.  Meta never produces a bare "ESC [",
 * "ESC O" or "ESC ]": those are the CSI, SS3 and OSC introducers and the
 * decoder would swallow what follows.
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>
#include <stdint.h>

enum gui_mod {
	GUI_MOD_SHIFT = 1,
	GUI_MOD_CTRL = 2,
	GUI_MOD_ALT = 4,
};

enum gui_named {
	GUI_KEY_NONE = 0, /* a character key: see `unicode` */
	GUI_KEY_UP,
	GUI_KEY_DOWN,
	GUI_KEY_LEFT,
	GUI_KEY_RIGHT,
	GUI_KEY_HOME,
	GUI_KEY_END,
	GUI_KEY_PAGE_UP,
	GUI_KEY_PAGE_DOWN,
	GUI_KEY_INSERT,
	GUI_KEY_DELETE,
	GUI_KEY_BACKSPACE,
	GUI_KEY_TAB,
	GUI_KEY_RETURN,
	GUI_KEY_ESCAPE,
	GUI_KEY_F1, /* F1..F12 are consecutive */
	GUI_KEY_F2,
	GUI_KEY_F3,
	GUI_KEY_F4,
	GUI_KEY_F5,
	GUI_KEY_F6,
	GUI_KEY_F7,
	GUI_KEY_F8,
	GUI_KEY_F9,
	GUI_KEY_F10,
	GUI_KEY_F11,
	GUI_KEY_F12,
};

/* `unicode` is the scalar the key types WITH shift applied (Shift+5 is
 * '%', Alt+Shift+, is '<'); for a named key it is ignored. */
struct gui_key {
	enum gui_named named;
	uint32_t unicode;
	unsigned mods; /* enum gui_mod bits */
};

#define GUI_KEY_BYTES_MAX 32

/* Write the bytes for `key` into `out` (GUI_KEY_BYTES_MAX); returns the
 * count, 0 when the chord has no terminal encoding. */
size_t gui_key_encode(const struct gui_key *key, char *out);

#endif /* KG_GUI_KEYS_H */
