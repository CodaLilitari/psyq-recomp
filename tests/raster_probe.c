/* Pictures whose result on a console is known: the scenes of gpu/triangle, gpu/quad, gpu/uv-interpolation, gpu/lines,
 * gpu/transparency and gpu/texture-flip in ps1-tests by Jakub Czekanski (https://github.com/JaCzekanski/ps1-tests,
 * commit f727802, MIT licence, see NOTICE), drawn with this toolkit's software renderer. Each scene's video memory
 * goes to NAME.bin. test_raster.py compares it with the console captures there. */
#include "devices.h"
#include "presentation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* No guest executable or scheduler needed. */
uint8_t psx_ram[PSX_RAM_MAX_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
uint64_t psx_frames;
void psx_irq_raise(unsigned bit) { (void)bit; }
void psx_schedule(psx_event_id id, uint64_t when) { (void)id; (void)when; }
void psx_note_progress(void) {}
void psx_trace_event(uint32_t pc, const char *fmt, ...) { (void)pc; (void)fmt; }

static void put(uint32_t word) { psx_gpu_gp0(word); }
static void at(int x, int y) { put((uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff)); }

enum { DRAW = 0xe1000400, DITHER = 0x200, PAGE_15BIT = 0x100 };

static void clear(uint32_t color) {
    psx_gpu_reset();
    psx_gpu_gp1(0x03000000);
    put(DRAW); put(0xe3000000); put(0xe4000000 | 511 << 10 | 1023); put(0xe5000000);
    for (int i = 0; i < 4; i++) { put(0x60000000 | color); at(i % 2 * 512, i / 2 * 256); at(512, 256); }
}

static void save(const char *name) {
    static uint16_t vram[1024 * 512];
    char path[64];
    snprintf(path, sizeof path, "%s.bin", name);
    psx_gpu_save_vram(vram);
    FILE *out = fopen(path, "wb");
    if (!out || fwrite(vram, 2, 1024 * 512, out) != 1024 * 512 || fclose(out)) { perror(path); exit(1); }
}

static void line(uint32_t color, int x0, int y0, int x1, int y1) { put(0x40000000 | color); at(x0, y0); at(x1, y1); }

static void shaded_line(int x0, int y0, uint32_t color, int x1, int y1) {
    put(0x50000000); at(x0, y0); put(color); at(x1, y1);
}

static void quad(uint32_t command, const int p[8]) {
    put(command);
    for (int i = 0; i < 8; i += 2) at(p[i], p[i + 1]);
}

static void triangle(void) {
    static const int p[3][6] = {{40, 223, 280, 223, 160, 16}, {518, 472, 1018, 472, 768, 39}, {40, 463, 280, 463, 160, 256}};
    clear(0xffffff);
    for (int i = 0; i < 3; i++) {
        put(DRAW | (i == 2 ? DITHER : 0));
        put(0x300000ff); at(p[i][0], p[i][1]);
        put(0x0000ff00); at(p[i][2], p[i][3]);
        put(0x00ff0000); at(p[i][4], p[i][5]);
    }
    save("triangle");
}

/* Five blended polygons that share their edges, and two rows of squares. */
static void quads(void) {
    clear(0xffffff);
    quad(0x2a000000, (int[]){48, 48, 176, 32, 64, 144, 208, 160});
    quad(0x2a0000ff, (int[]){0, 0, 48, 48, 0, 240, 64, 144});
    quad(0x2a00ff00, (int[]){0, 0, 320, 0, 48, 48, 176, 32});
    quad(0x2aff0000, (int[]){176, 32, 320, 0, 208, 160, 320, 240});
    quad(0x2aff00ff, (int[]){64, 144, 208, 160, 0, 240, 320, 240});
    for (int i = 0; i < 16; i++) {
        uint32_t bright = i < 8 ? 0xa0 : 0xff, color = bright * (i & 1) | bright * (i >> 1 & 1) << 8 | bright * (i >> 2 & 1) << 16;
        int x = 64 + i % 8 * 16, y = 192 + i / 8 * 16;
        quad(0x2a000000 | color, (int[]){x, y, x + 16, y, x, y + 16, x + 16, y + 16});
    }
    save("quad");
}

/* Two texels, then two colors, over every width up to 255. */
static void steps(void) {
    clear(0);
    put(0xa0000000); at(512, 0); at(2, 1); put(0x03e0001f);
    for (int w = 0; w < 256; w++) {
        put(0x2c808080); at(0, w); put(0);
        at(w, w); put((PAGE_15BIT | 512 / 64) << 16 | 1);
        at(0, w + 1); put(0);
        at(w, w + 1); put(1);
    }
    for (int i = 0; i < 512; i++) {
        int x = i / 256 * 256, y = 256 + i % 256, w = i % 256;
        if (!w) put(DRAW | (x ? DITHER : 0));
        put(0x380000ff); at(x, y); put(0x0000ff00); at(x + w, y);
        put(0x000000ff); at(x, y + 1); put(0x0000ff00); at(x + w, y + 1);
    }
    save("uv-interpolation");
}

static void lines(void) {
    static const int round[17][2] = {{228, 195}, {228, 205}, {224, 216}, {216, 224}, {205, 228}, {195, 228}, {184, 224}, {176, 216},
                                     {172, 205}, {172, 195}, {176, 184}, {184, 176}, {195, 172}, {205, 172}, {216, 176}, {224, 184}, {228, 195}};
    clear(0xffffff);
    for (int i = 0; i < 10; i++) line(0, 16, 16 + i * 8, 96, 16 + i * 9);
    for (int i = 0; i < 10; i++) line(0, 110 + i * 8, 16, 110 + i * 9, 96);
    for (int i = 0; i < 20; i++) line(0, 200, 16 + i * 4, 200 + i, 17 + i * 4);
    for (int x = 16; x <= 84; x += 68) {
        put(DRAW | (x > 16 ? DITHER : 0));
        for (int i = 0; i < 64; i++) line(0xaa, x, 100 + i, x + i, 100 + i);
        for (int i = 0; i < 64; i++) shaded_line(x, 166 + i, 0xff, x + i, 166 + i);
    }
    for (int i = 0; i < 2; i++) {                      /* polylines, solid and blended */
        int x = 150 + 60 * i;
        put(0x480000aa | (uint32_t)i << 25); at(x, 100); at(x + 32, 100); at(x + 32, 132); at(x, 100); put(0x55555555);
        put(0x580000ff | (uint32_t)i << 25); at(x, 140); put(0x00ff00); at(x + 32, 140);
        put(0xffff00); at(x + 32, 172); put(0x6400d2); at(x, 140); put(0x55555555);     /* the last color is unset there */
    }
    for (int i = 0; i < 16; i++) line(0, round[i][0], round[i][1], round[i + 1][0], round[i + 1][1]);
    save("lines");
}

static void transparency(void) {
    static const uint32_t gray[4] = {0, 64, 128, 255};
    clear(0);
    for (int i = 0; i < 4; i++) { put(0x02000000 | gray[i] * 0x010101); at(80 * i, 0); at(80, 240); }
    for (uint32_t mode = 0; mode < 4; mode++) {
        put(DRAW | mode << 5);
        for (int i = 0; i < 32; i++) {
            put(0x62000000 | (uint32_t)(128 * (i & 1)) | (uint32_t)(128 * (i >> 1 & 1)) << 8 | (uint32_t)(128 * (i >> 2 & 1)) << 16);
            at(1 + 10 * i, 64 + 24 * (int)mode); at(8, 8);
        }
    }
    save("transparency");
}

/* The two flip bits turn rectangles, not polygons. */
static void flips(void) {
    clear(0xffffff);
    put(0xa0000000); at(640, 0); at(256, 256);
    for (uint32_t i = 0; i < 65536; i += 2) put((i == 65534 ? 0x7fff : i + 1) << 16 | i);
    for (int i = 0; i < 4; i++) {
        uint32_t page = PAGE_15BIT | 640 / 64 | (uint32_t)i << 12;
        put(DRAW | page);
        put(0x64808080); at(260 * (i & 1), 260 * (i >> 1)); put(0); at(256, 256);
        if (i == 1 || i == 2) continue;
        int x = i ? 714 : 640;
        put(0x64808080); at(x, 260); put(0); at(64, 64);
        put(0x2c808080); at(x, 334); put(0); at(x + 64, 334); put((page & 0x9ff) << 16 | 64);
        at(x, 398); put(64 << 8); at(x + 64, 398); put(64 << 8 | 64);
    }
    save("texture-flip");
}

/* Every texel brightness with several colors. Not a scene from there; the formula was measured on gpu/rectangles. */
static void coloured(void) {
    static const uint32_t color[8] = {0, 32, 100, 119, 128, 129, 200, 255};
    clear(0);
    put(0xa0000000); at(640, 0); at(32, 1);
    for (uint32_t i = 0; i < 32; i += 2) put((i + 1) * 0x0421 << 16 | i * 0x0421 | (i ? 0 : 0x8000));   /* 8000h: a black that is drawn */
    put(DRAW | PAGE_15BIT | 640 / 64);
    for (int i = 0; i < 8; i++) { put(0x64000000 | color[i] * 0x010101); at(0, i); put(0); at(32, 1); }
    put(0x65ffffff); at(0, 8); put(0); at(32, 1);
    save("coloured");
}

/* Two triangles alike, with two corners equally far left, sent in both directions around. 32 rows of a texture lie over
 * 28 lines, so that line 14 falls exactly between rows 15 and 16. Not a scene from there either, see test_raster.py. */
static void corners(void) {
    clear(0);
    put(0xa0000000); at(640, 0); at(2, 32);
    for (uint32_t row = 0; row < 32; row++) put((row + 1) << 16 | (row + 1));
    static const int way[2][3][2] = {{{0, 0}, {40, 0}, {0, 28}}, {{0, 0}, {0, 28}, {40, 0}}};
    for (int i = 0; i < 2; i++) {
        put(0x25000000);
        for (int k = 0; k < 3; k++) {
            at(64 * i + way[i][k][0], way[i][k][1]);
            put((way[i][k][1] ? 31u << 8 : 0) | (k == 1 ? (PAGE_15BIT | 640 / 64) << 16 : 0));
        }
    }
    save("corners");
}

int main(void) {
    triangle(); quads(); steps(); lines(); transparency(); flips(); coloured(); corners();
    return 0;
}
