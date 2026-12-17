/* psyq-recomp runtime: the macroblock decoder (psx-spx, "Macroblock Decoder (MDEC)": the I/O
 * ports, commands, decompression and data format chapters).
 *
 * The Huffman half of a movie is the game's own library on the CPU; what arrives here is already
 * run-length data: per 8x8 block a DCT halfword (quantization factor and DC value), run/level
 * halfwords, and FE00h to end the block. This model dequantizes, runs the "real" IDCT core from
 * psx-spx (the matrix form over the MDEC(3) scale table, upper 13 bits of each entry, the book's
 * (sum+0FFFh)/2000h rounding), converts YUV to RGB with the book's coefficients in fixed point
 * (scaled by 256: 359, 88, 183, 454), and packs the result at the depth MDEC(1) asked for.
 *
 * One order differs from the chip: colored macroblocks come out as a 16x16 picture in raster
 * order. On hardware the MDEC delivers four 8x8 blocks and DMA1 itself scatters them into the
 * 16-wide strip in RAM; the words in RAM end up the same either way, which is all a game reading
 * them through DMA1 can see. The status register's current-block bits follow the same fiction.
 * The input and output FIFOs are as deep as the transfers make them (DMA here runs to the end at
 * once), so the data-in-full bit means "the last parameter word has been received".
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"

static uint8_t iq_y[64], iq_uv[64];
static int16_t scale_table[64];

static uint32_t req_in, req_out;               /* MDEC1 write bits 30 and 29 */
static unsigned depth, out_signed, out_bit15;  /* from the last command word, as in the status */
static int cmd;                                /* 0 none, else the command in progress */
static int32_t left;                           /* parameter words still expected */
static uint32_t cmd0_low;                      /* MDEC(0) and friends: bits 0-15 in the status */
static int in_done;                            /* the last parameter word has been received */
static unsigned param_at;                      /* words taken by MDEC(2) and MDEC(3) so far */

static uint16_t *in_fifo;
static size_t in_len, in_cap, in_pos;
static uint32_t *out_fifo;
static size_t out_len, out_cap, out_pos;
static uint32_t seg_words[8192];               /* output segments: words per block, for the status */
static int seg_block[8192];
static unsigned seg_head, seg_count;

static int in_step;                            /* colored: 0=Cr, 1=Cb, 2..5=Y1..Y4; mono: always 0 */
static int32_t cr_blk[64], cb_blk[64], y_blk[4][64];

static uint64_t stat_words_in, stat_words_out, stat_macroblocks;

static int colored(void) { return depth >= 2; }

static int in_block(void) {
    if (!colored()) return 4;
    return in_step == 0 ? 4 : in_step == 1 ? 5 : in_step - 2;
}

static void fifo_grow(void **buf, size_t *cap, size_t need, size_t size) {
    if (*cap >= need) return;
    size_t grown = *cap ? *cap : 4096;
    while (grown < need) grown *= 2;
    *buf = realloc(*buf, grown * size);
    *cap = grown;
}

static void in_push(uint16_t half) {
    if (in_pos && in_pos == in_len) in_pos = in_len = 0;
    fifo_grow((void **)&in_fifo, &in_cap, in_len + 1, sizeof *in_fifo);
    in_fifo[in_len++] = half;
}

static void out_push_word(uint32_t word) {
    if (out_pos && out_pos == out_len) {
        out_pos = out_len = 0;
        seg_head = seg_count = 0;
    }
    fifo_grow((void **)&out_fifo, &out_cap, out_len + 1, sizeof *out_fifo);
    out_fifo[out_len++] = word;
    stat_words_out++;
}

static void seg_push(uint32_t words, int block) {
    if (seg_head + seg_count == sizeof seg_words / sizeof seg_words[0]) {
        memmove(seg_words, seg_words + seg_head, seg_count * sizeof *seg_words);
        memmove(seg_block, seg_block + seg_head, seg_count * sizeof *seg_block);
        seg_head = 0;
    }
    if (seg_count == sizeof seg_words / sizeof seg_words[0]) return;   /* the status is approximate */
    seg_words[seg_head + seg_count] = words;
    seg_block[seg_head + seg_count] = block;
    seg_count++;
}

/* ---- one block: run-length decode and the IDCT ------------------------------------------------ */

static uint8_t zagzig[64];                     /* scan position -> natural index (built in reset) */

static const uint8_t zigzag[64] = {
    0, 1, 5, 6, 14, 15, 27, 28, 2, 4, 7, 13, 16, 26, 29, 42,
    3, 8, 12, 17, 25, 30, 41, 43, 9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63,
};

static int signed10(uint16_t n) {
    int v = n & 0x3FF;
    return v & 0x200 ? v - 0x400 : v;
}

static int clamp11(int v) { return v < -0x400 ? -0x400 : v > 0x3FF ? 0x3FF : v; }

static void idct(int32_t blk[64]) {
    int32_t tmp[64];
    int32_t *src = blk, *dst = tmp;
    for (int pass = 0; pass < 2; pass++) {
        for (int x = 0; x < 8; x++)
            for (int y = 0; y < 8; y++) {
                int64_t sum = 0;
                for (int z = 0; z < 8; z++)
                    sum += (int64_t)src[y + z * 8] * (scale_table[x + z * 8] >> 3);
                dst[x + y * 8] = (int32_t)((sum + 0xFFF) / 0x2000);
            }
        int32_t *swap = src;
        src = dst;
        dst = swap;
    }
    /* two swaps bring the result back to blk */
}

/* Decode one block from the input FIFO into blk. Returns 0 when more halfwords are needed. */
static int decode_block(int32_t blk[64], const uint8_t *qt) {
    size_t at = in_pos;
    while (at < in_len && in_fifo[at] == 0xFE00) at++;      /* padding before a block */
    if (at >= in_len) { in_pos = at; return 0; }
    memset(blk, 0, 64 * sizeof *blk);
    uint16_t n = in_fifo[at++];
    int q_scale = (n >> 10) & 0x3F;
    int k = 0;
    int val = signed10(n) * qt[0];
    for (;;) {
        if (q_scale == 0) val = signed10(n) * 2;
        val = clamp11(val);
        if (q_scale > 0) blk[zagzig[k]] = val;
        else blk[k] = val;
        if (at >= in_len) return 0;                         /* in_pos unchanged: try again later */
        n = in_fifo[at++];
        k += ((n >> 10) & 0x3F) + 1;
        if (k > 63) break;
        val = (signed10(n) * qt[k] * q_scale + 4) / 8;
    }
    in_pos = at;
    idct(blk);
    return 1;
}

/* ---- out of the decoder: colour conversion and packing --------------------------------------- */

static int sat8(int v) { return v < -128 ? -128 : v > 127 ? 127 : v; }

static uint32_t pack_word;
static unsigned pack_bytes;

static void out_byte(uint8_t b) {
    pack_word |= (uint32_t)b << (8 * pack_bytes);
    if (++pack_bytes == 4) {
        out_push_word(pack_word);
        pack_word = 0;
        pack_bytes = 0;
    }
}

static void out_flush(void) {
    if (pack_bytes) {
        out_push_word(pack_word);
        pack_word = 0;
        pack_bytes = 0;
    }
}

static void emit_colored(void) {
    uint32_t before = (uint32_t)stat_words_out;
    for (int row = 0; row < 16; row++)
        for (int col = 0; col < 16; col++) {
            int32_t y = y_blk[(row >= 8) * 2 + (col >= 8)][(row & 7) * 8 + (col & 7)];
            int32_t cr = cr_blk[(row / 2) * 8 + col / 2];
            int32_t cb = cb_blk[(row / 2) * 8 + col / 2];
            int r = sat8(y + ((359 * cr) >> 8));
            int g = sat8(y - ((88 * cb) >> 8) - ((183 * cr) >> 8));
            int b = sat8(y + ((454 * cb) >> 8));
            uint8_t rb = (uint8_t)r, gb = (uint8_t)g, bb = (uint8_t)b;
            if (!out_signed) { rb ^= 0x80; gb ^= 0x80; bb ^= 0x80; }
            if (depth == 2) {                       /* 24 bit: R, G, B bytes */
                out_byte(rb);
                out_byte(gb);
                out_byte(bb);
            } else {                                /* 15 bit */
                uint16_t px = (uint16_t)(((bb >> 3) << 10) | ((gb >> 3) << 5) | (rb >> 3));
                if (out_bit15) px |= 0x8000;
                out_byte((uint8_t)px);
                out_byte((uint8_t)(px >> 8));
            }
        }
    out_flush();
    uint32_t words = (uint32_t)stat_words_out - before;
    for (int i = 0; i < 4; i++) seg_push(words / 4, i);
    stat_macroblocks++;
}

static void emit_mono(const int32_t blk[64]) {
    uint32_t before = (uint32_t)stat_words_out;
    uint8_t low = 0;
    for (int i = 0; i < 64; i++) {
        int v = blk[i] & 0x1FF;
        if (v & 0x100) v -= 0x200;                  /* signed 9 bit */
        uint8_t b = (uint8_t)sat8(v);
        if (!out_signed) b ^= 0x80;
        if (depth == 1) out_byte(b);                /* 8 bit */
        else if ((i & 1) == 0) low = (uint8_t)(b >> 4);   /* 4 bit: two pixels to a byte, first low */
        else out_byte((uint8_t)(low | (b & 0xF0)));
    }
    out_flush();
    seg_push((uint32_t)stat_words_out - before, 4);
    stat_macroblocks++;
}

/* Decode and emit everything the FIFO already holds for the command in progress. */
static void pump(void) {
    if (cmd != 1) return;
    for (;;) {
        if (!colored()) {
            if (!decode_block(y_blk[0], iq_y)) return;
            emit_mono(y_blk[0]);
            continue;
        }
        int32_t *dst = in_step == 0 ? cr_blk : in_step == 1 ? cb_blk : y_blk[in_step - 2];
        if (!decode_block(dst, in_step < 2 ? iq_uv : iq_y)) return;
        if (++in_step == 6) {
            in_step = 0;
            emit_colored();
        }
    }
}

/* ---- commands, registers, DMA ------------------------------------------------------------------ */

static void start_command(uint32_t word) {
    depth = (word >> 27) & 3;                       /* every command updates these status bits */
    out_signed = (word >> 26) & 1;
    out_bit15 = (word >> 25) & 1;
    in_done = 0;
    param_at = 0;
    switch (word >> 29) {
    case 1:
        cmd = 1;
        left = (int32_t)(word & 0xFFFF);
        in_step = 0;
        if (!left) { cmd = 0; in_done = 1; }
        break;
    case 2:
        cmd = 2;
        left = (word & 1) ? 32 : 16;
        break;
    case 3:
        cmd = 3;
        left = 32;
        break;
    default:                                        /* 0 and 4..7: no function */
        cmd = 0;
        cmd0_low = word & 0xFFFF;
        break;
    }
    psx_trace_event(0, "MDEC command %08x (op %u, depth %u, %ld parameter words)", word,
                    word >> 29, depth, (long)left);
}

void psx_mdec_word_in(uint32_t word) {
    stat_words_in++;
    if (!cmd) { start_command(word); return; }
    if (cmd == 1) {
        in_push((uint16_t)word);
        in_push((uint16_t)(word >> 16));
        pump();
    } else if (cmd == 2) {
        for (int i = 0; i < 4; i++) {
            unsigned at = param_at * 4 + (unsigned)i;
            if (at < 64) iq_y[at] = (uint8_t)(word >> (8 * i));
            else if (at < 128) iq_uv[at - 64] = (uint8_t)(word >> (8 * i));
        }
        param_at++;
    } else if (cmd == 3) {
        if (param_at * 2 < 64) scale_table[param_at * 2] = (int16_t)word;
        if (param_at * 2 + 1 < 64) scale_table[param_at * 2 + 1] = (int16_t)(word >> 16);
        param_at++;
    }
    if (--left <= 0) {
        cmd = 0;
        in_done = 1;
        cmd0_low = 0xFFFF;                          /* no parameters remain */
    }
}

uint32_t psx_mdec_word_out(void) {
    if (out_pos >= out_len) return 0;
    uint32_t word = out_fifo[out_pos++];
    if (seg_count) {
        if (seg_words[seg_head] && --seg_words[seg_head] == 0) {
            seg_head++;
            seg_count--;
            if (!seg_count) seg_head = 0;
        }
    }
    return word;
}

static uint32_t status(void) {
    uint32_t s = 0;
    int out_empty = out_pos >= out_len;
    if (out_empty) s |= 1u << 31;
    if (in_done) s |= 1u << 30;
    if (cmd) s |= 1u << 29;
    if (req_in && cmd) s |= 1u << 28;
    if (req_out && !out_empty) s |= 1u << 27;
    s |= depth << 25;
    s |= out_signed << 24;
    s |= out_bit15 << 23;
    int block = !out_empty && seg_count ? seg_block[seg_head] : in_block();
    s |= (uint32_t)(block & 7) << 16;
    s |= cmd ? (uint32_t)(left - 1) & 0xFFFF : cmd0_low;
    return s;
}

uint32_t psx_mdec_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c; (void)size;
    if ((physical & 4) == 0) return psx_mdec_word_out();
    return status();
}

static void reset_state(int tables_too) {
    cmd = 0;
    left = 0;
    cmd0_low = 0;
    in_done = 0;
    param_at = 0;
    depth = out_signed = out_bit15 = 0;
    in_len = in_pos = 0;
    out_len = out_pos = 0;
    seg_head = seg_count = 0;
    in_step = 0;
    pack_word = 0;
    pack_bytes = 0;
    if (tables_too) {
        memset(iq_y, 0, sizeof iq_y);
        memset(iq_uv, 0, sizeof iq_uv);
        memset(scale_table, 0, sizeof scale_table);
    }
}

void psx_mdec_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c; (void)size;
    if ((physical & 4) == 0) { psx_mdec_word_in(value); return; }
    if (value & (1u << 31)) reset_state(0);
    req_in = (value >> 30) & 1;
    req_out = (value >> 29) & 1;
}

void psx_mdec_direct_reset(int tables_too) {
    reset_state(tables_too);
}

size_t psx_mdec_out_available(void) {
    return out_pos < out_len ? out_len - out_pos : 0;
}

void psx_mdec_reset(void) {
    reset_state(1);
    req_in = req_out = 0;
    stat_words_in = stat_words_out = stat_macroblocks = 0;
    for (int i = 0; i < 64; i++) zagzig[zigzag[i]] = (uint8_t)i;
}

void psx_mdec_report(FILE *out) {
    fprintf(out, "MDEC: %llu macroblocks decoded, %llu words in, %llu words out\n",
            (unsigned long long)stat_macroblocks, (unsigned long long)stat_words_in,
            (unsigned long long)stat_words_out);
}

