/* frontend_sync.c -- clipboard and title for `kg -G`; see frontend_sync.h. */

#include "frontend_sync.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base64.h"
#include "def.h"
#include "frontend.h"
#include "lisp.h"
#include "yank.h"

/* Longest window title, in bytes. */
#define KG_TITLE_MAX 4096

static bool clipboard_inhibited(void)
{
	return kg_lisp_variable_non_nil("kg-gui-inhibit-clipboard") != 0;
}

/* The kill ring generation the clipboard last agreed with. */
static uint32_t synced_generation;

static void sync_clipboard(void)
{
	static const char head[] = "\x1b]52;c;";
	size_t len = kill_ring_get_len();
	char *msg;
	size_t n;

	if (killring.generation == synced_generation) {
		return;
	}
	synced_generation = killring.generation;
	if (len == 0 || clipboard_inhibited()) {
		return;
	}
	msg = malloc(sizeof(head) - 1 + KG_B64_ENCODED_LEN(len) + 2);
	if (!msg) {
		return;
	}
	memcpy(msg, head, sizeof(head) - 1);
	n = sizeof(head) - 1;
	n += kg_b64_encode(
	    (const unsigned char *)kill_ring_get(), len, msg + n);
	msg[n++] = ESC;
	msg[n++] = '\\';
	(void)tty_write(msg, n);
	free(msg);
}

/* The title as last sent, so a changed name is the only thing that costs
 * bytes. */
static char sent_title[KG_TITLE_MAX];

/* Copy `name` to `out` as the screen would draw it: a byte that must not
 * reach a terminal as itself comes out as its visible spelling. */
static size_t sanitize_title(const char *name, char *out, size_t cap)
{
	int len = (int)strlen(name);
	size_t w = 0;
	int i = 0;

	while (i < len) {
		struct display_glyph g;

		display_glyph_at(name, len, i, &g);
		if (w + (size_t)g.len >= cap) {
			break;
		}
		memcpy(out + w, g.bytes, (size_t)g.len);
		w += (size_t)g.len;
		i += g.span;
	}
	out[w] = '\0';
	return w;
}

static void sync_title(void)
{
	char name[KG_TITLE_MAX];
	char title[KG_TITLE_MAX];
	char msg[KG_TITLE_MAX + 8];
	size_t n;

	buf_display_name(buf_current, name, sizeof(name));
	sanitize_title(name, title, sizeof(title));
	if (strcmp(title, sent_title) == 0) {
		return;
	}
	memcpy(sent_title, title, sizeof(sent_title));
	n = (size_t)snprintf(msg, sizeof(msg), "\x1b]2;%s\x1b\\", title);
	(void)tty_write(msg, n);
}

void kg_frontend_sync(void)
{
	if (!kg_frontend_active()) {
		return;
	}
	sync_clipboard();
	sync_title();
}

static void apply_clipboard_in(const unsigned char *bytes, long n)
{
	if (n <= 0 || (size_t)n > KG_KILL_RING_MAX_BYTES) {
		return;
	}
	if ((size_t)n != kill_ring_get_len()
	    || memcmp(bytes, kill_ring_get(), (size_t)n) != 0) {
		kill_ring_set((const char *)bytes, (size_t)n);
	}
	/* The ring and the clipboard now agree: do not echo it back out. */
	synced_generation = killring.generation;
}

void kg_frontend_osc_in(const char *payload, size_t len)
{
	unsigned char *bytes;
	long n;

	if (len < 5 || memcmp(payload, "52;c;", 5) != 0
	    || clipboard_inhibited()) {
		return;
	}
	payload += 5;
	len -= 5;
	bytes = malloc(len / 4 * 3 + 3);
	if (!bytes) {
		return;
	}
	n = kg_b64_decode(payload, len, bytes);
	apply_clipboard_in(bytes, n);
	free(bytes);
}
