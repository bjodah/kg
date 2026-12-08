/* config.c -- see config.h. */

#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* kg's 16 colours on a dark background: the standard xterm set, with the
 * normal row a little softer than pure primaries. */
static const uint32_t default_palette[GUI_PALETTE_SIZE] = {
	0x2e3436,
	0xcc0000,
	0x4e9a06,
	0xc4a000,
	0x3465a4,
	0x75507b,
	0x06989a,
	0xd3d7cf,
	0x555753,
	0xef2929,
	0x8ae234,
	0xfce94f,
	0x729fcf,
	0xad7fa8,
	0x34e2e2,
	0xeeeeec,
};

void gui_config_defaults(struct gui_config *c)
{
	memset(c, 0, sizeof(*c));
	snprintf(c->font, sizeof(c->font), "Monospace");
	c->font_size = 12;
	c->foreground = 0xd3d7cf;
	c->background = 0x1e2127;
	c->cursor = 0xeeeeec;
	memcpy(c->palette, default_palette, sizeof(c->palette));
}

static void trim(char *s)
{
	size_t n = strlen(s);

	while (n > 0 && isspace((unsigned char)s[n - 1])) {
		s[--n] = '\0';
	}
}

static bool hex6(const char *s)
{
	int i;

	for (i = 0; i < 6; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			return false;
		}
	}
	return s[6] == '\0';
}

static int parse_color(const char *text, uint32_t *out)
{
	if (text[0] != '#' || !hex6(text + 1)) {
		return -1;
	}
	*out = (uint32_t)strtoul(text + 1, NULL, 16);
	return 0;
}

static int parse_size(const char *text, double *out)
{
	char *end;
	double v = strtod(text, &end);

	if (end == text || *end != '\0' || !(v >= 4 && v <= 200)) {
		return -1;
	}
	*out = v;
	return 0;
}

/* "color0".."color15" -> 0..15, else -1. */
static int palette_index(const char *key)
{
	char *end;
	long n;

	if (strncmp(key, "color", 5) != 0 || !isdigit((unsigned char)key[5])) {
		return -1;
	}
	n = strtol(key + 5, &end, 10);
	return *end == '\0' && n >= 0 && n < GUI_PALETTE_SIZE ? (int)n : -1;
}

static int apply_color(struct gui_config *c, const char *key, const char *value)
{
	uint32_t *slot = NULL;
	int index = palette_index(key);

	if (index >= 0) {
		slot = &c->palette[index];
	} else if (strcmp(key, "foreground") == 0) {
		slot = &c->foreground;
	} else if (strcmp(key, "background") == 0) {
		slot = &c->background;
	} else if (strcmp(key, "cursor") == 0) {
		slot = &c->cursor;
	}
	if (!slot) {
		return 1; /* not a colour key */
	}
	return parse_color(value, slot) == 0 ? 0 : -1;
}

static int apply_font(struct gui_config *c, const char *value)
{
	if (value[0] == '\0') {
		return -1;
	}
	snprintf(c->font, sizeof(c->font), "%s", value);
	return 0;
}

static void say(char *err, size_t size, const char *what, const char *key)
{
	snprintf(err, size, "%s \"%s\"", what, key);
}

int gui_config_parse_line(
    struct gui_config *c, const char *line, char *err, size_t err_size)
{
	char buf[256], *key, *value, *eq;
	int rc;

	snprintf(buf, sizeof(buf), "%s", line);
	key = buf;
	while (isspace((unsigned char)*key)) {
		key++;
	}
	if (*key == '\0' || *key == '#') {
		return 0;
	}
	eq = strchr(key, '=');
	if (!eq) {
		say(err, err_size, "expected key = value, got", key);
		return -1;
	}
	*eq = '\0';
	value = eq + 1;
	while (isspace((unsigned char)*value)) {
		value++;
	}
	trim(key);
	trim(value);
	if (strcmp(key, "font") == 0) {
		rc = apply_font(c, value);
	} else if (strcmp(key, "font_size") == 0) {
		rc = parse_size(value, &c->font_size);
	} else {
		rc = apply_color(c, key, value);
		if (rc > 0) {
			say(err, err_size, "unknown setting", key);
			return -1;
		}
	}
	if (rc != 0) {
		say(err, err_size, "bad value for", key);
	}
	return rc;
}

/* The POSIX spellings: $XDG_CONFIG_HOME, else $HOME/.config. */
static void xdg_config_path(char *out, size_t size)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");

	out[0] = '\0';
	if (xdg && xdg[0] == '/') {
		snprintf(out, size, "%s/kg/gui.conf", xdg);
	} else if (home && home[0]) {
		snprintf(out, size, "%s/.config/kg/gui.conf", home);
	}
}

void gui_config_path(char *out, size_t size)
{
#ifdef _WIN32
	/* %APPDATA%\kg\gui.conf, or the POSIX spellings when there is no
	 * %APPDATA%. */
	const char *appdata = getenv("APPDATA");

	if (appdata && appdata[0]) {
		snprintf(out, size, "%s\\kg\\gui.conf", appdata);
		return;
	}
#endif
	xdg_config_path(out, size);
}

int gui_config_load(
    struct gui_config *c, const char *path, void (*warn)(const char *message))
{
	char line[256], err[320], msg[640];
	int bad = 0, number = 0;
	FILE *fp = fopen(path, "r");

	if (!fp) {
		return 0;
	}
	while (fgets(line, sizeof(line), fp)) {
		number++;
		if (gui_config_parse_line(c, line, err, sizeof(err)) != 0) {
			bad++;
			snprintf(
			    msg, sizeof(msg), "%s:%d: %s", path, number, err);
			if (warn) {
				warn(msg);
			}
		}
	}
	fclose(fp);
	return bad;
}
