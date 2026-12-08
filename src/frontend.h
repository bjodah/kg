#ifndef KG_FRONTEND_H
#define KG_FRONTEND_H

/* frontend.h -- `kg -G`, the mode kg-gui runs the editor in.
 *
 * kg-gui (gui/) spawns `kg -G` with its stdin and stdout on pipes and
 * acts as a small terminal that understands exactly what kg emits.  In
 * this mode kg does what it does on a terminal minus everything that
 * needs one: no termios, no ioctl, no $TERM gates (a desktop-launched
 * GUI has no TERM), no alternate screen, no suspend, and a closed pipe
 * is an EPIPE from tty_write() rather than a SIGPIPE.  The size comes in
 * band as the xterm report "CSI 8 ; rows ; cols t", which kg-gui writes
 * first and again on every resize.  doc/plans/2026-12-08-kg-gui.md.
 *
 * Self-contained so `make header-check` can compile it on its own. */

/* How long a byte inside an escape sequence may lag its introducer.  A
 * pipe has no VTIME, so this is the bare-ESC window a terminal gets from
 * VMIN=0/VTIME=1: the same 100 ms. */
#define KG_FRONTEND_ESC_WAIT_MS 100

/* How long startup waits for kg-gui's first size report before laying
 * out 24x80, so a peer that never sends one cannot wedge the editor. */
#define KG_FRONTEND_SIZE_WAIT_MS 1000

/* Whether this process is a GUI's child (-G was given). */
[[nodiscard]] bool kg_frontend_active(void);

/* Enter frontend mode: ignore SIGPIPE and, on Windows, put stdin and
 * stdout in binary mode.  Called once, from main(), before init_editor(). */
void kg_frontend_enable(void);

/* Wait up to `timeout_ms` for `fd` to have a byte (or hang up).  Returns 0
 * on timeout, else how many bytes are known to be readable without
 * waiting again (at least 1; a hang-up counts as 1, the read says EOF).
 * Callers reading a long string a byte at a time poll once per batch. */
[[nodiscard]] int kg_frontend_bytes_ready(int fd, int timeout_ms);

#endif /* KG_FRONTEND_H */
