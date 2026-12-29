/* psyq-recomp runtime: native libgpu (Phase 4).
 *
 * The library's calls that reach the GPU, over the runtime's renderer (psx_gpu_gp0, psx_gpu_gp1,
 * psx_gpu_direct_*): ResetGraph, SetGraphDebug, DrawSyncCallback, SetDispMask, DrawSync, ClearImage,
 * ClearImage2, LoadImage, StoreImage, MoveImage, ClearOTag, ClearOTagR, DrawPrim, DrawOTag, PutDrawEnv,
 * PutDispEnv, GetDrawEnv, GetDispEnv, SetVideoMode and GetVideoMode. No GPU register, DMA2 or DMA6 is
 * touched, so those models can be switched off (--disable-device gpu).
 *
 * The drawing queue always looks empty: the calls that answer a place in it answer 0, and DrawSync has
 * nothing to wait for. Every operation is finished when its call returns, except DrawOTag: its list is read
 * only when the game could notice (psx_gpu_finish_list), so what it adds to the list meanwhile is drawn, as
 * on the console. ClearOTag touches no hardware and is here only because clearing a list is such a moment.
 *
 * Checked against the original with tools/compare_calls.py (OpenMKSF's probes/libgpu.txt). Three things are
 * left different on purpose: an empty rectangle clears nothing (the original clears as far as it can); a clear reaches
 * the displayed area whatever the drawing environment says (the original's depends on the rectangle); and
 * the last entry ClearOTagR writes ends the list, where the original's points to a terminator of its own.
 */
#include <string.h>

#include "devices.h"

static uint32_t draw_sync_cb;
static uint32_t video_mode;   /* 0 = NTSC, 1 = PAL */
static uint32_t graph_debug;
static uint8_t saved_draw_env[92];
static uint8_t saved_disp_env[20];

void psx_libgpu_direct_reset(void) {
    draw_sync_cb = 0;
    video_mode = 0;
    graph_debug = 0;
    memset(saved_draw_env, 0, sizeof saved_draw_env);
    memset(saved_disp_env, 0, sizeof saved_disp_env);
}

static int16_t rd_i16(const uint8_t *p) {
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

typedef struct rect { int x, y, w, h; } rect;          /* a RECT: four signed halfwords */

static rect parse_rect(const uint8_t *p) {
    rect r = { rd_i16(p), rd_i16(p + 2), rd_i16(p + 4), rd_i16(p + 6) };
    return r;
}
static rect guest_rect(uint32_t address) {
    uint8_t raw[8];
    psx_guest_read(address, raw, sizeof raw);
    return parse_rect(raw);
}
static uint32_t pair(int low, int high) { return ((uint32_t)high << 16) | ((uint32_t)low & 0xFFFFu); }
static int clamp(int v, int low, int high) { return v < low ? low : v > high ? high : v; }

/* The queue has run dry: the game's draw-sync callback, from the interrupt that would have told it. */
static void queue_done(psx_cpu *c, uint32_t pc) { psx_libetc_deliver(c, pc, IRQ_DMA, draw_sync_cb, 0, NULL); }

/* A rectangle of VRAM in one colour: exactly the part of it that exists, whatever the mask settings,
 * which are left off. No more than 1023 x 511 at a time. */
static void clear(rect r, uint32_t rgb) {
    int max_h = psx_gpu_vram_2mb() ? 1024 : 512;
    int x1 = clamp(r.x, 0, 1024), y1 = clamp(r.y, 0, max_h);
    int x2 = clamp(r.x + clamp(r.w, 0, 1023), x1, 1024), y2 = clamp(r.y + clamp(r.h, 0, max_h - 1), y1, max_h);
    psx_gpu_gp0(0xE6000000u);
    psx_gpu_direct_fill((uint32_t)x1, (uint32_t)y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1), rgb);
}

/* ResetGraph(mode): 0 and 5 reset everything, 3 leaves the display as it is, 1 only empties the queue. */
void psx_libgpu_direct_reset_graph(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr) {
    uint32_t mode = c->r[4] & 7u;
    if (mode == 0u || mode == 3u || mode == 5u) {
        if (reset_cb_addr) {
            uint32_t saved_a0 = c->r[4];
            psx_call(c, reset_cb_addr, pc);
            c->r[4] = saved_a0;
        }
        draw_sync_cb = 0;
        if (mode == 3u) {
            /* Warm reset: clear command queue and IRQ without resetting display mode/enable. */
            psx_gpu_gp1(0x02000000u);
            psx_gpu_gp1(0x01000000u);
        } else {
            psx_gpu_gp1(0x00000000u);   /* GP1(00h): reset GPU */
            psx_gpu_gp1(0x03000001u);   /* GP1(03h): display off until SetDispMask(1) */
        }
        psx_note_progress();
    } else if (mode == 1u) {
        psx_gpu_gp1(0x02000000u);   /* GP1(02h): acknowledge GPU IRQ */
        psx_gpu_gp1(0x01000000u);   /* GP1(01h): reset command buffer */
    }
    c->r[2] = mode == 0u;           /* the kind of GPU found */
}

void psx_libgpu_direct_init_guest_env(uint32_t env_addr) {
    if (!env_addr) return;
    uint8_t hi_h = psx_gpu_vram_2mb() ? 0x04u : 0x02u;
    uint8_t hdr[8] = { 2u, 1u, 0u, (uint8_t)(video_mode & 1u), 0x00u, 0x04u, 0x00u, hi_h };
    psx_guest_write(env_addr, hdr, sizeof hdr);
}

void psx_libgpu_direct_set_debug(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = graph_debug;
    graph_debug = c->r[4];
    c->r[2] = old;
}

void psx_libgpu_direct_draw_sync_cb(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = draw_sync_cb;
    draw_sync_cb = c->r[4];
    c->r[2] = old;
}

void psx_libgpu_direct_set_disp_mask(psx_cpu *c, uint32_t pc) {
    (void)pc;
    psx_gpu_gp1(0x03000000u | (c->r[4] ? 0u : 1u));
    psx_note_progress();
}

void psx_libgpu_direct_draw_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    psx_gpu_finish_list();
    c->r[2] = 0u;   /* nothing else is ever left to draw */
}

/* ClearImage(rect, r, g, b), and ClearImage2, which also allows drawing to the displayed area. */
void psx_libgpu_direct_clear_image(psx_cpu *c, uint32_t pc) {
    clear(guest_rect(c->r[4]), (c->r[5] & 0xFFu) | (c->r[6] & 0xFFu) << 8 | (c->r[7] & 0xFFu) << 16);
    psx_note_progress();
    queue_done(c, pc);
    c->r[2] = 0u;
}

void psx_libgpu_direct_clear_image2(psx_cpu *c, uint32_t pc) {
    uint32_t st = psx_gpu_stat(c->cycles);
    uint32_t y2 = psx_gpu_vram_2mb() ? (((st >> 15) & 1u) << 11) : 0u;
    psx_gpu_gp0(0xE1000400u | (st & 0x3FFu) | y2);
    psx_libgpu_direct_clear_image(c, pc);
}

/* LoadImage(rect, pixels) and StoreImage(rect, pixels). An empty rectangle moves nothing. */
void psx_libgpu_direct_load_image(psx_cpu *c, uint32_t pc) {
    rect r = guest_rect(c->r[4]);
    uint32_t src = c->r[5];
    c->r[2] = 0u;
    if (r.w <= 0 || r.h <= 0) return;
    psx_gpu_gp0(0xA0000000u);
    psx_gpu_gp0(pair(r.x, r.y));
    psx_gpu_gp0(pair(r.w, r.h));
    for (uint32_t i = 0; i < ((uint32_t)r.w * (uint32_t)r.h + 1u) / 2u; i++) {
        uint32_t word;
        psx_guest_read(src + i * 4u, &word, 4u);
        psx_gpu_gp0(word);
    }
    psx_note_progress();
    queue_done(c, pc);
}

void psx_libgpu_direct_store_image(psx_cpu *c, uint32_t pc) {
    rect r = guest_rect(c->r[4]);
    uint32_t dst = c->r[5];
    c->r[2] = 0u;
    if (r.w <= 0 || r.h <= 0) return;
    psx_gpu_gp0(0xC0000000u);
    psx_gpu_gp0(pair(r.x, r.y));
    psx_gpu_gp0(pair(r.w, r.h));
    for (uint32_t i = 0; i < ((uint32_t)r.w * (uint32_t)r.h + 1u) / 2u; i++) {
        uint32_t word = psx_gpu_read_word();
        psx_guest_write(dst + i * 4u, &word, 4u);
    }
    psx_note_progress();
    queue_done(c, pc);
}

/* MoveImage(rect, x, y): -1 for an empty rectangle. */
void psx_libgpu_direct_move_image(psx_cpu *c, uint32_t pc) {
    rect r = guest_rect(c->r[4]);
    if (r.w <= 0 || r.h <= 0) { c->r[2] = 0xFFFFFFFFu; return; }
    psx_gpu_gp0(0x80000000u);
    psx_gpu_gp0(pair(r.x, r.y));
    psx_gpu_gp0(pair((int)c->r[5], (int)c->r[6]));
    psx_gpu_gp0(pair(r.w, r.h));
    psx_note_progress();
    queue_done(c, pc);
    c->r[2] = 0u;
}

/* ClearOTag(ot, n): each entry points to the next and the last one ends the list. Answers the last entry. */
void psx_libgpu_direct_clear_otag(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t ot = c->r[4], n = c->r[5];
    psx_gpu_finish_list();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t next = (i + 1u < n) ? ((ot + (i + 1u) * 4u) & 0x00FFFFFFu) : 0x00FFFFFFu;
        psx_guest_write(ot + i * 4u, &next, 4u);
    }
    c->r[2] = n ? ot + (n - 1u) * 4u : ot;
}

void psx_libgpu_direct_clear_otag_r(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t ot = c->r[4], n = c->r[5];
    psx_gpu_direct_otc_clear(ot, n);
    c->r[2] = ot;
}

void psx_libgpu_direct_draw_prim(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t p = c->r[4];
    uint32_t hdr = 0;
    psx_guest_read(p, &hdr, 4u);
    uint32_t count = hdr >> 24;
    for (uint32_t i = 1; i <= count; i++) {
        uint32_t word;
        psx_guest_read(p + i * 4u, &word, 4u);
        psx_gpu_gp0_from(p + i * 4u, word);
    }
    psx_note_progress();
}

void psx_libgpu_direct_draw_otag(psx_cpu *c, uint32_t pc) {
    psx_gpu_direct_otag(c->r[4]);
    if (draw_sync_cb) psx_gpu_finish_list();   /* the game wants to hear when it is drawn */
    queue_done(c, pc);
}

/* PutDrawEnv(env): a DRAWENV is the drawing area (a RECT), the offset, the texture window (a RECT), the
 * texture page, then dither, draw-to-display, background and its colour as bytes. */
void psx_libgpu_direct_put_draw_env(psx_cpu *c, uint32_t pc) {
    uint8_t *env = saved_draw_env;
    psx_guest_read(c->r[4], env, sizeof saved_draw_env);
    rect area = parse_rect(env), window = parse_rect(env + 12);
    int ox = rd_i16(env + 8), oy = rd_i16(env + 10);

    /* The texture window's mask and offset count in 8-pixel steps (psx-spx, "GP0(E2h)"). */
    uint32_t mask_x = (uint32_t)(-window.w & 0xFF) >> 3, mask_y = (uint32_t)(-window.h & 0xFF) >> 3;
    uint32_t from_x = (uint32_t)(window.x & 0xFF) >> 3, from_y = (uint32_t)(window.y & 0xFF) >> 3;
    int max_y = psx_gpu_vram_2mb() ? 1023 : 511;
    int x1 = clamp(area.x, 0, 1023), y1 = clamp(area.y, 0, max_y);
    int x2 = clamp(area.x + area.w - 1, 0, 1023), y2 = clamp(area.y + area.h - 1, 0, max_y);

    psx_gpu_gp0(0xE1000000u | (rd_u16(env + 20) & 0x09FFu) | (env[22] ? 0x0200u : 0u) | (env[23] ? 0x0400u : 0u));
    psx_gpu_gp0(0xE2000000u | from_y << 15 | from_x << 10 | mask_y << 5 | mask_x);
    psx_gpu_gp0(0xE3000000u | (uint32_t)y1 << 10 | (uint32_t)x1);
    psx_gpu_gp0(0xE4000000u | (uint32_t)y2 << 10 | (uint32_t)x2);
    psx_gpu_gp0(0xE5000000u | ((uint32_t)oy & 0x7FFu) << 11 | ((uint32_t)ox & 0x7FFu));
    if (env[24]) clear(area, (uint32_t)env[25] | (uint32_t)env[26] << 8 | (uint32_t)env[27] << 16);
    psx_note_progress();
    queue_done(c, pc);
    c->r[2] = c->r[4];
}

/* PutDispEnv(env): a DISPENV is the area of VRAM to show, the screen area to show it in (both RECTs),
 * then interlace and 24-bit colour as bytes. A screen area counts pixels from the usual corner and
 * 256ths of the usual width; 0 is all of it. The edges were measured from the original for each width. */
void psx_libgpu_direct_put_disp_env(psx_cpu *c, uint32_t pc) {
    (void)pc;
    static const struct { int up_to; uint32_t mode; int clocks, left, wide; } widths[] = {
        {280, 0x00, 10, 590, 2560}, {352, 0x01, 8, 600, 2560}, {400, 0x40, 7, 539, 2688},     /* 256, 320, 368 */
        {560, 0x02, 5, 615, 2560}, {INT16_MAX, 0x03, 4, 620, 2560},                           /* 512, 640 */
    };
    uint8_t *env = saved_disp_env;
    psx_guest_read(c->r[4], env, sizeof saved_disp_env);
    rect area = parse_rect(env), screen = parse_rect(env + 8);
    unsigned n = 0;
    while (area.w > widths[n].up_to) n++;

    int pal = video_mode != 0, lines = pal ? 256 : 240, last = pal ? 314 : 258;
    int left = widths[n].left + screen.x * widths[n].clocks;
    int right = left + (screen.w ? screen.w : 256) * widths[n].wide / 256;
    left = clamp(left, 500, 3250);
    right = clamp(right, left + 4 * widths[n].clocks, 3290);
    int top = (pal ? 19 : 16) + screen.y;
    int bottom = top + (screen.h ? screen.h : lines);
    top = clamp(top, 16, last - 1);
    bottom = clamp(bottom, top + 2, last);

    psx_gpu_gp1(0x05000000u | ((uint32_t)area.y & 0x3FFu) << 10 | ((uint32_t)area.x & 0x3FFu));
    psx_gpu_gp1(0x06000000u | (uint32_t)right << 12 | (uint32_t)left);
    psx_gpu_gp1(0x07000000u | (uint32_t)bottom << 10 | (uint32_t)top);
    psx_gpu_gp1(0x08000000u | widths[n].mode | (pal ? 0x08u : 0u) | (env[17] ? 0x10u : 0u) | (env[16] ? 0x20u : 0u) |
                (area.h > lines + (pal ? 32 : 16) ? 0x24u : 0u));      /* more than fits: 480 lines, interlaced */
    psx_note_progress();
    c->r[2] = c->r[4];
}

void psx_libgpu_direct_get_draw_env(psx_cpu *c, uint32_t pc) {
    (void)pc;
    if (c->r[4]) psx_guest_write(c->r[4], saved_draw_env, sizeof saved_draw_env);
    c->r[2] = c->r[4];
}

void psx_libgpu_direct_get_disp_env(psx_cpu *c, uint32_t pc) {
    (void)pc;
    if (c->r[4]) psx_guest_write(c->r[4], saved_disp_env, sizeof saved_disp_env);
    c->r[2] = c->r[4];
}

void psx_libgpu_direct_set_video_mode(psx_cpu *c, uint32_t pc) {
    (void)pc;
    video_mode = c->r[4] ? 1u : 0u;
    c->r[2] = video_mode;
}

void psx_libgpu_direct_get_video_mode(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = video_mode;
}
