/* psyq-recomp runtime: the GPU's registers, VRAM, transfers, drawing and video timing
 * (psx-spx, "GPU").
 *
 * VRAM is real: the transfer commands and the quick fill land in it halfword by halfword, with
 * the parameter masking, wrapping and mask-bit rules psx-spx gives ("GPU Memory Transfer
 * Commands"), and a frame can be written out from the display area for checks. The primitives
 * are drawn into it by a CPU renderer: polygons (two triangles to a quad), lines and
 * rectangles, flat, gouraud and textured, with the drawing area and offset, texture pages,
 * CLUTs and windows, semi-transparency, dithering and the mask bit. Colours travel as 8-bit
 * channels (a 5-bit channel expands by bit replication); modulation, blending and the final
 * 24-to-15-bit conversion follow psx-spx's formulas, and interpolation is integer barycentric
 * at pixel centres with the top-left rule, so a run is the same every time. GP1 commands set
 * what GPUSTAT shows. The GPU is always ready for commands and DMA. The vblank interrupt comes
 * at line 240 of every 263-line NTSC frame.
 */
#include <string.h>

#include "devices.h"
#include "presentation.h"

static uint32_t stat_bits;        /* the GPUSTAT bits that commands set; the rest is worked out */
static uint32_t read_latch;       /* GPUREAD outside a VRAM transfer */
static uint32_t display[8];       /* GP1(05h..07h) and the rest, as written */
static uint32_t draw_env[8];      /* GP0(E1h..E6h) as written, for GP1(10h) */

/* VRAM: 1024x512 halfwords (1 MB default), expandable to 1024x1024 (2 MB, Namco System 12 CXD8654Q)
 * via psx_gpu_set_vram_2mb(1). Coordinates wrap at both edges, with no carry from X to Y. */
enum { VRAM_W = 1024, VRAM_H_MAX = 1024 };
static uint16_t vram[VRAM_W * VRAM_H_MAX];
static int vram_2mb_enabled;

static uint32_t vram_h(void) { return vram_2mb_enabled ? 1024u : 512u; }
static uint32_t vram_h_mask(void) { return vram_2mb_enabled ? 1023u : 511u; }
static uint16_t *vram_at(uint32_t x, uint32_t y) { return &vram[(y & vram_h_mask()) * VRAM_W + (x & (VRAM_W - 1))]; }

void psx_gpu_set_vram_2mb(int enabled) { vram_2mb_enabled = enabled ? 1 : 0; }
int psx_gpu_vram_2mb(void) { return vram_2mb_enabled; }
size_t psx_gpu_vram_bytes(void) { return (size_t)VRAM_W * vram_h() * sizeof(uint16_t); }

const psx_gpu_hw_sink *psx_gpu_hw;
void (*psx_render_filter)(psx_render_vertex *, psx_render_edit *, uint32_t);
int psx_render_fills_wide;

/* The guest always draws into native VRAM. The renderer also draws HD primitives, so
 * only refresh its raw sampler when a later draw needs these words or a frame ends.
 * Coalesce adjacent dirty tiles (32 words x 16 lines) into a single upload. */
enum { TILE_W = 32, TILE_H = 16, TILE_ROWS_MAX = VRAM_H_MAX / TILE_H };
static uint32_t dirty[TILE_ROWS_MAX];

static void flush_tiles(unsigned row, unsigned end, uint32_t columns) {
    for (; row < end; row++) {
        uint32_t bits = dirty[row] & columns;
        unsigned x = 0;
        while (bits) {
            while (!(bits & (1u << x))) x++;
            unsigned first = x;
            while (x < 32 && (bits & (1u << x))) x++;
            uint32_t run = (UINT32_MAX << first) & (UINT32_MAX >> (32 - x));
            bits &= ~run;
            unsigned bottom = row;
            do { dirty[bottom++] &= ~run; } while (bottom < end && (dirty[bottom] & run) == run);
            psx_gpu_hw->on_raw_upload(first * TILE_W, row * TILE_H, (x - first) * TILE_W,
                                       (bottom - row) * TILE_H, vram);
        }
    }
}

void psx_render_keep(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (psx_gpu_hw && psx_gpu_hw->on_keep) psx_gpu_hw->on_keep(x, y, w, h);
}

void psx_gpu_flush_draws(void) {
    if (psx_gpu_hw && psx_gpu_hw->on_raw_upload) flush_tiles(0, vram_h() / TILE_H, UINT32_MAX);
}

/* A texture page or CLUT is at most 256 words and can wrap at the right edge. */
static uint32_t tile_columns(unsigned x, unsigned w) {
    unsigned first = x / TILE_W, last = (x + w - 1) / TILE_W;
    uint64_t bits = ((1ull << (last - first + 1)) - 1) << first;
    return (uint32_t)(bits | (bits >> 32));
}

static void flush_texture(uint32_t page, uint32_t clut) {
    if (!psx_gpu_hw->on_raw_upload) return;
    unsigned depth = (page >> 7) & 3;
    unsigned base_y = ((page >> 4) & 1) * 256u + (vram_2mb_enabled ? ((page >> 11) & 1) * 512u : 0u);
    unsigned row = base_y / TILE_H;
    unsigned w = depth == 0 ? 64 : depth == 1 ? 128 : 256;
    flush_tiles(row, row + 256 / TILE_H, tile_columns((page & 15) * 64, w));
    if (depth < 2) {
        row = ((clut >> 6) & vram_h_mask()) / TILE_H;
        flush_tiles(row, row + 1, tile_columns((clut & 63) * 16, depth ? 256 : 16));
    }
}

/* One of the two halfword streams (in or out): left counts halfwords, the position walks rows. */
typedef struct xfer {
    uint32_t x, y;        /* where the next halfword goes */
    uint32_t x0, y0, w, h;/* rect origin and dimensions (for HW upload flush) */
    uint64_t left;
} xfer;
static xfer xfer_in, xfer_out;

static void xfer_begin(xfer *t, uint32_t coord, uint32_t size) {
    uint32_t ym = vram_h_mask();
    t->x = t->x0 = coord & 0x3FF;
    t->y = t->y0 = (coord >> 16) & ym;
    t->w = (((size & 0xFFFF) - 1) & 0x3FF) + 1;
    t->h = ((((size >> 16) & 0xFFFF) - 1) & ym) + 1;
    t->left = (uint64_t)t->w * t->h;
}

static void xfer_next(xfer *t) {
    if (++t->x - t->x0 >= t->w) { t->x = t->x0; t->y++; }
}

static int mask_set(void) { return (stat_bits >> 11) & 1; }     /* GP0(E6h) bit 0, via GPUSTAT */
static int mask_check(void) { return (stat_bits >> 12) & 1; }   /* GP0(E6h) bit 1 */

/* Destination-mask draws need the exact native bit 15 at each pixel. Send only the
 * runs that passed the test, leaving protected HD pixels and transparent holes alone. */
static int run_x, run_y, run_w;

static void flush_masked_run(void) {
    if (!run_w) return;
    psx_gpu_hw->on_vram_upload(run_x, run_y, run_w, 1, vram);
    run_w = 0;
}

static void masked_pixel(int x, int y) {
    if (run_w && y == run_y) {
        if (x == run_x + run_w) { run_w++; return; }
        if (x == run_x - 1) { run_x--; run_w++; return; }
    }
    flush_masked_run();
    run_x = x;
    run_y = y;
    run_w = 1;
}

static int emit_hd(void) {
    return psx_gpu_hw && psx_gpu_hw->on_tri && !(mask_check() && psx_gpu_hw->on_vram_upload);
}

/* A transferred halfword, under the mask rules transfers obey (the quick fill does not). */
static void put_halfword(uint32_t x, uint32_t y, uint16_t value) {
    uint16_t *at = vram_at(x, y);
    if (mask_check() && (*at & 0x8000)) return;
    *at = mask_set() ? (uint16_t)(value | 0x8000) : value;
}

/* The list psx_gpu_direct_otag was given and nobody has walked yet. */
static uint32_t waiting_list;
static int list_waits;

/* GP0 command parser */
static uint32_t command[16];
static unsigned command_words, command_need;
static uint32_t command_from;        /* the guest address of its first word, or 0 */
static int polyline;

static uint64_t counts[8];
enum { COUNT_POLYGON, COUNT_LINE, COUNT_RECT, COUNT_FILL, COUNT_COPY, COUNT_TO_VRAM_WORDS, COUNT_FROM_VRAM_WORDS,
       COUNT_OTHER };

void psx_gpu_reset(void) {
    stat_bits = 0x00800000u;      /* GP1(00h): GPUSTAT 14802000h, display disabled */
    read_latch = 0;
    memset(display, 0, sizeof display);
    memset(draw_env, 0, sizeof draw_env);
    command_words = command_need = 0;
    polyline = 0;
    list_waits = 0;
    memset(&xfer_in, 0, sizeof xfer_in);
    memset(&xfer_out, 0, sizeof xfer_out);
    memset(vram, 0, sizeof vram);
    memset(dirty, 0, sizeof dirty);
    run_w = 0;
    memset(counts, 0, sizeof counts);
    if (psx_gpu_hw && psx_gpu_hw->on_reset) psx_gpu_hw->on_reset();
    psx_schedule(PSX_EVENT_VBLANK, (uint64_t)PSX_VBLANK_FIRST_LINE * PSX_CYCLES_PER_LINE);
}

uint32_t psx_gpu_display_control(unsigned op) { return op >= 5 && op <= 7 ? display[op] : 0; }

uint32_t psx_gpu_hres_dots(void) {
    if (stat_bits & (1u << 16)) return 368;
    static const uint32_t widths[4] = {256, 320, 512, 640};
    return widths[(stat_bits >> 17) & 3];
}

static uint32_t gpustat(uint64_t now) {
    uint32_t s = stat_bits | (1u << 26) | (1u << 28);
    if (xfer_out.left) s |= 1u << 27;
    unsigned direction = (s >> 29) & 3;
    if (direction == 1 || direction == 2) s |= 1u << 25;
    else if (direction == 3 && xfer_out.left) s |= 1u << 25;
    uint64_t frame = now / PSX_CYCLES_PER_FRAME;
    unsigned line = (unsigned)((now / PSX_CYCLES_PER_LINE) % PSX_LINES_PER_FRAME);
    int interlace480 = (s & (1u << 22)) && (s & (1u << 19));
    if (!(s & (1u << 22)) || (frame & 1)) s |= 1u << 13;
    if (line < PSX_VBLANK_FIRST_LINE && (interlace480 ? (frame & 1) : (line & 1))) s |= 1u << 31;
    return s;
}

uint32_t psx_gpu_stat(uint64_t now) {
    return gpustat(now);
}

void psx_gpu_vblank_event(psx_cpu *c, uint64_t now) {
    psx_gpu_finish_list();
    psx_frames++;
    psx_irq_raise(IRQ_VBLANK);
    psx_trace_event(c->pc, "vblank");
    psx_schedule(PSX_EVENT_VBLANK, now + PSX_CYCLES_PER_FRAME);
}

/* Words a GP0 command takes, from its first word (psx-spx, "GPU Render Polygon/Line/Rectangle Commands"). */
static unsigned command_length(uint32_t word) {
    uint32_t op = word >> 24;
    if (op >= 0x20 && op < 0x40) {
        unsigned vertices = (op & 0x08) ? 4 : 3, textured = (op >> 2) & 1, shaded = (op >> 4) & 1;
        return 1 + vertices * (1 + textured) + (shaded ? vertices - 1 : 0);
    }
    if (op >= 0x40 && op < 0x60) return (op & 0x10) ? 4 : 3;     /* poly-lines run to a terminator */
    if (op >= 0x60 && op < 0x80) return 2 + ((op >> 2) & 1) + (((op >> 3) & 3) == 0);
    if (op >= 0x80 && op < 0xA0) return 4;
    if (op >= 0xA0 && op < 0xE0) return 3;
    if (op == 0x02) return 3;
    return 1;
}

/* A rectangle of one colour, whatever the drawing area and mask settings. */
static void fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    uint8_t r = (uint8_t)(rgb & 0xFFu), g = (uint8_t)((rgb >> 8) & 0xFFu), b = (uint8_t)((rgb >> 16) & 0xFFu);
    uint16_t pixel = (uint16_t)(((rgb >> 3) & 0x1F) | (((rgb >> 8) >> 3 & 0x1F) << 5) | (((rgb >> 16) >> 3 & 0x1F) << 10));
    if (!w || !h) return;
    for (uint32_t row = 0; row < h; row++)
        for (uint32_t col = 0; col < w; col++) *vram_at(x + col, y + row) = pixel;
    if (psx_gpu_hw && psx_gpu_hw->on_vram_fill) psx_gpu_hw->on_vram_fill(x, y, w, h, r, g, b, pixel);
}

/* The quick fill (GP0(02h)): its own masking (X in steps of 16, sizes rounded up). */
static void fill_rect(void) {
    uint32_t ym = vram_h_mask();
    fill(command[1] & 0x3F0, (command[1] >> 16) & ym, ((command[2] & 0x3FF) + 0xF) & ~0xFu,
         (command[2] >> 16) & ym, command[0] & 0xFFFFFFu);
}

void psx_gpu_direct_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    psx_gpu_finish_list();
    counts[COUNT_FILL]++;
    fill(x, y, w, h, rgb);
}

/* VRAM to VRAM, halfword by halfword in order, under the mask rules. */
static void copy_vram(void) {
    uint32_t ym = vram_h_mask();
    uint32_t sx = command[1] & 0x3FF, sy = (command[1] >> 16) & ym;
    uint32_t dx = command[2] & 0x3FF, dy = (command[2] >> 16) & ym;
    uint32_t w = (((command[3] & 0xFFFF) - 1) & 0x3FF) + 1;
    uint32_t h = ((((command[3] >> 16) & 0xFFFF) - 1) & ym) + 1;
    for (uint32_t row = 0; row < h; row++)
        for (uint32_t col = 0; col < w; col++)
            put_halfword(dx + col, dy + row, *vram_at(sx + col, sy + row));
    if (psx_gpu_hw && psx_gpu_hw->on_vram_copy)
        psx_gpu_hw->on_vram_copy(sx, sy, dx, dy, w, h, (uint8_t)mask_set(), (uint8_t)mask_check(), vram);
}

/* ---- the renderer (psx-spx, "GPU Render Polygon/Line/Rectangle Commands" and "GPU Rendering
 * Attributes") ----------------------------------------------------------------------------------- */
typedef struct col { int r, g, b; } col;                 /* 8-bit channels, unclamped while blending */
typedef struct vtx { int x, y, u, v; col c; } vtx;

static int s11(uint32_t v) { v &= 0x7FF; return (v & 0x400) ? (int)v - 0x800 : (int)v; }
static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static int expand5(uint32_t c) { return (int)((c << 3) | (c >> 2)); }
static col col24(uint32_t word) { col c = {(int)(word & 0xFF), (int)(word >> 8 & 0xFF), (int)(word >> 16 & 0xFF)}; return c; }

static int draw_x1(void) { return (int)(draw_env[3] & 0x3FF); }
static int draw_y1(void) { return (int)((draw_env[3] >> 10) & vram_h_mask()); }
static int draw_x2(void) { return (int)(draw_env[4] & 0x3FF); }
static int draw_y2(void) { return (int)((draw_env[4] >> 10) & vram_h_mask()); }
static int draw_off_x(void) { return s11(draw_env[5]); }
static int draw_off_y(void) { return s11(draw_env[5] >> 11); }

static int interlaced_480(void) { return ((stat_bits >> 19) & 1) && ((stat_bits >> 22) & 1); }

static void display_rect(uint32_t *dx, uint32_t *dy, uint32_t *w, uint32_t *h) {
    uint32_t start = display[5] & 0xFFFFFFu;
    *dx = start & 0x3FF;
    *dy = (start >> 10) & vram_h_mask();
    *w = psx_gpu_hres_dots();
    uint32_t range = display[7] & 0xFFFFFFu;
    *h = range ? ((range >> 10) & 0x3FF) - (range & 0x3FF) : 0;
    int interlace480 = interlaced_480();
    if (interlace480 && *h && *h <= 256) *h *= 2;
    if (!*h || *h > 512u) *h = interlace480 ? 480 : 240;
}

static const int8_t dither_table[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

/* One pixel of a primitive: clip, display-area and mask rules, semi-transparency, dither. */
static void plot(int x, int y, col f, int semi, int abr, int dither, int tex_bit15) {
    if (x < draw_x1() || x > draw_x2() || y < draw_y1() || y > draw_y2()) return;
    int interlace480 = interlaced_480();
    if (!((draw_env[1] >> 10) & 1) && !interlace480) { /* drawing to display area prohibited (240p) */
        uint32_t dx, dy, dw, dh;
        display_rect(&dx, &dy, &dw, &dh);
        if (((uint32_t)(x - (int)dx) & (VRAM_W - 1)) < dw && ((uint32_t)(y - (int)dy) & vram_h_mask()) < dh) return;
    }
    uint16_t *at = vram_at((uint32_t)x, (uint32_t)y);
    if (mask_check() && (*at & 0x8000)) return;
    if (semi) {
        int b[3] = {expand5(*at & 0x1F), expand5(*at >> 5 & 0x1F), expand5(*at >> 10 & 0x1F)};
        int *fc[3] = {&f.r, &f.g, &f.b};
        for (int i = 0; i < 3; i++) {
            int v = *fc[i];
            *fc[i] = abr == 0 ? (b[i] + v) / 2 : abr == 1 ? b[i] + v : abr == 2 ? b[i] - v : b[i] + v / 4;
        }
    }
    int off = dither ? dither_table[y & 3][x & 3] : 0;
    uint16_t pixel = (uint16_t)((clamp255(f.r + off) >> 3) | ((clamp255(f.g + off) >> 3) << 5) |
                                ((clamp255(f.b + off) >> 3) << 10));
    if (mask_set() || tex_bit15) pixel |= 0x8000;
    *at = pixel;
    if (psx_gpu_hw) {
        if (mask_check() && psx_gpu_hw->on_vram_upload) masked_pixel(x, y);
        else if (psx_gpu_hw->on_raw_upload) dirty[((uint32_t)y & vram_h_mask()) / TILE_H] |= 1u << (((uint32_t)x & (VRAM_W - 1)) / TILE_W);
    }
}

/* A texel through the texture window and page; 0 returned for the fully transparent colour. */
static int fetch_texel(int u, int v, uint32_t tpage, uint32_t clut, uint16_t *out) {
    uint32_t win = draw_env[2];
    uint32_t mx = win & 0x1F, my = (win >> 5) & 0x1F, ox = (win >> 10) & 0x1F, oy = (win >> 15) & 0x1F;
    uint32_t uu = ((uint32_t)u & ~(mx * 8)) | ((ox & mx) * 8);
    uint32_t vv = ((uint32_t)v & ~(my * 8)) | ((oy & my) * 8);
    uu &= 0xFF; vv &= 0xFF;
    uint32_t base_x = (tpage & 0xF) * 64, base_y = ((tpage >> 4) & 1) * 256 + (vram_2mb_enabled ? ((tpage >> 11) & 1) * 512 : 0);
    unsigned depth = (tpage >> 7) & 3;
    uint16_t colour;
    if (depth >= 2) {
        colour = *vram_at(base_x + uu, base_y + vv);
    } else {
        uint32_t index;
        if (depth == 1) {
            uint16_t hw = *vram_at(base_x + uu / 2, base_y + vv);
            index = (hw >> ((uu & 1) * 8)) & 0xFF;
        } else {
            uint16_t hw = *vram_at(base_x + uu / 4, base_y + vv);
            index = (hw >> ((uu & 3) * 4)) & 0xF;
        }
        colour = *vram_at(((clut & 0x3F) * 16) + index, (clut >> 6) & vram_h_mask());
    }
    *out = colour;
    return colour != 0;
}

static col texel_col(uint16_t tex, col vcol, int raw) {
    col t = {expand5(tex & 0x1F), expand5(tex >> 5 & 0x1F), expand5(tex >> 10 & 0x1F)};
    if (raw) return t;
    t.r = clamp255(t.r * vcol.r / 128);
    t.g = clamp255(t.g * vcol.g / 128);
    t.b = clamp255(t.b * vcol.b / 128);
    return t;
}

static vtx read_vertex(uint32_t word) {
    vtx v;
    v.x = s11(word) + draw_off_x();
    v.y = s11(word >> 16) + draw_off_y();
    v.u = v.v = 0;
    v.c = (col){0, 0, 0};
    return v;
}

static int too_big(const vtx *vs, int n) {
    int minx = vs[0].x, maxx = vs[0].x, miny = vs[0].y, maxy = vs[0].y;
    for (int i = 1; i < n; i++) {
        if (vs[i].x < minx) minx = vs[i].x;
        if (vs[i].x > maxx) maxx = vs[i].x;
        if (vs[i].y < miny) miny = vs[i].y;
        if (vs[i].y > maxy) maxy = vs[i].y;
    }
    return maxx - minx > 1023 || maxy - miny > 511;
}

/* too_big limits deltas to 1023 x 511 before doubling. Even a weighted 8-bit
 * channel fits a signed int (the three nonnegative weights sum to area). */
static int edge2(int ax, int ay, int bx, int by, int px, int py) {
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static int top_left(int ax, int ay, int bx, int by) { return by < ay || (by == ay && bx > ax); }

static void draw_triangle(vtx a, vtx b, vtx c, int textured, int raw, int abe, int gouraud,
                          uint32_t tpage, uint32_t clut) {
    vtx vs[3] = {a, b, c};
    if (too_big(vs, 3)) return;
    int ax = 2 * a.x, ay = 2 * a.y, bx = 2 * b.x, by = 2 * b.y, cx = 2 * c.x, cy = 2 * c.y;
    int area = edge2(ax, ay, bx, by, cx, cy);
    if (!area) return;
    if (area < 0) {   /* walk every triangle in the same (positive) winding */
        vtx tv = vs[1]; vs[1] = vs[2]; vs[2] = tv;
        int ti = bx; bx = cx; cx = ti; ti = by; by = cy; cy = ti;
        area = -area;
    }
    int minx = vs[0].x, maxx = vs[0].x, miny = vs[0].y, maxy = vs[0].y;
    for (int i = 1; i < 3; i++) {
        if (vs[i].x < minx) minx = vs[i].x;
        if (vs[i].x > maxx) maxx = vs[i].x;
        if (vs[i].y < miny) miny = vs[i].y;
        if (vs[i].y > maxy) maxy = vs[i].y;
    }
    if (minx < draw_x1()) minx = draw_x1();
    if (miny < draw_y1()) miny = draw_y1();
    if (maxx > draw_x2()) maxx = draw_x2();
    if (maxy > draw_y2()) maxy = draw_y2();
    int dither = ((draw_env[1] >> 9) & 1) && (gouraud || (textured && !raw));
    int abr = (tpage >> 5) & 3;
    /* Increment the edge equations by one pixel at a time. The top-left bias
     * only affects coverage, never interpolation. */
    int px = 2 * minx + 1, py = 2 * miny + 1;
    int row0 = edge2(bx, by, cx, cy, px, py), bias0 = !top_left(bx, by, cx, cy);
    int row1 = edge2(cx, cy, ax, ay, px, py), bias1 = !top_left(cx, cy, ax, ay);
    int row2 = edge2(ax, ay, bx, by, px, py), bias2 = !top_left(ax, ay, bx, by);
    for (int y = miny; y <= maxy; y++) {
        int w0 = row0, w1 = row1, w2 = row2;
        row0 += 2 * (cx - bx);
        row1 += 2 * (ax - cx);
        row2 += 2 * (bx - ax);
        for (int x = minx; x <= maxx; x++, w0 += 2 * (by - cy), w1 += 2 * (cy - ay), w2 += 2 * (ay - by)) {
            if (w0 < bias0 || w1 < bias1 || w2 < bias2) continue;
            col f = vs[0].c;
            if (gouraud) {
                f.r = (vs[0].c.r * w0 + vs[1].c.r * w1 + vs[2].c.r * w2) / area;
                f.g = (vs[0].c.g * w0 + vs[1].c.g * w1 + vs[2].c.g * w2) / area;
                f.b = (vs[0].c.b * w0 + vs[1].c.b * w1 + vs[2].c.b * w2) / area;
            }
            int semi = abe, tex15 = 0;
            if (textured) {
                int u = (vs[0].u * w0 + vs[1].u * w1 + vs[2].u * w2) / area;
                int v = (vs[0].v * w0 + vs[1].v * w1 + vs[2].v * w2) / area;
                uint16_t tex;
                if (!fetch_texel(u, v, tpage, clut, &tex)) continue;
                tex15 = (tex >> 15) & 1;
                semi = abe && tex15;
                f = texel_col(tex, f, raw);
            }
            plot(x, y, f, semi, abr, dither, tex15);
        }
    }
}

static void hw_fill_state(psx_gpu_hw_draw_state *st, int textured, int raw, int abe, int dither,
                          int is_rect, uint32_t tpage, uint32_t clut) {
    st->clip_x1 = (int16_t)draw_x1();
    st->clip_y1 = (int16_t)draw_y1();
    st->clip_x2 = (int16_t)draw_x2();
    st->clip_y2 = (int16_t)draw_y2();
    st->tpage = tpage;
    st->clut = clut;
    st->texwin = draw_env[2];
    st->textured = (uint8_t)textured;
    st->raw = (uint8_t)raw;
    st->abe = (uint8_t)abe;
    st->dither = (uint8_t)dither;
    st->mask_set = (uint8_t)mask_set();
    st->mask_check = (uint8_t)mask_check();
    st->is_rect = (uint8_t)is_rect;
    st->packet = command_from;
    st->origin_x = (int16_t)draw_off_x();
    st->origin_y = (int16_t)draw_off_y();
}

static psx_gpu_hw_vtx hw_make_vtx(float x, float y, float u, float v, col c) {
    psx_gpu_hw_vtx out;
    out.x = x; out.y = y; out.u = u; out.v = v;
    out.r = (uint8_t)clamp255(c.r);
    out.g = (uint8_t)clamp255(c.g);
    out.b = (uint8_t)clamp255(c.b);
    out.a = 255u;
    return out;
}

static void hw_emit_segment(vtx a, vtx b, int abe) {
    psx_gpu_hw_draw_state st;
    hw_fill_state(&st, 0, 0, abe, (draw_env[1] >> 9) & 1, 0, draw_env[1], 0);
    if (st.clip_x2 < st.clip_x1 || st.clip_y2 < st.clip_y1) return;
    int dx = b.x - a.x, dy = b.y - a.y;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    psx_gpu_hw_vtx q[4];
    if (adx == 0 && ady == 0) {
        q[0] = hw_make_vtx((float)a.x, (float)a.y, 0.0f, 0.0f, a.c);
        q[1] = hw_make_vtx((float)(a.x + 1), (float)a.y, 0.0f, 0.0f, a.c);
        q[2] = hw_make_vtx((float)a.x, (float)(a.y + 1), 0.0f, 0.0f, a.c);
        q[3] = hw_make_vtx((float)(a.x + 1), (float)(a.y + 1), 0.0f, 0.0f, a.c);
    } else if (adx >= ady) {
        vtx p0 = a.x <= b.x ? a : b;
        vtx p1 = a.x <= b.x ? b : a;
        float m = (float)(p1.y - p0.y) / (float)(p1.x - p0.x);
        float y0 = (float)p0.y + 0.5f - 0.5f * m;
        float y1 = (float)p1.y + 0.5f + 0.5f * m;
        q[0] = hw_make_vtx((float)p0.x, y0 - 0.5f, 0.0f, 0.0f, p0.c);
        q[1] = hw_make_vtx((float)(p1.x + 1), y1 - 0.5f, 0.0f, 0.0f, p1.c);
        q[2] = hw_make_vtx((float)p0.x, y0 + 0.5f, 0.0f, 0.0f, p0.c);
        q[3] = hw_make_vtx((float)(p1.x + 1), y1 + 0.5f, 0.0f, 0.0f, p1.c);
    } else {
        vtx p0 = a.y <= b.y ? a : b;
        vtx p1 = a.y <= b.y ? b : a;
        float m = (float)(p1.x - p0.x) / (float)(p1.y - p0.y);
        float x0 = (float)p0.x + 0.5f - 0.5f * m;
        float x1 = (float)p1.x + 0.5f + 0.5f * m;
        q[0] = hw_make_vtx(x0 - 0.5f, (float)p0.y, 0.0f, 0.0f, p0.c);
        q[1] = hw_make_vtx(x0 + 0.5f, (float)p0.y, 0.0f, 0.0f, p0.c);
        q[2] = hw_make_vtx(x1 - 0.5f, (float)(p1.y + 1), 0.0f, 0.0f, p1.c);
        q[3] = hw_make_vtx(x1 + 0.5f, (float)(p1.y + 1), 0.0f, 0.0f, p1.c);
    }
    psx_gpu_hw_vtx t0[3] = {q[0], q[1], q[2]};
    psx_gpu_hw_vtx t1[3] = {q[1], q[2], q[3]};
    psx_gpu_hw->on_tri(t0, &st);
    psx_gpu_hw->on_tri(t1, &st);
}

static void draw_segment(vtx a, vtx b, int abe) {
    if (too_big((vtx[]){a, b}, 2)) return;
    if (emit_hd()) hw_emit_segment(a, b, abe);
    int dx = b.x - a.x, dy = b.y - a.y;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int steps = adx > ady ? adx : ady;
    int sx = dx > 0 ? 1 : -1, sy = dy > 0 ? 1 : -1;
    int err = adx - ady, x = a.x, y = a.y;
    int dither = (draw_env[1] >> 9) & 1;
    int abr = (draw_env[1] >> 5) & 3;
    for (;;) {
        col f = a.c;
        if (steps) {
            int t = adx >= ady ? (x - a.x < 0 ? a.x - x : x - a.x) : (y - a.y < 0 ? a.y - y : y - a.y);
            f.r = (a.c.r * (steps - t) + b.c.r * t) / steps;
            f.g = (a.c.g * (steps - t) + b.c.g * t) / steps;
            f.b = (a.c.b * (steps - t) + b.c.b * t) / steps;
        }
        plot(x, y, f, abe, abr, dither, 0);
        if (x == b.x && y == b.y) break;
        int e2 = 2 * err;
        if (e2 > -ady) { err -= ady; x += sx; }
        if (e2 < adx) { err += adx; y += sy; }
    }
    flush_masked_run();
}

/* Poly-lines stream past their first segment: the parser keeps the previous vertex here. */
static vtx poly_prev;
static col poly_flat, poly_pending;
static int poly_gouraud, poly_abe, poly_have_colour;

static void draw_polygon(void) {
    uint32_t w0 = command[0];
    int raw = (w0 >> 24) & 1, abe = (w0 >> 25) & 1, textured = (w0 >> 26) & 1;
    int quad = (w0 >> 27) & 1, gouraud = (w0 >> 28) & 1;
    int n = quad ? 4 : 3;
    vtx vs[4];
    uint32_t clut = 0, tpage = draw_env[1];
    col first = col24(w0);
    unsigned idx = 1;
    for (int i = 0; i < n; i++) {
        col c = i == 0 ? first : gouraud ? col24(command[idx++]) : first;
        vs[i] = read_vertex(command[idx++]);
        vs[i].c = c;
        if (textured) {
            uint32_t uv = command[idx++];
            vs[i].u = uv & 0xFF;
            vs[i].v = (uv >> 8) & 0xFF;
            if (i == 0) clut = uv >> 16;
            if (i == 1) {
                uint32_t at = uv >> 16;   /* the texture page; bits E1 alone owns stay E1's */
                tpage = (draw_env[1] & ((1u << 9) | (1u << 10) | (1u << 12) | (1u << 13))) | (at & (0x1FFu | (1u << 11)));
            }
        }
    }
    if (too_big(vs, n)) return;
    if (emit_hd()) {
        int dither = ((draw_env[1] >> 9) & 1) && (gouraud || (textured && !raw));
        psx_gpu_hw_draw_state st;
        hw_fill_state(&st, textured, raw, abe, dither, 0, tpage, clut);
        if (st.clip_x2 < st.clip_x1 || st.clip_y2 < st.clip_y1) return;
        if (textured) flush_texture(tpage, clut);
        psx_gpu_hw_vtx hv[4];
        for (int i = 0; i < n; i++)
            hv[i] = hw_make_vtx((float)vs[i].x, (float)vs[i].y, (float)vs[i].u, (float)vs[i].v, vs[i].c);
        psx_gpu_hw_vtx t0[3] = {hv[0], hv[1], hv[2]};
        psx_gpu_hw->on_tri(t0, &st);
        if (quad) {
            psx_gpu_hw_vtx t1[3] = {hv[1], hv[2], hv[3]};
            psx_gpu_hw->on_tri(t1, &st);
        }
    }
    draw_triangle(vs[0], vs[1], vs[2], textured, raw, abe, gouraud, tpage, clut);
    if (quad) draw_triangle(vs[1], vs[2], vs[3], textured, raw, abe, gouraud, tpage, clut);
    flush_masked_run();
}

static void draw_line_command(void) {
    uint32_t w0 = command[0];
    int abe = (w0 >> 25) & 1, pll = (w0 >> 27) & 1, gouraud = (w0 >> 28) & 1;
    col first = col24(w0);
    vtx a = read_vertex(command[1]);
    a.c = first;
    vtx b = read_vertex(command[gouraud ? 3 : 2]);
    b.c = gouraud ? col24(command[2]) : first;
    if (!pll) counts[COUNT_LINE]++;
    draw_segment(a, b, abe);
    if (pll) {
        polyline = 1;
        poly_prev = b;
        poly_flat = first;
        poly_gouraud = gouraud;
        poly_abe = abe;
        poly_have_colour = 0;
    }
}

static void draw_rect_command(void) {
    uint32_t w0 = command[0];
    int raw = (w0 >> 24) & 1, abe = (w0 >> 25) & 1, textured = (w0 >> 26) & 1;
    unsigned siz = (w0 >> 27) & 3;
    col base = col24(w0);
    vtx at = read_vertex(command[1]);
    unsigned idx = 2;
    uint32_t clut = 0;
    int u0 = 0, v0 = 0;
    if (textured) {
        uint32_t uv = command[idx++];
        u0 = uv & 0xFF;
        v0 = (uv >> 8) & 0xFF;
        clut = uv >> 16;
    }
    int w, h;
    if (siz == 0) {
        uint32_t size = command[idx];
        w = (int)((((size & 0xFFFF) - 1) & 0x3FF) + 1);
        h = (int)(((((size >> 16) & 0xFFFF) - 1) & 0x1FF) + 1);
    } else {
        w = h = siz == 1 ? 1 : siz == 2 ? 8 : 16;
    }
    int ustep = (draw_env[1] >> 12) & 1 ? -1 : 1, vstep = (draw_env[1] >> 13) & 1 ? -1 : 1;
    if (emit_hd()) {
        psx_gpu_hw_draw_state st;
        hw_fill_state(&st, textured, raw, abe, 0, 1, draw_env[1], clut);
        if (st.clip_x2 < st.clip_x1 || st.clip_y2 < st.clip_y1) return;
        if (textured) flush_texture(draw_env[1], clut);
        float fu0 = ustep > 0 ? (float)u0 : (float)u0 + 1.0f;
        float fu1 = fu0 + (float)(ustep * w);
        float fv0 = vstep > 0 ? (float)v0 : (float)v0 + 1.0f;
        float fv1 = fv0 + (float)(vstep * h);
        float x0 = (float)at.x, y0 = (float)at.y, x1 = (float)(at.x + w), y1 = (float)(at.y + h);
        psx_gpu_hw_vtx q[4] = {
            hw_make_vtx(x0, y0, fu0, fv0, base),
            hw_make_vtx(x1, y0, fu1, fv0, base),
            hw_make_vtx(x0, y1, fu0, fv1, base),
            hw_make_vtx(x1, y1, fu1, fv1, base),
        };
        psx_gpu_hw_vtx t0[3] = {q[0], q[1], q[2]};
        psx_gpu_hw_vtx t1[3] = {q[1], q[2], q[3]};
        psx_gpu_hw->on_tri(t0, &st);
        psx_gpu_hw->on_tri(t1, &st);
    }
    int abr = (draw_env[1] >> 5) & 3;
    for (int row = 0; row < h; row++) {
        for (int column = 0; column < w; column++) {
            col f = base;
            int semi = abe, tex15 = 0;
            if (textured) {
                uint16_t tex;
                if (!fetch_texel(u0 + ustep * column, v0 + vstep * row, draw_env[1], clut, &tex)) continue;
                tex15 = (tex >> 15) & 1;
                semi = abe && tex15;
                f = texel_col(tex, base, raw);
            }
            plot(at.x + column, at.y + row, f, semi, abr, 0, tex15);   /* rectangles never dither */
        }
    }
    flush_masked_run();
}

static void execute(void) {
    uint32_t op = command[0] >> 24;
    if (op >= 0x20 && op < 0x40) { counts[COUNT_POLYGON]++; draw_polygon(); }
    else if (op >= 0x40 && op < 0x60) draw_line_command();   /* counts itself (poly-lines at their end) */
    else if (op >= 0x60 && op < 0x80) { counts[COUNT_RECT]++; draw_rect_command(); }
    else if (op == 0x02) { counts[COUNT_FILL]++; fill_rect(); }
    else if (op >= 0x80 && op < 0xA0) { counts[COUNT_COPY]++; copy_vram(); }
    else if (op >= 0xA0 && op < 0xE0) {
        if (op < 0xC0) xfer_begin(&xfer_in, command[1], command[2]);
        else xfer_begin(&xfer_out, command[1], command[2]);
    } else if (op >= 0xE1 && op <= 0xE6) {
        draw_env[op - 0xE0] = command[0] & 0xFFFFFFu;
        if (op == 0xE1) stat_bits = (stat_bits & ~0x87FFu) | (command[0] & 0x7FFu) | ((command[0] >> 11 & 1) << 15);
        if (op == 0xE6) stat_bits = (stat_bits & ~0x1800u) | ((command[0] & 3) << 11);
    } else if (op == 0x1F) {
        stat_bits |= 1u << 24;
        psx_irq_raise(IRQ_GPU);
    } else if (op != 0x00 && op != 0x01) {
        counts[COUNT_OTHER]++;
    }
}

static void gp0(uint32_t word, uint32_t from) {
    if (xfer_in.left) {
        counts[COUNT_TO_VRAM_WORDS]++;
        put_halfword(xfer_in.x, xfer_in.y, (uint16_t)word);
        xfer_next(&xfer_in);
        if (--xfer_in.left) {
            put_halfword(xfer_in.x, xfer_in.y, (uint16_t)(word >> 16));
            xfer_next(&xfer_in);
            xfer_in.left--;
        }
        if (xfer_in.left == 0 && psx_gpu_hw && psx_gpu_hw->on_vram_upload)
            psx_gpu_hw->on_vram_upload(xfer_in.x0, xfer_in.y0, xfer_in.w, xfer_in.h, vram);
        return;
    }
    if (polyline) {
        if (poly_gouraud && !poly_have_colour) {
            if ((word & 0xF000F000u) == 0x50005000u) { polyline = 0; counts[COUNT_LINE]++; return; }
            poly_pending = col24(word);
            poly_have_colour = 1;
            return;
        }
        if (!poly_gouraud && (word & 0xF000F000u) == 0x50005000u) { polyline = 0; counts[COUNT_LINE]++; return; }
        vtx next = read_vertex(word);
        next.c = poly_gouraud ? poly_pending : poly_flat;
        poly_have_colour = 0;
        draw_segment(poly_prev, next, poly_abe);
        poly_prev = next;
        return;
    }
    if (command_words == 0) {
        command_need = command_length(word);
        command_from = from;
    }
    command[command_words++] = word;
    if (command_words < command_need) return;
    command_words = 0;
    execute();
}

void psx_gpu_gp0(uint32_t word) {
    if (list_waits) psx_gpu_finish_list();
    gp0(word, 0);
}

void psx_gpu_gp0_from(uint32_t address, uint32_t word) {
    if (list_waits) psx_gpu_finish_list();
    if ((address & 0x1FFFFFFFu) < 0x1F000000u) address = 0x80000000u | (address & psx_ram_mask);   /* one name for main RAM */
    gp0(word, address);
}

static void gp1(uint32_t value) {
    psx_gpu_finish_list();
    uint32_t op = (value >> 24) & 0x3F;
    switch (op) {
    case 0x00:
        stat_bits = 0x00800000u;
        command_words = 0; polyline = 0; xfer_in.left = xfer_out.left = 0;
        memset(draw_env, 0, sizeof draw_env);
        break;
    case 0x01: command_words = 0; polyline = 0; xfer_in.left = 0; break;
    case 0x02: stat_bits &= ~(1u << 24); break;
    case 0x03: stat_bits = (stat_bits & ~(1u << 23)) | ((value & 1) << 23); break;
    case 0x04: stat_bits = (stat_bits & ~(3u << 29)) | ((value & 3) << 29); break;
    case 0x05: case 0x06: case 0x07: display[op] = value & 0xFFFFFFu; break;
    case 0x08:
        stat_bits &= ~((3u << 17) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22) | (1u << 16) | (1u << 14));
        stat_bits |= ((value & 3) << 17) | ((value >> 2 & 1) << 19) | ((value >> 3 & 1) << 20) |
                     ((value >> 4 & 1) << 21) | ((value >> 5 & 1) << 22) | ((value >> 6 & 1) << 16) |
                     ((value >> 7 & 1) << 14);
        break;
    default:
        if (op >= 0x10 && op < 0x20) {
            unsigned info = value & 0xF;
            if (info >= 2 && info <= 5) read_latch = draw_env[info];
            else if (info == 7) read_latch = 2;     /* GPU version: the newer 208-pin GPU */
        }
        break;
    }
}

void psx_gpu_gp1(uint32_t value) { gp1(value); }

uint32_t psx_gpu_read_word(void) {
    psx_gpu_finish_list();
    if (xfer_out.left) {
        counts[COUNT_FROM_VRAM_WORDS]++;
        uint32_t word = *vram_at(xfer_out.x, xfer_out.y);
        xfer_next(&xfer_out);
        if (--xfer_out.left) {
            word |= (uint32_t)*vram_at(xfer_out.x, xfer_out.y) << 16;
            xfer_next(&xfer_out);
            xfer_out.left--;
        }
        return word;
    }
    return read_latch;
}

/* The console reads a list from RAM while the game goes on, as fast as the GPU can draw what comes before.
 * A game can therefore still add to a list it has just submitted: Masters of Teras Kasi's memory card
 * screens add their prompts that way. We have no drawing times, so the list waits here as long as the game
 * cannot tell: until the next GPU command, DrawSync, a cleared list, or the end of the frame. */
void psx_gpu_direct_otag(uint32_t addr) {
    psx_gpu_finish_list();
    waiting_list = addr;
    list_waits = 1;
    psx_note_progress();
}

void psx_gpu_finish_list(void) {
    if (!list_waits) return;
    list_waits = 0;
    uint32_t rmask4 = psx_ram_mask & ~3u;
    uint32_t node = waiting_list & rmask4;
    for (unsigned guard = 0; guard < (1u << 20); guard++) {
        uint32_t header = 0;
        memcpy(&header, psx_ram + node, 4);
        uint32_t count = header >> 24;
        for (uint32_t i = 1; i <= count; i++) {
            uint32_t word = 0, at = (node + 4u * i) & rmask4;
            memcpy(&word, psx_ram + at, 4);
            gp0(word, 0x80000000u | at);
        }
        if (header & 0x800000u) break;
        node = header & rmask4;
    }
}

void psx_gpu_direct_otc_clear(uint32_t addr, uint32_t count) {
    psx_gpu_finish_list();
    if (count == 0) return;
    uint32_t rmask4 = psx_ram_mask & ~3u;
    uint32_t base = addr & rmask4;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = (i == 0) ? 0x00FFFFFFu : ((base + (i - 1u) * 4u) & psx_ram_mask);
        memcpy(psx_ram + ((base + i * 4u) & rmask4), &v, 4);
    }
}

uint32_t psx_gpu_read(psx_cpu *c, uint32_t physical, int size) {
    (void)size;
    if ((physical & ~3u) == 0x1F801814u) return gpustat(c->cycles);
    return psx_gpu_read_word();
}

void psx_gpu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c; (void)size;
    if ((physical & ~3u) == 0x1F801814u) gp1(value);
    else psx_gpu_gp0(value);
}

/* One display pixel (the area itself is display_rect, above); 24-bit display reads VRAM as a
 * byte stream. */
static void display_pixel(uint32_t dx, uint32_t dy, uint32_t x, uint32_t y, uint8_t rgb[3]) {
    if ((stat_bits >> 21) & 1) {                              /* 24-bit: VRAM as a byte stream */
        size_t total = psx_gpu_vram_bytes();
        size_t byte_at = ((size_t)((dy + y) & vram_h_mask()) * VRAM_W + dx) * 2 + (size_t)x * 3;
        for (int i = 0; i < 3; i++) {
            size_t at = (byte_at + i) % total;
            rgb[i] = (uint8_t)(vram[at / 2] >> (8 * (at & 1)));
        }
    } else {
        uint16_t p = *vram_at(dx + x, dy + y);
        rgb[0] = (uint8_t)(((p & 0x1F) << 3) | ((p & 0x1F) >> 2));
        rgb[1] = (uint8_t)(((p >> 5 & 0x1F) << 3) | ((p >> 5 & 0x1F) >> 2));
        rgb[2] = (uint8_t)(((p >> 10 & 0x1F) << 3) | ((p >> 10 & 0x1F) >> 2));
    }
}

void psx_gpu_get_display_info(psx_gpu_hw_display_info *out) {
    uint32_t dx, dy, w, h;
    display_rect(&dx, &dy, &w, &h);
    out->x = dx;
    out->y = dy;
    out->w = w;
    out->h = h;
    out->lines = (((stat_bits >> 20) & 1u) ? 256u : 240u) << interlaced_480();
    out->rgb24 = (uint8_t)((stat_bits >> 21) & 1u);
    out->disabled = (uint8_t)((stat_bits >> 23) & 1u);
}

/* Whatever the number of its pixels, a full picture is 4:3. One with far fewer lines is a movie in cinema format, and a
 * television leaves the rest black. A few lines less are what its frame hides anyway: such a picture counts as full. */
float psx_gpu_display_shape(const psx_gpu_hw_display_info *d) {
    float full = 4.0f / 3.0f;
    return d->h && d->h * 6u < d->lines * 5u ? full * (float)d->lines / (float)d->h : full;
}

void psx_gpu_read_display(uint32_t *rgba, uint32_t *width, uint32_t *height) {
    uint32_t dx, dy, w, h;
    display_rect(&dx, &dy, &w, &h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t rgb[3];
            display_pixel(dx, dy, x, y, rgb);
            rgba[y * w + x] = 0xFF000000u | (uint32_t)rgb[2] << 16 | (uint32_t)rgb[1] << 8 | rgb[0];
        }
    *width = w;
    *height = h;
}

void psx_gpu_load_vram(const uint16_t *src) {
    memcpy(vram, src, psx_gpu_vram_bytes());
    if (psx_gpu_hw && psx_gpu_hw->on_vram_upload) psx_gpu_hw->on_vram_upload(0, 0, VRAM_W, vram_h(), vram);
}

void psx_gpu_save_vram(uint16_t *dst) {
    memcpy(dst, vram, psx_gpu_vram_bytes());
}

uint16_t psx_gpu_peek_vram(uint32_t x, uint32_t y) {
    return *vram_at(x, y);
}

uint64_t psx_gpu_vram_hash(void) {
    uint64_t h = 14695981039346656037ull;
    const uint8_t *raw = (const uint8_t *)(const void *)vram;
    size_t nbytes = psx_gpu_vram_bytes();
    for (size_t i = 0; i < nbytes; i += 8) {
        uint64_t w;
        memcpy(&w, raw + i, 8);
        h ^= w;
        h *= 1099511628211ull;
    }
    h ^= (uint64_t)stat_bits;
    h *= 1099511628211ull;
    for (int i = 0; i < 8; i++) {
        h ^= (uint64_t)display[i] | ((uint64_t)draw_env[i] << 32);
        h *= 1099511628211ull;
    }
    return h;
}

void psx_gpu_write_frame(FILE *out) {
    uint32_t dx, dy, w, h;
    display_rect(&dx, &dy, &w, &h);
    fprintf(out, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t rgb[3];
            display_pixel(dx, dy, x, y, rgb);
            fwrite(rgb, 1, 3, out);
        }
    }
}

void psx_gpu_report(FILE *out) {
    fprintf(out, "GPU (primitives drawn into VRAM by the CPU renderer): %llu polygons, %llu lines, %llu rectangles, "
            "%llu fills, %llu VRAM copies, %llu words to VRAM, %llu words read back, %llu other\n",
            (unsigned long long)counts[COUNT_POLYGON], (unsigned long long)counts[COUNT_LINE],
            (unsigned long long)counts[COUNT_RECT], (unsigned long long)counts[COUNT_FILL],
            (unsigned long long)counts[COUNT_COPY], (unsigned long long)counts[COUNT_TO_VRAM_WORDS],
            (unsigned long long)counts[COUNT_FROM_VRAM_WORDS], (unsigned long long)counts[COUNT_OTHER]);
    fprintf(out, "  GPUSTAT bits set by commands %08x, frames %llu\n", stat_bits, (unsigned long long)psx_frames);
}
