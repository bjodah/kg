/* keys.c -- see keys.h. */

#include "keys.h"

#define ESC_BYTE '\x1b'

/* xterm's modifier parameter: 1 + shift + 2 alt + 4 ctrl. */
static unsigned xterm_mod(unsigned mods)
{
	return 1 + ((mods & GUI_MOD_SHIFT) ? 1 : 0)
	    + ((mods & GUI_MOD_ALT) ? 2 : 0) + ((mods & GUI_MOD_CTRL) ? 4 : 0);
}

/* "ESC [ [1 ;]m final" or "ESC [ n [;m] ~": `number` 0 means the letter
 * form. */
static size_t csi_key(unsigned number, char final, unsigned mods, char *out)
{
	unsigned m = xterm_mod(mods);
	int n = 0;

	out[n++] = ESC_BYTE;
	out[n++] = '[';
	if (number >= 10) {
		out[n++] = (char)('0' + number / 10);
	}
	if (number) {
		out[n++] = (char)('0' + number % 10);
	} else if (m > 1) {
		out[n++] = '1';
	}
	if (m > 1) {
		out[n++] = ';';
		out[n++] = (char)('0' + m);
	}
	out[n++] = final;
	return (size_t)n;
}

static const struct {
	enum gui_named named;
	char final;
} letter_keys[] = {
	{ GUI_KEY_UP, 'A' },
	{ GUI_KEY_DOWN, 'B' },
	{ GUI_KEY_RIGHT, 'C' },
	{ GUI_KEY_LEFT, 'D' },
	{ GUI_KEY_HOME, 'H' },
	{ GUI_KEY_END, 'F' },
};

static const struct {
	enum gui_named named;
	unsigned number;
} tilde_keys[] = {
	{ GUI_KEY_INSERT, 2 },
	{ GUI_KEY_DELETE, 3 },
	{ GUI_KEY_PAGE_UP, 5 },
	{ GUI_KEY_PAGE_DOWN, 6 },
};

/* F5..F12 */
static const unsigned fkey_numbers[] = { 15, 17, 18, 19, 20, 21, 23, 24 };

static size_t function_key(enum gui_named named, unsigned mods, char *out)
{
	unsigned index = (unsigned)(named - GUI_KEY_F1);

	if (index >= 4) {
		return csi_key(fkey_numbers[index - 4], '~', mods, out);
	}
	if (xterm_mod(mods) == 1) {
		out[0] = ESC_BYTE;
		out[1] = 'O';
		out[2] = (char)('P' + index);
		return 3;
	}
	return csi_key(0, (char)('P' + index), mods, out);
}

/* The Ctrl-modified byte of a character, or -1 when xterm has none. */
static int ctrl_byte(uint32_t u)
{
	if (u >= 'a' && u <= 'z') {
		return (int)(u - 'a' + 1);
	}
	if (u >= 'A' && u <= 'Z') {
		return (int)(u - 'A' + 1);
	}
	switch (u) {
	case '@':
	case ' ':
	case '2':
		return 0;
	case '[':
		return 27;
	case '\\':
		return 28;
	case ']':
		return 29;
	case '^':
		return 30;
	case '_':
	case '/':
		return 31;
	case '?':
		return 127;
	default:
		return -1;
	}
}

/* A key that is one byte, with Alt as an ESC prefix.  False when the
 * chord is unbindable: Ctrl on a key xterm gives no byte to, or an Alt
 * pair that would read as a CSI/SS3/OSC introducer. */
static size_t byte_key(int byte, unsigned mods, char *out)
{
	size_t n = 0;

	if (byte < 0) {
		return 0;
	}
	if ((mods & GUI_MOD_ALT)
	    && (byte == '[' || byte == 'O' || byte == ']')) {
		return 0;
	}
	if (mods & GUI_MOD_ALT) {
		out[n++] = ESC_BYTE;
	}
	out[n++] = (char)byte;
	return n;
}

static size_t utf8_encode(uint32_t u, char *out)
{
	if (u < 0x80) {
		out[0] = (char)u;
		return 1;
	}
	if (u < 0x800) {
		out[0] = (char)(0xC0 | (u >> 6));
		out[1] = (char)(0x80 | (u & 0x3F));
		return 2;
	}
	if (u < 0x10000) {
		out[0] = (char)(0xE0 | (u >> 12));
		out[1] = (char)(0x80 | ((u >> 6) & 0x3F));
		out[2] = (char)(0x80 | (u & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (u >> 18));
	out[1] = (char)(0x80 | ((u >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((u >> 6) & 0x3F));
	out[3] = (char)(0x80 | (u & 0x3F));
	return 4;
}

static bool valid_key_scalar(uint32_t u)
{
	return u >= 0x20 && u != 0x7f && u <= 0x10FFFF
	    && !(u >= 0xD800 && u <= 0xDFFF);
}

static size_t character_key(uint32_t u, unsigned mods, char *out)
{
	size_t n = 0;

	if (!valid_key_scalar(u)) {
		return 0;
	}
	if (mods & GUI_MOD_CTRL) {
		bool letter = (u | 0x20) >= 'a' && (u | 0x20) <= 'z';

		/* C-S-x is not a chord a terminal can send. */
		if (letter && (mods & GUI_MOD_SHIFT)) {
			return 0;
		}
		return byte_key(ctrl_byte(u), mods, out);
	}
	if ((mods & GUI_MOD_ALT) && u < 0x80) {
		return byte_key((int)u, mods, out);
	}
	if (mods & GUI_MOD_ALT) {
		out[n++] = ESC_BYTE;
	}
	return n + utf8_encode(u, out + n);
}

/* Backspace, Tab, Return and Escape: one byte, Alt as a prefix, and no
 * encoding for the Ctrl and Shift forms xterm would spell as another
 * key's byte (C-Backspace is C-h, which is help; S-Tab is CSI Z). */
static size_t editing_key(enum gui_named named, unsigned mods, char *out)
{
	int byte = named == GUI_KEY_BACKSPACE ? 0x7f
	    : named == GUI_KEY_TAB	      ? '\t'
	    : named == GUI_KEY_RETURN	      ? '\r'
					      : ESC_BYTE;

	if ((mods & GUI_MOD_CTRL)
	    || (named == GUI_KEY_TAB && (mods & GUI_MOD_SHIFT))) {
		return 0;
	}
	return byte_key(byte, mods, out);
}

static size_t cursor_key(enum gui_named named, unsigned mods, char *out)
{
	size_t i;

	for (i = 0; i < sizeof(letter_keys) / sizeof(letter_keys[0]); i++) {
		if (letter_keys[i].named == named) {
			return csi_key(0, letter_keys[i].final, mods, out);
		}
	}
	for (i = 0; i < sizeof(tilde_keys) / sizeof(tilde_keys[0]); i++) {
		if (tilde_keys[i].named == named) {
			return csi_key(tilde_keys[i].number, '~', mods, out);
		}
	}
	return 0;
}

size_t gui_key_encode(const struct gui_key *key, char *out)
{
	enum gui_named named = key->named;

	if (named == GUI_KEY_NONE) {
		return character_key(key->unicode, key->mods, out);
	}
	if (named >= GUI_KEY_F1 && named <= GUI_KEY_F12) {
		return function_key(named, key->mods, out);
	}
	if (named >= GUI_KEY_BACKSPACE && named <= GUI_KEY_ESCAPE) {
		return editing_key(named, key->mods, out);
	}
	return cursor_key(named, key->mods, out);
}
