#ifndef KG_BASE64_H
#define KG_BASE64_H

/* base64.h -- the clipboard's wire encoding (OSC 52), both directions: kg -G
 * (src/frontend_sync.c) and kg-gui (gui/) both link it.
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>

/* Bytes needed to encode `n` bytes (no terminator). */
#define KG_B64_ENCODED_LEN(n) (4 * (((n) + 2) / 3))

/* Encode `n` bytes into `out`, which holds KG_B64_ENCODED_LEN(n); returns
 * the count written. */
size_t kg_b64_encode(const unsigned char *in, size_t n, char *out);

/* Decode strictly (whole quads, '=' only at the end) into `out`, which
 * holds 3 * n / 4 bytes.  Returns the byte count, or -1 on bad input. */
long kg_b64_decode(const char *in, size_t n, unsigned char *out);

#endif /* KG_BASE64_H */
