/* psyq-recomp runtime: PSY-Q's libgpu in C (psyq.h), as far as it only writes into memory: packets, and the settings that
 * libgpu_direct.c hands to the GPU.
 *
 * What the words mean is in psx-spx, "GPU Render Polygon Commands", "GPU Render Line Commands" and "GPU Rendering Attributes".
 * Which of them the library writes, and what it does with places outside of video memory, was watched from outside.
 */
#include <stddef.h>
#include <string.h>

#include "psyq.h"

enum { VRAM_WIDTH = 1024, VRAM_HEIGHT = 512 };

/* ---- settings --------------------------------------------------------------------------------------------------------- */

void psyq_set_def_draw_env(psyq_draw_env *env, int32_t x, int32_t y, int32_t w, int32_t h, int pal) {
    uint8_t whole_screen = h <= (pal ? 288 : 256);
    psyq_draw_env set = {
        .clip = {(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h}, .offset = {(int16_t)x, (int16_t)y},
        .texture_page = 10, .dither = 1, .draw_shown = whole_screen,
    };
    memcpy(env, &set, offsetof(psyq_draw_env, packet));
}

void psyq_set_def_disp_env(psyq_disp_env *env, int32_t x, int32_t y, int32_t w, int32_t h) {
    *env = (psyq_disp_env){.shown = {(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h}};
}

/* ---- numbers in packets ----------------------------------------------------------------------------------------------- */

uint32_t psyq_get_tpage(int32_t colors, int32_t blending, int32_t x, int32_t y) {
    uint32_t column = (uint32_t)x / 64 & 15, row = (uint32_t)y;
    return column | (row >> 8 & 1) << 4 | ((uint32_t)blending & 3) << 5 | ((uint32_t)colors & 3) << 7 | (row >> 9 & 1) << 11;
}

uint32_t psyq_get_clut(int32_t x, int32_t y) { return ((uint32_t)y << 6 | ((uint32_t)x >> 4 & 63)) & 0xFFFF; }

/* ---- packets ---------------------------------------------------------------------------------------------------------- */

/* A packet begins with a word for its place in a list: the address of the next one, and in the upper byte how many words
 * follow. The first of those has a color, with the GPU's command in the upper byte. */
enum { WORDS = 3, COMMAND = 7 };
enum { POLYGON = 0x20, LINE = 0x40, SHADED = 0x10, FOUR_CORNERS = 0x08, LONG = 0x08, TEXTURED = 0x04, SEMI_TRANSPARENT = 0x02 };
enum { SET_MODE = 0xE1, SET_FIRST_CORNER = 0xE3, SET_LAST_CORNER = 0xE4, SET_OFFSET = 0xE5 };

static void begin(void *packet, uint8_t words, uint8_t command) {
    ((uint8_t *)packet)[WORDS] = words;
    ((uint8_t *)packet)[COMMAND] = command;
}

static void set_word(void *packet, unsigned number, uint32_t value) { memcpy((uint8_t *)packet + 4 * number, &value, 4); }
static uint32_t setting(uint32_t command, uint32_t value) { return command << 24 | value; }

void psyq_set_poly_f3(void *packet) { begin(packet, 4, POLYGON); }
void psyq_set_poly_g3(void *packet) { begin(packet, 6, POLYGON | SHADED); }
void psyq_set_poly_gt3(void *packet) { begin(packet, 9, POLYGON | SHADED | TEXTURED); }
void psyq_set_poly_f4(void *packet) { begin(packet, 5, POLYGON | FOUR_CORNERS); }
void psyq_set_poly_ft3(void *packet) { begin(packet, 7, POLYGON | TEXTURED); }
void psyq_set_poly_ft4(void *packet) { begin(packet, 9, POLYGON | FOUR_CORNERS | TEXTURED); }
void psyq_set_poly_g4(void *packet) { begin(packet, 8, POLYGON | FOUR_CORNERS | SHADED); }
void psyq_set_poly_gt4(void *packet) { begin(packet, 12, POLYGON | FOUR_CORNERS | SHADED | TEXTURED); }
void psyq_set_sprt16(void *packet) { begin(packet, 3, 0x7C); }
void psyq_set_tile(void *packet) { begin(packet, 3, 0x60); }

void psyq_set_line_g4(void *packet) {
    begin(packet, 9, 0x5C);
    set_word(packet, 9, 0x55555555);
}

void psyq_set_shade_tex(void *packet, int32_t raw) {
    uint8_t *command = (uint8_t *)packet + COMMAND;
    *command = (uint8_t)(raw ? *command | 1 : *command & ~1);
}

void psyq_set_line_f2(void *packet) { begin(packet, 3, LINE); }
void psyq_set_line_g2(void *packet) { begin(packet, 4, LINE | SHADED); }

void psyq_set_line_f3(void *packet) {
    begin(packet, 5, LINE | LONG);
    set_word(packet, 5, 0x55555555);
}

void psyq_set_semi_trans(void *packet, int32_t on) {
    uint8_t *command = (uint8_t *)packet + COMMAND;
    *command = (uint8_t)(on ? *command | SEMI_TRANSPARENT : *command & ~SEMI_TRANSPARENT);
}

/* The nearest place in video memory. A number that has grown out of 16 bits comes back from the other side first. */
static uint32_t corner(int32_t x, int32_t y) {
    x = (int16_t)x;
    y = (int16_t)y;
    x = x < 0 ? 0 : x >= VRAM_WIDTH ? VRAM_WIDTH - 1 : x;
    y = y < 0 ? 0 : y >= VRAM_HEIGHT ? VRAM_HEIGHT - 1 : y;
    return (uint32_t)y << 10 | (uint32_t)x;
}

void psyq_set_draw_area(void *packet, const psyq_rect *area) {
    ((uint8_t *)packet)[WORDS] = 2;
    set_word(packet, 1, setting(SET_FIRST_CORNER, corner(area->x, area->y)));
    set_word(packet, 2, setting(SET_LAST_CORNER, corner(area->x + area->w - 1, area->y + area->h - 1)));
}

void psyq_set_draw_offset(void *packet, const int16_t offset[2]) {
    ((uint8_t *)packet)[WORDS] = 2;
    set_word(packet, 1, setting(SET_OFFSET, ((uint32_t)offset[1] & 0x7FF) << 11 | ((uint32_t)offset[0] & 0x7FF)));
    set_word(packet, 2, 0);                             /* a command that does nothing */
}

static uint32_t draw_mode(int32_t draw_shown, int32_t dither, uint32_t texture_page) {
    return setting(SET_MODE, (draw_shown ? 0x400u : 0) | (dither ? 0x200u : 0) | (texture_page & 0x9FF));
}

static uint32_t texture_window(const psyq_rect *window) {
    if (!window) return 0;
    uint32_t w = ((uint32_t)-window->w >> 3) & 31u, h = ((uint32_t)-window->h >> 3) & 31u;
    uint32_t x = ((uint32_t)window->x >> 3) & 31u, y = ((uint32_t)window->y >> 3) & 31u;
    return setting(0xE2, w | h << 5 | x << 10 | y << 15);
}

void psyq_set_tex_window(void *packet, const psyq_rect *window) {
    ((uint8_t *)packet)[WORDS] = 2;
    set_word(packet, 1, texture_window(window));
    set_word(packet, 2, 0);
}

void psyq_set_draw_mode(void *packet, int32_t draw_shown, int32_t dither, uint32_t texture_page, const psyq_rect *window) {
    ((uint8_t *)packet)[WORDS] = 2;
    set_word(packet, 1, draw_mode(draw_shown, dither, texture_page));
    set_word(packet, 2, texture_window(window));
}

void psyq_set_draw_tpage(void *packet, int32_t draw_shown, int32_t dither, uint32_t texture_page) {
    ((uint8_t *)packet)[WORDS] = 1;
    set_word(packet, 1, draw_mode(draw_shown, dither, texture_page));
}

/* TIM's block lengths include their own length word and the rectangle
 * preceding the colour or pixel data. No assumption about host alignment. */
static uint32_t tim_word(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint32_t psyq_read_tim(const void *source, uint32_t available, psyq_tim *image) {
    const uint8_t *p = (const uint8_t *)source;
    if (!p || !image || available < 8 || tim_word(p) != 16) return 0;
    psyq_tim result = {tim_word(p + 4), 0, 0, 0, 0};
    uint32_t offset = 8;
    for (int clut = !!(result.mode & 8); clut >= 0; --clut) {
        if (available - offset < 12) return 0;
        uint32_t size = tim_word(p + offset);
        if (size < 12 || size > available - offset) return 0;
        if (clut) {
            result.clut_rect = offset + 4;
            result.clut_data = offset + 12;
        } else {
            result.pixel_rect = offset + 4;
            result.pixel_data = offset + 12;
        }
        offset += size;
    }
    *image = result;
    return offset;
}
