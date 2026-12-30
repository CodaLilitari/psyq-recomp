/* psyq-recomp runtime: PSY-Q's libgte in C (psyq.h): sines and roots, matrices, and settings of the GTE.
 *
 * The library was called from outside, with every number there is or with millions of vectors and matrices, and these are the
 * rules that give the same (tests/test_psyq.py). It has tables of sines, arctangents and roots. Here they are calculated: by
 * which formula, and rounded which way, was found by trying until all results were the library's. What the GTE's registers and
 * commands do is in psx-spx, "GTE Registers" and after.
 *
 * The library is that of Mortal Kombat: Special Forces (SLUS_008.24). In another version some things may be different that no
 * game should ask for, such as the root of a negative number.
 */
#include <string.h>

#include "port.h"
#include "psyq.h"

enum { ONE = 4096, TURN = 4096, QUARTER = TURN / 4 };

/* ---- angles ----------------------------------------------------------------------------------------------------------- */

static int16_t sines[QUARTER + 1];                      /* of a quarter of a turn, to the nearest whole number */
static int16_t arctangents[1024 + 1];                   /* of 0 to 1, in 1024ths */

/* Goes around a quarter of the circle in half steps. No number comes nearer than 0.0005 to where it would be rounded the other
 * way, so it does not matter how exactly a machine calculates. */
static void make_tables(void) {
    const double step = 3.14159265358979323846 / TURN;
    const double c = 1 - step * step / 2 * (1 - step * step / 12), s = step * (1 - step * step / 6 * (1 - step * step / 20));
    double cosine = 1, sine = 0;
    int ratio = 0;
    for (int half = 0; half <= 2 * QUARTER; half++) {
        if (half % 2 == 0) sines[half / 2] = (int16_t)(ONE * sine + 0.5);
        /* The nearest angle, but of a ratio that is 3/8 larger: the ratio that somebody looks up has been cut off. */
        else for (; ratio <= 1024 && 1024 * sine > (ratio + 0.375) * cosine; ratio++) arctangents[ratio] = (int16_t)(half / 2);
        double next = cosine * c - sine * s;
        sine = cosine * s + sine * c;
        cosine = next;
    }
}

int32_t psyq_rsin(int32_t angle) {
    if (!sines[QUARTER]) make_tables();
    int32_t a = angle & (TURN - 1), in_half = a & (2 * QUARTER - 1);
    int32_t sine = sines[in_half <= QUARTER ? in_half : 2 * QUARTER - in_half];
    return a < 2 * QUARTER ? sine : -sine;
}

int32_t psyq_rcos(int32_t angle) { return psyq_rsin((int32_t)((uint32_t)angle + QUARTER)); }

int32_t psyq_ratan2(int32_t y, int32_t x) {
    enum { LARGE = 1 << 21 };                           /* from here on it has no room for 10 bits more */
    int32_t across = x < 0 ? -x : x, up = y < 0 ? -y : y;
    int32_t less = across <= up ? across : up, more = across <= up ? up : across;
    if (!more) return 0;
    if (!sines[QUARTER]) make_tables();
    int32_t angle = arctangents[less < LARGE ? less * 1024 / more : less / (more / 1024)];
    if (across <= up) angle = QUARTER - angle;
    if (x < 0) angle = 2 * QUARTER - angle;
    return y < 0 ? -angle : angle;
}

/* ---- roots ------------------------------------------------------------------------------------------------------------ */

static int32_t whole_root(uint32_t of) {
    uint32_t root = 0;
    for (uint32_t bit = 1u << 15; bit; bit >>= 1)
        if ((root | bit) * (root | bit) <= of) root |= bit;
    return (int32_t)root;
}

/* 4096 times the root of n / 64, cut off. The library has a table of these from 64 on. What a negative number gets out of it
 * are sines, so that table seems to lie in front of this one. */
static int32_t root_of_64ths(int32_t n) { return n < 0 ? psyq_rsin(n + 976) : whole_root((uint32_t)n << 18); }

/* A number, moved by a power of 4 to where it is 64 to 255. The GTE counts the zeros in front of it, or the ones if it is
 * negative. */
static int32_t in_64ths(int32_t of, int zeros) {
    return zeros <= 24 ? of >> (24 - zeros) : (int32_t)((uint32_t)of << (zeros - 24));
}

static int leading_zeros(int32_t of) {
    gte_set(GTE_LZCS, (uint32_t)of);
    return (int)gte_get(GTE_LZCR);
}

int32_t psyq_square_root0(int32_t of) {
    int zeros = leading_zeros(of);
    if (zeros == 32) return 0;
    zeros &= ~1;
    return root_of_64ths(in_64ths(of, zeros)) << (15 - zeros / 2) >> 12;
}

int32_t psyq_square_root12(int32_t of) {
    int zeros = leading_zeros(of);
    if (zeros == 32) return 0;
    zeros &= ~1;
    int32_t root = root_of_64ths(in_64ths(of, zeros));
    return zeros <= 18 ? root << (9 - zeros / 2) : root >> (zeros / 2 - 9);
}

/* ---- vectors ---------------------------------------------------------------------------------------------------------- */

static void set_ir(int32_t x, int32_t y, int32_t z) {
    gte_set(GTE_IR1, (uint32_t)x);
    gte_set(GTE_IR2, (uint32_t)y);
    gte_set(GTE_IR3, (uint32_t)z);
}

static void get_mac(int32_t to[3]) {
    for (int i = 0; i < 3; i++) to[i] = (int32_t)gte_get(GTE_MAC1 + i);
}

/* Multiplies a vector with one over its length, which comes from the square of the length as a root does. */
static int32_t normalize(int32_t x, int32_t y, int32_t z, int32_t result[3]) {
    int32_t squares[3];
    set_ir(x, y, z);
    gte_do(GTE_SQR_UNSHIFTED);
    get_mac(squares);
    uint32_t square = (uint32_t)squares[0] + (uint32_t)squares[1] + (uint32_t)squares[2];
    int zeros = leading_zeros((int32_t)square) & ~1;
    uint32_t n = zeros <= 24 ? square >> (24 - zeros) : square << (zeros - 24);
    gte_set(GTE_IR0, (uint32_t)(n ? whole_root((1u << 30) / n) : root_of_64ths(202)));      /* for 0 any number would do */
    set_ir(x, y, z);
    gte_do(GTE_GPF_UNSHIFTED);
    get_mac(result);
    for (int i = 0; n && i < 3; i++) result[i] >>= 15 - zeros / 2;
    return (int32_t)square;
}

int32_t psyq_vector_normal(const psyq_vector *v, psyq_vector *result) {
    int32_t r[3], square = normalize(v->x, v->y, v->z, r);
    memcpy(result, r, sizeof r);
    return square;
}

int32_t psyq_vector_normal_s(const psyq_vector *v, int16_t result[3]) {
    int32_t r[3], square = normalize(v->x, v->y, v->z, r);
    for (int i = 0; i < 3; i++) result[i] = (int16_t)r[i];
    return square;
}

int32_t psyq_vector_normal_ss(const int16_t v[3], int16_t result[3]) {
    int32_t r[3], square = normalize(v[0], v[1], v[2], r);
    for (int i = 0; i < 3; i++) result[i] = (int16_t)r[i];
    return square;
}

/* ---- rotations by angles ---------------------------------------------------------------------------------------------- */

static int32_t mul(int32_t a, int32_t b) { return a * b >> 12; }

typedef struct turns { int32_t s1, c1, s2, c2, s3, c3; } turns;         /* sines and cosines about x, y and z */

static turns turns_of(const int16_t angles[3]) {
    return (turns){psyq_rsin(angles[0]), psyq_rcos(angles[0]), psyq_rsin(angles[1]), psyq_rcos(angles[1]),
                   psyq_rsin(angles[2]), psyq_rcos(angles[2])};
}

static void put(psyq_matrix *to, const int32_t m[9]) {
    for (int i = 0; i < 9; i++) to->m[i / 3][i % 3] = (int16_t)m[i];
}

/* It matters where a minus stands, since a product is cut off downwards. */
static void rotate_xyz(turns t, psyq_matrix *result) {
    int32_t a = mul(-t.s2, t.c3), b = mul(-t.s2, t.s3);
    put(result, (const int32_t[9]){
        mul(t.c2, t.c3), mul(-t.c2, t.s3), t.s2,
        mul(t.c1, t.s3) - mul(a, t.s1), mul(t.c1, t.c3) + mul(b, t.s1), mul(-t.c2, t.s1),
        mul(t.s1, t.s3) + mul(a, t.c1), mul(t.s1, t.c3) - mul(b, t.c1), mul(t.c1, t.c2)});
}

void psyq_rot_matrix(const int16_t angles[3], psyq_matrix *result) { rotate_xyz(turns_of(angles), result); }

/* For the earlier matrix API a quarter turn has 1024 samples, endpoints
 * included. The two complementary angles then add up to 1023. Negative
 * angles first use their magnitude, then reverse the sine. */
static int32_t quarter_sine(int32_t angle, int cosine) {
    uint32_t phase = angle < 0 ? 0u - (uint32_t)angle : (uint32_t)angle;
    if (cosine) phase += QUARTER;
    int32_t offset = (int32_t)(phase & (QUARTER - 1));
    int32_t value = psyq_rsin(phase & QUARTER ? QUARTER - 1 - offset : offset);
    return ((phase & (QUARTER * 2)) != 0) != (!cosine && angle < 0) ? -value : value;
}

static turns early_turns(const int16_t v[3]) {
    return (turns){quarter_sine(v[0], 0), quarter_sine(v[0], 1), quarter_sine(v[1], 0), quarter_sine(v[1], 1),
                   quarter_sine(v[2], 0), quarter_sine(v[2], 1)};
}

void psyq_rot_matrix_1023(const int16_t angles[3], psyq_matrix *result) { rotate_xyz(early_turns(angles), result); }

void psyq_rot_matrix_zyx_1023(const int16_t angles[3], psyq_matrix *result) {
    turns t = early_turns(angles);
    int32_t a = mul(t.s2, t.s1), b = mul(t.s2, t.c1);
    put(result, (const int32_t[9]){
        mul(t.c2, t.c3), mul(a, t.c3) - mul(t.c1, t.s3), mul(b, t.c3) + mul(t.s1, t.s3),
        mul(t.c2, t.s3), mul(a, t.s3) + mul(t.c1, t.c3), mul(b, t.s3) - mul(t.s1, t.c3),
        -t.s2, mul(t.c2, t.s1), mul(t.c1, t.c2)});
}

void psyq_rot_axis_1023(int axis, int32_t angle, psyq_matrix *m) {
    if ((unsigned)axis > 2) return;
    int32_t s = quarter_sine(angle, 0), c = quarter_sine(angle, 1);
    int a = (axis + 1) % 3, b = (axis + 2) % 3;
    for (int j = 0; j < 3; ++j) {
        int32_t u = m->m[a][j], v = m->m[b][j];
        m->m[a][j] = (int16_t)((u * c - v * s) >> 12);
        m->m[b][j] = (int16_t)((u * s + v * c) >> 12);
    }
}

static void scale_axes(psyq_matrix *m, const psyq_vector *scale, int local) {
    int32_t factors[3] = {scale->x, scale->y, scale->z};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        uint32_t product = (uint32_t)m->m[i][j] * (uint32_t)factors[local ? j : i];
        m->m[i][j] = (int16_t)(product >> 12);
        /* The ninth entry is written as a signed word, including any overflow. */
        if (i == 2 && j == 2) m->pad = (int16_t)((int32_t)product >> 28);
    }
}

void psyq_scale_matrix(psyq_matrix *m, const psyq_vector *scale) { scale_axes(m, scale, 0); }
void psyq_scale_matrix_local(psyq_matrix *m, const psyq_vector *scale) { scale_axes(m, scale, 1); }

void psyq_rot_matrix_yxz(const int16_t angles[3], psyq_matrix *result) {
    turns t = turns_of(angles);
    int32_t a = mul(t.s1, t.s2), b = mul(t.s1, t.c2);
    put(result, (const int32_t[9]){
        mul(t.c2, t.c3) + mul(a, t.s3), mul(a, t.c3) - mul(t.c2, t.s3), mul(t.c1, t.s2),
        mul(t.c1, t.s3), mul(t.c1, t.c3), -t.s1,
        mul(b, t.s3) - mul(t.s2, t.c3), mul(t.s2, t.s3) + mul(b, t.c3), mul(t.c1, t.c2)});
}

void psyq_rot_matrix_zxy(const int16_t angles[3], psyq_matrix *result) {
    turns t = turns_of(angles);
    int32_t a = mul(t.s1, t.s2), b = mul(t.s1, t.c2);
    put(result, (const int32_t[9]){
        mul(t.c2, t.c3) - mul(a, t.s3), mul(-t.c1, t.s3), mul(t.s2, t.c3) + mul(b, t.s3),
        mul(t.c2, t.s3) + mul(a, t.c3), mul(t.c1, t.c3), mul(t.s2, t.s3) - mul(b, t.c3),
        mul(-t.c1, t.s2), t.s1, mul(t.c1, t.c2)});
}

/* The same for three numbers at once, by the GTE, whose registers show it afterwards */
static void mul_all(int32_t by, int32_t x, int32_t y, int32_t z, int32_t to[3]) {
    gte_set(GTE_IR0, (uint32_t)by);
    set_ir(x, y, z);
    gte_do(GTE_GPF);
    get_mac(to);
}

void psyq_rot_matrix_gte(const int16_t angles[3], psyq_matrix *result) {
    turns t = turns_of(angles);
    int32_t c1[3], s1[3], c3[3], s3[3];
    mul_all(t.c1, t.s2, t.s3, t.c3, c1);
    mul_all(t.s1, t.s2, t.s3, t.c3, s1);
    mul_all(t.c3, t.c2, s1[0], c1[0], c3);
    mul_all(t.s3, t.c2, s1[0], c1[0], s3);
    put(result, (const int32_t[9]){
        c3[0], -s3[0], t.s2,
        c1[1] + c3[1], c1[2] - s3[1], -mul(t.c2, t.s1),
        s1[1] - c3[2], s1[2] + s3[2], mul(t.c1, t.c2)});
}

void psyq_rot_matrix_zyx_gte(const int16_t angles[3], psyq_matrix *result) {
    turns t = turns_of(angles);
    int32_t c1[3], s1[3], c3[3], s3[3];
    mul_all(t.c1, t.s2, t.s3, t.c3, c1);
    mul_all(t.s1, t.s2, t.s3, t.c3, s1);
    mul_all(t.c3, t.c2, s1[0], c1[0], c3);
    mul_all(t.s3, t.c2, s1[0], c1[0], s3);
    put(result, (const int32_t[9]){
        c3[0], c3[1] - c1[1], s1[1] + c3[2],
        s3[0], c1[2] + s3[1], s3[2] - s1[2],
        -t.s2, mul(t.c2, t.s1), mul(t.c1, t.c2)});
}

void psyq_rot_matrix_yxz_gte(const int16_t angles[3], psyq_matrix *result) {
    turns t = turns_of(angles);
    int32_t c2[3], s2[3], c3[3], s3[3];
    mul_all(t.c2, t.s1, t.s3, t.c3, c2);
    mul_all(t.s2, t.s1, t.s3, t.c3, s2);
    mul_all(t.c3, t.c1, s2[0], c2[0], c3);
    mul_all(t.s3, t.c1, s2[0], c2[0], s3);
    put(result, (const int32_t[9]){
        c2[2] + s3[1], c3[1] - c2[1], mul(t.c1, t.s2),
        s3[0], c3[0], -t.s1,
        s3[2] - s2[2], s2[1] + c3[2], mul(t.c1, t.c2)});
}

/* ---- the GTE's matrices ----------------------------------------------------------------------------------------------- */

enum { ROTATION = 0, ITS_VECTOR_0 = 0, ITS_IR = 3, AND_TRANSLATION = 0, ALONE = 3 };                      /* for GTE_MVMVA */

static uint32_t two(int16_t low, int16_t high) { return (uint16_t)low | (uint32_t)(uint16_t)high << 16; }

static void set_vector_0(int16_t x, int16_t y, int16_t z) {
    gte_set(GTE_VXY0, two(x, y));
    gte_set(GTE_VZ0, (uint32_t)(int32_t)z);
}

static void get_ir(int16_t to[3]) {
    for (int i = 0; i < 3; i++) to[i] = (int16_t)gte_get(GTE_IR1 + i);
}

/* Rotation, lighting and color use the same packed layout. */
static void set_matrix(int base, const psyq_matrix *m) {
    gte_set_control(base,     two(m->m[0][0], m->m[0][1]));
    gte_set_control(base + 1, two(m->m[0][2], m->m[1][0]));
    gte_set_control(base + 2, two(m->m[1][1], m->m[1][2]));
    gte_set_control(base + 3, two(m->m[2][0], m->m[2][1]));
    gte_set_control(base + 4, two(m->m[2][2], m->pad));
}

void psyq_set_rot_matrix(const psyq_matrix *m) { set_matrix(GTE_RT11_12, m); }
void psyq_set_light_matrix(const psyq_matrix *m) { set_matrix(GTE_L11_12, m); }
void psyq_set_color_matrix(const psyq_matrix *m) { set_matrix(GTE_LR1_2, m); }

static void set_rgb(int base, int32_t r, int32_t g, int32_t b) {
    gte_set_control(base,     (uint32_t)r << 4);
    gte_set_control(base + 1, (uint32_t)g << 4);
    gte_set_control(base + 2, (uint32_t)b << 4);
}

void psyq_set_back_color(int32_t r, int32_t g, int32_t b) { set_rgb(GTE_RBK, r, g, b); }
void psyq_set_far_color(int32_t r, int32_t g, int32_t b) { set_rgb(GTE_RFC, r, g, b); }

void psyq_get_geom_offset(int32_t *x, int32_t *y) {
    *x = (int32_t)gte_get_control(GTE_OFX) >> 16;
    *y = (int32_t)gte_get_control(GTE_OFY) >> 16;
}

void psyq_transpose_matrix(const psyq_matrix *m, psyq_matrix *result) {
    /* Columns are read in succession. With the same input and output the
     * upper triangle has already been overwritten when it is read. */
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) result->m[i][j] = m->m[j][i];
}

void psyq_trans_matrix(psyq_matrix *m, const psyq_vector *v) {
    m->t[0] = v->x;
    m->t[1] = v->y;
    m->t[2] = v->z;
}

void psyq_set_trans_matrix(const psyq_matrix *m) {
    for (int i = 0; i < 3; i++) gte_set_control(GTE_TRX + i, (uint32_t)m->t[i]);
}

void psyq_read_rot_matrix(psyq_matrix *result) {
    uint32_t words[8];
    for (int i = 0; i < 8; i++) words[i] = gte_get_control(GTE_RT11_12 + i);
    memcpy(result, words, sizeof words);
}

void psyq_push_matrix(psyq_matrix_stack *stack) {
    if (stack->bytes >= sizeof stack->matrix || stack->bytes % sizeof(psyq_matrix)) return;
    psyq_read_rot_matrix(&stack->matrix[stack->bytes / sizeof(psyq_matrix)]);
    stack->bytes += sizeof(psyq_matrix);
}

void psyq_pop_matrix(psyq_matrix_stack *stack) {
    if (!stack->bytes || stack->bytes > sizeof stack->matrix || stack->bytes % sizeof(psyq_matrix)) return;
    stack->bytes -= sizeof(psyq_matrix);
    const psyq_matrix *m = &stack->matrix[stack->bytes / sizeof(psyq_matrix)];
    psyq_set_rot_matrix(m);
    psyq_set_trans_matrix(m);
}

/* The product of a and b is a applied to each column of b. */
static void product(const psyq_matrix *a, const psyq_matrix *b, psyq_matrix *result) {
    int16_t columns[3][3];
    psyq_set_rot_matrix(a);
    for (int i = 0; i < 3; i++) {
        set_vector_0(b->m[0][i], b->m[1][i], b->m[2][i]);
        gte_do(GTE_MVMVA(1, ROTATION, ITS_VECTOR_0, ALONE, 0));
        get_ir(columns[i]);
    }
    for (int i = 0; i < 9; i++) result->m[i / 3][i % 3] = columns[i % 3][i / 3];
    result->pad = columns[2][2] < 0 ? -1 : 0;           /* the last element is written as a whole word */
}

void psyq_mul_matrix0(const psyq_matrix *a, const psyq_matrix *b, psyq_matrix *result) { product(a, b, result); }
void psyq_mul_matrix(psyq_matrix *a, const psyq_matrix *b) { product(a, b, a); }
void psyq_mul_matrix2(const psyq_matrix *a, psyq_matrix *b) { product(a, b, b); }

void psyq_apply_matrix(const psyq_matrix *m, const int16_t v[3], psyq_vector *result) {
    int32_t output[3];
    psyq_set_rot_matrix(m);
    set_vector_0(v[0], v[1], v[2]);
    gte_do(GTE_MVMVA(1, ROTATION, ITS_VECTOR_0, ALONE, 0));
    get_mac(output);
    memcpy(result, output, sizeof output);
}

void psyq_apply_matrix_sv(const psyq_matrix *m, const int16_t v[3], int16_t result[3]) {
    psyq_set_rot_matrix(m);
    set_vector_0(v[0], v[1], v[2]);
    gte_do(GTE_MVMVA(1, ROTATION, ITS_VECTOR_0, ALONE, 0));
    get_ir(result);
}

/* The GTE's vectors have 16 bits a number, so the upper and the lower 15 bits go one after the other. */
void psyq_apply_matrix_lv(const psyq_matrix *m, const psyq_vector *v, psyq_vector *result) {
    enum { PART = 1 << 15 };
    int32_t upper[3], lower[3];
    psyq_set_rot_matrix(m);
    set_ir(v->x / PART, v->y / PART, v->z / PART);
    gte_do(GTE_MVMVA(0, ROTATION, ITS_IR, ALONE, 0));
    get_mac(upper);
    set_ir(v->x % PART, v->y % PART, v->z % PART);
    gte_do(GTE_MVMVA(1, ROTATION, ITS_IR, ALONE, 0));
    get_mac(lower);
    result->x = upper[0] * (PART >> 12) + lower[0];
    result->y = upper[1] * (PART >> 12) + lower[1];
    result->z = upper[2] * (PART >> 12) + lower[2];
}

/* ---- the picture ------------------------------------------------------------------------------------------------------ */

void psyq_set_geom_offset(int32_t x, int32_t y) {
    gte_set_control(GTE_OFX, (uint32_t)x << 16);
    gte_set_control(GTE_OFY, (uint32_t)y << 16);
}

void psyq_set_geom_screen(int32_t distance) { gte_set_control(GTE_H, (uint32_t)distance); }

/* The library also asks the BIOS for its table of functions and has the instruction cache emptied. In an old console it mends the
 * handler of interrupts there, for the GTE's sake (psx-spx, "BIOS Patches"). Here is nothing to mend, but whoever compares the
 * calls that a game makes should find these. */
void psyq_init_geom(void) {
    enum { COP2_ENABLED = 1 << 30 };                    /* CU2 of SR: psx-spx, "COP0 - Exception Handling" */
    psyq_enter_critical_section();
    port_cpu->r[9] = 0x56;                              /* GetC0Table */
    psx_call(port_cpu, 0xB0, 0);
    port_cpu->r[9] = 0x44;                              /* FlushCache */
    psx_call(port_cpu, 0xA0, 0);
    psyq_exit_critical_section();
    psx_mtc0(port_cpu, COP0_SR, psx_mfc0(port_cpu, COP0_SR, 0) | COP2_ENABLED, 0);
    gte_set_control(GTE_ZSF3, ONE / 4 / 3);             /* a quarter of the mean depth of three points */
    gte_set_control(GTE_ZSF4, ONE / 4 / 4);             /* and of four */
    psyq_set_geom_offset(0, 0);
    psyq_set_geom_screen(1000);
    gte_set_control(GTE_DQA, (uint32_t)-4194);          /* fog from a fifth of the greatest depth to all of it */
    gte_set_control(GTE_DQB, 5 * ONE / 4 * ONE);
}

/* The GTE makes depth_cue = DQA * distance / depth + DQB, with 4096 for all fog. */
/* With a fixed 5:1 ratio there is one intercept. Unlike NearFar these
 * two variants divide toward zero, then write the low 16 bits of DQA. */
static void one_plane_fog(int32_t depth, uint32_t factor, int32_t distance) {
    if (!distance) return;
    int32_t numerator = (int32_t)(0u - (uint32_t)depth * factor);
    gte_set_control(GTE_DQA, (uint32_t)((int64_t)numerator / distance));
    gte_set_control(GTE_DQB, 5 * ONE / 4 * ONE);
}

void psyq_set_fog_far(int32_t depth, int32_t distance) { one_plane_fog(depth, 64, distance); }
void psyq_set_fog_near(int32_t depth, int32_t distance) { one_plane_fog(depth, 320, distance); }

void psyq_set_fog_near_far(int32_t begins, int32_t full, int32_t distance) {
    int32_t deep = full - begins;
    if (deep < 100 || !distance) return;
    int64_t slope = (int64_t)(-begins * full / deep * 256) / distance;
    gte_set_control(GTE_DQA, (uint32_t)(slope < INT16_MIN ? INT16_MIN : slope > INT16_MAX ? INT16_MAX : (int32_t)slope));
    gte_set_control(GTE_DQB, (uint32_t)(full * 4096 / deep * 4096));
}

int32_t psyq_rot_trans_pers(const int16_t v[3], uint32_t *place, int32_t *depth_cue, int32_t *flags) {
    set_vector_0(v[0], v[1], v[2]);
    gte_do(GTE_RTPS);
    *place = gte_get(GTE_SXY2);
    *depth_cue = (int32_t)gte_get(GTE_IR0);
    *flags = (int32_t)gte_get_control(GTE_FLAG);
    return (int32_t)(gte_get(GTE_SZ3) >> 2);
}

void psyq_rot_trans(const int16_t v[3], psyq_vector *result, int32_t *flags) {
    int32_t r[3];
    set_vector_0(v[0], v[1], v[2]);
    gte_do(GTE_MVMVA(1, ROTATION, ITS_VECTOR_0, AND_TRANSLATION, 0));
    get_mac(r);
    memcpy(result, r, sizeof r);
    *flags = (int32_t)gte_get_control(GTE_FLAG);
}

/* ---- a surface in pieces ---------------------------------------------------------------------------------------------- */

typedef struct corner { int16_t at[3]; uint32_t place; int32_t depth; } corner;
typedef struct drawing { uint32_t color, *packet, *order; int32_t nearest, left, right, top, bottom; } drawing;

static void load(int vector, const corner *c) {
    gte_set(GTE_VXY0 + 2 * vector, two(c->at[0], c->at[1]));
    gte_set(GTE_VZ0 + 2 * vector, (uint32_t)(int32_t)c->at[2]);
}

static void get_place(corner *c, int which) {
    c->place = gte_get(GTE_SXY0 + which);
    c->depth = (int32_t)gte_get(GTE_SZ1 + which);
}

static corner between(const corner *a, const corner *b) {
    corner c = {{0}, 0, 0};
    for (int i = 0; i < 3; i++) c.at[i] = (int16_t)((a->at[i] + b->at[i]) >> 1);
    return c;
}

/* All corners are too near, or all are on the same side of the picture. */
static int is_hidden(const drawing *to, const corner *const corners[4]) {
    int near = 0, left = 0, right = 0, above = 0, below = 0;
    for (int i = 0; i < 4; i++) {
        int32_t x = (int16_t)corners[i]->place, y = (int16_t)(corners[i]->place >> 16);
        near += corners[i]->depth < to->nearest;
        left += x < to->left;
        right += x > to->right;
        above += y < to->top;
        below += y > to->bottom;
    }
    return near == 4 || left == 4 || right == 4 || above == 4 || below == 4;
}

/* Cuts a surface into four. Each of them begins with a corner of the whole and ends in its middle. */
static void divide(drawing *to, const corner *const corners[4], int32_t times) {
    const corner *a = corners[0], *b = corners[1], *c = corners[2], *d = corners[3];
    if (is_hidden(to, corners)) return;
    corner ab = between(a, b), ac = between(a, c), bd = between(b, d), cd = between(c, d), middle = between(&ab, &cd);
    load(0, &ab), load(1, &ac);
    gte_do(GTE_RTPT);
    get_place(&ab, 0), get_place(&ac, 1);
    load(0, &bd), load(1, &cd), load(2, &middle);
    gte_do(GTE_RTPT);
    get_place(&bd, 0), get_place(&cd, 1), get_place(&middle, 2);
    const corner *const parts[4][4] = {{a, &ab, &ac, &middle}, {b, &bd, &ab, &middle},
                                       {c, &ac, &cd, &middle}, {d, &cd, &bd, &middle}};
    for (int i = 0; i < 4; i++) {
        if (times > 1) { divide(to, parts[i], times - 1); continue; }
        uint32_t packet[6] = {*to->order | 5u << 24, to->color};                /* The last one is drawn first. */
        for (int k = 0; k < 4; k++) packet[2 + k] = parts[i][k]->place;
        memcpy(to->packet, packet, sizeof packet);
        *to->order = ADDRESS(to->packet) & 0xFFFFFF;
        to->packet += 6;
    }
}

uint32_t *psyq_divide_f4(const int16_t *const corners[4], uint32_t color, uint32_t *packets, uint32_t *order, int32_t times,
                         int32_t width, int32_t height) {
    int32_t x = (int32_t)gte_get_control(GTE_OFX) >> 16, y = (int32_t)gte_get_control(GTE_OFY) >> 16;
    int32_t nearest = (int32_t)gte_get_control(GTE_H) / 2;
    drawing to = {color, packets, order, nearest, x - width / 2, x + width / 2, y - height / 2, y + height / 2};
    corner whole[4];
    memset(whole, 0, sizeof whole);
    for (int i = 0; i < 4; i++) memcpy(whole[i].at, corners[i], sizeof whole[i].at);
    for (int i = 0; i < 3; i++) load(i, &whole[i]);
    gte_do(GTE_RTPT);
    for (int i = 0; i < 3; i++) get_place(&whole[i], i);
    gte_do(GTE_NCLIP);
    if ((int32_t)gte_get(GTE_MAC0) <= 0) return packets;                            /* seen from behind */
    load(0, &whole[3]);
    gte_do(GTE_RTPS);
    get_place(&whole[3], 2);
    gte_do(GTE_AVSZ4);                                  /* the mean depth: the library leaves it there and does not use it */
    if (times > 0) divide(&to, (const corner *const[4]){&whole[0], &whole[1], &whole[2], &whole[3]}, times);
    return to.packet;
}
