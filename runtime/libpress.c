/* psyq-recomp runtime: clean-room direct libpress (MDEC) replacement (Phase 4).
 *
 * Replaces the hardware-touching PSY-Q libpress boundary (DecDCTReset, DecDCTSetIQ,
 * DecDCTin, DecDCTout, DecDCTinSync, DecDCToutSync, DecDCTinCallback, DecDCToutCallback)
 * directly over the host macroblock decoder in mdec.c (psx_mdec_direct_reset,
 * psx_mdec_word_in, psx_mdec_word_out, psx_mdec_out_available), with zero MDEC MMIO
 * (1F801820..1F801827) and zero DMA0/DMA1 transfers.
 *
 * DecDCTout callbacks run non-reentrantly: if a game's DecDCToutCallback chains the next
 * slice via DecDCTout before uploading the just-finished slice to VRAM (the standard
 * double-buffered PS1 STR movie pattern), the nested DecDCTout copies the next slice into
 * the alternate buffer and defers its callback until the current callback returns.
 *
 * Once a game routes its libpress boundary here, `--disable-device mdec` switches off the
 * MDEC register model, DMA0, and DMA1 completely while preserving bit-exact FMV output.
 */
#include <string.h>

#include "devices.h"

/* Standard PS1 MDEC default quantization matrix in raster order (psx-spx, "MDEC Quantization Table"). */
static const uint8_t default_iq_raster[64] = {
     2, 16, 19, 22, 26, 27, 29, 34,
    16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48,
    26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69,
    27, 29, 35, 38, 46, 56, 69, 83,
};

/* Zigzag scan mapping (natural index -> scan position, psx-spx "MDEC Decompression"). */
static const uint8_t zigzag_order[64] = {
     0,  1,  5,  6, 14, 15, 27, 28,
     2,  4,  7, 13, 16, 26, 29, 42,
     3,  8, 12, 17, 25, 30, 41, 43,
     9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54,
    20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61,
    35, 36, 48, 49, 57, 58, 62, 63,
};

/* Standard 8x8 orthonormal DCT-II IDCT scale matrix in Q1.14 (psx-spx, "MDEC Scale Table"). */
static const uint16_t default_scale_table[64] = {
    0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82,
    0x7D8A, 0x6A6D, 0x471C, 0x18F8, 0xE707, 0xB8E3, 0x9592, 0x8275,
    0x7641, 0x30FB, 0xCF04, 0x89BE, 0x89BE, 0xCF04, 0x30FB, 0x7641,
    0x6A6D, 0xE707, 0x8275, 0xB8E3, 0x471C, 0x7D8A, 0x18F8, 0x9592,
    0x5A82, 0xA57D, 0xA57D, 0x5A82, 0x5A82, 0xA57D, 0xA57D, 0x5A82,
    0x471C, 0x8275, 0x18F8, 0x6A6D, 0x9592, 0xE707, 0x7D8A, 0xB8E3,
    0x30FB, 0x89BE, 0x7641, 0xCF04, 0xCF04, 0x7641, 0x89BE, 0x30FB,
    0x18F8, 0xB8E3, 0x6A6D, 0x8275, 0x7D8A, 0x9592, 0x471C, 0xE707,
};

static uint32_t in_cb, out_cb;
static int in_cb_active, out_cb_active;
static int in_pending, out_pending;
static uint32_t deferred_out_buf, deferred_out_words;
static int deferred_out_armed;
static uint8_t iq_table[128];

static void init_default_iq(void) {
    uint8_t zz[64];
    for (int i = 0; i < 64; i++) zz[zigzag_order[i]] = default_iq_raster[i];
    memcpy(iq_table, zz, 64);
    memcpy(iq_table + 64, zz, 64);
}

static void upload_iq_table(void) {
    psx_mdec_word_in(0x40000001u);   /* MDEC(2): set luminance + chrominance quant tables */
    for (unsigned i = 0; i < 128; i += 4) {
        uint32_t w = (uint32_t)iq_table[i]
                   | ((uint32_t)iq_table[i + 1] << 8)
                   | ((uint32_t)iq_table[i + 2] << 16)
                   | ((uint32_t)iq_table[i + 3] << 24);
        psx_mdec_word_in(w);
    }
}

static void upload_scale_table(void) {
    psx_mdec_word_in(0x60000000u);   /* MDEC(3): set IDCT scale table */
    for (unsigned i = 0; i < 64; i += 2) {
        uint32_t w = (uint32_t)default_scale_table[i]
                   | ((uint32_t)default_scale_table[i + 1] << 16);
        psx_mdec_word_in(w);
    }
}

void psx_libpress_reset(void) {
    in_cb = 0;
    out_cb = 0;
    in_cb_active = 0;
    out_cb_active = 0;
    in_pending = 0;
    out_pending = 0;
    deferred_out_buf = 0;
    deferred_out_words = 0;
    deferred_out_armed = 0;
    init_default_iq();
}

static void invoke_guest_cb(psx_cpu *c, uint32_t target, uint32_t pc) {
    uint32_t saved_r[32];
    uint32_t saved_hi = c->hi, saved_lo = c->lo, saved_pc = c->pc;
    memcpy(saved_r, c->r, sizeof saved_r);
    c->r[29] = (c->r[29] - 32u) & ~3u;
    psx_call(c, target, pc);
    memcpy(c->r, saved_r, sizeof saved_r);
    c->hi = saved_hi;
    c->lo = saved_lo;
    c->pc = saved_pc;
}

static void drain_out_callbacks(psx_cpu *c, uint32_t pc) {
    if (out_cb_active) return;
    out_cb_active = 1;
    while (out_pending) {
        out_pending = 0;
        if (out_cb) invoke_guest_cb(c, out_cb, pc);
    }
    out_cb_active = 0;
}

static void drain_in_callbacks(psx_cpu *c, uint32_t pc) {
    if (in_cb_active) return;
    in_cb_active = 1;
    while (in_pending) {
        in_pending = 0;
        if (in_cb) invoke_guest_cb(c, in_cb, pc);
    }
    in_cb_active = 0;
}

static void complete_out_transfer(psx_cpu *c, uint32_t buf, uint32_t words, uint32_t pc) {
    for (uint32_t i = 0; i < words; i++) {
        uint32_t w = psx_mdec_word_out();
        psx_guest_write(buf + i * 4u, &w, 4u);
    }
    psx_note_progress();
    out_pending = 1;
    drain_out_callbacks(c, pc);
}

void psx_libpress_dec_dct_reset(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t mode = c->r[4];
    deferred_out_armed = 0;
    deferred_out_buf = 0;
    deferred_out_words = 0;
    in_pending = 0;
    out_pending = 0;
    if (mode == 0u) {
        in_cb = 0;
        out_cb = 0;
        psx_mdec_direct_reset(0);
        upload_iq_table();               /* the game's own, if it has set one: a reset does not forget it */
        upload_scale_table();
        psx_note_progress();
    } else if (mode == 1u) {
        psx_mdec_direct_reset(0);
        psx_note_progress();
    }
    c->r[2] = 0u;
}

void psx_libpress_dec_dct_set_iq(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr = c->r[4];
    psx_guest_read(addr, iq_table, sizeof iq_table);
    upload_iq_table();
    upload_scale_table();
    psx_note_progress();
    c->r[2] = addr;
}

void psx_libpress_dec_dct_in(psx_cpu *c, uint32_t pc) {
    uint32_t buf = c->r[4];
    uint32_t mode = c->r[5];
    uint32_t header = 0;
    psx_guest_read(buf, &header, 4u);

    /* PSY-Q DecDCTin mode bits:
     *   bit 0 = 0 -> 16-bit output (depth 3: bit 27 set); bit 0 = 1 -> 24-bit output (depth 2: bit 27 clear).
     *   bit 1 = 1 -> STP bit 15 set (bit 25 set); bit 1 = 0 -> STP clear (bit 25 clear). */
    if (mode & 1u) header &= ~0x08000000u;
    else header |= 0x08000000u;
    if (mode & 2u) header |= 0x02000000u;
    else header &= ~0x02000000u;
    psx_guest_write(buf, &header, 4u);

    uint32_t param_words = header & 0xFFFFu;
    psx_mdec_word_in(header);
    for (uint32_t i = 0; i < param_words; i++) {
        uint32_t w = 0;
        psx_guest_read(buf + 4u + i * 4u, &w, 4u);
        psx_mdec_word_in(w);
    }
    psx_note_progress();

    in_pending = 1;
    drain_in_callbacks(c, pc);

    /* If DecDCTout was armed before DecDCTin, fulfill it now that decoded pixels are ready. */
    while (deferred_out_armed && psx_mdec_out_available() >= deferred_out_words) {
        uint32_t dst = deferred_out_buf;
        uint32_t cnt = deferred_out_words;
        deferred_out_armed = 0;
        complete_out_transfer(c, dst, cnt, pc);
    }
    c->r[2] = 0u;
}

void psx_libpress_dec_dct_out(psx_cpu *c, uint32_t pc) {
    uint32_t buf = c->r[4];
    uint32_t words = c->r[5];
    if (psx_mdec_out_available() < words) {
        deferred_out_buf = buf;
        deferred_out_words = words;
        deferred_out_armed = 1;
        c->r[2] = 0u;
        return;
    }
    complete_out_transfer(c, buf, words, pc);
    c->r[2] = 0u;
}

void psx_libpress_dec_dct_in_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = 0u;
}

void psx_libpress_dec_dct_out_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t mode = c->r[4];
    c->r[2] = (mode != 0u && deferred_out_armed) ? 1u : 0u;
}

void psx_libpress_dec_dct_in_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = in_cb;
    in_cb = c->r[4];
    c->r[2] = old;
}

void psx_libpress_dec_dct_out_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = out_cb;
    out_cb = c->r[4];
    c->r[2] = old;
}
