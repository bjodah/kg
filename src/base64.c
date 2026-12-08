/* base64.c -- see base64.h. */

#include "base64.h"

#include <string.h>

static const char digits[]
    = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t kg_b64_encode(const unsigned char *in, size_t n, char *out)
{
	size_t i, w = 0;

	for (i = 0; i < n; i += 3) {
		unsigned long v = (unsigned long)in[i] << 16;

		v |= i + 1 < n ? (unsigned long)in[i + 1] << 8 : 0;
		v |= i + 2 < n ? in[i + 2] : 0;
		out[w++] = digits[(v >> 18) & 63];
		out[w++] = digits[(v >> 12) & 63];
		out[w++] = i + 1 < n ? digits[(v >> 6) & 63] : '=';
		out[w++] = i + 2 < n ? digits[v & 63] : '=';
	}
	return w;
}

static int value(unsigned char c)
{
	const char *p = c ? strchr(digits, c) : NULL;

	return p ? (int)(p - digits) : -1;
}

/* How many '=' end the quad at `in`: 0, 1 or 2, or -1 when the quad is
 * malformed (a digit after padding, padding that is not last, a bad
 * digit). */
static int quad_padding(const char *in, int last)
{
	int pad = (in[2] == '=') + (in[3] == '=');

	if (value((unsigned char)in[0]) < 0
	    || value((unsigned char)in[1]) < 0) {
		return -1;
	}
	if (pad == 0) {
		return value((unsigned char)in[2]) < 0
			|| value((unsigned char)in[3]) < 0
		    ? -1
		    : 0;
	}
	if (!last || (pad == 1 && value((unsigned char)in[2]) < 0)
	    || (pad == 2 && in[2] != '=')) {
		return -1;
	}
	return pad;
}

long kg_b64_decode(const char *in, size_t n, unsigned char *out)
{
	size_t i, w = 0;

	if (n % 4 != 0) {
		return -1;
	}
	for (i = 0; i < n; i += 4) {
		int pad = quad_padding(in + i, i + 4 == n);
		int c = pad == 2 ? 0 : value((unsigned char)in[i + 2]);
		int d = pad ? 0 : value((unsigned char)in[i + 3]);
		int a = value((unsigned char)in[i]);
		int b = value((unsigned char)in[i + 1]);

		if (pad < 0) {
			return -1;
		}
		out[w++] = (unsigned char)((a << 2) | (b >> 4));
		if (pad < 2) {
			out[w++] = (unsigned char)((b << 4) | (c >> 2));
		}
		if (pad < 1) {
			out[w++] = (unsigned char)((c << 6) | d);
		}
	}
	return (long)w;
}
