/* psyq-recomp runtime: the sound processing unit (psx-spx, "Sound Processing Unit": overview,
 * ADPCM samples and pitch, volume and ADSR, voice flags, noise, control/status, interrupt).
 *
 * Twenty-four voices decode SPU-ADPCM from sound RAM (the same predictor as XA-ADPCM, with the
 * fifth filter), pitch-shift it through the book's 4-point gaussian table, and run it through
 * ADSR envelopes and sweep volumes; noise voices take the shared noise generator instead. The
 * mixer adds CD input (XA arrives through psx_spu_cd_samples), applies the main volume, writes the
 * capture buffers (CD left/right, voices 1 and 3 after their envelopes), and hands 44.1 kHz
 * stereo to psx_spu_sink when a front end has set one. Samples are made in blocks of 32 on a
 * scheduled event (one sample is exactly 768 CPU cycles), so voice-end and IRQ timing is good to
 * under a millisecond. Reverb is not in yet: its registers keep what is written, and the
 * reverb-send voices are mixed dry.
 */
#include <string.h>

#include "devices.h"

enum { SAMPLE_CYCLES = 768, BLOCK_SAMPLES = 32 };

static uint16_t regs[0x200];        /* 1F801C00..1F801FFF, as halfwords */
static uint8_t sound_ram[512 * 1024];
static uint32_t transfer_address;

static const int16_t gauss[512] = {
    -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1,
    0, 0, 0, 0, 0, 0, 0, 1,
    1, 1, 1, 2, 2, 2, 3, 3,
    3, 4, 4, 5, 5, 6, 7, 7,
    8, 9, 9, 10, 11, 12, 13, 14,
    15, 16, 17, 18, 19, 21, 22, 24,
    25, 27, 28, 30, 32, 33, 35, 37,
    39, 41, 44, 46, 48, 51, 53, 56,
    58, 61, 64, 67, 70, 73, 77, 80,
    84, 87, 91, 95, 99, 103, 107, 111,
    116, 120, 125, 130, 135, 140, 145, 150,
    156, 161, 167, 173, 179, 186, 192, 199,
    205, 212, 219, 227, 234, 242, 250, 257,
    266, 274, 283, 291, 300, 309, 319, 328,
    338, 348, 358, 369, 379, 390, 401, 412,
    424, 436, 448, 460, 473, 485, 498, 512,
    525, 539, 553, 567, 582, 597, 612, 627,
    643, 659, 675, 692, 708, 726, 743, 761,
    779, 797, 816, 835, 854, 874, 894, 914,
    935, 956, 977, 999, 1020, 1043, 1066, 1089,
    1112, 1136, 1160, 1184, 1209, 1234, 1260, 1286,
    1312, 1339, 1366, 1394, 1422, 1450, 1479, 1508,
    1537, 1567, 1598, 1628, 1660, 1691, 1723, 1756,
    1789, 1822, 1856, 1890, 1924, 1959, 1995, 2031,
    2067, 2104, 2141, 2179, 2217, 2256, 2295, 2334,
    2374, 2415, 2456, 2497, 2539, 2582, 2624, 2668,
    2712, 2756, 2801, 2846, 2892, 2938, 2985, 3032,
    3079, 3128, 3176, 3225, 3275, 3325, 3376, 3427,
    3479, 3531, 3584, 3637, 3691, 3745, 3799, 3855,
    3910, 3967, 4023, 4081, 4138, 4197, 4255, 4315,
    4374, 4435, 4495, 4557, 4619, 4681, 4744, 4807,
    4871, 4935, 5000, 5065, 5131, 5197, 5264, 5332,
    5399, 5468, 5536, 5606, 5676, 5746, 5817, 5888,
    5959, 6032, 6104, 6177, 6251, 6325, 6400, 6475,
    6550, 6626, 6702, 6779, 6856, 6934, 7012, 7091,
    7170, 7249, 7329, 7409, 7490, 7571, 7653, 7735,
    7817, 7900, 7983, 8066, 8150, 8234, 8319, 8404,
    8489, 8575, 8661, 8748, 8834, 8922, 9009, 9097,
    9185, 9273, 9362, 9451, 9541, 9630, 9720, 9811,
    9901, 9992, 10083, 10174, 10266, 10358, 10450, 10542,
    10635, 10727, 10820, 10913, 11007, 11100, 11194, 11288,
    11382, 11476, 11571, 11665, 11760, 11855, 11950, 12045,
    12140, 12236, 12331, 12427, 12522, 12618, 12714, 12809,
    12905, 13001, 13097, 13193, 13289, 13385, 13481, 13577,
    13673, 13769, 13865, 13961, 14056, 14152, 14248, 14343,
    14439, 14534, 14630, 14725, 14820, 14915, 15010, 15104,
    15199, 15293, 15387, 15481, 15575, 15669, 15762, 15855,
    15948, 16041, 16133, 16226, 16317, 16409, 16500, 16592,
    16682, 16773, 16863, 16953, 17042, 17131, 17220, 17308,
    17396, 17484, 17571, 17658, 17744, 17830, 17916, 18001,
    18086, 18170, 18254, 18337, 18420, 18502, 18584, 18665,
    18746, 18826, 18905, 18985, 19063, 19141, 19219, 19295,
    19372, 19447, 19522, 19597, 19671, 19744, 19816, 19888,
    19959, 20030, 20100, 20169, 20238, 20306, 20373, 20439,
    20505, 20570, 20634, 20698, 20760, 20822, 20884, 20944,
    21004, 21063, 21121, 21178, 21235, 21290, 21345, 21399,
    21452, 21505, 21556, 21607, 21657, 21706, 21754, 21801,
    21848, 21893, 21938, 21982, 22025, 22066, 22107, 22148,
    22187, 22225, 22262, 22299, 22334, 22369, 22402, 22435,
    22467, 22498, 22527, 22556, 22584, 22611, 22637, 22662,
    22686, 22709, 22731, 22752, 22772, 22791, 22809, 22826,
    22842, 22857, 22872, 22885, 22897, 22908, 22918, 22927,
    22935, 22942, 22948, 22953, 22957, 22960, 22962, 22963,
};

enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE, ENV_OFF };

typedef struct {
    uint32_t cur;                 /* current ADPCM block, a sound RAM byte address */
    int16_t block[28];
    unsigned block_at;            /* next sample of the block to feed the interpolation */
    uint8_t block_flags;
    int32_t hist[4];              /* newest last: decoded samples feeding the interpolation */
    int32_t old, older;           /* the ADPCM predictor */
    uint32_t counter;             /* the pitch counter; bits 12+ count samples within the block */
    int env_phase;
    int32_t env_level;
    uint32_t env_wait;
    int32_t vol_l, vol_r;         /* current (possibly sweeping) voice volumes */
    uint32_t sweep_wait_l, sweep_wait_r;
    int32_t outx;                 /* last sample after the envelope (pitch modulation, capture) */
    int started;                  /* keyed on at least once: the block machinery is loaded */
} voice_state;

static voice_state voices[24];
static int32_t main_vol_l, main_vol_r;
static uint32_t main_sweep_wait_l, main_sweep_wait_r;
static int32_t noise_level, noise_timer;
static unsigned capture_at;       /* sample index within the 512-sample capture buffers */
static int irq_flag;
static uint64_t next_sample;      /* cycle of the next output sample */
static int16_t cd_in[2];          /* the current CD input sample (XA), until the CD model sends more */
static uint64_t stat_samples, stat_keyed;

void (*psx_spu_sink)(const int16_t *stereo, unsigned pairs);

static uint16_t reg_at(uint32_t byte_address) { return regs[(byte_address - 0x1F801C00u) / 2]; }
static uint16_t spucnt(void) { return reg_at(0x1F801DAAu); }
static uint16_t vreg(int n, int field) { return regs[n * 8 + field]; }

static int sat16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

/* ---- envelopes (ADSR and volume sweep share the operation) ------------------------------------ */

/* One envelope step, taken when *wait runs out. Returns the new level, saturated to lo..hi. */
static int32_t env_step(int32_t level, int shift, int step_base, int exponential, int increase,
                        uint32_t *wait, int32_t lo, int32_t hi) {
    if (*wait > 0) { (*wait)--; return level; }
    uint32_t cycles = 1u << (shift > 11 ? shift - 11 : 0);
    int32_t step = step_base << (shift < 11 ? 11 - shift : 0);
    if (exponential && increase && level > 0x6000) cycles *= 4;
    if (exponential && !increase) step = step * level / 0x8000;
    *wait = cycles - 1;
    level += step;
    return level < lo ? lo : level > hi ? hi : level;
}

static void adsr_tick(voice_state *v, int n) {
    uint16_t lo = vreg(n, 4), hi = vreg(n, 5);
    switch (v->env_phase) {
    case ENV_ATTACK: {
        int exp = (lo >> 15) & 1, shift = (lo >> 10) & 0x1F, step = 7 - ((lo >> 8) & 3);
        v->env_level = env_step(v->env_level, shift, step, exp, 1, &v->env_wait, 0, 0x7FFF);
        if (v->env_level >= 0x7FFF) { v->env_phase = ENV_DECAY; v->env_wait = 0; }
        break;
    }
    case ENV_DECAY: {
        int shift = (lo >> 4) & 0xF;
        int32_t sustain = ((lo & 0xF) + 1) * 0x800;
        v->env_level = env_step(v->env_level, shift, -8, 1, 0, &v->env_wait, 0, 0x7FFF);
        if (v->env_level <= sustain) { v->env_phase = ENV_SUSTAIN; v->env_wait = 0; }
        break;
    }
    case ENV_SUSTAIN: {
        int exp = (hi >> 15) & 1, down = (hi >> 14) & 1, shift = (hi >> 8) & 0x1F;
        int step = down ? -(8 - ((hi >> 6) & 3)) : 7 - ((hi >> 6) & 3);
        v->env_level = env_step(v->env_level, shift, step, exp, !down, &v->env_wait, 0, 0x7FFF);
        break;
    }
    case ENV_RELEASE: {
        int exp = (hi >> 5) & 1, shift = hi & 0x1F;
        v->env_level = env_step(v->env_level, shift, -8, exp, 0, &v->env_wait, 0, 0x7FFF);
        if (v->env_level <= 0) { v->env_level = 0; v->env_phase = ENV_OFF; }
        break;
    }
    default: break;
    }
    regs[n * 8 + 6] = (uint16_t)v->env_level;
}

/* A fixed or sweeping volume: the current level for one side of one control register. With the
 * phase bit set the sweep runs on the negative side, mirrored here through zero. */
static int32_t volume_tick(uint16_t control, int32_t current, uint32_t *wait) {
    if (!(control & 0x8000)) return (int16_t)(control << 1);          /* fixed: 15-bit signed, doubled */
    int exp = (control >> 14) & 1, down = (control >> 13) & 1, phase = (control >> 12) & 1;
    int shift = (control >> 2) & 0x1F;
    int step = down ? -(8 - (control & 3)) : 7 - (control & 3);
    int32_t magnitude = env_step(phase ? -current : current, shift, step, exp, !down, wait, 0, 0x7FFF);
    return phase ? -magnitude : magnitude;
}

/* ---- ADPCM blocks ------------------------------------------------------------------------------- */

static const int adpcm_f0[5] = {0, 60, 115, 98, 122};
static const int adpcm_f1[5] = {0, 0, -52, -55, -60};

static void check_irq_addr(uint32_t byte_address);

static void decode_block(voice_state *v, int n) {
    const uint8_t *p = sound_ram + (v->cur & 0x7FFF0);
    unsigned shift = p[0] & 0xF, filter = (p[0] >> 4) & 7;
    if (shift > 12) shift = 9;
    if (filter > 4) filter = 4;
    v->block_flags = p[1];
    for (int i = 0; i < 28; i++) {
        int nib = (p[2 + i / 2] >> (4 * (i & 1))) & 0xF;
        if (nib & 8) nib -= 16;
        int s = ((nib << 12) >> (int)shift) + ((v->old * adpcm_f0[filter] + v->older * adpcm_f1[filter] + 32) >> 6);
        s = sat16(s);
        v->block[i] = (int16_t)s;
        v->older = v->old;
        v->old = s;
    }
    check_irq_addr(v->cur & 0x7FFF0);
    if (v->block_flags & 4) regs[n * 8 + 7] = (uint16_t)((v->cur & 0x7FFF0) / 8);   /* loop start */
}

/* The block just finished: loop back or move on, and decode what plays next. */
static void block_done(voice_state *v, int n) {
    uint32_t here = v->cur & 0x7FFF0;
    if (v->block_flags & 1) {
        regs[0xCE + (n >= 16)] |= (uint16_t)(1u << (n & 15));         /* ENDX */
        v->cur = (uint32_t)vreg(n, 7) * 8;
        if (!(v->block_flags & 2)) {                                  /* end + mute */
            v->env_phase = ENV_OFF;
            v->env_level = 0;
            regs[n * 8 + 6] = 0;
        }
    } else {
        v->cur = here + 16;
    }
    v->cur &= 0x7FFFF;
    decode_block(v, n);
}

static void key_on(int n) {
    if (!(spucnt() & 0x8000)) return;                                 /* SPU reset: key on ignored */
    voice_state *v = &voices[n];
    regs[0xCE + (n >= 16)] &= (uint16_t)~(1u << (n & 15));            /* ENDX cleared */
    regs[n * 8 + 7] = vreg(n, 3);                                     /* repeat = start */
    v->cur = (uint32_t)vreg(n, 3) * 8 & 0x7FFFF;
    v->block_at = 0;
    v->counter = 0;
    v->old = v->older = 0;
    memset(v->hist, 0, sizeof v->hist);
    v->env_phase = ENV_ATTACK;
    v->env_level = 0;
    v->env_wait = 0;
    regs[n * 8 + 6] = 0;
    v->started = 1;
    stat_keyed++;
    decode_block(v, n);
}

/* One output sample from one voice: interpolation (or noise), then the envelope. */
static int32_t voice_tick(voice_state *v, int n, int32_t prev_outx) {
    if (!v->started) return 0;
    if (!(spucnt() & 0x8000)) { v->env_level = 0; v->env_phase = ENV_OFF; regs[n * 8 + 6] = 0; }
    int noise = (regs[0xCA + (n >= 16)] >> (n & 15)) & 1;
    int32_t sample;
    if (noise) {
        sample = noise_level;
    } else {
        int step = vreg(n, 2);
        if (n > 0 && ((regs[0xC8 + (n >= 16)] >> (n & 15)) & 1)) {    /* pitch modulation */
            int32_t factor = prev_outx + 0x8000;
            step = (int32_t)(int16_t)step * factor >> 15;
            step &= 0xFFFF;
        }
        if (step > 0x3FFF) step = 0x4000;
        v->counter += (uint32_t)step;
        while (v->counter >= 0x1000) {
            v->counter -= 0x1000;
            v->hist[0] = v->hist[1]; v->hist[1] = v->hist[2]; v->hist[2] = v->hist[3];
            v->hist[3] = v->block[v->block_at];
            if (++v->block_at >= 28) { v->block_at = 0; block_done(v, n); }
        }
        unsigned i = (v->counter >> 4) & 0xFF;
        sample = (gauss[0xFF - i] * v->hist[0] >> 15) + (gauss[0x1FF - i] * v->hist[1] >> 15) +
                 (gauss[0x100 + i] * v->hist[2] >> 15) + (gauss[i] * v->hist[3] >> 15);
    }
    adsr_tick(v, n);
    v->outx = sample * v->env_level >> 15;
    v->vol_l = volume_tick(vreg(n, 0), v->vol_l, &v->sweep_wait_l);
    v->vol_r = volume_tick(vreg(n, 1), v->vol_r, &v->sweep_wait_r);
    regs[0x100 + n * 2] = (uint16_t)v->vol_l;
    regs[0x100 + n * 2 + 1] = (uint16_t)v->vol_r;
    return v->outx;
}

/* ---- IRQ address, noise, CD input, and the mixer ------------------------------------------------ */

static void check_irq_addr(uint32_t byte_address) {
    uint16_t cnt = spucnt();
    if (!(cnt & 0x8000) || !(cnt & 0x40) || irq_flag) return;
    if (byte_address == (uint32_t)reg_at(0x1F801DA4u) * 8) {
        irq_flag = 1;
        psx_irq_raise(9);
    }
}

static void noise_tick(void) {
    uint16_t cnt = spucnt();
    noise_timer -= 4 + ((cnt >> 8) & 3);
    int parity = ((noise_level >> 15) & 1) ^ ((noise_level >> 12) & 1) ^
                 ((noise_level >> 11) & 1) ^ ((noise_level >> 10) & 1) ^ 1;
    if (noise_timer < 0) noise_level = (int16_t)(noise_level * 2 + parity);
    while (noise_timer < 0) noise_timer += 0x20000 >> ((cnt >> 10) & 0xF);
}

/* CD audio (XA) arrives from the CD model at its own rate; a linear resampler takes it to 44.1 kHz
 * (the hardware's 25-point zigzag filter is not modelled). */
static int16_t cd_fifo[2][8192];
static unsigned cd_head, cd_tail;
static uint32_t cd_phase, cd_step = 0x10000;    /* 16.16 input samples per output sample */
static int16_t cd_prev[2], cd_cur[2];

void psx_spu_cd_samples(const int16_t *stereo, unsigned pairs, unsigned rate) {
    cd_step = (uint32_t)(((uint64_t)rate << 16) / 44100);
    for (unsigned i = 0; i < pairs; i++) {
        unsigned next = (cd_tail + 1) & 8191;
        if (next == cd_head) return;                              /* full: drop the rest */
        cd_fifo[0][cd_tail] = stereo[2 * i];
        cd_fifo[1][cd_tail] = stereo[2 * i + 1];
        cd_tail = next;
    }
}

static void cd_tick(void) {
    cd_phase += cd_step;
    while (cd_phase >= 0x10000) {
        cd_phase -= 0x10000;
        if (cd_head != cd_tail) {
            cd_prev[0] = cd_cur[0]; cd_prev[1] = cd_cur[1];
            cd_cur[0] = cd_fifo[0][cd_head];
            cd_cur[1] = cd_fifo[1][cd_head];
            cd_head = (cd_head + 1) & 8191;
        }
    }
    unsigned frac = cd_phase >> 8;
    cd_in[0] = (int16_t)(cd_prev[0] + ((cd_cur[0] - cd_prev[0]) * (int)frac >> 8));
    cd_in[1] = (int16_t)(cd_prev[1] + ((cd_cur[1] - cd_prev[1]) * (int)frac >> 8));
}

static void capture_write(uint32_t base, int16_t sample) {
    uint32_t at = base + capture_at * 2;
    memcpy(sound_ram + at, &sample, 2);
    check_irq_addr(at);
}

static void mix_block(int16_t *out) {
    uint16_t cnt = spucnt();
    for (int s = 0; s < BLOCK_SAMPLES; s++) {
        noise_tick();
        cd_tick();
        int32_t sum_l = 0, sum_r = 0, prev = 0;
        for (int n = 0; n < 24; n++) {
            voice_state *v = &voices[n];
            int32_t o = voice_tick(v, n, prev);
            prev = v->outx;
            sum_l += o * v->vol_l >> 15;
            sum_r += o * v->vol_r >> 15;
            if (n == 1) capture_write(0x800, (int16_t)sat16(o));
            if (n == 3) capture_write(0xC00, (int16_t)sat16(o));
        }
        capture_write(0x000, cd_in[0]);
        capture_write(0x400, cd_in[1]);
        capture_at = (capture_at + 1) & 511;
        main_vol_l = volume_tick(reg_at(0x1F801D80u), main_vol_l, &main_sweep_wait_l);
        main_vol_r = volume_tick(reg_at(0x1F801D82u), main_vol_r, &main_sweep_wait_r);
        regs[0xDC] = (uint16_t)main_vol_l;
        regs[0xDD] = (uint16_t)main_vol_r;
        if (!(cnt & 0x4000)) { sum_l = 0; sum_r = 0; }                /* muted: voices only */
        int32_t l = sum_l * main_vol_l >> 15;
        int32_t r = sum_r * main_vol_r >> 15;
        if (cnt & 1) {                                                /* CD audio enabled */
            l += cd_in[0] * (int16_t)reg_at(0x1F801DB0u) >> 15;
            r += cd_in[1] * (int16_t)reg_at(0x1F801DB2u) >> 15;
        }
        out[2 * s] = (int16_t)sat16(l);
        out[2 * s + 1] = (int16_t)sat16(r);
        stat_samples++;
    }
    if (psx_spu_sink) psx_spu_sink(out, BLOCK_SAMPLES);
}

void psx_spu_event(psx_cpu *c, uint64_t when) {
    (void)when;
    int16_t out[BLOCK_SAMPLES * 2];
    while (next_sample <= c->cycles) {
        mix_block(out);
        next_sample += SAMPLE_CYCLES * BLOCK_SAMPLES;
    }
    psx_schedule(PSX_EVENT_SPU, next_sample);
}

/* ---- registers ---------------------------------------------------------------------------------- */

static uint32_t spustat(void) {
    uint16_t cnt = spucnt();
    unsigned mode = (cnt >> 4) & 3;
    uint32_t v = cnt & 0x3F;
    if (irq_flag) v |= 1u << 6;
    if (cnt & 0x20) v |= 1u << 7;
    if (mode == 2) v |= 1u << 8;
    if (mode == 3) v |= 1u << 9;
    if (capture_at >= 256) v |= 1u << 11;
    return v;
}

uint32_t psx_spu_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c;
    uint32_t index = (physical - 0x1F801C00u) / 2;
    uint32_t value;
    if (physical == 0x1F801DAEu) {
        value = spustat();
    } else if (physical == 0x1F801DA6u) {
        value = transfer_address / 8;
    } else if (physical == 0x1F801DA8u) {
        memcpy(&value, sound_ram + (transfer_address & 0x7FFFE), 2);
        value &= 0xFFFF;
        transfer_address = (transfer_address + 2) & 0x7FFFF;
    } else {
        value = regs[index & 0x1FF];
    }
    if (size == 4 && physical != 0x1F801DA8u) value |= (uint32_t)regs[(index + 1) & 0x1FF] << 16;
    return value;
}

void psx_spu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c;
    for (int half = 0; half < (size == 4 ? 2 : 1); half++, physical += 2, value >>= 16) {
        uint32_t index = (physical - 0x1F801C00u) / 2;
        uint16_t v = (uint16_t)value;
        if (size == 1 && !(physical & 1)) v = (uint16_t)((regs[index & 0x1FF] & 0xFF00u) | (value & 0xFFu));
        if (size == 1 && (physical & 1)) continue;                    /* odd byte writes do nothing */
        if (index == 0xCE || index == 0xCF) continue;                 /* ENDX is the hardware's */
        if (physical == 0x1F801DA6u) transfer_address = (uint32_t)v * 8u;
        if (physical == 0x1F801DA8u) {
            memcpy(sound_ram + (transfer_address & 0x7FFFE), &v, 2);
            check_irq_addr(transfer_address & 0x7FFFE);
            transfer_address = (transfer_address + 2) & 0x7FFFF;
        }
        if (physical == 0x1F801DAAu && !(v & 0x40)) irq_flag = 0;     /* IRQ acknowledge */
        regs[index & 0x1FF] = v;
        if (physical == 0x1F801D88u || physical == 0x1F801D8Au) {
            int base = physical == 0x1F801D8Au ? 16 : 0;
            for (int b = 0; b < 16 && base + b < 24; b++) if (v >> b & 1) key_on(base + b);
        }
        if (physical == 0x1F801D8Cu || physical == 0x1F801D8Eu) {
            int base = physical == 0x1F801D8Eu ? 16 : 0;
            for (int b = 0; b < 16 && base + b < 24; b++)
                if ((v >> b & 1) && voices[base + b].env_phase != ENV_OFF) voices[base + b].env_phase = ENV_RELEASE;
        }
        if (index < 24 * 8 && (index & 7) == 6) voices[index / 8].env_level = (int16_t)v;
        if (index >= 0x100 && index < 0x100 + 48) {
            voice_state *voice = &voices[(index - 0x100) / 2];
            if ((index & 1) == 0) voice->vol_l = (int16_t)v; else voice->vol_r = (int16_t)v;
        }
        if (physical == 0x1F801DB8u) main_vol_l = (int16_t)v;
        if (physical == 0x1F801DBAu) main_vol_r = (int16_t)v;
    }
}

void psx_spu_dma_write(const uint8_t *data, uint32_t bytes) {
    uint32_t start = transfer_address & 0x7FFFF;
    for (uint32_t i = 0; i < bytes; i++) sound_ram[(start + i) & 0x7FFFF] = data[i];
    uint32_t irq = (uint32_t)reg_at(0x1F801DA4u) * 8;
    if (bytes && ((irq - start) & 0x7FFFF) < bytes) check_irq_addr(irq);
    transfer_address = (start + bytes) & 0x7FFFF;
}

void psx_spu_dma_read(uint8_t *out, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) out[i] = sound_ram[(transfer_address + i) & 0x7FFFF];
    transfer_address = (transfer_address + bytes) & 0x7FFFF;
}

void psx_spu_reset(void) {
    memset(regs, 0, sizeof regs);
    memset(sound_ram, 0, sizeof sound_ram);
    memset(voices, 0, sizeof voices);
    transfer_address = 0;
    main_vol_l = main_vol_r = 0;
    main_sweep_wait_l = main_sweep_wait_r = 0;
    noise_level = 0;
    noise_timer = 0;
    capture_at = 0;
    irq_flag = 0;
    cd_head = cd_tail = 0;
    cd_phase = 0;
    cd_prev[0] = cd_prev[1] = cd_cur[0] = cd_cur[1] = 0;
    cd_in[0] = cd_in[1] = 0;
    stat_samples = stat_keyed = 0;
    next_sample = SAMPLE_CYCLES * BLOCK_SAMPLES;
    psx_schedule(PSX_EVENT_SPU, next_sample);
}

void psx_spu_report(FILE *out) {
    fprintf(out, "SPU: %llu samples mixed, %llu voices keyed on\n",
            (unsigned long long)stat_samples, (unsigned long long)stat_keyed);
}

