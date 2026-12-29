/* psyq-recomp runtime: the GTE (COP2) register file and its commands.
 *
 * Register transfers follow psx-spx, "GTE Registers": which registers read back sign- or
 * zero-extended, the SXY FIFO, IRGB/ORGB, LZCS/LZCR and FLAG's summary bit. The commands are
 * written from psx-spx's GTE chapter: the command encoding and each opcode's formula, the
 * 44-bit accumulators and saturation to the FLAG register ("GTE Saturation"), and the
 * perspective division ("GTE Division Inaccuracy", the UNR algorithm). An opcode psx-spx lists
 * as unused still stops the run and says so.
 */
#include "devices.h"
#include "presentation.h"

void (*psx_projection_hook)(const psx_projection *point);
int psx_projection_unwidened;

static volatile int gte_ws_num = 1;
static volatile int gte_ws_den = 1;
static uint64_t gte_rtps_counter;

void psx_gte_set_widescreen(int num, int den) {
    if (num <= 0 || den <= 0) { num = 1; den = 1; }
    gte_ws_num = num;
    gte_ws_den = den;
}

void psx_gte_get_widescreen(int *out_num, int *out_den) {
    if (out_num) *out_num = gte_ws_num;
    if (out_den) *out_den = gte_ws_den;
}

int psx_gte_widescreen_enabled(void) { return gte_ws_num != gte_ws_den; }
uint64_t psx_gte_rtps_count(void) { return gte_rtps_counter; }

static const char *command_name(uint32_t command) {
    switch (command & 0x3F) {
    case 0x01: return "RTPS"; case 0x06: return "NCLIP"; case 0x0C: return "OP"; case 0x10: return "DPCS";
    case 0x11: return "INTPL"; case 0x12: return "MVMVA"; case 0x13: return "NCDS"; case 0x14: return "CDP";
    case 0x16: return "NCDT"; case 0x1B: return "NCCS"; case 0x1C: return "CC"; case 0x1E: return "NCS";
    case 0x20: return "NCT"; case 0x28: return "SQR"; case 0x29: return "DCPL"; case 0x2A: return "DPCT";
    case 0x2D: return "AVSZ3"; case 0x2E: return "AVSZ4"; case 0x30: return "RTPT"; case 0x3D: return "GPF";
    case 0x3E: return "GPL"; case 0x3F: return "NCCT";
    }
    return "?";
}

static uint32_t sext16(uint32_t v) { return (uint32_t)(int32_t)(int16_t)v; }

static int32_t clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

uint32_t gte_read_data(psx_cpu *c, int reg) {
    uint32_t *d = c->gte_data;
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        return sext16(d[reg]);
    case 7: case 16: case 17: case 18: case 19:
        return d[reg] & 0xFFFFu;
    case 15:
        return d[14];                                  /* SXYP reads as SXY2 */
    case 28: case 29: {                                /* IRGB and ORGB both read the saturated IR1..3 / 80h */
        uint32_t r = (uint32_t)clamp((int16_t)d[9] >> 7, 0, 0x1F);
        uint32_t g = (uint32_t)clamp((int16_t)d[10] >> 7, 0, 0x1F);
        uint32_t b = (uint32_t)clamp((int16_t)d[11] >> 7, 0, 0x1F);
        return r | (g << 5) | (b << 10);
    }
    default:
        return d[reg];
    }
}

void gte_write_data(psx_cpu *c, int reg, uint32_t value) {
    uint32_t *d = c->gte_data;
    switch (reg) {
    case 15:                                           /* SXYP: push the screen XY FIFO */
        d[12] = d[13]; d[13] = d[14]; d[14] = value;
        return;
    case 28:                                           /* IRGB: sets IR1..3 from 5-bit fields */
        d[28] = value & 0x7FFFu;
        d[9] = (value & 0x1F) << 7;
        d[10] = ((value >> 5) & 0x1F) << 7;
        d[11] = ((value >> 10) & 0x1F) << 7;
        return;
    case 29:                                           /* ORGB is read-only */
        return;
    case 30: {                                         /* LZCS: LZCR counts leading bits equal to bit 31 */
        d[30] = value;
        uint32_t v = (value & 0x80000000u) ? ~value : value;
        uint32_t n = 0;
        while (n < 32 && !(v & (0x80000000u >> n))) n++;
        d[31] = n;
        return;
    }
    case 31:                                           /* LZCR is read-only */
        return;
    default:
        d[reg] = value;
    }
}

uint32_t gte_read_ctrl(psx_cpu *c, int reg) {
    uint32_t *k = c->gte_ctrl;
    switch (reg) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        return sext16(k[reg]);                         /* H (26) reads sign-extended too (psx-spx) */
    default:
        return k[reg];
    }
}

void gte_write_ctrl(psx_cpu *c, int reg, uint32_t value) {
    if (reg == 31) {
        value &= 0x7FFFF000u;
        if (value & 0x7F87E000u) value |= 0x80000000u;
    }
    c->gte_ctrl[reg] = value;
}

/* ---- the commands ---------------------------------------------------------------------------------
 * One command at a time, in 64-bit host arithmetic. The accumulators are 44-bit on the hardware:
 * each stage's sum is wrapped to 44 bits and beyond that sets its FLAG bit, MAC1..3 keep the low
 * 32 bits of the shifted result, and IR1..3 keep it saturated (psx-spx, "GTE Saturation"). FLAG is
 * cleared at the start of every command, as the hardware does. */
typedef struct gte {
    psx_cpu *c;
    uint32_t *d, *k;
    uint32_t flag;
    int sf, lm;
} gte;

enum { IDX_MAC0 = 24, FLAG_MAC0_POS = 1 << 16, FLAG_MAC0_NEG = 1 << 15,
       FLAG_SZ = 1 << 18, FLAG_DIV = 1 << 17, FLAG_SX = 1 << 14, FLAG_SY = 1 << 13, FLAG_IR0 = 1 << 12 };

static int32_t s16(uint32_t v) { return (int16_t)v; }

/* A matrix element: 9 of them packed two to a control register word, sign-extended. */
static int32_t mat_at(const gte *g, int base, int i) {
    uint32_t word = g->k[base + i / 2];
    return s16(i & 1 ? word >> 16 : word);
}

static void mat_of(const gte *g, int base, int32_t m[9]) {
    for (int i = 0; i < 9; i++) m[i] = mat_at(g, base, i);
}

static void vec_of(const gte *g, int which, int32_t v[3]) {
    if (which == 3) {
        v[0] = s16(g->d[9]); v[1] = s16(g->d[10]); v[2] = s16(g->d[11]);
    } else {
        v[0] = s16(g->d[which * 2]);
        v[1] = s16(g->d[which * 2] >> 16);
        v[2] = s16(g->d[which * 2 + 1]);
    }
}

static int64_t wrap44(gte *g, int mac, int64_t v) {
    if (v > (int64_t)0x7FFFFFFFFFFLL) g->flag |= 1u << (30 - (mac - 1));
    else if (v < -(int64_t)0x80000000000LL) g->flag |= 1u << (27 - (mac - 1));
    v &= 0xFFFFFFFFFFFLL;
    return (v & 0x80000000000LL) ? v - 0x100000000000LL : v;
}

static int64_t store_mac0(gte *g, int64_t v) {
    if (v > 0x7FFFFFFFLL) g->flag |= FLAG_MAC0_POS;
    else if (v < -(int64_t)0x80000000LL) g->flag |= FLAG_MAC0_NEG;
    g->d[IDX_MAC0] = (uint32_t)v;
    return v;
}

static void store_macs(gte *g, const int64_t acc[3]) {
    for (int i = 0; i < 3; i++) g->d[25 + i] = (uint32_t)acc[i];
}

static int32_t sat_ir(gte *g, int i, int64_t v, int lm) {
    int32_t lo = lm ? 0 : -32768;
    if (v < lo) { g->flag |= 1u << (24 - i); return lo; }
    if (v > 32767) { g->flag |= 1u << (24 - i); return 32767; }
    return (int32_t)v;
}

static void ir_from(gte *g, const int64_t acc[3]) {
    for (int i = 0; i < 3; i++) g->d[9 + i] = (uint32_t)sat_ir(g, i, acc[i], g->lm);
}

/* MAC = (T*1000h + M*V) SAR (sf*12). T arrives already scaled by 1000h. If first_col is 1 the
 * MVMVA far-colour bug applies: the first product of each row is left out. */
static void matvec(gte *g, const int32_t m[9], const int32_t v[3], const int64_t t[3],
                   int first_col, int64_t acc[3], int64_t raw[3]) {
    for (int r = 0; r < 3; r++) {
        int64_t sum = t[r];
        for (int col = first_col; col < 3; col++) sum += (int64_t)m[r * 3 + col] * v[col];
        sum = wrap44(g, r + 1, sum);
        if (raw) raw[r] = sum;
        acc[r] = g->sf ? sum >> 12 : sum;
    }
    store_macs(g, acc);
}

/* The (BK*1000h + LCM*IR) stage the colour commands share; the vector is IR as it now stands. */
static void stage_colour_matrix(gte *g, int64_t acc[3]) {
    int32_t m[9], v[3];
    int64_t t[3];
    mat_of(g, 16, m);
    vec_of(g, 3, v);
    for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)g->k[13 + i] * 0x1000;
    matvec(g, m, v, t, 0, acc, NULL);
    ir_from(g, acc);
}

/* MAC+(FC-MAC)*IR0, in psx-spx's two steps; the difference is saturated as if lm were 0. */
static void stage_depth_cue(gte *g, int64_t acc[3]) {
    int32_t ir0 = s16(g->d[8]);
    int32_t diff[3];
    for (int i = 0; i < 3; i++) {
        int64_t d = ((int64_t)(int32_t)g->k[21 + i] << 12) - acc[i];
        if (g->sf) d >>= 12;
        diff[i] = sat_ir(g, i, d, 0);
        g->d[9 + i] = (uint32_t)diff[i];
    }
    for (int i = 0; i < 3; i++) acc[i] = wrap44(g, i + 1, acc[i] + (int64_t)diff[i] * ir0);
}

/* The colour finish: the FIFO moves down and takes MAC/16 saturated, with RGBC's code byte. */
static void colour_finish(gte *g, const int64_t acc[3]) {
    uint32_t bytes[3];
    for (int i = 0; i < 3; i++) {
        int64_t b = acc[i] >> 4;
        if (b < 0) { g->flag |= 1u << (21 - i); b = 0; }
        if (b > 255) { g->flag |= 1u << (21 - i); b = 255; }
        bytes[i] = (uint32_t)b;
    }
    g->d[20] = g->d[21];
    g->d[21] = g->d[22];
    g->d[22] = (g->d[6] & 0xFF000000u) | (bytes[2] << 16) | (bytes[1] << 8) | bytes[0];
    ir_from(g, acc);
}

/* (H*20000h/SZ3 + 1)/2 the hardware's way (psx-spx, "GTE Division Inaccuracy"). */
static uint32_t unr_divide(gte *g, uint32_t h, uint32_t sz) {
    if (h >= sz * 2) {
        g->flag |= FLAG_DIV;
        return 0x1FFFF;
    }
    int z = 0;
    while (z < 15 && !(sz & (0x8000u >> z))) z++;
    uint32_t n = h << z, d = sz << z;
    uint32_t at = (d - 0x7FC0u) >> 7;
    int32_t entry = (int32_t)((0x40000u / (at + 0x100u) + 1) / 2) - 0x101;
    uint32_t u = (uint32_t)(entry < 0 ? 0 : entry) + 0x101u;
    d = (0x2000080u - d * u) >> 8;
    d = (0x80u + d * u) >> 8;
    uint64_t q = ((uint64_t)n * d + 0x8000u) >> 16;
    return q > 0x1FFFFu ? 0x1FFFFu : (uint32_t)q;
}

static void rtps_one(gte *g, int which) {
    int32_t m[9], v[3];
    int64_t t[3], acc[3], raw[3];
    mat_of(g, 0, m);
    vec_of(g, which, v);
    for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)g->k[5 + i] * 0x1000;
    matvec(g, m, v, t, 0, acc, raw);
    /* The screen FIFOs move down before the new entry lands. */
    g->d[12] = g->d[13]; g->d[13] = g->d[14];
    g->d[16] = g->d[17]; g->d[17] = g->d[18]; g->d[18] = g->d[19];
    int64_t sz = raw[2] >> 12;
    if (sz < 0) { g->flag |= FLAG_SZ; sz = 0; }
    if (sz > 0xFFFF) { g->flag |= FLAG_SZ; sz = 0xFFFF; }
    g->d[19] = (uint32_t)sz;
    int32_t ir1 = sat_ir(g, 0, acc[0], g->lm), ir2 = sat_ir(g, 1, acc[1], g->lm);
    g->d[9] = (uint32_t)ir1;
    g->d[10] = (uint32_t)ir2;
    /* The IR3 flag always reads as if lm were 0, over MAC3/1000h when sf is 0; the stored IR3
     * itself follows lm (psx-spx, RTPS note). */
    int64_t check = g->sf ? acc[2] : raw[2] >> 12;
    if (check < -32768 || check > 32767) g->flag |= 1u << 22;
    int32_t lo = g->lm ? 0 : -32768;
    g->d[11] = (uint32_t)(acc[2] < lo ? lo : acc[2] > 32767 ? 32767 : (int32_t)acc[2]);
    gte_rtps_counter++;
    uint32_t n = unr_divide(g, g->k[26] & 0xFFFFu, (uint32_t)sz);
    int64_t proj_x = (int64_t)n * ir1;
    int ws_n = gte_ws_num, ws_d = gte_ws_den;
    if (psx_projection_unwidened) ws_n = ws_d = 1;
    if (ws_n != ws_d) proj_x = (proj_x * ws_n) / ws_d;
    int64_t mac0 = store_mac0(g, proj_x + (int32_t)g->k[24]);
    int64_t sx = mac0 >> 16;
    if (sx < -0x400) { g->flag |= FLAG_SX; sx = -0x400; }
    if (sx > 0x3FF) { g->flag |= FLAG_SX; sx = 0x3FF; }
    mac0 = store_mac0(g, (int64_t)n * ir2 + (int32_t)g->k[25]);
    int64_t sy = mac0 >> 16;
    if (sy < -0x400) { g->flag |= FLAG_SY; sy = -0x400; }
    if (sy > 0x3FF) { g->flag |= FLAG_SY; sy = 0x3FF; }
    g->d[14] = ((uint32_t)sy << 16) | ((uint32_t)sx & 0xFFFFu);
    if (psx_projection_hook) {
        float lens = (float)(g->k[26] & 0xffffu);
        psx_projection p = {
            {v[0], v[1], v[2]},
            {raw[0] / 4096.f, raw[1] / 4096.f, raw[2] / 4096.f},
            (int32_t)sx, (int32_t)sy,
            (proj_x + (int32_t)g->k[24]) / 65536.f,
            ((int64_t)n * ir2 + (int32_t)g->k[25]) / 65536.f,
            lens * ws_n / ws_d, lens
        };
        psx_projection_hook(&p);
    }
    mac0 = store_mac0(g, (int64_t)n * s16(g->k[27]) + (int32_t)g->k[28]);
    int64_t ir0 = mac0 >> 12;
    if (ir0 < 0) { g->flag |= FLAG_IR0; ir0 = 0; }
    if (ir0 > 0x1000) { g->flag |= FLAG_IR0; ir0 = 0x1000; }
    g->d[8] = (uint32_t)ir0;
}

/* One of the colour commands: optional light stage, the colour-matrix stage, and the optional
 * RGB multiply and depth cue (psx-spx's shared formula for NCS/NCT/NCCS/NCCT/NCDS/NCDT/CC/CDP). */
static void colour_once(gte *g, int vec, int light, int rgb, int depth) {
    int64_t acc[3];
    if (light) {
        int32_t m[9], v[3];
        int64_t t[3] = {0, 0, 0};
        mat_of(g, 8, m);
        vec_of(g, vec, v);
        matvec(g, m, v, t, 0, acc, NULL);
        ir_from(g, acc);
    }
    stage_colour_matrix(g, acc);
    if (rgb) {
        for (int i = 0; i < 3; i++)
            acc[i] = wrap44(g, i + 1, (int64_t)((g->d[6] >> (8 * i)) & 0xFF) * s16(g->d[9 + i]) * 16);
        if (depth) stage_depth_cue(g, acc);
        for (int i = 0; i < 3; i++) if (g->sf) acc[i] >>= 12;
        store_macs(g, acc);
    }
    colour_finish(g, acc);
}

/* DPCS/DPCT/DCPL/INTPL: seed the accumulators, depth-cue, shift, finish. */
static void depth_cue_once(gte *g, const int64_t seed[3]) {
    int64_t acc[3];
    for (int i = 0; i < 3; i++) acc[i] = wrap44(g, i + 1, seed[i]);
    stage_depth_cue(g, acc);
    for (int i = 0; i < 3; i++) if (g->sf) acc[i] >>= 12;
    store_macs(g, acc);
    colour_finish(g, acc);
}

void gte_command(psx_cpu *c, uint32_t command, uint32_t pc) {
    c->pc = pc;
    gte g = {c, c->gte_data, c->gte_ctrl, 0, (command >> 19) & 1, (command >> 10) & 1};
    gte *G = &g;
    int op = command & 0x3F;
    switch (op) {
    case 0x01:   /* RTPS */
        rtps_one(G, 0);
        break;
    case 0x30:   /* RTPT */
        for (int i = 0; i < 3; i++) rtps_one(G, i);
        break;
    case 0x06: { /* NCLIP */
        int32_t sx[3], sy[3];
        for (int i = 0; i < 3; i++) { sx[i] = s16(g.d[12 + i]); sy[i] = s16(g.d[12 + i] >> 16); }
        store_mac0(G, (int64_t)sx[0] * sy[1] + (int64_t)sx[1] * sy[2] + (int64_t)sx[2] * sy[0]
                    - (int64_t)sx[0] * sy[2] - (int64_t)sx[1] * sy[0] - (int64_t)sx[2] * sy[1]);
        break;
    }
    case 0x2D: case 0x2E: {   /* AVSZ3 / AVSZ4 */
        int64_t sum = (g.d[17] & 0xFFFFu) + (g.d[18] & 0xFFFFu) + (g.d[19] & 0xFFFFu);
        if (op == 0x2E) sum += g.d[16] & 0xFFFFu;
        int64_t mac0 = store_mac0(G, (int64_t)s16(g.k[op == 0x2D ? 29 : 30]) * sum);
        int64_t otz = mac0 >> 12;
        if (otz < 0) { g.flag |= FLAG_SZ; otz = 0; }
        if (otz > 0xFFFF) { g.flag |= FLAG_SZ; otz = 0xFFFF; }
        g.d[7] = (uint32_t)otz;
        break;
    }
    case 0x12: { /* MVMVA */
        int mx = (command >> 17) & 3, vv = (command >> 15) & 3, cv = (command >> 13) & 3;
        int32_t m[9], v[3];
        int64_t t[3] = {0, 0, 0}, acc[3];
        if (mx == 3) {   /* the reserved matrix psx-spx documents: -R*10h, R*10h, IR0, then RT13s and RT22s */
            int32_t r = (int32_t)(g.d[6] & 0xFF) * 16;
            m[0] = -r; m[1] = r; m[2] = s16(g.d[8]);
            m[3] = m[4] = m[5] = mat_at(G, 0, 2);
            m[6] = m[7] = m[8] = mat_at(G, 0, 4);
        } else {
            mat_of(G, mx == 0 ? 0 : mx == 1 ? 8 : 16, m);
        }
        vec_of(G, vv, v);
        int first_col = 0;
        if (cv == 0 || cv == 1) {
            int base = cv == 0 ? 5 : 13;
            for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)g.k[base + i] * 0x1000;
        } else if (cv == 2) {
            first_col = 1;   /* FC: the translation and each row's first product are dropped */
        }
        matvec(G, m, v, t, first_col, acc, NULL);
        ir_from(G, acc);
        break;
    }
    case 0x28: { /* SQR */
        int64_t acc[3];
        for (int i = 0; i < 3; i++) {
            int64_t ir = s16(g.d[9 + i]);
            acc[i] = wrap44(G, i + 1, ir * ir);
            if (g.sf) acc[i] >>= 12;
        }
        store_macs(G, acc);
        ir_from(G, acc);
        break;
    }
    case 0x0C: { /* OP */
        int32_t d1 = mat_at(G, 0, 0), d2 = mat_at(G, 0, 4), d3 = mat_at(G, 0, 8);
        int32_t ir[3] = {s16(g.d[9]), s16(g.d[10]), s16(g.d[11])};
        int64_t acc[3] = {(int64_t)ir[2] * d2 - (int64_t)ir[1] * d3,
                          (int64_t)ir[0] * d3 - (int64_t)ir[2] * d1,
                          (int64_t)ir[1] * d1 - (int64_t)ir[0] * d2};
        for (int i = 0; i < 3; i++) {
            acc[i] = wrap44(G, i + 1, acc[i]);
            if (g.sf) acc[i] >>= 12;
        }
        store_macs(G, acc);
        ir_from(G, acc);
        break;
    }
    case 0x1E: colour_once(G, 0, 1, 0, 0); break;   /* NCS */
    case 0x20: for (int i = 0; i < 3; i++) colour_once(G, i, 1, 0, 0); break;   /* NCT */
    case 0x1B: colour_once(G, 0, 1, 1, 0); break;   /* NCCS */
    case 0x3F: for (int i = 0; i < 3; i++) colour_once(G, i, 1, 1, 0); break;   /* NCCT */
    case 0x13: colour_once(G, 0, 1, 1, 1); break;   /* NCDS */
    case 0x16: for (int i = 0; i < 3; i++) colour_once(G, i, 1, 1, 1); break;   /* NCDT */
    case 0x1C: colour_once(G, 0, 0, 1, 0); break;   /* CC */
    case 0x14: colour_once(G, 0, 0, 1, 1); break;   /* CDP */
    case 0x10: { /* DPCS */
        int64_t seed[3];
        for (int i = 0; i < 3; i++) seed[i] = (int64_t)((g.d[6] >> (8 * i)) & 0xFF) << 16;
        depth_cue_once(G, seed);
        break;
    }
    case 0x2A:   /* DPCT: as DPCS, three times, each seeded from the FIFO's bottom */
        for (int n = 0; n < 3; n++) {
            int64_t seed[3];
            for (int i = 0; i < 3; i++) seed[i] = (int64_t)((g.d[20] >> (8 * i)) & 0xFF) << 16;
            depth_cue_once(G, seed);
        }
        break;
    case 0x29: { /* DCPL */
        int64_t seed[3];
        for (int i = 0; i < 3; i++)
            seed[i] = (int64_t)((g.d[6] >> (8 * i)) & 0xFF) * s16(g.d[9 + i]) * 16;
        depth_cue_once(G, seed);
        break;
    }
    case 0x11: { /* INTPL */
        int64_t seed[3];
        for (int i = 0; i < 3; i++) seed[i] = (int64_t)s16(g.d[9 + i]) << 12;
        depth_cue_once(G, seed);
        break;
    }
    case 0x3D: case 0x3E: {   /* GPF / GPL */
        int64_t acc[3];
        int32_t ir0 = s16(g.d[8]);
        for (int i = 0; i < 3; i++) {
            int64_t base = op == 0x3E ? (int64_t)(int32_t)g.d[25 + i] << (g.sf ? 12 : 0) : 0;
            acc[i] = wrap44(G, i + 1, base + (int64_t)s16(g.d[9 + i]) * ir0);
            if (g.sf) acc[i] >>= 12;
        }
        store_macs(G, acc);
        colour_finish(G, acc);
        break;
    }
    default:
        c->gte_ctrl[31] = 0;
        psx_stop(PSX_STOP_MISSING, pc, "GTE command %s (%07x) in function %08x: not a GTE command psx-spx lists",
                 command_name(command), command, psx_function_owner(pc));
    }
    if (g.flag & 0x7F87E000u) g.flag |= 0x80000000u;
    c->gte_ctrl[31] = g.flag;
}
