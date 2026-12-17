/* psyq-recomp runtime: clean-room, zero-dependency PNG reader & writer (Phase 4).
 *
 * Implemented from W3C PNG 1.2, RFC 1950 (zlib), and RFC 1951 (DEFLATE).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "png_io.h"

static const uint8_t png_sig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    static uint32_t table[256];
    static int inited;
    if (!inited) {
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        inited = 1;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

static uint32_t adler32_calc(const uint8_t *buf, size_t len) {
    uint32_t a = 1u, b = 0u;
    for (size_t i = 0; i < len; i++) {
        a = (a + buf[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static int write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    write_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    if (fwrite(hdr, 1, 8, f) != 8) return -1;
    if (len && fwrite(data, 1, len, f) != len) return -1;
    uint32_t crc = crc32_update(0u, (const uint8_t *)type, 4);
    if (len) crc = crc32_update(crc, data, len);
    uint8_t crc_be[4];
    write_be32(crc_be, crc);
    if (fwrite(crc_be, 1, 4, f) != 4) return -1;
    return 0;
}

/* ---- PNG writer (32-bit RGBA, stored DEFLATE blocks) ------------------------------------------ */
int psx_png_write_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || !w || !h || w > 16384u || h > 16384u) return -1;
    size_t row_bytes = (size_t)w * 4u + 1u;
    size_t raw_len = row_bytes * (size_t)h;
    uint8_t *raw = malloc(raw_len);
    if (!raw) return -1;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row_bytes;
        dst[0] = 0u; /* filter type 0: None */
        memcpy(dst + 1, rgba + (size_t)y * w * 4u, (size_t)w * 4u);
    }

    size_t num_blocks = (raw_len + 65534u) / 65535u;
    if (num_blocks == 0) num_blocks = 1;
    size_t zlib_len = 2u + raw_len + num_blocks * 5u + 4u;
    uint8_t *zbuf = malloc(zlib_len);
    if (!zbuf) {
        free(raw);
        return -1;
    }

    size_t zpos = 0;
    zbuf[zpos++] = 0x78u; /* CMF: deflate, 32K window */
    zbuf[zpos++] = 0x01u; /* FLG: no dict, check bits (0x7801 % 31 == 0) */
    size_t rem = raw_len, off = 0;
    do {
        uint16_t chunk = (uint16_t)(rem > 65535u ? 65535u : rem);
        uint16_t nchunk = (uint16_t)~chunk;
        rem -= chunk;
        zbuf[zpos++] = rem == 0 ? 0x01u : 0x00u; /* BFINAL | BTYPE=00 (stored) */
        zbuf[zpos++] = (uint8_t)(chunk & 0xFFu);
        zbuf[zpos++] = (uint8_t)(chunk >> 8);
        zbuf[zpos++] = (uint8_t)(nchunk & 0xFFu);
        zbuf[zpos++] = (uint8_t)(nchunk >> 8);
        if (chunk) {
            memcpy(zbuf + zpos, raw + off, chunk);
            zpos += chunk;
            off += chunk;
        }
    } while (rem > 0);
    write_be32(zbuf + zpos, adler32_calc(raw, raw_len));
    zpos += 4u;
    free(raw);

    FILE *f = fopen(path, "wb");
    if (!f) {
        free(zbuf);
        return -1;
    }
    int rc = 0;
    if (fwrite(png_sig, 1, 8, f) != 8) rc = -1;
    uint8_t ihdr[13];
    write_be32(ihdr + 0, w);
    write_be32(ihdr + 4, h);
    ihdr[8] = 8u;  /* bit depth */
    ihdr[9] = 6u;  /* color type: RGBA */
    ihdr[10] = 0u; /* compression */
    ihdr[11] = 0u; /* filter */
    ihdr[12] = 0u; /* interlace: none */
    if (!rc && write_chunk(f, "IHDR", ihdr, sizeof ihdr)) rc = -1;
    if (!rc && write_chunk(f, "IDAT", zbuf, (uint32_t)zpos)) rc = -1;
    if (!rc && write_chunk(f, "IEND", NULL, 0u)) rc = -1;
    if (fclose(f) != 0) rc = -1;
    free(zbuf);
    return rc;
}

/* ---- RFC 1951 DEFLATE inflate ----------------------------------------------------------------- */
typedef struct bit_reader {
    const uint8_t *src;
    size_t len, pos;
    uint32_t bits;
    int count;
} bit_reader;

static int br_fill(bit_reader *br, int need) {
    while (br->count < need) {
        if (br->pos >= br->len) return -1;
        br->bits |= (uint32_t)br->src[br->pos++] << br->count;
        br->count += 8;
    }
    return 0;
}

static int br_read(bit_reader *br, int n, uint32_t *out) {
    if (n == 0) { *out = 0u; return 0; }
    if (br_fill(br, n)) return -1;
    *out = br->bits & ((1u << n) - 1u);
    br->bits >>= n;
    br->count -= n;
    return 0;
}

static void br_align_byte(bit_reader *br) {
    int drop = br->count & 7;
    br->bits >>= drop;
    br->count -= drop;
}

typedef struct huff_table {
    uint16_t count[16];     /* number of codes of each bit length 1..15 */
    uint16_t symbols[320];  /* symbols sorted by (length, symbol) */
} huff_table;

static int huff_build(huff_table *ht, const uint8_t *lengths, int num_syms) {
    memset(ht->count, 0, sizeof ht->count);
    for (int i = 0; i < num_syms; i++) {
        if (lengths[i] > 15u) return -1;
        ht->count[lengths[i]]++;
    }
    if (ht->count[0] == num_syms) return 0; /* empty alphabet allowed for unused dist tree */

    /* Check over-subscribed code lengths */
    int left = 1;
    for (int bits = 1; bits <= 15; bits++) {
        left <<= 1;
        left -= ht->count[bits];
        if (left < 0) return -1;
    }

    uint16_t offsets[16];
    offsets[1] = 0u;
    for (int bits = 1; bits < 15; bits++)
        offsets[bits + 1] = (uint16_t)(offsets[bits] + ht->count[bits]);

    for (int i = 0; i < num_syms; i++) {
        if (lengths[i] != 0u)
            ht->symbols[offsets[lengths[i]]++] = (uint16_t)i;
    }
    return 0;
}

static int huff_decode(bit_reader *br, const huff_table *ht, uint32_t *out_sym) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        uint32_t bit = 0;
        if (br_read(br, 1, &bit)) return -1;
        code |= (int)bit;
        int cnt = ht->count[len];
        if (code - cnt < first) {
            *out_sym = ht->symbols[index + (code - first)];
            return 0;
        }
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

static int zlib_inflate(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (src_len < 6u) return -1;
    uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0Fu) != 8u) return -1;
    if ((((uint32_t)cmf << 8) | flg) % 31u != 0u) return -1;
    if (flg & 0x20u) return -1; /* preset dictionary not used in PNG */

    bit_reader br = {src + 2, src_len - 2u, 0u, 0u, 0};
    size_t out = 0u;

    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static const uint8_t cl_order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    huff_table lit_tab, dist_tab;
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (br_read(&br, 1, &bfinal) || br_read(&br, 2, &btype)) return -1;
        if (btype == 0u) {
            br_align_byte(&br);
            uint32_t lo = 0, hi = 0, nlo = 0, nhi = 0;
            if (br_read(&br, 8, &lo) || br_read(&br, 8, &hi) ||
                br_read(&br, 8, &nlo) || br_read(&br, 8, &nhi)) return -1;
            uint16_t blen = (uint16_t)(lo | (hi << 8));
            uint16_t nblen = (uint16_t)(nlo | (nhi << 8));
            if ((uint16_t)(blen ^ nblen) != 0xFFFFu) return -1;
            if (out + blen > dst_cap) return -1;
            for (uint16_t i = 0; i < blen; i++) {
                uint32_t b = 0;
                if (br_read(&br, 8, &b)) return -1;
                dst[out++] = (uint8_t)b;
            }
        } else if (btype == 1u || btype == 2u) {
            if (btype == 1u) {
                uint8_t lbits[288], dbits[32];
                for (int i = 0; i <= 143; i++) lbits[i] = 8u;
                for (int i = 144; i <= 255; i++) lbits[i] = 9u;
                for (int i = 256; i <= 279; i++) lbits[i] = 7u;
                for (int i = 280; i <= 287; i++) lbits[i] = 8u;
                for (int i = 0; i < 32; i++) dbits[i] = 5u;
                if (huff_build(&lit_tab, lbits, 288) || huff_build(&dist_tab, dbits, 32)) return -1;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (br_read(&br, 5, &hlit) || br_read(&br, 5, &hdist) || br_read(&br, 4, &hclen))
                    return -1;
                hlit += 257u;
                hdist += 1u;
                hclen += 4u;
                if (hlit > 286u || hdist > 30u) return -1;

                uint8_t cl_lens[19];
                memset(cl_lens, 0, sizeof cl_lens);
                for (uint32_t i = 0; i < hclen; i++) {
                    uint32_t v = 0;
                    if (br_read(&br, 3, &v)) return -1;
                    cl_lens[cl_order[i]] = (uint8_t)v;
                }
                huff_table cl_tab;
                if (huff_build(&cl_tab, cl_lens, 19)) return -1;

                uint8_t all_lens[286 + 30];
                uint32_t total = hlit + hdist, idx = 0;
                while (idx < total) {
                    uint32_t sym = 0;
                    if (huff_decode(&br, &cl_tab, &sym)) return -1;
                    if (sym < 16u) {
                        all_lens[idx++] = (uint8_t)sym;
                    } else if (sym == 16u) {
                        if (idx == 0) return -1;
                        uint32_t rep = 0;
                        if (br_read(&br, 2, &rep)) return -1;
                        rep += 3u;
                        uint8_t prev = all_lens[idx - 1u];
                        if (idx + rep > total) return -1;
                        while (rep--) all_lens[idx++] = prev;
                    } else if (sym == 17u) {
                        uint32_t rep = 0;
                        if (br_read(&br, 3, &rep)) return -1;
                        rep += 3u;
                        if (idx + rep > total) return -1;
                        while (rep--) all_lens[idx++] = 0u;
                    } else if (sym == 18u) {
                        uint32_t rep = 0;
                        if (br_read(&br, 7, &rep)) return -1;
                        rep += 11u;
                        if (idx + rep > total) return -1;
                        while (rep--) all_lens[idx++] = 0u;
                    } else {
                        return -1;
                    }
                }
                if (huff_build(&lit_tab, all_lens, (int)hlit) ||
                    huff_build(&dist_tab, all_lens + hlit, (int)hdist))
                    return -1;
            }

            for (;;) {
                uint32_t sym = 0;
                if (huff_decode(&br, &lit_tab, &sym)) return -1;
                if (sym < 256u) {
                    if (out >= dst_cap) return -1;
                    dst[out++] = (uint8_t)sym;
                } else if (sym == 256u) {
                    break;
                } else {
                    if (sym > 285u) return -1;
                    uint32_t lidx = sym - 257u, lex = 0;
                    if (br_read(&br, len_extra[lidx], &lex)) return -1;
                    uint32_t length = len_base[lidx] + lex;

                    uint32_t dsym = 0, dex = 0;
                    if (huff_decode(&br, &dist_tab, &dsym) || dsym >= 30u) return -1;
                    if (br_read(&br, dist_extra[dsym], &dex)) return -1;
                    uint32_t dist = dist_base[dsym] + dex;
                    if (dist == 0u || dist > out || out + length > dst_cap) return -1;
                    for (uint32_t k = 0; k < length; k++) {
                        dst[out] = dst[out - dist];
                        out++;
                    }
                }
            }
        } else {
            return -1;
        }
    } while (!bfinal);

    *out_len = out;
    return 0;
}

static uint8_t paeth_pred(int a, int b, int c) {
    int p = a + b - c;
    int pa = p >= a ? p - a : a - p;
    int pb = p >= b ? p - b : b - p;
    int pc = p >= c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

/* ---- PNG reader (8-bit / sub-byte indexed & gray / RGB / RGBA -> RGBA8) ----------------------- */
int psx_png_read_rgba(const char *path, uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h) {
    if (!path || !out_rgba || !out_w || !out_h) return -1;
    *out_rgba = NULL; *out_w = 0u; *out_h = 0u;

    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long flen = ftell(f);
    if (flen < 33 || flen > 64 * 1024 * 1024) { fclose(f); return -1; }
    rewind(f);
    uint8_t *filebuf = malloc((size_t)flen);
    if (!filebuf) { fclose(f); return -1; }
    if (fread(filebuf, 1, (size_t)flen, f) != (size_t)flen) {
        free(filebuf); fclose(f); return -1;
    }
    fclose(f);

    if (memcmp(filebuf, png_sig, 8) != 0) { free(filebuf); return -1; }

    uint32_t w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0;
    int have_ihdr = 0;
    uint8_t plte[256 * 3];
    uint32_t plte_entries = 0;
    uint8_t trns[256];
    memset(trns, 255, sizeof trns);
    int have_trns = 0;
    uint16_t trns_key[3] = {0, 0, 0};

    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;

    size_t pos = 8u;
    int rc = 0;
    while (pos + 12u <= (size_t)flen) {
        uint32_t clen = read_be32(filebuf + pos);
        const uint8_t *ctype = filebuf + pos + 4u;
        const uint8_t *cdata = filebuf + pos + 8u;
        if (pos + 12u + clen > (size_t)flen) { rc = -1; break; }

        if (memcmp(ctype, "IHDR", 4) == 0) {
            if (clen != 13u) { rc = -1; break; }
            w = read_be32(cdata + 0);
            h = read_be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            if (!w || !h || w > 16384u || h > 16384u ||
                cdata[10] != 0u || cdata[11] != 0u || cdata[12] != 0u) {
                rc = -1; break;
            }
            have_ihdr = 1;
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            if (clen % 3u != 0u || clen > 768u) { rc = -1; break; }
            memcpy(plte, cdata, clen);
            plte_entries = clen / 3u;
        } else if (memcmp(ctype, "tRNS", 4) == 0) {
            have_trns = 1;
            if (color_type == 3u) {
                uint32_t n = clen > 256u ? 256u : clen;
                memcpy(trns, cdata, n);
            } else if (color_type == 0u && clen >= 2u) {
                trns_key[0] = (uint16_t)((cdata[0] << 8) | cdata[1]);
            } else if (color_type == 2u && clen >= 6u) {
                trns_key[0] = (uint16_t)((cdata[0] << 8) | cdata[1]);
                trns_key[1] = (uint16_t)((cdata[2] << 8) | cdata[3]);
                trns_key[2] = (uint16_t)((cdata[4] << 8) | cdata[5]);
            }
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            if (idat_len + clen > idat_cap) {
                size_t ncap = idat_cap ? idat_cap : 4096u;
                while (ncap < idat_len + clen) ncap *= 2u;
                uint8_t *np = realloc(idat, ncap);
                if (!np) { rc = -1; break; }
                idat = np;
                idat_cap = ncap;
            }
            memcpy(idat + idat_len, cdata, clen);
            idat_len += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12u + clen;
    }
    free(filebuf);

    if (rc || !have_ihdr || !idat || !idat_len) {
        free(idat);
        return -1;
    }

    uint32_t channels = 0;
    if (color_type == 0u) channels = 1u;
    else if (color_type == 2u) channels = 3u;
    else if (color_type == 3u) channels = 1u;
    else if (color_type == 4u) channels = 2u;
    else if (color_type == 6u) channels = 4u;
    else { free(idat); return -1; }

    if (bit_depth != 8u && !(color_type == 3u && (bit_depth == 1u || bit_depth == 2u || bit_depth == 4u)) &&
        !(color_type == 0u && (bit_depth == 1u || bit_depth == 2u || bit_depth == 4u))) {
        free(idat);
        return -1;
    }

    size_t scan_bytes = ((size_t)w * channels * bit_depth + 7u) / 8u;
    size_t raw_cap = (scan_bytes + 1u) * (size_t)h;
    uint8_t *raw = malloc(raw_cap);
    if (!raw) { free(idat); return -1; }

    size_t raw_got = 0;
    rc = zlib_inflate(idat, idat_len, raw, raw_cap, &raw_got);
    free(idat);
    if (rc || raw_got != raw_cap) {
        free(raw);
        return -1;
    }

    /* Unfilter scanlines in-place */
    size_t bpp = (channels * bit_depth + 7u) / 8u;
    if (bpp < 1u) bpp = 1u;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (scan_bytes + 1u);
        uint8_t ftype = row[0];
        uint8_t *cur = row + 1u;
        const uint8_t *prev = y ? (raw + (size_t)(y - 1u) * (scan_bytes + 1u) + 1u) : NULL;
        for (size_t x = 0; x < scan_bytes; x++) {
            int a = x >= bpp ? cur[x - bpp] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            switch (ftype) {
            case 0: break;
            case 1: cur[x] = (uint8_t)(cur[x] + a); break;
            case 2: cur[x] = (uint8_t)(cur[x] + b); break;
            case 3: cur[x] = (uint8_t)(cur[x] + ((a + b) >> 1)); break;
            case 4: cur[x] = (uint8_t)(cur[x] + paeth_pred(a, b, c)); break;
            default: free(raw); return -1;
            }
        }
    }

    uint8_t *rgba = malloc((size_t)w * h * 4u);
    if (!rgba) { free(raw); return -1; }

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = raw + (size_t)y * (scan_bytes + 1u) + 1u;
        uint8_t *dst = rgba + (size_t)y * w * 4u;
        if (color_type == 6u) {
            memcpy(dst, src, (size_t)w * 4u);
        } else if (color_type == 2u) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t r = src[x * 3u + 0], g = src[x * 3u + 1], b = src[x * 3u + 2];
                uint8_t a = (have_trns && r == trns_key[0] && g == trns_key[1] && b == trns_key[2]) ? 0u : 255u;
                dst[x * 4u + 0] = r; dst[x * 4u + 1] = g; dst[x * 4u + 2] = b; dst[x * 4u + 3] = a;
            }
        } else if (color_type == 4u) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t g = src[x * 2u + 0], a = src[x * 2u + 1];
                dst[x * 4u + 0] = g; dst[x * 4u + 1] = g; dst[x * 4u + 2] = g; dst[x * 4u + 3] = a;
            }
        } else if (color_type == 0u) {
            uint32_t maxv = (1u << bit_depth) - 1u;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v;
                if (bit_depth == 8u) {
                    v = src[x];
                } else {
                    uint32_t bitpos = x * bit_depth;
                    v = (src[bitpos >> 3] >> (8u - bit_depth - (bitpos & 7u))) & maxv;
                }
                uint8_t g = (uint8_t)(bit_depth == 8u ? v : (v * 255u) / maxv);
                uint8_t a = (have_trns && v == trns_key[0]) ? 0u : 255u;
                dst[x * 4u + 0] = g; dst[x * 4u + 1] = g; dst[x * 4u + 2] = g; dst[x * 4u + 3] = a;
            }
        } else if (color_type == 3u) {
            uint32_t maxv = (1u << bit_depth) - 1u;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t idx;
                if (bit_depth == 8u) {
                    idx = src[x];
                } else {
                    uint32_t bitpos = x * bit_depth;
                    idx = (src[bitpos >> 3] >> (8u - bit_depth - (bitpos & 7u))) & maxv;
                }
                if (idx < plte_entries) {
                    dst[x * 4u + 0] = plte[idx * 3u + 0];
                    dst[x * 4u + 1] = plte[idx * 3u + 1];
                    dst[x * 4u + 2] = plte[idx * 3u + 2];
                    dst[x * 4u + 3] = trns[idx];
                } else {
                    dst[x * 4u + 0] = dst[x * 4u + 1] = dst[x * 4u + 2] = dst[x * 4u + 3] = 0u;
                }
            }
        }
    }

    free(raw);
    *out_rgba = rgba;
    *out_w = w;
    *out_h = h;
    return 0;
}
