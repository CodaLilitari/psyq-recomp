/* psyq-recomp runtime: native libgte replacements (Phase 4).
 *
 * Written from the behaviour of the library as the first game's copy is observed to work
 * and from psx-spx's GTE chapter; nothing here is library code. First slices: the matrix
 * and geometry setters, which only move words between the caller's structures and the
 * GTE control registers, and the square-root and vector-normalize helpers, which drive
 * the GTE's SQR/GPF commands and its leading-zero count and scale by a table the game
 * supplies through the layout (games link those tables at their own addresses).
 *
 * Each replacement charges the cycles its guest body charged (the emitter's block sums
 * on the path taken), and the trapping adds and subtracts trap where the guest's do,
 * through psx_overflow. */
#include "psx.h"

static uint32_t add_trap(psx_cpu *c, uint32_t pc, uint32_t a, uint32_t b) {
    uint32_t s = a + b;
    if (((a ^ s) & (b ^ s)) >> 31) psx_overflow(c, pc);
    return s;
}
static uint32_t sub_trap(psx_cpu *c, uint32_t pc, uint32_t a, uint32_t b) {
    uint32_t s = a - b;
    if (((a ^ b) & (a ^ s)) >> 31) psx_overflow(c, pc);
    return s;
}

void psx_libgte_set_rot_matrix(psx_cpu *c, uint32_t pc) {
    c->cycles += 32;
    uint32_t at = c->r[4];
    for (int i = 0; i < 5; i++) gte_write_ctrl(c, i, psx_lw(c, at + (uint32_t)i * 4u, pc));
}

void psx_libgte_set_trans_matrix(psx_cpu *c, uint32_t pc) {
    c->cycles += 20;
    uint32_t at = c->r[4];
    for (int i = 0; i < 3; i++) gte_write_ctrl(c, 5 + i, psx_lw(c, at + 20u + (uint32_t)i * 4u, pc));
}

void psx_libgte_set_geom_offset(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 6;
    gte_write_ctrl(c, 24, c->r[4] << 16);
    gte_write_ctrl(c, 25, c->r[5] << 16);
}

void psx_libgte_set_geom_screen(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 3;
    gte_write_ctrl(c, 26, c->r[4]);
}

/* The square root the library computes from the leading-zero count: the count (made
 * even) picks a normalizing shift that brings the value into the table's range, the
 * table halfword is the root of the normalized value, and a second shift puts it back.
 * Zero (a count of 32) answers 0. */
void psx_libgte_square_root0(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 7;
    gte_write_data(c, 30, value);
    uint32_t count = gte_read_data(c, 31);
    if (count == 32u) {
        c->cycles += 2;
        c->r[2] = 0;
        return;
    }
    c->cycles += 9;
    uint32_t even = count & 0xFFFFFFFEu;
    int32_t back = (int32_t)sub_trap(c, pc, 19, even) >> 1;
    uint32_t norm;
    int32_t shift = (int32_t)add_trap(c, pc, even, 0xFFFFFFE8u);   /* count - 24 */
    if (shift >= 0) {
        c->cycles += 3;
        norm = value << (shift & 31);
    } else {
        c->cycles += 3;
        norm = (uint32_t)((int32_t)value >> (sub_trap(c, pc, 24, even) & 31));
    }
    c->cycles += 12;
    uint32_t root = psx_lh(c, l->sqrt_table + (add_trap(c, pc, norm, 0xFFFFFFC0u) << 1), pc);
    if (back >= 0) {
        c->cycles += 3;
        c->r[2] = root << (back & 31);
    } else {
        c->cycles += 3;
        c->r[2] = root >> ((int32_t)sub_trap(c, pc, 0, (uint32_t)back) & 31);
    }
}

/* The scaled square root beside it: the same leading-zero normalization and
 * table, but the shift back starts from 31 instead of 19 and the widened
 * root is then shifted down 12, so the answer carries the root at a fixed
 * scale. Zero answers 0. */
void psx_libgte_square_root_scaled(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 7;
    gte_write_data(c, 30, value);
    uint32_t count = gte_read_data(c, 31);
    if (count == 32u) {
        c->cycles += 2;
        c->r[2] = 0;
        return;
    }
    c->cycles += 9;
    uint32_t even = count & 0xFFFFFFFEu;
    int32_t back = (int32_t)sub_trap(c, pc, 31, even) >> 1;
    uint32_t norm;
    int32_t shift = (int32_t)add_trap(c, pc, even, 0xFFFFFFE8u);   /* count - 24 */
    if (shift >= 0) {
        c->cycles += 3;
        norm = value << (shift & 31);
    } else {
        c->cycles += 3;
        norm = (uint32_t)((int32_t)value >> (sub_trap(c, pc, 24, even) & 31));
    }
    c->cycles += 14;
    uint32_t root = psx_lh(c, l->sqrt_table + (add_trap(c, pc, norm, 0xFFFFFFC0u) << 1), pc);
    c->r[2] = (root << (back & 31)) >> 12;
}

/* The shared body of the two normalize entries: square and sum the three components
 * in the GTE, take the reciprocal root from the table by the sum's leading-zero count,
 * multiply through with GPF and shift back. The components enter and leave in x/y/z;
 * the sum stays in v0 as the guest leaves it. */
static void normalize(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l,
                      uint32_t *x, uint32_t *y, uint32_t *z) {
    c->cycles += 26;
    gte_write_data(c, 9, *x);
    gte_write_data(c, 10, *y);
    gte_write_data(c, 11, *z);
    gte_command(c, 0x0A00428u, pc);   /* SQR */
    uint32_t sum = add_trap(c, pc, add_trap(c, pc, gte_read_data(c, 25), gte_read_data(c, 26)),
                            gte_read_data(c, 27));
    gte_write_data(c, 30, sum);
    uint32_t even = gte_read_data(c, 31) & 0xFFFFFFFEu;
    int32_t back = (int32_t)sub_trap(c, pc, 31, even) >> 1;
    uint32_t norm;
    int32_t shift = (int32_t)add_trap(c, pc, even, 0xFFFFFFE8u);   /* count - 24 */
    if (shift < 0) {
        c->cycles += 3;
        norm = (uint32_t)((int32_t)sum >> (sub_trap(c, pc, 24, even) & 31));
    } else {
        c->cycles += 2;
        norm = sum << (shift & 31);
    }
    c->cycles += 29;
    gte_write_data(c, 8, psx_lh(c, l->rsqrt_table + (add_trap(c, pc, norm, 0xFFFFFFC0u) << 1), pc));
    gte_write_data(c, 9, *x);
    gte_write_data(c, 10, *y);
    gte_write_data(c, 11, *z);
    gte_command(c, 0x190003Du, pc);   /* GPF */
    *x = (uint32_t)((int32_t)gte_read_data(c, 25) >> (back & 31));
    *y = (uint32_t)((int32_t)gte_read_data(c, 26) >> (back & 31));
    *z = (uint32_t)((int32_t)gte_read_data(c, 27) >> (back & 31));
    c->r[2] = sum;
}

void psx_libgte_normalize_long(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t in = c->r[4], out = c->r[5];
    c->cycles += 18;
    uint32_t x = psx_lw(c, in, pc), y = psx_lw(c, in + 4u, pc), z = psx_lw(c, in + 8u, pc);
    normalize(c, pc, l, &x, &y, &z);
    c->cycles += 9;
    psx_sw(c, out, x, pc);
    psx_sw(c, out + 4u, y, pc);
    psx_sw(c, out + 8u, z, pc);
}

/* The long-in/short-out normalize some library copies also carry: its entry
 * charges 17 for the loads and its jump into the shared tail, then 3 more. */
void psx_libgte_normalize_long_to_short(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t in = c->r[4], out = c->r[5];
    c->cycles += 17;
    uint32_t x = psx_lw(c, in, pc), y = psx_lw(c, in + 4u, pc), z = psx_lw(c, in + 8u, pc);
    c->cycles += 3;
    normalize(c, pc, l, &x, &y, &z);
    c->cycles += 9;
    psx_sh(c, out, x, pc);
    psx_sh(c, out + 2u, y, pc);
    psx_sh(c, out + 4u, z, pc);
}

void psx_libgte_normalize_short(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t in = c->r[4], out = c->r[5];
    c->cycles += 18;
    uint32_t x = psx_lh(c, in, pc), y = psx_lh(c, in + 2u, pc), z = psx_lh(c, in + 4u, pc);
    normalize(c, pc, l, &x, &y, &z);
    c->cycles += 9;
    psx_sh(c, out, x, pc);
    psx_sh(c, out + 2u, y, pc);
    psx_sh(c, out + 4u, z, pc);
}

/* The register entry into the same body: the components enter
 * and leave in t0, t1 and t2. */
void psx_libgte_normalize_regs(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *l) {
    uint32_t x = c->r[8], y = c->r[9], z = c->r[10];
    normalize(c, pc, l, &x, &y, &z);
    c->r[8] = x;
    c->r[9] = y;
    c->r[10] = z;
}

/* The matrix composition: the matrix at a0 is installed as the rotation
 * matrix, each column of the matrix at a1 is multiplied by it (MVMVA with
 * no translation), and the packed product replaces one matrix's rotation
 * part (its translation words keep their values) and is the answer. The
 * packed layout is the setters': consecutive pairs of elements share a
 * word, low half first, running down the columns. */
static void mul_matrix(psx_cpu *c, uint32_t pc, int which) {
    uint32_t a = c->r[4], b = c->r[5];
    uint32_t out = which == 0 ? a : which == 1 ? b : c->r[6];
    c->cycles += 149;
    for (int i = 0; i < 5; i++) gte_write_ctrl(c, i, psx_lw(c, a + (uint32_t)i * 4u, pc));
    gte_write_data(c, 0, psx_lhu(c, b, pc) | (psx_lw(c, b + 4u, pc) & 0xFFFF0000u));
    gte_write_data(c, 1, psx_lw(c, b + 12u, pc));
    gte_command(c, 0x0486012u, pc);   /* MVMVA: rotation matrix, V0, no translation, shift 12 */
    uint32_t c10 = gte_read_data(c, 9), c11 = 0, c12 = 0;
    uint32_t t0 = psx_lhu(c, b + 2u, pc) | (psx_lw(c, b + 8u, pc) << 16);
    uint32_t t2 = psx_lh(c, b + 14u, pc);
    c11 = gte_read_data(c, 10);
    c12 = gte_read_data(c, 11);
    gte_write_data(c, 0, t0);
    gte_write_data(c, 1, t2);
    gte_command(c, 0x0486012u, pc);
    t0 = psx_lhu(c, b + 4u, pc) | (psx_lw(c, b + 8u, pc) & 0xFFFF0000u);
    t2 = psx_lw(c, b + 16u, pc);
    uint32_t c20 = gte_read_data(c, 9), c21 = gte_read_data(c, 10), c22 = gte_read_data(c, 11);
    gte_write_data(c, 0, t0);
    gte_write_data(c, 1, t2);
    gte_command(c, 0x0486012u, pc);
    psx_sw(c, out, (c20 << 16) | (c10 & 0xFFFFu), pc);
    psx_sw(c, out + 12u, (c22 << 16) | (c12 & 0xFFFFu), pc);
    uint32_t c30 = gte_read_data(c, 9), c31 = gte_read_data(c, 10);
    psx_sw(c, out + 4u, (c30 & 0xFFFFu) | (c11 << 16), pc);
    psx_sw(c, out + 8u, (c31 << 16) | (c21 & 0xFFFFu), pc);
    psx_sw(c, out + 16u, gte_read_data(c, 11), pc);
    c->r[2] = out;
}

void psx_libgte_mul_matrix(psx_cpu *c, uint32_t pc) { mul_matrix(c, pc, 0); }

/* The same composition with the product written over the second matrix
 * instead, which is also the answer; the first matrix keeps its values. */
void psx_libgte_mul_matrix_into_second(psx_cpu *c, uint32_t pc) { mul_matrix(c, pc, 1); }

/* The same composition with the product written to a third matrix at a2,
 * which is also the answer; both inputs keep their values. */
void psx_libgte_mul_matrix_into_third(psx_cpu *c, uint32_t pc) { mul_matrix(c, pc, 2); }

/* One long component split for the GTE's short vector registers: the high
 * part (the value shifted down 15) and the signed remainder under 8000h,
 * each negated around the shift the way the guest does (wrapping). */
static void split_long(psx_cpu *c, uint32_t value, uint32_t *high, uint32_t *low) {
    if ((int32_t)value >= 0) {
        c->cycles += 2;
        *high = (uint32_t)((int32_t)value >> 15);
        *low = value & 0x7FFFu;
    } else {
        c->cycles += 6;
        uint32_t w = 0u - value;
        *high = 0u - (uint32_t)((int32_t)w >> 15);
        *low = 0u - (w & 0x7FFFu);
    }
}

/* The high part's product scaled back up: shifted up 3 around a negation
 * for negative values, as the guest does (the two agree bit for bit). */
static uint32_t scale_high(psx_cpu *c, uint32_t value) {
    if ((int32_t)value >= 0) {
        c->cycles += 1;
        return value << 3;
    }
    c->cycles += 4;
    return 0u - ((0u - value) << 3);
}

/* The apply-matrix entry for a long vector: installs a0's rotation matrix,
 * splits the three long components at a1 into high and low 15-bit parts,
 * multiplies the highs with no fraction shift and the lows with the 12-bit
 * shift (both MVMVA over the IR vector, no translation), and stores the
 * recombined long results at a2, which is also the answer. */
void psx_libgte_apply_matrix_long(psx_cpu *c, uint32_t pc) {
    uint32_t mat = c->r[4], in = c->r[5], out = c->r[6];
    uint32_t high[3], low[3], top[3];
    c->cycles += 47;
    for (int i = 0; i < 5; i++) gte_write_ctrl(c, i, psx_lw(c, mat + (uint32_t)i * 4u, pc));
    for (int i = 0; i < 3; i++) {
        if (i) c->cycles += 2;
        split_long(c, psx_lw(c, in + (uint32_t)i * 4u, pc), &high[i], &low[i]);
    }
    c->cycles += 29;
    for (int i = 0; i < 3; i++) gte_write_data(c, 9 + i, high[i]);
    gte_command(c, 0x041E012u, pc);   /* MVMVA: rotation matrix, IR vector, no translation, no shift */
    for (int i = 0; i < 3; i++) top[i] = gte_read_data(c, 25 + i);
    for (int i = 0; i < 3; i++) gte_write_data(c, 9 + i, low[i]);
    gte_command(c, 0x049E012u, pc);   /* MVMVA: same, with the 12-bit fraction shift */
    for (int i = 0; i < 3; i++) {
        if (i) c->cycles += 2;
        top[i] = scale_high(c, top[i]);
    }
    c->cycles += 14;
    for (int i = 0; i < 3; i++)
        psx_sw(c, out + (uint32_t)i * 4u, gte_read_data(c, 25 + i) + top[i], pc);
    c->r[2] = out;
}

/* One angle's sine and cosine from the library's packed table: the entry at
 * |angle| masked to 12 bits holds sine in its low half and cosine in its
 * high half; a negative angle negates the sine. The charge depends on the
 * sign and on which of the builder's three lookups this is, so the caller
 * charges the two blocks around this fetch. */
static void trig_pair(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l, uint32_t angle,
                      uint32_t *sin_out, uint32_t *cos_out) {
    uint32_t index = ((int32_t)angle >= 0 ? angle : 0u - angle) & 0xFFFu;
    uint32_t word = psx_lw(c, l->trig_table + index * 4u, pc);
    uint32_t sine = (uint32_t)(int32_t)(int16_t)word;
    *sin_out = (int32_t)angle >= 0 ? sine : 0u - sine;
    *cos_out = (uint32_t)((int32_t)word >> 16);
}

void psx_libgte_sine_quadrant(psx_cpu *c, uint32_t pc, const psx_libgte_sine_layout *l) {
    int32_t angle = (int32_t)c->r[4];
    int32_t value;
    c->cycles += 3;
    if (angle < 2049) {
        c->cycles += 2;
        if (angle < 1025) {
            c->cycles += 9;
            value = psx_lh(c, l->sine_table + (uint32_t)(angle << 1), pc);
        } else {
            c->cycles += 12;
            value = psx_lh(c, l->sine_table + (uint32_t)((2048 - angle) << 1), pc);
        }
    } else {
        c->cycles += 3;
        if (angle < 3073) {
            c->cycles += 9;
            value = -(int32_t)psx_lh(c, l->sine_table + (uint32_t)(angle << 1) - 0x1000u, pc);
        } else {
            c->cycles += 12;
            value = -(int32_t)psx_lh(c, l->sine_table + (uint32_t)((4096 - angle) << 1), pc);
        }
    }
    c->cycles += 2;
    c->r[2] = (uint32_t)value;
}

void psx_libgte_cosine_quadrant(psx_cpu *c, uint32_t pc, const psx_libgte_sine_layout *l) {
    c->cycles += 2;
    uint32_t angle = c->r[4];
    if ((int32_t)angle < 0) {
        c->cycles += 1;
        angle = 0u - angle;
    }
    c->cycles += 4;
    angle &= 0x0FFFu;
    int32_t value;
    if ((int32_t)angle < 2049) {
        c->cycles += 2;
        if ((int32_t)angle < 1025) {
            c->cycles += 11;
            value = psx_lh(c, l->sine_table + (1024u - angle) * 2u, pc);
        } else {
            c->cycles += 10;
            value = -psx_lh(c, l->sine_table + (angle - 1024u) * 2u, pc);
        }
    } else {
        c->cycles += 3;
        if ((int32_t)angle < 3073) {
            c->cycles += 11;
            value = -psx_lh(c, l->sine_table + (3072u - angle) * 2u, pc);
        } else {
            c->cycles += 10;
            value = psx_lh(c, l->sine_table + (angle - 3072u) * 2u, pc);
        }
    }
    c->cycles += 2;
    c->r[2] = (uint32_t)value;
}

/* The rotation-matrix builder: three halfword angles at a0 become the nine
 * halfword elements at a1 (offsets 0..16), through the sines and cosines
 * from the layout's table and a fixed web of unsigned multiplies, each
 * product shifted down 12 (the negation ahead of that shift where the
 * guest negates). It answers a1. */
void psx_libgte_rot_matrix(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 8;
    c->r[2] = out;
    uint32_t a1st = psx_lh(c, angles, pc);
    if ((int32_t)a1st >= 0) c->cycles += 12; else c->cycles += 17;
    trig_pair(c, pc, l, a1st, &s1, &c1);
    c->cycles += 8;
    uint32_t a2nd = psx_lh(c, angles + 2u, pc);
    if ((int32_t)a2nd >= 0) c->cycles += 13; else c->cycles += 17;
    trig_pair(c, pc, l, a2nd, &s2, &c2);
    uint32_t ns2 = 0u - s2;
    c->cycles += 32;
    psx_sh(c, out + 4u, s2, pc);
    psx_sh(c, out + 10u, (uint32_t)((int32_t)(0u - (uint32_t)((uint64_t)c2 * s1)) >> 12), pc);
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    if ((int32_t)a3rd >= 0) c->cycles += 16; else c->cycles += 21;
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * c1) >> 12), pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    c->cycles += 177;
    psx_sh(c, out, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * c2) >> 12), pc);
    psx_sh(c, out + 2u, (uint32_t)((int32_t)(0u - (uint32_t)((uint64_t)s3 * c2)) >> 12), pc);
    uint32_t x = (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * ns2) >> 12);
    uint32_t t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s1) >> 12);
    psx_sh(c, out + 6u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * c1) >> 12) - t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c1) >> 12);
    psx_sh(c, out + 12u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * s1) >> 12) + t, pc);
    x = (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * ns2) >> 12);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s1) >> 12);
    psx_sh(c, out + 8u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * c1) >> 12) + t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c1) >> 12);
    psx_sh(c, out + 14u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * s1) >> 12) - t, pc);
}

/* The second rotation-matrix builder: the same table and product web with
 * the first angle in the middle role (its sine stands alone at offset 14),
 * so the elements combine differently: offset 14 is sin(first), offset 12
 * the negated cos(first)*sin(second), offset 16 cos(first)*cos(second),
 * and the rest through the third angle. It answers a1. */
void psx_libgte_rot_matrix_first(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 8;
    c->r[2] = out;
    uint32_t a1st = psx_lh(c, angles, pc);
    if ((int32_t)a1st >= 0) c->cycles += 12; else c->cycles += 17;
    trig_pair(c, pc, l, a1st, &s1, &c1);
    c->cycles += 8;
    uint32_t a2nd = psx_lh(c, angles + 2u, pc);
    if ((int32_t)a2nd >= 0) c->cycles += 12; else c->cycles += 17;
    trig_pair(c, pc, l, a2nd, &s2, &c2);
    c->cycles += 32;
    psx_sh(c, out + 14u, s1, pc);
    psx_sh(c, out + 12u, (uint32_t)((int32_t)(0u - (uint32_t)((uint64_t)c1 * s2)) >> 12), pc);
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    if ((int32_t)a3rd >= 0) c->cycles += 16; else c->cycles += 21;
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c1 * c2) >> 12), pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    c->cycles += 177;
    psx_sh(c, out + 8u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * c1) >> 12), pc);
    psx_sh(c, out + 2u, (uint32_t)((int32_t)(0u - (uint32_t)((uint64_t)s3 * c1)) >> 12), pc);
    uint32_t x = (uint32_t)((int32_t)(uint32_t)((uint64_t)s1 * s2) >> 12);
    uint32_t t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s3) >> 12);
    psx_sh(c, out, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * c2) >> 12) - t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c3) >> 12);
    psx_sh(c, out + 6u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * c2) >> 12) + t, pc);
    x = (uint32_t)((int32_t)(uint32_t)((uint64_t)s1 * c2) >> 12);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s3) >> 12);
    psx_sh(c, out + 4u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * s2) >> 12) + t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c3) >> 12);
    psx_sh(c, out + 10u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * s2) >> 12) - t, pc);
}

/* The third rotation-matrix builder: again the first angle in the middle
 * role, but its negated sine stands alone at offset 10, sin(second)*
 * cos(first) sits at offset 4, and the products combine in the third
 * order. It answers a1. */
void psx_libgte_rot_matrix_first_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 8;
    c->r[2] = out;
    uint32_t a1st = psx_lh(c, angles, pc);
    if ((int32_t)a1st >= 0) c->cycles += 13; else c->cycles += 17;
    trig_pair(c, pc, l, a1st, &s1, &c1);
    c->cycles += 8;
    uint32_t a2nd = psx_lh(c, angles + 2u, pc);
    if ((int32_t)a2nd >= 0) c->cycles += 12; else c->cycles += 17;
    trig_pair(c, pc, l, a2nd, &s2, &c2);
    c->cycles += 32;
    psx_sh(c, out + 10u, 0u - s1, pc);
    psx_sh(c, out + 4u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s2 * c1) >> 12), pc);
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    if ((int32_t)a3rd >= 0) c->cycles += 16; else c->cycles += 21;
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * c1) >> 12), pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    c->cycles += 177;
    psx_sh(c, out + 6u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s3 * c1) >> 12), pc);
    psx_sh(c, out + 8u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c3 * c1) >> 12), pc);
    uint32_t x = (uint32_t)((int32_t)(uint32_t)((uint64_t)s2 * s1) >> 12);
    uint32_t t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s3) >> 12);
    psx_sh(c, out, (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * c3) >> 12) + t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c3) >> 12);
    psx_sh(c, out + 2u, (0u - (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * s3) >> 12)) + t, pc);
    x = (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * s1) >> 12);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * c3) >> 12);
    psx_sh(c, out + 14u, (uint32_t)((int32_t)(uint32_t)((uint64_t)s2 * s3) >> 12) + t, pc);
    t = (uint32_t)((int32_t)(uint32_t)((uint64_t)x * s3) >> 12);
    psx_sh(c, out + 12u, (0u - (uint32_t)((int32_t)(uint32_t)((uint64_t)s2 * c3) >> 12)) + t, pc);
}

/* The first GTE rotation-matrix builder: the same packed table, but the
 * products run through four GPF commands (the two cos(second) products stay
 * on the CPU) and the nine elements go out as packed words. The second
 * angle is in the middle role: its negated sine stands alone at offset 12,
 * cos(second)*sin(first) at 14 and cos(second)*cos(first) at 16. The body
 * is one straight block, charged whole; it answers a1 and leaves the last
 * GPF's results in IR1..3 and MAC1..3, as the guest does. */
void psx_libgte_rot_matrix_gte_second_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 184;
    c->r[2] = out;
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    uint32_t pair = psx_lw(c, angles, pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    trig_pair(c, pc, l, (uint32_t)((int32_t)pair >> 16), &s2, &c2);
    trig_pair(c, pc, l, (uint32_t)(int32_t)(int16_t)pair, &s1, &c1);
    gte_write_data(c, 8, c1);
    gte_write_data(c, 9, s2);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s2, s3, c3) * c1 */
    uint32_t x1 = gte_read_data(c, 9), x2 = gte_read_data(c, 10), x3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s1);
    gte_write_data(c, 9, s2);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s2, s3, c3) * s1 */
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * c1) >> 12), pc);
    uint32_t y1 = gte_read_data(c, 9), y2 = gte_read_data(c, 10), y3 = gte_read_data(c, 11);
    gte_write_data(c, 8, c3);
    gte_write_data(c, 9, c2);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c2, s2*s1, s2*c1) * c3 */
    uint32_t z1 = gte_read_data(c, 9), z2 = gte_read_data(c, 10), z3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s3);
    gte_write_data(c, 9, c2);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    psx_sw(c, out + 12u, ((0u - s2) & 0xFFFFu)
           | ((uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * s1) >> 12) << 16), pc);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c2, s2*s1, s2*c1) * s3 */
    uint32_t w1 = gte_read_data(c, 9), w2 = gte_read_data(c, 10), w3 = gte_read_data(c, 11);
    psx_sw(c, out, (z1 & 0xFFFFu) | ((z2 - x2) << 16), pc);
    psx_sw(c, out + 4u, ((z3 + y2) & 0xFFFFu) | (w1 << 16), pc);
    psx_sw(c, out + 8u, ((w2 + x3) & 0xFFFFu) | ((w3 - y3) << 16), pc);
}

/* The second GTE rotation-matrix builder: the same fetch and four GPF runs
 * as its neighbour, but the results combine in the plain builder's web:
 * the second angle is again in the middle role, here with its sine alone
 * (positive) at offset 4, the negated cos(second)*sin(third) at offset 2
 * and the negated cos(second)*sin(first) at offset 10. One straight block,
 * charged whole; it answers a1. */
void psx_libgte_rot_matrix_gte_second(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 189;
    c->r[2] = out;
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    uint32_t pair = psx_lw(c, angles, pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    trig_pair(c, pc, l, (uint32_t)((int32_t)pair >> 16), &s2, &c2);
    trig_pair(c, pc, l, (uint32_t)(int32_t)(int16_t)pair, &s1, &c1);
    gte_write_data(c, 8, c1);
    gte_write_data(c, 9, s2);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s2, s3, c3) * c1 */
    uint32_t x1 = gte_read_data(c, 9), x2 = gte_read_data(c, 10), x3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s1);
    gte_write_data(c, 9, s2);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s2, s3, c3) * s1 */
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * c1) >> 12), pc);
    uint32_t y1 = gte_read_data(c, 9), y2 = gte_read_data(c, 10), y3 = gte_read_data(c, 11);
    gte_write_data(c, 8, c3);
    gte_write_data(c, 9, c2);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c2, s2*s1, s2*c1) * c3 */
    uint32_t z1 = gte_read_data(c, 9), z2 = gte_read_data(c, 10), z3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s3);
    gte_write_data(c, 9, c2);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c2, s2*s1, s2*c1) * s3 */
    uint32_t w1 = gte_read_data(c, 9), w2 = gte_read_data(c, 10), w3 = gte_read_data(c, 11);
    psx_sw(c, out + 4u, (s2 & 0xFFFFu) | ((z2 + x2) << 16), pc);
    psx_sw(c, out, (z1 & 0xFFFFu) | ((0u - w1) << 16), pc);
    psx_sw(c, out + 8u, ((x3 - w2) & 0xFFFFu)
           | ((0u - (uint32_t)((int32_t)(uint32_t)((uint64_t)c2 * s1) >> 12)) << 16), pc);
    psx_sw(c, out + 12u, ((y2 - z3) & 0xFFFFu) | ((y3 + w3) << 16), pc);
}

/* The third GTE rotation-matrix builder: the GPF twin of the third plain
 * builder. The first angle is in the middle role (its negated sine alone
 * at offset 10, sin(second)*cos(first) at offset 4); the first two GPF
 * runs take the first two angles in the opposite order to its neighbours,
 * and the two cos(first) products stay on the CPU. One straight block,
 * charged whole; it answers a1. */
void psx_libgte_rot_matrix_gte_first_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *l) {
    uint32_t angles = c->r[4], out = c->r[5];
    uint32_t s1, c1, s2, c2, s3, c3;
    c->cycles += 184;
    c->r[2] = out;
    uint32_t a3rd = psx_lh(c, angles + 4u, pc);
    uint32_t pair = psx_lw(c, angles, pc);
    trig_pair(c, pc, l, a3rd, &s3, &c3);
    trig_pair(c, pc, l, (uint32_t)((int32_t)pair >> 16), &s2, &c2);
    trig_pair(c, pc, l, (uint32_t)(int32_t)(int16_t)pair, &s1, &c1);
    gte_write_data(c, 8, c2);
    gte_write_data(c, 9, s1);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s1, s3, c3) * c2 */
    uint32_t x1 = gte_read_data(c, 9), x2 = gte_read_data(c, 10), x3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s2);
    gte_write_data(c, 9, s1);
    gte_write_data(c, 10, s3);
    gte_write_data(c, 11, c3);
    gte_command(c, 0x198003Du, pc);   /* GPF: (s1, s3, c3) * s2 */
    psx_sh(c, out + 16u, (uint32_t)((int32_t)(uint32_t)((uint64_t)c1 * c2) >> 12), pc);
    uint32_t y1 = gte_read_data(c, 9), y2 = gte_read_data(c, 10), y3 = gte_read_data(c, 11);
    gte_write_data(c, 8, c3);
    gte_write_data(c, 9, c1);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c1, s1*s2, s1*c2) * c3 */
    uint32_t z1 = gte_read_data(c, 9), z2 = gte_read_data(c, 10), z3 = gte_read_data(c, 11);
    gte_write_data(c, 8, s3);
    gte_write_data(c, 9, c1);
    gte_write_data(c, 10, y1);
    gte_write_data(c, 11, x1);
    gte_command(c, 0x198003Du, pc);   /* GPF: (c1, s1*s2, s1*c2) * s3 */
    uint32_t w1 = gte_read_data(c, 9), w2 = gte_read_data(c, 10), w3 = gte_read_data(c, 11);
    psx_sw(c, out + 8u, (z1 & 0xFFFFu) | ((0u - s1) << 16), pc);
    psx_sw(c, out, ((x3 + w2) & 0xFFFFu) | ((z2 - x2) << 16), pc);
    psx_sw(c, out + 4u, ((uint32_t)((int32_t)(uint32_t)((uint64_t)c1 * s2) >> 12) & 0xFFFFu)
           | (w1 << 16), pc);
    psx_sw(c, out + 12u, ((w3 - y3) & 0xFFFFu) | ((z3 + y2) << 16), pc);
}

/* The four-vertex rotate, translate and perspective entry: the packed
 * short vectors at a0, a1 and a2 go through RTPT, the GTE flags land
 * through the last stack pointer, and NCLIP decides the rest. A back face
 * (the clip result not positive) answers that result at once; otherwise
 * the three screen points go through the first three stack pointers, the
 * vector at a3 goes through RTPS, its screen point, IR0, the combined
 * flags and the AVSZ4 OTZ follow through the remaining pointers, and the
 * clip result is still the answer. */
void psx_libgte_rot_trans_pers4(psx_cpu *c, uint32_t pc) {
    uint32_t sp = c->r[29];
    c->cycles += 90;
    gte_write_data(c, 0, psx_lw(c, c->r[4], pc));
    gte_write_data(c, 1, psx_lw(c, c->r[4] + 4u, pc));
    gte_write_data(c, 2, psx_lw(c, c->r[5], pc));
    gte_write_data(c, 3, psx_lw(c, c->r[5] + 4u, pc));
    gte_write_data(c, 4, psx_lw(c, c->r[6], pc));
    gte_write_data(c, 5, psx_lw(c, c->r[6] + 4u, pc));
    gte_command(c, 0x0280030u, pc);   /* RTPT */
    uint32_t flags_at = psx_lw(c, sp + 40u, pc);
    uint32_t flags = gte_read_ctrl(c, 31);
    psx_sw(c, flags_at, flags, pc);
    gte_command(c, 0x1400006u, pc);   /* NCLIP */
    uint32_t sxy0_at = psx_lw(c, sp + 16u, pc);
    uint32_t sxy1_at = psx_lw(c, sp + 20u, pc);
    uint32_t sxy2_at = psx_lw(c, sp + 24u, pc);
    c->r[2] = gte_read_data(c, 24);
    if ((int32_t)c->r[2] <= 0) {
        c->cycles += 4;
        return;
    }
    c->cycles += 70;
    psx_sw(c, sxy0_at, gte_read_data(c, 12), pc);
    psx_sw(c, sxy1_at, gte_read_data(c, 13), pc);
    psx_sw(c, sxy2_at, gte_read_data(c, 14), pc);
    gte_write_data(c, 0, psx_lw(c, c->r[7], pc));
    gte_write_data(c, 1, psx_lw(c, c->r[7] + 4u, pc));
    gte_command(c, 0x0180001u, pc);   /* RTPS */
    psx_sw(c, psx_lw(c, sp + 28u, pc), gte_read_data(c, 14), pc);
    flags |= gte_read_ctrl(c, 31);
    psx_sw(c, psx_lw(c, sp + 32u, pc), gte_read_data(c, 8), pc);
    psx_sw(c, psx_lw(c, sp + 40u, pc), flags, pc);
    gte_command(c, 0x168002Eu, pc);   /* AVSZ4 */
    psx_sw(c, psx_lw(c, sp + 36u, pc), gte_read_data(c, 7), pc);
    c->cycles += 2;
}

/* One guarded division: the divide runs, then the compiler's two break
 * checks (a zero divisor, then INT_MIN / -1), charged as the guest's
 * blocks charge them. */
static void div_checked(psx_cpu *c, uint32_t num, uint32_t den, uint32_t zero_pc, uint32_t ovf_pc) {
    psx_div(c, num, den);
    if (den == 0) {
        c->cycles += 1;
        psx_break(c, zero_pc, 0x1C00u);
    }
    c->cycles += 3;
    if (den == 0xFFFFFFFFu) {
        c->cycles += 2;
        if (num == 0x80000000u) {
            c->cycles += 1;
            psx_break(c, ovf_pc, 0x1800u);
        }
    }
}

/* The arctangent of a0/a1 in 4096ths of a turn: signs are taken off both
 * arguments, the smaller-over-larger ratio is scaled by 1024 through a
 * guarded divide (down first when the numerator would overflow the
 * shift), the layout's halfword table turns the ratio into the first
 * quadrant's angle (1024 minus it on the reciprocal side), and the signs
 * fold it back into its quadrant. Both zero answers 0. */
void psx_libgte_arctan(psx_cpu *c, uint32_t pc, const psx_libgte_atan_layout *l) {
    uint32_t x = c->r[4], y = c->r[5], neg_y = 0, neg_x = 0, v1;
    c->cycles += 3;
    if ((int32_t)y < 0) { c->cycles += 2; neg_y = 1; y = 0u - y; }
    c->cycles += 2;
    if ((int32_t)x < 0) { c->cycles += 2; neg_x = 1; x = 0u - x; }
    c->cycles += 2;
    if (y == 0) {
        c->cycles += 2;
        if (x == 0) { c->cycles += 2; c->r[2] = 0; return; }
        c->cycles += 1;
    }
    c->cycles += 2;
    if ((int32_t)x < (int32_t)y) {
        uint32_t q;
        c->cycles += 3;
        if (x & 0x7FE00000u) {
            c->cycles += 38;
            div_checked(c, x, (uint32_t)((int32_t)y >> 10), pc + 0x58u, pc + 0x70u);
            c->cycles += 3;
        } else {
            c->cycles += 39;
            div_checked(c, x << 10, y, pc + 0x90u, pc + 0xA8u);
            c->cycles += 2;
        }
        q = c->lo;
        c->cycles += 9;
        v1 = psx_lh(c, l->atan_table + (q << 1), pc);
    } else {
        uint32_t q;
        c->cycles += 3;
        if (y & 0x7FE00000u) {
            c->cycles += 38;
            div_checked(c, y, (uint32_t)((int32_t)x >> 10), pc + 0xE0u, pc + 0xF8u);
            c->cycles += 3;
        } else {
            c->cycles += 39;
            div_checked(c, y << 10, x, pc + 0x118u, pc + 0x130u);
            c->cycles += 2;
        }
        q = c->lo;
        c->cycles += 9;
        v1 = 1024u - psx_lh(c, l->atan_table + (q << 1), pc);
    }
    c->cycles += 2;
    if (neg_y) { c->cycles += 1; v1 = 2048u - v1; }
    c->cycles += 2;
    if (neg_x) { c->cycles += 2; v1 = 0u - v1; }
    c->r[2] = v1;
    c->cycles += 2;
}

/* The subdivision leaf: build one six-word ordering-table packet at a0
 * from the words at +16 in the context at a1 and in the four vertex
 * structures t0..t3, link it at the head word a1+20 points to (the old
 * head, marked as five following words, becomes the packet's first word),
 * and leave a0 past the packet. The answer register is untouched. */
void psx_libgte_subdiv_packet(psx_cpu *c, uint32_t pc) {
    uint32_t packet = c->r[4], context = c->r[5];
    c->cycles += 56;
    uint32_t w0 = psx_lw(c, context + 16u, pc);
    uint32_t w1 = psx_lw(c, c->r[8] + 16u, pc);
    uint32_t w2 = psx_lw(c, c->r[9] + 16u, pc);
    uint32_t w3 = psx_lw(c, c->r[10] + 16u, pc);
    uint32_t w4 = psx_lw(c, c->r[11] + 16u, pc);
    psx_sw(c, packet + 4u, w0, pc);
    psx_sw(c, packet + 8u, w1, pc);
    psx_sw(c, packet + 12u, w2, pc);
    psx_sw(c, packet + 16u, w3, pc);
    psx_sw(c, packet + 20u, w4, pc);
    uint32_t head = psx_lw(c, context + 20u, pc);
    uint32_t old = psx_lw(c, head, pc);
    psx_sw(c, head, packet & 0xFFFFFFu, pc);
    psx_sw(c, packet, old | 0x05000000u, pc);
    c->r[4] = packet + 24u;
}

/* One level of the quad subdivision: the frame is the work area at a3
 * (five vertex structures of 24 bytes, the four source pointers at +120
 * and the saved return address at +136); depth and entry_ra travel with
 * the recursion as the guest's registers do. */
static void subdiv_level(psx_cpu *c, uint32_t pc, uint32_t frame, uint32_t depth, uint32_t entry_ra) {
    uint32_t context = c->r[5];
    uint32_t vert[4], z[4];
    int i;
    c->cycles += 45;
    for (i = 0; i < 4; i++) vert[i] = psx_lw(c, frame + 120u + 4u * (uint32_t)i, pc);
    uint32_t half_h = (uint32_t)((int32_t)gte_read_ctrl(c, 26) >> 1);
    for (i = 0; i < 4; i++) z[i] = psx_lw(c, vert[i] + 20u, pc);
    for (i = 0; i < 4; i++) {
        if (z[i] >= half_h) break;
        if (i < 3) c->cycles += 2;
    }
    if (i == 4) { c->cycles += 3; c->r[2] = c->r[4]; return; }
    c->cycles += 38;
    int32_t ofx = (int32_t)gte_read_ctrl(c, 24) >> 16;
    uint32_t half_w = psx_lw(c, context + 4u, pc) >> 1;
    uint32_t half_ht = psx_lw(c, context + 8u, pc) >> 1;
    int32_t sx[4], sy[4];
    for (i = 0; i < 4; i++) sx[i] = (int32_t)psx_lh(c, vert[i] + 16u, pc);
    int32_t bound = (int32_t)((uint32_t)ofx + half_w);
    for (i = 0; i < 4; i++) {
        if (!(bound < sx[i])) break;
        if (i < 3) c->cycles += 2;
    }
    if (i == 4) { c->cycles += 3; c->r[2] = c->r[4]; return; }
    c->cycles += 4;
    bound = (int32_t)((uint32_t)ofx - half_w);
    for (i = 0; i < 4; i++) {
        if (!(sx[i] < bound)) break;
        if (i < 3) c->cycles += 2;
    }
    if (i == 4) { c->cycles += 3; c->r[2] = c->r[4]; return; }
    c->cycles += 26;
    int32_t ofy = (int32_t)gte_read_ctrl(c, 25) >> 16;
    for (i = 0; i < 4; i++) sy[i] = (int32_t)psx_lh(c, vert[i] + 18u, pc);
    bound = (int32_t)((uint32_t)ofy + half_ht);
    for (i = 0; i < 4; i++) {
        if (!(bound < sy[i])) break;
        if (i < 3) c->cycles += 2;
    }
    if (i == 4) { c->cycles += 3; c->r[2] = c->r[4]; return; }
    c->cycles += 4;
    bound = (int32_t)((uint32_t)ofy - half_ht);
    for (i = 0; i < 4; i++) {
        if (!(sy[i] < bound)) break;
        if (i < 3) c->cycles += 2;
    }
    if (i == 4) { c->cycles += 3; c->r[2] = c->r[4]; return; }
    c->cycles += 279;
    /* The five midpoints: M01 at +0, M02 at +24, M31 at +48, M32 at +72
     * and the centre at +96, each the component-wise average of two
     * vertices, transformed in two RTPT runs part-way through. */
    int32_t p[4][3], m[5][3];
    for (i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) p[i][j] = (int32_t)psx_lh(c, vert[i] + 2u * (uint32_t)j, pc);
    for (i = 0; i < 2; i++)
        for (int j = 0; j < 3; j++) {
            m[i][j] = (p[0][j] + p[1 + i][j]) >> 1;
            psx_sh(c, frame + 24u * (uint32_t)i + 2u * (uint32_t)j, (uint32_t)m[i][j], pc);
        }
    gte_write_data(c, 0, psx_lw(c, frame, pc));
    gte_write_data(c, 1, psx_lw(c, frame + 4u, pc));
    gte_write_data(c, 2, psx_lw(c, frame + 24u, pc));
    gte_write_data(c, 3, psx_lw(c, frame + 28u, pc));
    gte_command(c, 0x0280030u, pc);   /* RTPT on M01, M02 and V2 as left */
    for (int j = 0; j < 3; j++) p[3][j] = (int32_t)psx_lh(c, vert[3] + 2u * (uint32_t)j, pc);
    for (int j = 0; j < 3; j++) {
        m[3][j] = (p[3][j] + p[2][j]) >> 1;
        psx_sh(c, frame + 72u + 2u * (uint32_t)j, (uint32_t)m[3][j], pc);
    }
    for (int j = 0; j < 3; j++) p[1][j] = (int32_t)psx_lh(c, vert[1] + 2u * (uint32_t)j, pc);
    for (int j = 0; j < 3; j++) {
        m[2][j] = (p[3][j] + p[1][j]) >> 1;
        psx_sh(c, frame + 48u + 2u * (uint32_t)j, (uint32_t)m[2][j], pc);
    }
    for (int j = 0; j < 3; j++) {
        m[4][j] = (m[0][j] + m[3][j]) >> 1;
        psx_sh(c, frame + 96u + 2u * (uint32_t)j, (uint32_t)m[4][j], pc);
    }
    psx_sw(c, frame + 16u, gte_read_data(c, 12), pc);
    psx_sw(c, frame + 40u, gte_read_data(c, 13), pc);
    psx_sw(c, frame + 20u, gte_read_data(c, 17), pc);
    psx_sw(c, frame + 44u, gte_read_data(c, 18), pc);
    gte_write_data(c, 0, psx_lw(c, frame + 48u, pc));
    gte_write_data(c, 1, psx_lw(c, frame + 52u, pc));
    gte_write_data(c, 2, psx_lw(c, frame + 72u, pc));
    gte_write_data(c, 3, psx_lw(c, frame + 76u, pc));
    gte_write_data(c, 4, psx_lw(c, frame + 96u, pc));
    gte_write_data(c, 5, psx_lw(c, frame + 100u, pc));
    gte_command(c, 0x0280030u, pc);   /* RTPT on M31, M32 and the centre */
    depth += 1u;
    if (psx_lw(c, context, pc) == depth) {
        c->cycles += 17;
        psx_sw(c, frame + 64u, gte_read_data(c, 12), pc);
        psx_sw(c, frame + 88u, gte_read_data(c, 13), pc);
        psx_sw(c, frame + 112u, gte_read_data(c, 14), pc);
        static const uint8_t leaf[4][4] = {{0, 0, 24, 96}, {1, 48, 0, 96},
                                           {2, 24, 72, 96}, {3, 72, 48, 96}};
        for (i = 0; i < 4; i++) {
            if (i) c->cycles += 10;
            c->r[8] = vert[leaf[i][0]];
            c->r[9] = frame + leaf[i][1];
            c->r[10] = frame + leaf[i][2];
            c->r[11] = frame + leaf[i][3];
            psx_libgte_subdiv_packet(c, pc);
        }
        c->cycles += 4;
    } else {
        uint32_t child = frame + 140u;
        static const uint8_t sub[4][3] = {{0, 24, 96}, {48, 0, 96}, {24, 72, 96}, {72, 48, 96}};
        static const uint32_t rets[4] = {0x390u, 0x3B8u, 0x3E0u, 0x408u};
        c->cycles += 33;
        psx_sw(c, child + 136u, entry_ra, pc);
        psx_sw(c, child + 120u, vert[0], pc);
        psx_sw(c, child + 124u, frame + sub[0][0], pc);
        psx_sw(c, child + 128u, frame + sub[0][1], pc);
        psx_sw(c, child + 132u, frame + sub[0][2], pc);
        psx_sw(c, frame + 64u, gte_read_data(c, 12), pc);
        psx_sw(c, frame + 88u, gte_read_data(c, 13), pc);
        psx_sw(c, frame + 112u, gte_read_data(c, 14), pc);
        psx_sw(c, frame + 68u, gte_read_data(c, 17), pc);
        psx_sw(c, frame + 92u, gte_read_data(c, 18), pc);
        psx_sw(c, frame + 116u, gte_read_data(c, 19), pc);
        subdiv_level(c, pc, child, depth, pc + rets[0]);
        for (i = 1; i < 4; i++) {
            c->cycles += 18;
            psx_sw(c, child + 120u, vert[i], pc);
            psx_sw(c, child + 124u, frame + sub[i][0], pc);
            psx_sw(c, child + 128u, frame + sub[i][1], pc);
            psx_sw(c, child + 132u, frame + sub[i][2], pc);
            subdiv_level(c, pc, child, depth, pc + rets[i]);
        }
        c->cycles += 7;
    }
    c->cycles += 3;
    c->r[2] = c->r[4];
}

/* The quad subdivision: unless the four vertices a3's pointer table names
 * are all nearer than half the projection plane or all outside one side
 * of the screen bounds in a1, split the quad at its edge midpoints and
 * centre and either emit four packets (at the depth a1's first word
 * names) or recurse on the four sub-quads in the next 140-byte frame of
 * the work area. It answers the packet cursor a0, advanced past whatever
 * was emitted. */
void psx_libgte_subdiv_quad(psx_cpu *c, uint32_t pc) {
    subdiv_level(c, pc, c->r[7], c->r[6], c->r[31]);
}

/* The transform-and-subdivide entry: the four vectors at a0..a3 are
 * copied (unaligned) into the work structure the fourth stack argument
 * names, transformed by the layout's four-vertex entry with the screen
 * points landing in the structures, and for a front face the depths
 * follow through the layout's FIFO reader, the third stack argument and
 * the word the first stack argument points to become the context's head
 * pointer and context word, and the layout's subdivision emits from the
 * packet cursor the second stack argument names. It answers the cursor,
 * advanced past whatever was emitted (or as given, for a back face). */
void psx_libgte_subdiv_transform(psx_cpu *c, uint32_t pc, const psx_libgte_subdiv_layout *l) {
    uint32_t in[4] = {c->r[4], c->r[5], c->r[6], c->r[7]};
    c->cycles += 170;
    c->r[29] -= 80u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 64u, c->r[16], pc);
    uint32_t work = psx_lw(c, sp + 108u, pc);
    psx_sw(c, sp + 68u, c->r[17], pc);
    uint32_t cursor = psx_lw(c, sp + 100u, pc);
    psx_sw(c, sp + 76u, c->r[31], pc);
    psx_sw(c, sp + 72u, c->r[18], pc);
    int i;
    for (i = 0; i < 4; i++)
        psx_sw(c, work + 240u + 4u * (uint32_t)i, work + 24u + 24u * (uint32_t)i, pc);
    for (i = 0; i < 4; i++) {
        uint32_t dst = work + 24u + 24u * (uint32_t)i;
        uint32_t w0 = psx_lwr(c, in[i], psx_lwl(c, in[i] + 3u, 0, pc), pc);
        uint32_t w1 = psx_lwr(c, in[i] + 4u, psx_lwl(c, in[i] + 7u, 0, pc), pc);
        psx_swl(c, dst + 3u, w0, pc);
        psx_swr(c, dst, w0, pc);
        psx_swl(c, dst + 7u, w1, pc);
        psx_swr(c, dst + 4u, w1, pc);
    }
    c->r[4] = work + 24u;
    c->r[5] = work + 48u;
    c->r[6] = work + 72u;
    c->r[7] = work + 96u;
    psx_sw(c, sp + 16u, work + 40u, pc);
    psx_sw(c, sp + 20u, work + 64u, pc);
    psx_sw(c, sp + 24u, work + 88u, pc);
    psx_sw(c, sp + 28u, work + 112u, pc);
    psx_sw(c, sp + 32u, sp + 48u, pc);
    psx_sw(c, sp + 36u, sp + 52u, pc);
    psx_sw(c, sp + 40u, sp + 56u, pc);
    psx_call(c, l->transform4, pc);
    c->cycles += 2;
    if ((int32_t)c->r[2] > 0) {
        c->cycles += 4;
        c->r[4] = work + 44u;
        c->r[5] = work + 68u;
        c->r[6] = work + 92u;
        c->r[7] = work + 116u;
        psx_call(c, l->store_depths, pc);
        c->cycles += 33;
        psx_sw(c, work + 20u, psx_lw(c, sp + 104u, pc), pc);
        uint32_t src = psx_lw(c, sp + 96u, pc);
        uint32_t w = psx_lwr(c, src, psx_lwl(c, src + 3u, 0, pc), pc);
        psx_swl(c, work + 19u, w, pc);
        psx_swr(c, work + 16u, w, pc);
        c->r[4] = cursor;
        c->r[5] = work;
        c->r[6] = 0;
        c->r[7] = work + 120u;
        psx_call(c, l->subdiv, pc);
        c->cycles += 1;
        cursor = c->r[2];
    }
    c->cycles += 23;
    c->r[2] = cursor;
    c->r[31] = psx_lw(c, sp + 76u, pc);
    c->r[18] = psx_lw(c, sp + 72u, pc);
    c->r[17] = psx_lw(c, sp + 68u, pc);
    c->r[16] = psx_lw(c, sp + 64u, pc);
    c->r[29] += 80u;
}

/* The geometry init: parks the return address in the layout's word, runs the
 * guest helper (the library's own set-up, still guest code), enables COP2 in
 * the COP0 status register, and loads the default geometry state: ZSF3 341,
 * ZSF4 256, H 1000, DQA -4194, DQB 1400000h and both offsets zero. It
 * answers the new status register. */
void psx_libgte_init_geom(psx_cpu *c, uint32_t pc, const psx_libgte_init_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    c->cycles += 5;
    psx_sw(c, l->return_word, saved_ra, pc);
    psx_call(c, l->helper, pc);
    c->cycles += 32;
    saved_ra = psx_lw(c, l->return_word, pc);
    uint32_t status = psx_mfc0(c, 12, pc) | 0x40000000u;   /* CU2 */
    psx_mtc0(c, 12, status, pc);
    gte_write_ctrl(c, 29, 341u);
    gte_write_ctrl(c, 30, 256u);
    gte_write_ctrl(c, 26, 1000u);
    gte_write_ctrl(c, 27, 0xFFFFEF9Eu);   /* -4194 */
    gte_write_ctrl(c, 28, 0x01400000u);
    gte_write_ctrl(c, 24, 0u);
    gte_write_ctrl(c, 25, 0u);
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = status;
}

/* The one-vertex rotate, translate and perspective entry: the packed short
 * vector at a0 goes into V0, RTPS runs, and the new screen point (SXY2), the
 * interpolation factor (IR0) and the GTE flags land at a1, a2 and a3. It
 * answers the projected depth (SZ3) shifted down 2. */
void psx_libgte_rot_trans_pers(psx_cpu *c, uint32_t pc) {
    uint32_t in = c->r[4], sxy = c->r[5], ir0 = c->r[6], flag = c->r[7];
    c->cycles += 36;
    gte_write_data(c, 0, psx_lw(c, in, pc));
    gte_write_data(c, 1, psx_lw(c, in + 4u, pc));
    gte_command(c, 0x0180001u, pc);   /* RTPS */
    psx_sw(c, sxy, gte_read_data(c, 14), pc);
    psx_sw(c, ir0, gte_read_data(c, 8), pc);
    uint32_t flags = gte_read_ctrl(c, 31);
    uint32_t depth = gte_read_data(c, 19);
    psx_sw(c, flag, flags, pc);
    c->r[2] = (uint32_t)((int32_t)depth >> 2);
}

/* The matrix getter: GTE control registers 0..7 (the rotation matrix's five
 * packed words and the translation vector) copied to the structure at a0. */
void psx_libgte_get_matrix(psx_cpu *c, uint32_t pc) {
    uint32_t at = c->r[4];
    c->cycles += 26;
    for (int i = 0; i < 8; i++) psx_sw(c, at + (uint32_t)i * 4u, gte_read_ctrl(c, i), pc);
}

/* The apply-matrix entry with the matrix given: the five packed words at a0
 * are installed as the rotation matrix, the packed short vector at a1 is
 * multiplied by it with no translation (MVMVA, 12-bit fraction shift), and
 * the saturated results land as halfwords at a2, which is also the answer. */
void psx_libgte_apply_matrix_short(psx_cpu *c, uint32_t pc) {
    uint32_t mat = c->r[4], in = c->r[5], out = c->r[6];
    c->cycles += 61;
    for (int i = 0; i < 5; i++) gte_write_ctrl(c, i, psx_lw(c, mat + (uint32_t)i * 4u, pc));
    gte_write_data(c, 0, psx_lw(c, in, pc));
    gte_write_data(c, 1, psx_lw(c, in + 4u, pc));
    gte_command(c, 0x0486012u, pc);   /* MVMVA: rotation matrix, V0, no translation, shift 12 */
    for (int i = 0; i < 3; i++) psx_sh(c, out + (uint32_t)i * 2u, gte_read_data(c, 9 + i), pc);
    c->r[2] = out;
}

/* The depth-range setup: from three scalars (a0, a1, a2) it derives the two
 * depth-queue coefficients and installs them through the DQA and DQB
 * setters. When a1 - a0 is under 100 (signed) it does nothing. Otherwise,
 * with d = a1 - a0: DQB takes ((a1 << 12) / d) << 12 and DQA takes
 * (((-a0 * a1) / d << 8) / a2) clamped to -32768..32767, the divisions
 * truncating and guarded the way the guest's compiler guards them. */
void psx_libgte_set_depth_range(psx_cpu *c, uint32_t pc, const psx_libgte_depth_range_layout *l) {
    uint32_t first = c->r[4], second = c->r[5], third = c->r[6];
    c->cycles += 8;
    c->r[29] -= 24u;
    uint32_t diff = second - first;
    c->r[2] = (int32_t)diff < 100 ? 1u : 0u;
    psx_sw(c, c->r[29] + 20u, c->r[31], pc);
    psx_sw(c, c->r[29] + 16u, c->r[16], pc);
    if ((int32_t)diff >= 100) {
        c->cycles += 51;
        uint32_t prod = (uint32_t)((int64_t)(int32_t)(0u - first) * (int32_t)second);
        div_checked(c, prod, diff, pc + 0x38u, pc + 0x50u);
        c->cycles += 41;
        uint32_t q1 = c->lo;
        div_checked(c, second << 12, diff, pc + 0x6Cu, pc + 0x84u);
        c->cycles += 41;
        uint32_t q2 = c->lo;
        div_checked(c, q1 << 8, third, pc + 0xA0u, pc + 0xB8u);
        c->cycles += 4;
        uint32_t q3 = c->lo;
        c->r[16] = q2 << 12;
        if ((int32_t)q3 < -32768) {
            c->cycles += 1;
            q3 = 0xFFFF8000u;
        }
        c->cycles += 4;
        c->r[2] = 32767 < (int32_t)q3 ? 1u : 0u;
        if (c->r[2]) {
            c->cycles += 1;
            q3 = 32767u;
        }
        c->cycles += 2;
        c->r[4] = q3;
        psx_call(c, l->set_depth_a, pc);
        c->cycles += 2;
        c->r[4] = c->r[16];
        psx_call(c, l->set_depth_b, pc);
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, c->r[29] + 20u, pc);
    c->r[16] = psx_lw(c, c->r[29] + 16u, pc);
    c->r[29] += 24u;
}

/* The depth-queue coefficient setters: the argument straight into the GTE
 * control register (27 for DQA, 28 for DQB), three cycles each. */
void psx_libgte_set_depth_a(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 3;
    gte_write_ctrl(c, 27, c->r[4]);
}

void psx_libgte_set_depth_b(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 3;
    gte_write_ctrl(c, 28, c->r[4]);
}

/* The depth FIFO reader: SZ0..SZ3 stored to the four argument pointers. */
void psx_libgte_store_depths(psx_cpu *c, uint32_t pc) {
    c->cycles += 10;
    for (int i = 0; i < 4; i++) psx_sw(c, c->r[4 + i], gte_read_data(c, 16 + i), pc);
}

/* The apply-matrix entry, long form: the packed short vector at a0 goes into
 * V0 and is multiplied by the rotation matrix with the translation vector
 * added (MVMVA with the 12-bit fraction shift). The three MAC results land
 * as words at a1 and the GTE flags at a2; it answers the flags. */
void psx_libgte_apply_rot_trans(psx_cpu *c, uint32_t pc) {
    uint32_t in = c->r[4], out = c->r[5], flag = c->r[6];
    c->cycles += 29;
    gte_write_data(c, 0, psx_lw(c, in, pc));
    gte_write_data(c, 1, psx_lw(c, in + 4u, pc));
    gte_command(c, 0x0480012u, pc);   /* MVMVA: rotation matrix, V0, translation, shift 12 */
    psx_sw(c, out, gte_read_data(c, 25), pc);
    psx_sw(c, out + 4u, gte_read_data(c, 26), pc);
    psx_sw(c, out + 8u, gte_read_data(c, 27), pc);
    uint32_t flags = gte_read_ctrl(c, 31);
    psx_sw(c, flag, flags, pc);
    c->r[2] = flags;
}
