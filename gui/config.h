#ifndef KG_GUI_CONFIG_H
#define KG_GUI_CONFIG_H

/* config.h -- gui.conf: font, size and colours for kg-gui.
 *
 * `key = value` lines, '#' starts a comment, read from
 * $XDG_CONFIG_HOME/kg/gui.conf (%APPDATA%\kg\gui.conf on Windows).  It is
 * deliberately not Lisp: this process has no interpreter.  Keys:
 *
 *   font = Monospace          family
 *   font_size = 12            points
 *   foreground, background, cursor = #rrggbb
 *   color0 .. color15 = #rrggbb     the 16 colours kg's SGR 30-37 / 90-97 name
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>
#include <stdint.h>

#define GUI_FONT_MAX 128
#define GUI_PALETTE_SIZE 16

struct gui_config {
	char font[GUI_FONT_MAX];
	double font_size; /* points */
	uint32_t foreground, background, cursor; /* 0xRRGGBB */
	uint32_t palette[GUI_PALETTE_SIZE];
};

void gui_config_defaults(struct gui_config *c);

/* Apply one line.  0 when it was blank, a comment or applied; -1 with a
 * sentence in `err` when it is not understood (the setting is then left
 * alone). */
int gui_config_parse_line(
    struct gui_config *c, const char *line, char *err, size_t err_size);

/* Where gui.conf lives, or "" when neither $XDG_CONFIG_HOME nor $HOME is
 * set. */
void gui_config_path(char *out, size_t size);

/* Apply a file.  A missing file is not an error (0); a bad line is
 * reported to `warn` (may be NULL) as "path:line: sentence" and skipped.
 * Returns the number of bad lines. */
int gui_config_load(
    struct gui_config *c, const char *path, void (*warn)(const char *message));

#endif /* KG_GUI_CONFIG_H */
