/* psyq-recomp runtime: clean-room direct libspu replacement (Phase 4).
 *
 * Replaces the PSY-Q libspu boundary (_SpuInit, SpuSetTransferMode, SpuSetTransferStartAddr,
 * SpuWrite, SpuRead, SpuIsTransferCompleted, SpuSetTransferCallback, SpuSetReverb,
 * SpuSetReverbModeParam, SpuSetReverbDepth, SpuClearReverbWorkArea, SpuSetReverbVoice,
 * SpuSetNoiseVoice, SpuSetPitchModVoice, SpuSetKey, SpuSetKeyOnWithAttr,
 * SpuGetAllKeysStatus, SpuSetVoiceAttr, SpuSetCommonAttr) directly over the host audio
 * synthesizer in spu.c (psx_spu_direct_*), with zero SPU MMIO (1F801C00..1F801FFF),
 * zero DMA4 (1F8010C0..1F8010CC), and zero SPU_DELAY polling.
 *
 * Reverb mode presets and work-area sizes are taken verbatim from Martin Korth's public
 * psx-spx hardware documentation ("SPU Reverb Examples").
 *
 * Once a game routes its libspu boundary here, `--disable-device spu` switches off the
 * SPU register model and DMA4 completely while preserving full 44.1 kHz audio output.
 */
#include <string.h>

#include "devices.h"

/* Offsets relative to SPU base 0x1F801C00 (psx-spx, "SPU I/O Port Summary"). */
enum {
    SPU_MVOL_L  = 0x180, SPU_MVOL_R  = 0x182,
    SPU_EVOL_L  = 0x184, SPU_EVOL_R  = 0x186,
    SPU_KON_LO  = 0x188, SPU_KON_HI  = 0x18A,
    SPU_KOFF_LO = 0x18C, SPU_KOFF_HI = 0x18E,
    SPU_PMON_LO = 0x190, SPU_PMON_HI = 0x192,
    SPU_NON_LO  = 0x194, SPU_NON_HI  = 0x196,
    SPU_EON_LO  = 0x198, SPU_EON_HI  = 0x19A,
    SPU_ESA     = 0x1A2,
    SPU_TSA     = 0x1A6,
    SPU_CNT     = 0x1AA,
    SPU_TCTRL   = 0x1AC,
    SPU_CDVOL_L = 0x1B0, SPU_CDVOL_R = 0x1B2,
    SPU_EXT_L   = 0x1B4, SPU_EXT_R   = 0x1B6,
    SPU_REV_REG = 0x1C0,
};

/* Standard SPU Reverb preset footprints in bytes (psx-spx, "SPU Reverb Examples"):
 *   0=OFF, 1=ROOM, 2=STUDIO_A (Small), 3=STUDIO_B (Medium), 4=STUDIO_C (Large),
 *   5=HALL, 6=SPACE (Space Echo), 7=ECHO (Chaos Echo), 8=DELAY, 9=PIPE (Half Echo). */
static const uint32_t rev_wa_size[10] = {
    0x00010u, 0x026C0u, 0x01F40u, 0x04840u, 0x06FE0u,
    0x0ADE0u, 0x0F6C0u, 0x18040u, 0x18040u, 0x03C00u,
};

/* 32 reverb configuration registers (1F801DC0..1F801DFE) per mode (psx-spx, "SPU Reverb Examples"). For
 * OFF psx-spx has 1 in some of them; the library in SLUS-00824 leaves them all 0. Both are silent. */
static const uint16_t rev_presets[10][32] = {
    /* 0: OFF */
    { 0 },
    /* 1: ROOM */
    { 0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80,
      0x5800, 0x5300, 0x04D6, 0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF,
      0x0334, 0x01B5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
      0x0000, 0x0000, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000 },
    /* 2: STUDIO_A (Studio Small) */
    { 0x0033, 0x0025, 0x70F0, 0x4FA8, 0xBCE0, 0x4410, 0xC0F0, 0x9C00,
      0x5280, 0x4EC0, 0x03E4, 0x031B, 0x03A4, 0x02AF, 0x0372, 0x0266,
      0x031C, 0x025D, 0x025C, 0x018E, 0x022F, 0x0135, 0x01D2, 0x00B7,
      0x018F, 0x00B5, 0x00B4, 0x0080, 0x004C, 0x0026, 0x8000, 0x8000 },
    /* 3: STUDIO_B (Studio Medium) */
    { 0x00B1, 0x007F, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xB4C0,
      0x5280, 0x4EC0, 0x0904, 0x076B, 0x0824, 0x065F, 0x07A2, 0x0616,
      0x076C, 0x05ED, 0x05EC, 0x042E, 0x050F, 0x0305, 0x0462, 0x02B7,
      0x042F, 0x0265, 0x0264, 0x01B2, 0x0100, 0x0080, 0x8000, 0x8000 },
    /* 4: STUDIO_C (Studio Large) */
    { 0x00E3, 0x00A9, 0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680,
      0x5680, 0x52C0, 0x0DFB, 0x0B58, 0x0D09, 0x0A3C, 0x0BD9, 0x0973,
      0x0B59, 0x08DA, 0x08D9, 0x05E9, 0x07EC, 0x04B0, 0x06EF, 0x03D2,
      0x05EA, 0x031D, 0x031C, 0x0238, 0x0154, 0x00AA, 0x8000, 0x8000 },
    /* 5: HALL */
    { 0x01A5, 0x0139, 0x6000, 0x5000, 0x4C00, 0xB800, 0xBC00, 0xC000,
      0x6000, 0x5C00, 0x15BA, 0x11BB, 0x14C2, 0x10BD, 0x11BC, 0x0DC1,
      0x11C0, 0x0DC3, 0x0DC0, 0x09C1, 0x0BC4, 0x07C1, 0x0A00, 0x06CD,
      0x09C2, 0x05C1, 0x05C0, 0x041A, 0x0274, 0x013A, 0x8000, 0x8000 },
    /* 6: SPACE (Space Echo) */
    { 0x033D, 0x0231, 0x7E00, 0x5000, 0xB400, 0xB000, 0x4C00, 0xB000,
      0x6000, 0x5400, 0x1ED6, 0x1A31, 0x1D14, 0x183B, 0x1BC2, 0x16B2,
      0x1A32, 0x15EF, 0x15EE, 0x1055, 0x1334, 0x0F2D, 0x11F6, 0x0C5D,
      0x1056, 0x0AE1, 0x0AE0, 0x07A2, 0x0464, 0x0232, 0x8000, 0x8000 },
    /* 7: ECHO (Chaos Echo) */
    { 0x0001, 0x0001, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x8100,
      0x0000, 0x0000, 0x1FFF, 0x0FFF, 0x1005, 0x0005, 0x0000, 0x0000,
      0x1005, 0x0005, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
      0x0000, 0x0000, 0x1004, 0x1002, 0x0004, 0x0002, 0x8000, 0x8000 },
    /* 8: DELAY (one-shot echo) */
    { 0x0001, 0x0001, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x0000,
      0x0000, 0x0000, 0x1FFF, 0x0FFF, 0x1005, 0x0005, 0x0000, 0x0000,
      0x1005, 0x0005, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
      0x0000, 0x0000, 0x1004, 0x1002, 0x0004, 0x0002, 0x8000, 0x8000 },
    /* 9: PIPE (Half Echo) */
    { 0x0017, 0x0013, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0x8500,
      0x5F80, 0x54C0, 0x0371, 0x02AF, 0x02E5, 0x01DF, 0x02B0, 0x01D7,
      0x0358, 0x026A, 0x01D6, 0x011E, 0x012D, 0x00B1, 0x011F, 0x0059,
      0x01A0, 0x00E3, 0x0058, 0x0040, 0x0028, 0x0014, 0x8000, 0x8000 },
};

static uint32_t transfer_mode;        /* 0 = DMA, 1 = IO */
static uint32_t transfer_start_addr;  /* SPU RAM byte address (8-byte aligned) */
static uint32_t transfer_cb;
static uint32_t key_status_mask;      /* voices currently keyed on (for SpuGetAllKeysStatus) */
static uint32_t rev_enabled;          /* 0 = off, 1 = on */
static uint32_t rev_mode;             /* 0..9 */
static uint16_t rev_params[32];       /* the mode's registers as set now */
static uint16_t rev_depth_l, rev_depth_r;
static uint16_t voice_center_note[24];

void psx_libspu_reset(void) {
    transfer_mode = 0;
    transfer_start_addr = 0x1000u;
    transfer_cb = 0;
    key_status_mask = 0;
    rev_enabled = 0;
    rev_mode = 0;
    memset(rev_params, 0, sizeof rev_params);
    rev_depth_l = 0;
    rev_depth_r = 0;
    for (int i = 0; i < 24; i++) voice_center_note[i] = 0xC000u;
}

static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static int16_t  rd_i16(const uint8_t *p) { return (int16_t)rd_u16(p); }
static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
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

/* Pack a volume halfword given fixed level or sweep mode 1..7. */
static uint16_t pack_volume(int16_t vol, int16_t mode, int has_mode) {
    if (has_mode && mode >= 1 && mode <= 7) {
        int32_t rate = vol;
        if (rate < 0) rate = 0;
        else if (rate > 127) rate = 127;
        return (uint16_t)((0x7000u + ((uint32_t)mode << 12)) | (uint32_t)rate);
    }
    return (uint16_t)((uint16_t)vol & 0x7FFFu);
}

/* The pitch that plays a sample whose own note is `center` at `note`: 1000h (44.1 kHz) times a power of
 * two, to the nearest unit (the original's own tables can land one unit away). Notes are semitones with a
 * fraction of 128ths; the centre's fraction raises it. */
static uint16_t note_to_pitch(uint16_t center, uint16_t note) {
    /* 2^(2^n / 1536) - 1 with 32 fraction bits: an octave has 12 semitones of 128 steps. */
    static const uint32_t power[11] = {
        1938617u, 3878110u, 7759721u, 15533462u, 31123104u, 62471738u,
        125852148u, 255392046u, 525970492u, 1116352409u, 2522868308u,
    };
    int32_t steps = ((int32_t)(note >> 8) - (int32_t)(center >> 8)) * 128 + (note & 0xFF) + (center & 0xFF);
    int32_t octave = steps >= 0 ? steps / 1536 : -((1535 - steps) / 1536);
    uint32_t rest = (uint32_t)(steps - octave * 1536);
    if (octave >= 2) return 0x3FFFu;                   /* the highest pitch the SPU has */
    if (octave < -14) return 0u;
    uint64_t factor = 1ull << 32;
    for (unsigned n = 0; n < 11; n++)
        if (rest & (1u << n)) factor += ((factor >> 2) * power[n]) >> 30;
    unsigned shift = (unsigned)(20 - octave);          /* 32 fraction bits, less the 12 of 1000h */
    return (uint16_t)((factor + (1ull << (shift - 1))) >> shift);
}

static uint32_t align8_up(uint32_t addr) {
    return (addr + 7u) & ~7u;
}

/* _SpuInit, which SpuInit calls with 0 */
void psx_libspu_init(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr) {
    uint32_t mode = c->r[4];   /* 0 = cold init, nonzero = hot init */
    if (reset_cb_addr) {
        uint32_t saved_a0 = c->r[4];
        psx_call(c, reset_cb_addr, pc);
        c->r[4] = saved_a0;
    }

    /* Reset SPU control registers while SPU is disabled (so nothing keys on during init). */
    psx_spu_direct_write_reg(SPU_MVOL_L, 0);
    psx_spu_direct_write_reg(SPU_MVOL_R, 0);
    psx_spu_direct_write_reg(SPU_CNT, 0);
    psx_spu_direct_write_reg(SPU_TCTRL, 4);
    psx_spu_direct_write_reg(SPU_EVOL_L, 0);
    psx_spu_direct_write_reg(SPU_EVOL_R, 0);
    psx_spu_direct_write_reg(SPU_KOFF_LO, 0xFFFFu);
    psx_spu_direct_write_reg(SPU_KOFF_HI, 0x00FFu);
    psx_spu_direct_write_reg(SPU_PMON_LO, 0);
    psx_spu_direct_write_reg(SPU_PMON_HI, 0);
    psx_spu_direct_write_reg(SPU_NON_LO, 0);
    psx_spu_direct_write_reg(SPU_NON_HI, 0);
    psx_spu_direct_write_reg(SPU_EON_LO, 0);
    psx_spu_direct_write_reg(SPU_EON_HI, 0);
    psx_spu_direct_write_reg(SPU_CDVOL_L, 0);
    psx_spu_direct_write_reg(SPU_CDVOL_R, 0);
    psx_spu_direct_write_reg(SPU_EXT_L, 0);
    psx_spu_direct_write_reg(SPU_EXT_R, 0);

    /* A block that loops on itself at 1000h, with every voice pointed at it. */
    uint8_t quiet[16];
    memset(quiet, 0x07, sizeof quiet);
    psx_spu_direct_write_ram(0x1000u, quiet, sizeof quiet);
    for (unsigned v = 0; v < 24; v++) {
        uint32_t off = v * 16u;
        psx_spu_direct_write_reg(off + 0u, 0);
        psx_spu_direct_write_reg(off + 2u, 0);
        psx_spu_direct_write_reg(off + 4u, 0x3FFFu);
        psx_spu_direct_write_reg(off + 6u, 0x0200u);   /* 0x1000 / 8 */
        psx_spu_direct_write_reg(off + 8u, 0);
        psx_spu_direct_write_reg(off + 10u, 0);
        if (mode == 0u) voice_center_note[v] = 0xC000u;
    }

    /* Reverb off by default (ESA = (0x80000 - 0x10) / 8 = 0xFFFE). */
    rev_mode = 0;
    memset(rev_params, 0, sizeof rev_params);
    rev_enabled = 0;
    rev_depth_l = 0;
    rev_depth_r = 0;
    key_status_mask = 0;
    transfer_mode = 0;
    transfer_start_addr = 0x1000u;
    transfer_cb = 0;
    psx_spu_direct_write_reg(SPU_ESA, (uint16_t)((0x80000u - rev_wa_size[0]) >> 3));
    psx_spu_direct_write_reg(SPU_CNT, 0xC000u);        /* SPU enable + unmute */
    psx_note_progress();
    c->r[2] = 0u;
}

void psx_libspu_set_transfer_mode(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t m = c->r[4];
    transfer_mode = (m == 1u) ? 1u : 0u;
    c->r[2] = transfer_mode;
}

void psx_libspu_set_transfer_start_addr(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr = c->r[4];
    if (addr < 0x1010u || addr > 0x7FFF8u) {
        c->r[2] = 0u;
        return;
    }
    uint32_t aligned = align8_up(addr);
    transfer_start_addr = aligned;
    psx_spu_direct_write_reg(SPU_TSA, (uint16_t)(aligned >> 3));
    c->r[2] = aligned;
}

void psx_libspu_write(psx_cpu *c, uint32_t pc) {
    uint32_t src = c->r[4];
    uint32_t size = c->r[5];
    if (size > 0x7EFF0u) size = 0x7EFF0u;
    uint8_t chunk[4096];
    uint32_t done = 0;
    while (done < size) {
        uint32_t n = size - done;
        if (n > sizeof chunk) n = sizeof chunk;
        psx_guest_read(src + done, chunk, n);
        psx_spu_direct_write_ram(transfer_start_addr + done, chunk, n);
        done += n;
    }
    psx_spu_note_write_done(transfer_start_addr, size);
    psx_note_progress();
    if (transfer_cb) invoke_guest_cb(c, transfer_cb, pc);
    c->r[2] = size;
}

void psx_libspu_read(psx_cpu *c, uint32_t pc) {
    uint32_t dst = c->r[4];
    uint32_t size = c->r[5];
    if (size > 0x7EFF0u) size = 0x7EFF0u;
    uint8_t chunk[4096];
    uint32_t done = 0;
    while (done < size) {
        uint32_t n = size - done;
        if (n > sizeof chunk) n = sizeof chunk;
        psx_spu_direct_read_ram(transfer_start_addr + done, chunk, n);
        psx_guest_write(dst + done, chunk, n);
        done += n;
    }
    psx_note_progress();
    if (transfer_cb) invoke_guest_cb(c, transfer_cb, pc);
    c->r[2] = size;
}

void psx_libspu_is_transfer_completed(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = 1u;   /* host RAM transfers complete synchronously */
}

void psx_libspu_set_transfer_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = transfer_cb;
    transfer_cb = c->r[4];
    c->r[2] = old;
}

void psx_libspu_set_reverb(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t on_off = c->r[4];
    if (on_off == 0u) {
        uint16_t cnt = psx_spu_direct_read_reg(SPU_CNT);
        psx_spu_direct_write_reg(SPU_CNT, (uint16_t)(cnt & ~0x0080u));
        rev_enabled = 0;
    } else if (on_off == 1u) {
        uint16_t cnt = psx_spu_direct_read_reg(SPU_CNT);
        psx_spu_direct_write_reg(SPU_CNT, (uint16_t)(cnt | 0x0080u));
        rev_enabled = 1;
    }
    psx_note_progress();
    c->r[2] = rev_enabled;
}

void psx_libspu_clear_reverb_work_area(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t mode = c->r[4];
    if (mode >= 10u) { c->r[2] = 0xFFFFFFFFu; return; }
    uint32_t sz = rev_wa_size[mode];
    psx_spu_direct_clear_ram(0x80000u - sz, sz);
    psx_note_progress();
    c->r[2] = 0u;
}

void psx_libspu_set_reverb_depth(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t buf[12];
    psx_guest_read(c->r[4], buf, sizeof buf);
    uint32_t mask = rd_u32(buf + 0);
    if (mask == 0u || (mask & 0x02u)) {
        rev_depth_l = rd_u16(buf + 8);
        psx_spu_direct_write_reg(SPU_EVOL_L, rev_depth_l);
    }
    if (mask == 0u || (mask & 0x04u)) {
        rev_depth_r = rd_u16(buf + 10);
        psx_spu_direct_write_reg(SPU_EVOL_R, rev_depth_r);
    }
    psx_note_progress();
    c->r[2] = 0u;
}

void psx_libspu_set_reverb_mode_param(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t buf[20];
    psx_guest_read(c->r[4], buf, sizeof buf);
    uint32_t mask = rd_u32(buf + 0);
    int set_mode = (mask == 0u || (mask & 0x01u));
    int set_dl   = (mask == 0u || (mask & 0x02u));
    int set_dr   = (mask == 0u || (mask & 0x04u));
    int set_del  = (mask == 0u || (mask & 0x08u));
    int set_fb   = (mask == 0u || (mask & 0x10u));

    int clear_wa = 0;
    uint16_t *params = rev_params;           /* a delay or feedback set earlier stays until the mode changes */
    int write_params = 0;

    if (set_mode) {
        uint32_t raw = rd_u32(buf + 4);
        if (raw & 0x100u) {
            clear_wa = 1;
            raw &= ~0x100u;
        }
        if (raw >= 10u) { c->r[2] = 0xFFFFFFFFu; return; }
        rev_mode = raw;
        memcpy(params, rev_presets[rev_mode], sizeof rev_params);
        write_params = 1;
    }

    if (set_del && (rev_mode == 7u || rev_mode == 8u)) {
        int32_t delay = (int32_t)rd_u32(buf + 12);
        int32_t d1 = (delay << 13) / 127;
        int32_t d2 = (delay << 12) / 127;
        params[10] = (uint16_t)(d1 - (int32_t)params[0]);
        params[11] = (uint16_t)(d2 - (int32_t)params[1]);
        params[12] = (uint16_t)((int32_t)params[13] + d2);
        params[16] = (uint16_t)((int32_t)params[17] + d2);
        params[26] = (uint16_t)((int32_t)params[28] + d2);
        params[27] = (uint16_t)((int32_t)params[29] + d2);
        write_params = 1;
    }

    if (set_fb && (rev_mode == 7u || rev_mode == 8u)) {
        int32_t fb = (int32_t)rd_u32(buf + 16);
        int32_t vwall = ((fb * 129) << 8) / 127;
        params[7] = (uint16_t)vwall;
        write_params = 1;
    }

    uint16_t was_reverb = 0;
    if (set_mode) {
        uint16_t cnt = psx_spu_direct_read_reg(SPU_CNT);
        was_reverb = (uint16_t)(cnt & 0x0080u);
        if (was_reverb) psx_spu_direct_write_reg(SPU_CNT, (uint16_t)(cnt & ~0x0080u));
        /* A new mode starts at depth 0, whatever depth comes with it: the game sets it afterwards. */
        rev_depth_l = 0;
        rev_depth_r = 0;
        psx_spu_direct_write_reg(SPU_EVOL_L, 0);
        psx_spu_direct_write_reg(SPU_EVOL_R, 0);
    }
    if (set_dl && !set_mode) {
        rev_depth_l = rd_u16(buf + 8);
        psx_spu_direct_write_reg(SPU_EVOL_L, rev_depth_l);
    }
    if (set_dr && !set_mode) {
        rev_depth_r = rd_u16(buf + 10);
        psx_spu_direct_write_reg(SPU_EVOL_R, rev_depth_r);
    }
    if (write_params) {
        for (unsigned i = 0; i < 32; i++)
            psx_spu_direct_write_reg(SPU_REV_REG + i * 2u, params[i]);
    }
    if (clear_wa) {
        uint32_t sz = rev_wa_size[rev_mode];
        psx_spu_direct_clear_ram(0x80000u - sz, sz);
    }
    if (set_mode) {
        uint32_t sz = rev_wa_size[rev_mode];
        psx_spu_direct_write_reg(SPU_ESA, (uint16_t)((0x80000u - sz) >> 3));
        if (was_reverb) {
            uint16_t cnt = psx_spu_direct_read_reg(SPU_CNT);
            psx_spu_direct_write_reg(SPU_CNT, (uint16_t)(cnt | 0x0080u));
        }
    }
    psx_note_progress();
    c->r[2] = 0u;
}

static uint32_t set_voice_flag(uint32_t on_off, uint32_t voice_bit, uint32_t lo_off, uint32_t hi_off) {
    voice_bit &= 0x00FFFFFFu;
    uint16_t lo = psx_spu_direct_read_reg(lo_off);
    uint16_t hi = psx_spu_direct_read_reg(hi_off) & 0x00FFu;
    uint32_t cur = (uint32_t)lo | ((uint32_t)hi << 16);
    if (on_off == 1u) {
        cur |= voice_bit;
    } else if (on_off == 0u) {
        cur &= ~voice_bit;
    } else if (on_off == 8u) {   /* SPU_SET */
        cur = voice_bit;
    } else {
        return cur;
    }
    psx_spu_direct_write_reg(lo_off, (uint16_t)(cur & 0xFFFFu));
    psx_spu_direct_write_reg(hi_off, (uint16_t)((cur >> 16) & 0x00FFu));
    return cur;
}

void psx_libspu_set_reverb_voice(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = set_voice_flag(c->r[4], c->r[5], SPU_EON_LO, SPU_EON_HI);
}

void psx_libspu_set_noise_voice(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = set_voice_flag(c->r[4], c->r[5], SPU_NON_LO, SPU_NON_HI);
}

void psx_libspu_set_pitch_mod_voice(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = set_voice_flag(c->r[4], c->r[5], SPU_PMON_LO, SPU_PMON_HI);
}

void psx_libspu_set_key(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t on_off = c->r[4];
    uint32_t bits = c->r[5] & 0x00FFFFFFu;
    if (on_off == 1u) {
        psx_spu_direct_write_reg(SPU_KON_LO, (uint16_t)(bits & 0xFFFFu));
        psx_spu_direct_write_reg(SPU_KON_HI, (uint16_t)((bits >> 16) & 0x00FFu));
        key_status_mask |= bits;
        psx_note_progress();
    } else if (on_off == 0u) {
        psx_spu_direct_write_reg(SPU_KOFF_LO, (uint16_t)(bits & 0xFFFFu));
        psx_spu_direct_write_reg(SPU_KOFF_HI, (uint16_t)((bits >> 16) & 0x00FFu));
        key_status_mask &= ~bits;
        psx_note_progress();
    }
}

void psx_libspu_get_all_keys_status(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t status[24];
    for (unsigned i = 0; i < 24; i++) {
        uint16_t envx = psx_spu_direct_read_reg(i * 16u + 12u);
        int keyed = (int)((key_status_mask >> i) & 1u);
        if (keyed) status[i] = envx ? 1u : 3u;   /* SPU_ON : SPU_ON_ENV_OFF */
        else       status[i] = envx ? 2u : 0u;   /* SPU_OFF_ENV_ON : SPU_OFF */
    }
    psx_guest_write(c->r[4], status, sizeof status);
}

void psx_libspu_set_voice_attr(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t buf[64];
    psx_guest_read(c->r[4], buf, sizeof buf);
    uint32_t voice_bits = rd_u32(buf + 0) & 0x00FFFFFFu;
    uint32_t mask = rd_u32(buf + 4);
    int all = (mask == 0u);

    for (unsigned v = 0; v < 24; v++) {
        if (!(voice_bits & (1u << v))) continue;
        uint32_t off = v * 16u;

        if (all || (mask & 0x00010u))
            psx_spu_direct_write_reg(off + 4u, rd_u16(buf + 20));
        if (all || (mask & 0x00040u))
            voice_center_note[v] = rd_u16(buf + 24);
        if (all || (mask & 0x00020u))
            psx_spu_direct_write_reg(off + 4u, note_to_pitch(voice_center_note[v], rd_u16(buf + 22)));

        if (all || (mask & 0x00001u)) {
            uint16_t vl = pack_volume(rd_i16(buf + 8), rd_i16(buf + 12), all || (mask & 0x00004u));
            psx_spu_direct_write_reg(off + 0u, vl);
        }
        if (all || (mask & 0x00002u)) {
            uint16_t vr = pack_volume(rd_i16(buf + 10), rd_i16(buf + 14), all || (mask & 0x00008u));
            psx_spu_direct_write_reg(off + 2u, vr);
        }
        if (all || (mask & 0x00080u)) {
            uint32_t addr = align8_up(rd_u32(buf + 28));
            psx_spu_direct_write_reg(off + 6u, (uint16_t)(addr >> 3));
        }
        if (all || (mask & 0x10000u)) {
            uint32_t laddr = align8_up(rd_u32(buf + 32));
            psx_spu_direct_write_reg(off + 14u, (uint16_t)(laddr >> 3));
        }
        if (all || (mask & 0x20000u))
            psx_spu_direct_write_reg(off + 8u, rd_u16(buf + 58));
        if (all || (mask & 0x40000u))
            psx_spu_direct_write_reg(off + 10u, rd_u16(buf + 60));

        if (all || (mask & 0x00800u)) {
            uint16_t ar = rd_u16(buf + 48);
            if (ar > 127u) ar = 127u;
            uint16_t amode = 0;
            if (all || (mask & 0x00100u)) {
                if (rd_u32(buf + 36) == 5u) amode = 0x8000u;   /* SPU_VOICE_EXPIncN */
            }
            uint16_t adsr1 = psx_spu_direct_read_reg(off + 8u);
            adsr1 = (uint16_t)((adsr1 & 0x00FFu) | amode | (ar << 8));
            psx_spu_direct_write_reg(off + 8u, adsr1);
        }
        if (all || (mask & 0x01000u)) {
            uint16_t dr = rd_u16(buf + 50);
            if (dr > 15u) dr = 15u;
            uint16_t adsr1 = psx_spu_direct_read_reg(off + 8u);
            adsr1 = (uint16_t)((adsr1 & 0xFF0Fu) | (dr << 4));
            psx_spu_direct_write_reg(off + 8u, adsr1);
        }
        if (all || (mask & 0x02000u)) {
            uint16_t sr = rd_u16(buf + 52);
            if (sr > 127u) sr = 127u;
            uint16_t smode = 0x4000u;   /* default linear dec (SPU_VOICE_LINEARDecN = 3) */
            if (all || (mask & 0x00200u)) {
                uint32_t sm = rd_u32(buf + 40);
                if (sm == 1u) smode = 0x0000u;        /* SPU_VOICE_LINEARIncN */
                else if (sm == 5u) smode = 0x8000u;   /* SPU_VOICE_EXPIncN */
                else if (sm == 7u) smode = 0xC000u;   /* SPU_VOICE_EXPDec */
            }
            uint16_t adsr2 = psx_spu_direct_read_reg(off + 10u);
            adsr2 = (uint16_t)((adsr2 & 0x003Fu) | smode | (sr << 6));
            psx_spu_direct_write_reg(off + 10u, adsr2);
        }
        if (all || (mask & 0x04000u)) {
            uint16_t rr = rd_u16(buf + 54);
            if (rr > 31u) rr = 31u;
            uint16_t rmode = 0;
            if (all || (mask & 0x00400u)) {
                if (rd_u32(buf + 44) == 7u) rmode = 0x0020u;   /* SPU_VOICE_EXPDec */
            }
            uint16_t adsr2 = psx_spu_direct_read_reg(off + 10u);
            adsr2 = (uint16_t)((adsr2 & 0xFFC0u) | rmode | rr);
            psx_spu_direct_write_reg(off + 10u, adsr2);
        }
        if (all || (mask & 0x08000u)) {
            uint16_t sl = rd_u16(buf + 56);
            if (sl > 15u) sl = 15u;
            uint16_t adsr1 = psx_spu_direct_read_reg(off + 8u);
            adsr1 = (uint16_t)((adsr1 & 0xFFF0u) | sl);
            psx_spu_direct_write_reg(off + 8u, adsr1);
        }
    }
    psx_note_progress();
}

void psx_libspu_set_key_on_with_attr(psx_cpu *c, uint32_t pc) {
    uint32_t attr_addr = c->r[4];
    psx_libspu_set_voice_attr(c, pc);
    uint32_t voice_bits = 0;
    psx_guest_read(attr_addr, &voice_bits, 4u);
    uint32_t saved_a0 = c->r[4], saved_a1 = c->r[5];
    c->r[4] = 1u;
    c->r[5] = voice_bits;
    psx_libspu_set_key(c, pc);
    c->r[4] = saved_a0;
    c->r[5] = saved_a1;
}

void psx_libspu_set_common_attr(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t buf[40];
    psx_guest_read(c->r[4], buf, sizeof buf);
    uint32_t mask = rd_u32(buf + 0);
    int all = (mask == 0u);

    if (all || (mask & 0x0001u))
        psx_spu_direct_write_reg(SPU_MVOL_L, pack_volume(rd_i16(buf + 4), rd_i16(buf + 8), all || (mask & 0x0004u)));
    if (all || (mask & 0x0002u))
        psx_spu_direct_write_reg(SPU_MVOL_R, pack_volume(rd_i16(buf + 6), rd_i16(buf + 10), all || (mask & 0x0008u)));
    if (all || (mask & 0x0040u))
        psx_spu_direct_write_reg(SPU_CDVOL_L, rd_u16(buf + 16));
    if (all || (mask & 0x0080u))
        psx_spu_direct_write_reg(SPU_CDVOL_R, rd_u16(buf + 18));
    if (all || (mask & 0x0400u))
        psx_spu_direct_write_reg(SPU_EXT_L, rd_u16(buf + 28));
    if (all || (mask & 0x0800u))
        psx_spu_direct_write_reg(SPU_EXT_R, rd_u16(buf + 30));

    if (all || (mask & 0x3300u)) {
        uint16_t cnt = psx_spu_direct_read_reg(SPU_CNT);
        if (all || (mask & 0x0100u)) cnt = rd_u32(buf + 20) ? (uint16_t)(cnt | 0x0004u) : (uint16_t)(cnt & ~0x0004u);
        if (all || (mask & 0x0200u)) cnt = rd_u32(buf + 24) ? (uint16_t)(cnt | 0x0001u) : (uint16_t)(cnt & ~0x0001u);
        if (all || (mask & 0x1000u)) cnt = rd_u32(buf + 32) ? (uint16_t)(cnt | 0x0008u) : (uint16_t)(cnt & ~0x0008u);
        if (all || (mask & 0x2000u)) cnt = rd_u32(buf + 36) ? (uint16_t)(cnt | 0x0002u) : (uint16_t)(cnt & ~0x0002u);
        psx_spu_direct_write_reg(SPU_CNT, cnt);
    }
    psx_note_progress();
}
