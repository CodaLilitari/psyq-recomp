/* What the library functions in C (runtime/psyq.h) give for whole ranges of numbers, and for millions of vectors and matrices.
 *
 *     psyq_probe NAME            a checksum of all that NAME gives and leaves in the GTE
 *     psyq_probe numbers         or vectors, or start: some of what they give, to read
 *     psyq_probe frame ...       one frame of a movie, unpacked
 *
 * test_psyq.py knows the checksums. They are those of the library itself: this program printed them when it was built with
 * -DANOTHER_LIBRARY and linked, instead of runtime/psyq_*.c, with functions of the same names that call the recompiled libraries
 * of a game (SLUS_008.24). So calls that stop the library, such as a division by 0, are left out here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port.h"
#include "psyq.h"

#ifdef ANOTHER_LIBRARY
void library_begin(void);
#else
/* As much of the runtime as the functions need */
uint8_t psx_ram[PSX_RAM_MAX_SIZE], psx_scratchpad[PSX_SCRATCH_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
uint64_t psx_next_event;
static psx_cpu cpu;

static void library_begin(void) { port_cpu = &cpu; }
void psx_events(psx_cpu *c, uint32_t pc) { (void)c, (void)pc; }
void psx_stop(int kind, uint32_t pc, const char *text, ...) { (void)kind, (void)pc; puts(text); exit(1); }
uint32_t psx_function_owner(uint32_t address) { return address; }
void psx_overlay_is_loaded(const char *name) { (void)name; }
uint32_t psx_mfc0(psx_cpu *c, int number, uint32_t pc) { (void)pc; return c->cop0[number]; }
void psx_mtc0(psx_cpu *c, int number, uint32_t value, uint32_t pc) { (void)pc; c->cop0[number] = value; }
static int trace_pads;
void psx_call(psx_cpu *c, uint32_t address, uint32_t pc) {
    (void)pc;
    uint32_t op = c->r[9];
    printf("BIOS function %02X:%02X", address, op);
    if (trace_pads) {
        int count = op == 0x12 ? 4 : op == 0x4e ? 3 : op == 0x15 ? 2 : (op == 0x5b || op == 0x4a || op == 0x50);
        for (int i = 0; i < count; ++i) printf(" %x", c->r[4 + i]);
        /* The firmware is free to use the argument registers. */
        for (int i = 4; i < 8; ++i) c->r[i] = 0xaaaaaaaa;
        c->r[2] = 0x100 + op;
    }
    putchar('\n');
}
void psx_syscall(psx_cpu *c, uint32_t pc) {
    (void)pc;
    printf("system call %u\n", c->r[4]);
    c->r[2] = (c->cop0[COP0_SR] & 0x401) == 0x401;
    c->cop0[COP0_SR] = c->r[4] == 1 ? c->cop0[COP0_SR] & ~0x401u : c->cop0[COP0_SR] | 0x401u;
}
#endif

/* ---- numbers to try, always the same ones, and a checksum ------------------------------------------------------------- */

static uint64_t chance = 0x9E3779B97F4A7C15u, sum = 0xCBF29CE484222325u;

/* One at a time: which argument of a call a compiler works out first is its own business. */
static uint32_t any(void) {
    chance ^= chance << 13;
    chance ^= chance >> 7;
    chance ^= chance << 17;
    return (uint32_t)(chance >> 16);
}
/* Small ones as often as large ones, of either sign */
static int32_t any_size(void) {
    int32_t number = (int32_t)any();
    return number >> any() % 32;
}
static void any_sizes(int32_t to[], int count) {
    for (int i = 0; i < count; i++) to[i] = any_size();
}

static void add(uint32_t word) { sum = (sum ^ word) * 0x100000001B3u; }
static void add_all(const void *from, size_t bytes) {
    uint32_t word;
    for (size_t i = 0; i < bytes; i += 4) {
        memcpy(&word, (const uint8_t *)from + i, 4);
        add(word);
    }
}
static void add_gte(void) {
    for (int i = 0; i < 32; i++) add(gte_get(i));
    for (int i = 0; i < 32; i++) add(gte_get_control(i));
}

static void fill(void *to, size_t bytes) {
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t word = any();
        memcpy((uint8_t *)to + i, &word, 4);
    }
}
/* A matrix of any numbers, or, every other time, of such as turns have */
static psyq_matrix any_matrix(void) {
    psyq_matrix m;
    fill(&m, sizeof m);
    if (any() & 1)
        for (int i = 0; i < 9; i++) m.m[i / 3][i % 3] = (int16_t)(m.m[i / 3][i % 3] % 4097);
    return m;
}
static void any_gte(void) {
    for (int i = 0; i < 28; i++) gte_set(i == 15 ? 0 : i, any());
    for (int i = 0; i < 31; i++) gte_set_control(i, i >= 5 && i < 8 ? (uint32_t)any_size() : any());
}

/* ---- what is asked for ------------------------------------------------------------------------------------------------ */

static void of_every_angle(int32_t function(int32_t)) {
    for (int32_t a = -70000; a <= 70000; a++) add((uint32_t)function(a));
}

/* All numbers of up to 24 bits, and every 251st of the others */
static void of_every_number(int32_t function(int32_t)) {
    for (uint32_t n = 0; n < 1u << 24; n++) add((uint32_t)function((int32_t)n));
    for (uint64_t n = 1u << 24; n < 1ull << 32; n += 251) {
        add((uint32_t)function((int32_t)(uint32_t)n));
        add(gte_get(GTE_LZCR));
    }
}

static void of_points(void) {
    for (int32_t y = -900; y <= 900; y += 3)
        for (int32_t x = -1024; x <= 1024; x++) add((uint32_t)psyq_ratan2(y, x));
    for (int i = 0; i < 3000000; i++) {
        int32_t y = any_size(), x = any_size();
        if (i % 4 == 0) x = y + x % 9;
        if ((y || x != INT32_MIN) && (x || y != INT32_MIN)) add((uint32_t)psyq_ratan2(y, x));
    }
}

static void of_vectors(int which) {
    psyq_vector v = {0, 0, 0, 0}, l = v;
    int16_t s[4] = {0, 0, 0, 0}, r[4] = {0, 0, 0, 0};
    any_gte();
    for (int i = 0; i < 700000; i++) {
        int shift = 16 + i % 16;
        for (int k = 0; k < 3; k++) s[k] = (int16_t)((int32_t)any() >> shift);
        if ((int64_t)s[0] * s[0] + (int64_t)s[1] * s[1] + (int64_t)s[2] * s[2] > INT32_MAX) continue;
        v.x = s[0], v.y = s[1], v.z = s[2];
        if (which == 0) add((uint32_t)psyq_vector_normal(&v, &l));
        if (which == 1) add((uint32_t)psyq_vector_normal_s(&v, r));
        if (which == 2) add((uint32_t)psyq_vector_normal_ss(s, r));
        add_all(&l, sizeof l);
        add_all(r, sizeof r);
        add_gte();
    }
}

static void of_angles(void function(const int16_t[3], psyq_matrix *)) {
    any_gte();
    for (int i = 0; i < 700000; i++) {
        int16_t angles[4];
        psyq_matrix m = {{{0}}, 0, {0}};
        fill(angles, sizeof angles);
        if (i % 4 == 0) angles[i / 4 % 3] = (int16_t)(angles[i / 4 % 3] & ~1023);         /* a multiple of a quarter */
        function(angles, &m);
        add_all(&m, sizeof m);
        add_gte();
    }
}

static void of_matrices(int which) {
    any_gte();
    for (int i = 0; i < 700000; i++) {
        psyq_matrix a = any_matrix(), b = any_matrix(), r = {{{0}}, 0, {0}};
        psyq_vector v = {0, 0, 0, 0}, l = v;
        int16_t s[4], t[4] = {0, 0, 0, 0};
        any_sizes(&v.x, 3);
        fill(s, sizeof s);
        if (which == 0) psyq_mul_matrix0(&a, &b, &r);
        if (which == 1) psyq_mul_matrix(&a, &b);
        if (which == 2) psyq_mul_matrix2(&a, &b);
        if (which == 3) psyq_apply_matrix_sv(&a, s, t);
        if (which == 4) psyq_apply_matrix_lv(&a, &v, &l);
        add_all(&a, sizeof a), add_all(&b, sizeof b), add_all(&r, sizeof r), add_all(&l, sizeof l), add_all(t, sizeof t);
        add_gte();
    }
}

static void of_settings(void) {
    for (int i = 0; i < 300000; i++) {
        psyq_matrix m, r = {{{0}}, 0, {0}};
        psyq_vector l = {0, 0, 0, 0};
        int16_t s[4];
        uint32_t place = 0;
        int32_t cue = 0, flags = 0, lens[3];
        any_sizes(lens, 3);
        fill(&m, sizeof m);
        fill(s, sizeof s);
        any_gte();
        psyq_read_rot_matrix(&r);
        if (i % 4) psyq_set_rot_matrix(&m);
        if (i % 3) psyq_set_trans_matrix(&m);
        psyq_set_geom_offset(lens[0], lens[1]);
        psyq_set_geom_screen(lens[2] & 0x7FFF);
        add((uint32_t)psyq_rot_trans_pers(s, &place, &cue, &flags));
        add(place), add((uint32_t)cue), add((uint32_t)flags);
        add_gte();
        psyq_rot_trans(s, &l, &flags);
        add((uint32_t)flags);
        add_all(&l, sizeof l), add_all(&r, sizeof r);
        add_gte();
    }
}

static void of_fog(void) {
    for (int i = 0; i < 1000000; i++) {
        int32_t n[3];                                   /* where it begins, where it is full, and how far the screen is */
        any_sizes(n, 3);
        if (i % 2) n[0] &= 0xFFFF, n[1] &= 0xFFFF, n[2] = 1 + (n[2] & 0xFFF);
        if (!n[2] || n[2] == -1) continue;
        psyq_set_fog_near_far(n[0], n[1], n[2]);
        add(gte_get_control(GTE_DQA)), add(gte_get_control(GTE_DQB));
    }
}

static void of_packets(void) {
    static void (*const heads[])(void *) = {psyq_set_poly_f4, psyq_set_poly_ft3, psyq_set_poly_ft4, psyq_set_poly_g4,
                                            psyq_set_line_f2, psyq_set_line_f3, psyq_set_line_g2};
    uint32_t packet[16];
    int32_t n[10];
    psyq_rect area;
    for (int i = 0; i < 300000; i++) {
        fill(packet, sizeof packet);
        if (i < 700) heads[i % 7](packet), add_all(packet, sizeof packet);
        psyq_set_semi_trans(packet, i % 3 - 1);
        add_all(packet, sizeof packet);
        any_sizes(n, 10);
        area = (psyq_rect){(int16_t)n[0], (int16_t)n[1], (int16_t)n[2], (int16_t)n[3]};
        const int16_t offset[2] = {area.x, area.y};
        psyq_set_draw_area(packet, &area);
        psyq_set_draw_offset(packet + 4, offset);
        psyq_set_draw_tpage(packet + 8, i % 3, i % 2, (uint32_t)n[4]);
        add_all(packet, sizeof packet);
        add(psyq_get_tpage(n[5], n[6], n[7], n[8]));
        add(psyq_get_clut(n[8], n[9]));
    }
}

static int32_t up_to_400(void) { return (int32_t)(any() % 800) - 400; }

/* Surfaces near the eye, turned any way, some of them bent */
static void of_surfaces(void) {
    uint32_t *order = (uint32_t *)(void *)(psx_ram + 0x150000), *packets = order + 1;
    for (int i = 0; i < 40000; i++) {
        psyq_matrix m;
        int16_t angles[4], points[4][3];
        const int16_t *const corners[4] = {points[0], points[1], points[2], points[3]};
        any_gte();
        fill(angles, sizeof angles);
        psyq_rot_matrix(angles, &m);
        for (int k = 0; k < 3; k++) {
            int32_t from = up_to_400(), across = up_to_400(), down = up_to_400();
            for (int c = 0; c < 4; c++)
                points[c][k] = (int16_t)(from + (c & 1) * across + (c >> 1) * down + (i & 1 ? (int32_t)(any() % 20) : 0));
            m.t[k] = up_to_400() + (k == 2 ? 600 : 0);
        }
        psyq_set_rot_matrix(&m);
        psyq_set_trans_matrix(&m);
        psyq_set_geom_offset(160, 120);
        psyq_set_geom_screen(320);
        uint32_t color = any();
        *order = any();
        uint32_t words = (uint32_t)(psyq_divide_f4(corners, color, packets, order, 1 + i % 3, 320, 240) - packets);
        add(words);
        add_all(order, 4 * (1 + words));
        add_gte();
    }
}

static void of_default_settings(void) {
    for (int32_t h = -2; h < 1000; h++)
        for (int pal = 0; pal < 2; pal++) {
            psyq_draw_env draw;
            psyq_disp_env disp;
            int32_t n[3];
            fill(&draw, sizeof draw), fill(&disp, sizeof disp);
            any_sizes(n, 3);
            psyq_set_def_draw_env(&draw, n[0], n[1], n[2], h, pal);
            psyq_set_def_disp_env(&disp, n[2], n[1], n[0], h);
            add_all(&draw, sizeof draw), add_all(&disp, sizeof disp);
        }
}

/* ---- frames of movies, in the game's memory ---- */
enum { FRAME = 0x140000, CODES = 0x150000, CODE_BYTES = 0x8000, FRAME_HEAD = 4 };
static uint16_t *const frame = (uint16_t *)(void *)(psx_ram + FRAME), *const codes = (uint16_t *)(void *)(psx_ram + CODES);
static unsigned bits_put;

static void begin_frame(unsigned words, unsigned scale, unsigned version) {
    memset(frame, 0, CODES - FRAME);
    memset(codes, 0, CODE_BYTES);
    frame[0] = (uint16_t)words, frame[1] = 0x3800, frame[2] = (uint16_t)scale, frame[3] = (uint16_t)version;
    bits_put = 0;
}
static void put_bits(uint32_t bits, unsigned count) {
    for (; count--; bits_put++) if (bits >> count & 1) frame[FRAME_HEAD + bits_put / 16] |= (uint16_t)(0x8000u >> bits_put % 16);
}

/* Any bits, and then the end of a block and of a frame, until both are met */
static void of_frames(void) {
    for (int i = 0; i < 3000; i++) {
        unsigned version = 1 + (unsigned)i % 3, words = any() % 2000, scale = any() % 64;
        begin_frame(words, scale, version);
        for (unsigned left = any() % 200; left; left--) {
            uint32_t bits = any(), fewer = any();
            put_bits(fewer & 0x30000 ? bits : bits & fewer, 16);
        }
        for (int left = 40; left; left--) {
            uint32_t bits = any();
            put_bits(bits >> 3, bits & 7);
            put_bits(2, 2);
            put_bits(version < 3 ? 0x1FF : 0x3FF, 10);
        }
        psyq_dec_dct_vlc(frame, codes);
        add_all(codes, CODE_BYTES);
    }
}

/* psyq_probe frame VERSION SCALE WORDS BITS: what the MDEC gets */
static void print_frame(char **how) {
    unsigned words = (unsigned)atoi(how[2]);
    begin_frame(words, (unsigned)atoi(how[1]), (unsigned)atoi(how[0]));
    for (const char *c = how[3]; *c; c++) put_bits(*c == '1', 1);
    psyq_dec_dct_vlc(frame, codes);
    for (unsigned k = 0; k < 2 * words + 2; k++) printf("%04X ", codes[k]);
}

/* Lists of free sound memory for any number of blocks, where something else was before, and ways to send sound */
static void of_sound(void) {
    for (int i = 0; i < 4096; i++) {
        uint32_t list[4];
        fill(list, sizeof list);
        int32_t blocks = i < 64 ? i - 32 : any_size(), mode = i < 64 ? i - 32 : any_size();
        add((uint32_t)psyq_spu_init_malloc(blocks, list));
        add_all(list, sizeof list);
        add((uint32_t)psyq_spu_set_transfer_mode(mode));
    }
}

static void print_numbers(void) {
    for (int32_t a = 0; a < 4096; a++) printf("rsin %d %d\nrcos %d %d\n", a, psyq_rsin(a), a, psyq_rcos(a));
    for (int32_t n = 0; n < 70000; n += 1 + n / 200)
        printf("root0 %d %d\nroot12 %d %d\n", n, psyq_square_root0(n), n, psyq_square_root12(n));
    for (int32_t y = -60; y <= 60; y += 5)
        for (int32_t x = -60; x <= 60; x++) printf("ratan2 %d,%d %d\n", y, x, psyq_ratan2(y, x));
}

typedef struct turn { const char *name; void (*function)(const int16_t[3], psyq_matrix *); } turn;
static const turn turns[] = {
    {"rot_matrix", psyq_rot_matrix}, {"rot_matrix_yxz", psyq_rot_matrix_yxz}, {"rot_matrix_zxy", psyq_rot_matrix_zxy},
    {"rot_matrix_gte", psyq_rot_matrix_gte}, {"rot_matrix_yxz_gte", psyq_rot_matrix_yxz_gte},
    {"rot_matrix_zyx_gte", psyq_rot_matrix_zyx_gte}
};
enum { TURNS = sizeof turns / sizeof turns[0] };

static void print_matrix(const psyq_matrix *m) { for (int i = 0; i < 9; i++) printf(" %d", m->m[i / 3][i % 3]); }

/* Short, independently observed examples of the earlier routines in SLUS_005.62. */
static void print_early(void) {
    const int16_t angles[][3] = {{1, 1, 1}, {256, 256, 256}, {2848, 1023, 338}};
    psyq_matrix m = {{{0}}, 0, {0}};
    for (unsigned i = 0; i < sizeof angles / sizeof *angles; ++i) {
        psyq_rot_matrix_1023(angles[i], &m);
        print_matrix(&m);
        psyq_rot_matrix_zyx_1023(angles[i], &m);
        print_matrix(&m);
        puts("");
    }

    for (int i = 0; i < 9; ++i) m.m[i / 3][i % 3] = (int16_t)(i + 1);
    psyq_transpose_matrix(&m, &m);
    print_matrix(&m);
    puts("");
    for (int i = 0; i < 2; ++i) {
        uint32_t packet[3] = {0x12456789, 0xa4a3a2a1, 0xbbbbbbbb};
        const psyq_rect window = {16, 24, 8, 32};
        psyq_set_shade_tex(packet, i);
        printf("%x ", packet[1]);
        psyq_set_tex_window(packet, i ? &window : NULL);
        printf("%x %x %x ", packet[0], packet[1], packet[2]);
        psyq_set_draw_mode(packet, 1, 0, 0xabcd, i ? &window : NULL);
        printf("%x %x %x\n", packet[0], packet[1], packet[2]);
    }
}

/* A vector turned by a matrix, moved, and seen on the screen */
static void print_vectors(void) {
    for (int i = 0; i < 40; i++) {
        int16_t angles[4], s[3], r[3];
        psyq_vector v = {0, 0, 0, 0}, l = v, n = v;
        psyq_matrix m[TURNS], p = {{{0}}, 0, {0}};
        int32_t numbers[3];
        fill(angles, sizeof angles);
        any_sizes(numbers, 3);
        v = (psyq_vector){numbers[0] % 1000000, numbers[1] % 1000000, numbers[2] % 1000000, 0};
        for (int k = 0; k < TURNS; k++) {
            turns[k].function(angles, &m[k]);
            printf("%s %d,%d,%d", turns[k].name, angles[0], angles[1], angles[2]);
            print_matrix(&m[k]);
            printf("\n");
        }
        psyq_mul_matrix0(&m[1], &m[2], &p);
        printf("mul_matrix0");
        print_matrix(&m[1]), print_matrix(&m[2]), print_matrix(&p);
        psyq_apply_matrix_lv(&m[0], &v, &l);
        printf("\napply_matrix_lv");
        print_matrix(&m[0]);
        printf(" %d %d %d %d %d %d\n", v.x, v.y, v.z, l.x, l.y, l.z);
        for (int k = 0; k < 3; k++) s[k] = (int16_t)(any_size() % 15000);
        psyq_apply_matrix_sv(&m[0], s, r);
        printf("apply_matrix_sv");
        print_matrix(&m[0]);
        printf(" %d %d %d %d %d %d\n", s[0], s[1], s[2], r[0], r[1], r[2]);
        v = (psyq_vector){s[0], s[1], s[2], 0};
        int32_t square = psyq_vector_normal(&v, &n);
        printf("vector_normal %d %d %d %d %d %d %d\n", s[0], s[1], s[2], n.x, n.y, n.z, square);
    }
}

/* A square of 512 by 256 in front of the eye, in pieces, as the GPU finds them */
static void print_surface(void) {
    static const int16_t corners[4][3] = {{-256, -128, 1000}, {256, -128, 1000}, {-256, 128, 1000}, {256, 128, 1000}};
    const int16_t *const c[4] = {corners[0], corners[1], corners[2], corners[3]};
    const psyq_matrix straight = {{{4096, 0, 0}, {0, 4096, 0}, {0, 0, 4096}}, 0, {0, 0, 0}};
    uint32_t *order = (uint32_t *)(void *)(psx_ram + 0x150000);
    psyq_set_rot_matrix(&straight);
    psyq_set_trans_matrix(&straight);
    psyq_set_geom_offset(0, 0);
    psyq_set_geom_screen(1000);
    *order = 0xFFFFFF;
    psyq_divide_f4(c, 0x28112233, order + 1, order, 2, 512, 256);
    for (uint32_t at = *order; at != 0xFFFFFF;) {
        const uint32_t *p = (const uint32_t *)(const void *)(psx_ram + at);
        printf("piece %u %08x", p[0] >> 24, p[1]);
        for (int i = 2; i < 6; i++) printf(" %d %d", (int16_t)p[i], (int16_t)(p[i] >> 16));
        printf("\n");
        at = p[0] & 0xFFFFFF;
    }
}

static void print_start(void) {
    for (uint32_t before = 0; before < 0x800; before += 0x401) {
        port_cpu->cop0[COP0_SR] = before;
        psyq_init_geom();
        printf("SR %08x\n", port_cpu->cop0[COP0_SR]);
    }
    for (int i = GTE_OFX; i < GTE_FLAG; i++) printf("control %d %d\n", i, (int32_t)gte_get_control(i));
    int32_t first = psyq_enter_critical_section(), second = psyq_enter_critical_section();
    psyq_exit_critical_section();
    printf("were on %d, then %d, SR %08x\n", first, second, port_cpu->cop0[COP0_SR]);
}

#ifndef ANOTHER_LIBRARY
static void print_pads(void) {
    trace_pads = 1;
    psyq_pad_init(0x80040000);
    printf("ports %x\n", (unsigned)psyq_init_pad(0x80050000, 34, 0x80050022, 32));
    printf("start %x\n", (unsigned)psyq_start_pad());
    psyq_init_card(1);
    psyq_start_card();
    printf("clear %x\n", (unsigned)psyq_card_clear(0x10));
    psyq_stop_card();
    printf("SR %x\n", port_cpu->cop0[COP0_SR]);
}

static void print_polygons(void) {
    static void (*const kinds[])(void *) = {
        psyq_set_poly_f3, psyq_set_poly_ft3, psyq_set_poly_g3, psyq_set_poly_gt3,
        psyq_set_poly_f4, psyq_set_poly_ft4, psyq_set_poly_g4, psyq_set_poly_gt4,
    };
    for (unsigned i = 0; i < sizeof kinds / sizeof *kinds; ++i) {
        uint32_t packet[14];
        memset(packet, 0xa5, sizeof packet);
        kinds[i](packet);
        for (unsigned j = 0; j < sizeof packet; ++j) printf("%02x", ((uint8_t *)packet)[j]);
        putchar('\n');
    }
}

static void print_padding(void) {
    for (int ac = 0; ac < 2; ++ac) {
        for (int words = 1; words <= 128; words *= 8) {
            begin_frame(words, 3, 2);
            put_bits(0, 10);                  /* DC */
            if (ac) put_bits(6, 3);           /* +1 at the next position */
            put_bits(2, 2);
            put_bits(0x1ff, 10);
            psyq_dec_dct_vlc_block(frame, codes);
            unsigned n = 2;
            while (n < 100 && codes[n]) n++;
            unsigned end = n;
            while (n > 2 && codes[n - 1] == 0xfe00) --n;
            printf("%u %x %x %x %u %u\n", codes[0], codes[1], codes[2], codes[3], end, end - n);
        }
    }
}

/* The same frames plain and scrambled. The head of a scrambled one says a wrong number of codes and a wrong version. */
static void print_scrambled(void) {
    static uint16_t plain[64];
    for (int version = 2; version <= 3; ++version) {
        for (int ac = 0; ac < 2; ++ac) {
            const uint16_t key = (uint16_t)(0x5A0F + version);
            for (int turn = 0; turn < 2; ++turn) {
                begin_frame(turn ? 1 : 32, 9, turn ? 0xBEEF : version);
                for (int block = 0; block < 7; ++block) {
                    if (version == 2) put_bits(0x0F0 + block, 10);
                    else put_bits(block % 6 < 2 ? 3 : 1, 3);        /* one more than the last of its kind */
                    if (ac) put_bits(6, 3);
                    put_bits(1, 6), put_bits(0x1234 + block, 16);
                    put_bits(2, 2);
                }
                put_bits(version == 3 ? 0x3FF : 0x1FF, 10);
                if (!turn) {
                    psyq_dec_dct_vlc(frame, codes);
                    memcpy(plain, codes, sizeof plain);
                    continue;
                }
                for (int i = FRAME_HEAD; i < 200; ++i) frame[i] ^= key;
                psyq_dec_dct_vlc_scrambled(frame, codes, version, key);
            }
            unsigned end = 2, same;
            while (end < 200 && codes[end]) ++end;
            unsigned used = end;
            while (used > 2 && codes[used - 1] == 0xfe00 && codes[used - 2] == 0xfe00) --used;
            for (same = 1; same < used && codes[same] == plain[same];) ++same;
            printf("%d %d %u %u %s\n", version, codes[0], used, end - used, same == used ? "same" : "different");
        }
    }
}

static void print_planes(void) {
    psyq_matrix_stack saved = {0};
    for (int n = 1; n <= 2; ++n) {
        for (int i = 0; i < 8; ++i)
            gte_set_control(i, (n == 1 ? 0x10001u : 0x20010u) * (i + 1));
        psyq_push_matrix(&saved);
        if (saved.bytes != (uint32_t)n * 32u ||
            (char *)&saved.matrix[n - 1] - (char *)&saved != 4 + (n - 1) * 32) {
            puts("unexpected matrix stack layout");
            return;
        }
    }
    for (int i = 0; i < 8; ++i) gte_set_control(i, 0);
    for (int n = 0; n < 3; ++n) {
        psyq_pop_matrix(&saved);
        if (saved.bytes != (n == 0 ? 32u : 0u) || saved.matrix[1].m[0][0] != 0x10) {
            puts("invalid matrix cursor or overwritten save");
            return;
        }
        for (int i = 0; i < 8; ++i) printf("%x ", gte_get_control(i));
        puts("");
    }
    static const int32_t inputs[][2] = {{18432,512}, {128,321}, {-383,497}, {777,100}, {0,512}};
    for (int i = 0; i < 5; ++i) {
        psyq_set_fog_far(inputs[i][0], inputs[i][1]);
        printf("%d %d ", (int)gte_get_control(GTE_DQA), (int)gte_get_control(GTE_DQB));
        psyq_set_fog_near(inputs[i][0], inputs[i][1]);
        printf("%d %d\n", (int)gte_get_control(GTE_DQA), (int)gte_get_control(GTE_DQB));
    }

    uint8_t stream[101] = {0};
    uint8_t *p = stream + 1;    /* exercise unaligned input */
    p[0] = 16; p[4] = 9; p[8] = 44; p[52] = 20;
    p[72] = 16; p[76] = 2; p[80] = 16;
    psyq_tim image = {0};
    for (int i = 0; i < 2; ++i) {
        uint32_t size = psyq_read_tim(p, 96 - (uint32_t)(p - stream - 1), &image);
        printf("%u %u %u %u %u %u\n", size, image.mode, image.clut_rect,
               image.clut_data, image.pixel_rect, image.pixel_data);
        p += size;
    }
    p = stream + 1;
    for (int i = 0; i < 72; ++i)
        if (psyq_read_tim(p, (uint32_t)i, &image)) exit(2);
    p[8] = 0;
    if (psyq_read_tim(p, 96, &image)) exit(3);
    memset(p + 8, 255, 4);
    if (psyq_read_tim(p, 96, &image)) exit(4);
    if (image.mode != 2 || image.pixel_data != 20) exit(5);
}
#endif

int main(int argc, char **argv) {
    const char *name = argc > 1 ? argv[1] : "";
    static const char *const vectors[] = {"vector_normal", "vector_normal_s", "vector_normal_ss"};
    static const char *const products[] = {"mul_matrix0", "mul_matrix", "mul_matrix2", "apply_matrix_sv", "apply_matrix_lv"};
    int known = 1;
    library_begin();
#ifndef ANOTHER_LIBRARY
    if (!strcmp(name, "polygons")) { print_polygons(); return 0; }
    if (!strcmp(name, "padding")) { print_padding(); return 0; }
    if (!strcmp(name, "scrambled")) { print_scrambled(); return 0; }
    if (!strcmp(name, "pads")) { print_pads(); return 0; }
    if (!strcmp(name, "planes")) { print_planes(); return 0; }
#endif
    if (!strcmp(name, "early")) { print_early(); return 0; }
    if (!strcmp(name, "numbers")) { print_numbers(); return 0; }
    if (!strcmp(name, "vectors")) { print_vectors(); print_surface(); return 0; }
    if (!strcmp(name, "start")) { print_start(); return 0; }
    if (!strcmp(name, "frame") && argc == 6) { print_frame(argv + 2); return 0; }
    if (!strcmp(name, "rsin")) of_every_angle(psyq_rsin);
    else if (!strcmp(name, "rcos")) of_every_angle(psyq_rcos);
    else if (!strcmp(name, "ratan2")) of_points();
    else if (!strcmp(name, "square_root0")) of_every_number(psyq_square_root0);
    else if (!strcmp(name, "square_root12")) of_every_number(psyq_square_root12);
    else if (!strcmp(name, "settings")) of_settings();
    else if (!strcmp(name, "fog")) of_fog();
    else if (!strcmp(name, "divide_f4")) of_surfaces();
    else if (!strcmp(name, "packets")) of_packets();
    else if (!strcmp(name, "default_settings")) of_default_settings();
    else if (!strcmp(name, "frames")) of_frames();
    else if (!strcmp(name, "sound")) of_sound();
    else known = 0;
    for (int i = 0; i < TURNS; i++) if (!strcmp(name, turns[i].name)) known = 1, of_angles(turns[i].function);
    for (int i = 0; i < 3; i++) if (!strcmp(name, vectors[i])) known = 1, of_vectors(i);
    for (int i = 0; i < 5; i++) if (!strcmp(name, products[i])) known = 1, of_matrices(i);
    if (!known) { fprintf(stderr, "psyq_probe: no %s\n", name); return 2; }
    printf("%016llx\n", (unsigned long long)sum);
    return 0;
}
