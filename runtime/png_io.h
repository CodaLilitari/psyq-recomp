/* psyq-recomp runtime: clean-room, zero-dependency PNG reader & writer (Phase 4).
 *
 * Implements W3C PNG 1.2 + RFC 1950 (zlib) + RFC 1951 (DEFLATE) from specification:
 *   - Writer: valid 32-bit RGBA PNG using uncompressed DEFLATE stored blocks (CRC32 + Adler32).
 *   - Reader: standard 8-bit non-interlaced PNG (color types 0 Gray, 2 RGB, 3 Indexed/PLTE+tRNS,
 *             4 Gray+Alpha, 6 RGBA; stored/fixed/dynamic Huffman DEFLATE; all 5 scanline filters
 *             None, Sub, Up, Average, Paeth) decoded to tightly-packed RGBA8.
 */
#ifndef PSX_PNG_IO_H
#define PSX_PNG_IO_H

#include <stdint.h>

/* Write a tightly packed w*h RGBA8 image to a PNG file. Returns 0 on success, -1 on error. */
int psx_png_write_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);

/* Read a PNG file into a newly malloc'd RGBA8 buffer (*out_rgba, 4 * w * h bytes).
 * Caller must free(*out_rgba). Returns 0 on success, -1 on error. */
int psx_png_read_rgba(const char *path, uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h);

#endif /* PSX_PNG_IO_H */
