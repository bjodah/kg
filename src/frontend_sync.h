#ifndef KG_FRONTEND_SYNC_H
#define KG_FRONTEND_SYNC_H

/* frontend_sync.h -- what `kg -G` tells kg-gui besides the frame, and the
 * one thing kg-gui tells it back (src/frontend.h, doc/plans/2026-12-08-
 * kg-gui.md).
 *
 * Out: the kill ring's head as OSC 52 ("ESC ] 52 ; c ; base64 ESC \"),
 * and the current buffer's name as OSC 2 (the window title).  Both are
 * emitted once per main-loop iteration, never from inside
 * kill_ring_append() -- C-u 100 C-k must cost one payload, not a hundred
 * -- and only when they changed, so a terminal's byte stream is never
 * touched (nothing here runs without -G).
 *
 * In: the system clipboard as the same OSC 52, read by src/tty.c's escape
 * parser and handed over here to be decoded and pushed on the kill ring
 * -- unless it is already the head, which is also what stops a clipboard
 * kg just wrote from coming straight back.
 *
 * Both directions are base64 (the title is sanitised through
 * display_glyph_at()), so no byte of a clipboard or a file name can become
 * terminal syntax.  `(setq kg-gui-inhibit-clipboard t)` in the init file
 * turns the clipboard side off.
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>

/* Longest OSC payload kg -G accepts: base64 of the kill ring's 8 MiB
 * entry cap, plus the "52;c;" prefix and a little slack. */
#define KG_FRONTEND_OSC_MAX ((size_t)11 * 1024 * 1024)

/* Called by the main loop just before it paints a frame; does nothing
 * unless -G was given. */
void kg_frontend_sync(void);

/* An OSC string from kg-gui, without the introducer and terminator.  Only
 * "52;c;<base64>" means anything; the rest is ignored. */
void kg_frontend_osc_in(const char *payload, size_t len);

#endif /* KG_FRONTEND_SYNC_H */
