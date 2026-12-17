/* psyq-recomp runtime: clean-room direct libgpu replacement (Phase 4).
 *
 * Replaces the hardware-touching PSY-Q libgpu boundary (ResetGraph, SetGraphDebug,
 * DrawSyncCallback, SetDispMask, DrawSync, ClearImage, LoadImage, StoreImage, MoveImage,
 * ClearOTagR, DrawPrim, DrawOTag, PutDrawEnv, PutDispEnv, SetVideoMode/GetVideoMode)
 * directly over the host GPU renderer (psx_gpu_gp0, psx_gpu_gp1, psx_gpu_read_word,
 * psx_gpu_direct_otag, psx_gpu_direct_otc_clear), with zero GPU MMIO (1F801810..1F801817),
 * zero DMA2 (GPU), and zero DMA6 (OTC).
 *
 * Once a game routes its libgpu boundary here, `--disable-device gpu` switches off the
 * GPU register model, DMA2, and DMA6 completely while preserving pixel-accurate rendering.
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

static void invoke_draw_sync_cb(psx_cpu *c, uint32_t pc) {
    if (!draw_sync_cb) return;
    uint32_t saved_r[32];
    uint32_t saved_hi = c->hi, saved_lo = c->lo, saved_pc = c->pc;
    memcpy(saved_r, c->r, sizeof saved_r);
    c->r[29] = (c->r[29] - 32u) & ~3u;
    psx_call(c, draw_sync_cb, pc);
    memcpy(c->r, saved_r, sizeof saved_r);
    c->hi = saved_hi;
    c->lo = saved_lo;
    c->pc = saved_pc;
}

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
    c->r[2] = 0u;
}

void psx_libgpu_direct_init_guest_env(uint32_t env_addr) {
    if (!env_addr) return;
    uint8_t hdr[8] = { 2u, 1u, 0u, (uint8_t)(video_mode & 1u), 0x00u, 0x04u, 0x00u, 0x02u };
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
    c->r[2] = 0u;
}

void psx_libgpu_direct_draw_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = 0u;   /* host GPU commands complete synchronously */
}

void psx_libgpu_direct_clear_image(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t rb[8];
    psx_guest_read(c->r[4], rb, sizeof rb);
    int16_t x = rd_i16(rb + 0), y = rd_i16(rb + 2), w = rd_i16(rb + 4), h = rd_i16(rb + 6);
    if (w <= 0 || h <= 0) { c->r[2] = 0xFFFFFFFFu; return; }
    uint32_t r = c->r[5] & 0xFFu, g = c->r[6] & 0xFFu, b = c->r[7] & 0xFFu;
    psx_gpu_gp0(0x02000000u | (b << 16) | (g << 8) | r);
    psx_gpu_gp0(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    psx_gpu_gp0(((uint32_t)(uint16_t)h << 16) | (uint16_t)w);
    psx_note_progress();
    c->r[2] = 1u;
}

void psx_libgpu_direct_load_image(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t rb[8];
    psx_guest_read(c->r[4], rb, sizeof rb);
    int16_t x = rd_i16(rb + 0), y = rd_i16(rb + 2), w = rd_i16(rb + 4), h = rd_i16(rb + 6);
    if (w <= 0 || h <= 0) { c->r[2] = 0xFFFFFFFFu; return; }
    uint32_t src = c->r[5];
    uint32_t nwords = ((uint32_t)(uint16_t)w * (uint32_t)(uint16_t)h + 1u) / 2u;
    psx_gpu_gp0(0xA0000000u);
    psx_gpu_gp0(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    psx_gpu_gp0(((uint32_t)(uint16_t)h << 16) | (uint16_t)w);
    for (uint32_t i = 0; i < nwords; i++) {
        uint32_t word;
        psx_guest_read(src + i * 4u, &word, 4u);
        psx_gpu_gp0(word);
    }
    psx_note_progress();
    c->r[2] = 1u;
}

void psx_libgpu_direct_store_image(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t rb[8];
    psx_guest_read(c->r[4], rb, sizeof rb);
    int16_t x = rd_i16(rb + 0), y = rd_i16(rb + 2), w = rd_i16(rb + 4), h = rd_i16(rb + 6);
    if (w <= 0 || h <= 0) { c->r[2] = 0xFFFFFFFFu; return; }
    uint32_t dst = c->r[5];
    uint32_t nwords = ((uint32_t)(uint16_t)w * (uint32_t)(uint16_t)h + 1u) / 2u;
    psx_gpu_gp0(0xC0000000u);
    psx_gpu_gp0(((uint32_t)(uint16_t)y << 16) | (uint16_t)x);
    psx_gpu_gp0(((uint32_t)(uint16_t)h << 16) | (uint16_t)w);
    for (uint32_t i = 0; i < nwords; i++) {
        uint32_t word = psx_gpu_read_word();
        psx_guest_write(dst + i * 4u, &word, 4u);
    }
    psx_note_progress();
    c->r[2] = 1u;
}

void psx_libgpu_direct_move_image(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t rb[8];
    psx_guest_read(c->r[4], rb, sizeof rb);
    int16_t sx = rd_i16(rb + 0), sy = rd_i16(rb + 2), w = rd_i16(rb + 4), h = rd_i16(rb + 6);
    if (w <= 0 || h <= 0) { c->r[2] = 0xFFFFFFFFu; return; }
    uint16_t dx = (uint16_t)c->r[5], dy = (uint16_t)c->r[6];
    psx_gpu_gp0(0x80000000u);
    psx_gpu_gp0(((uint32_t)(uint16_t)sy << 16) | (uint16_t)sx);
    psx_gpu_gp0(((uint32_t)dy << 16) | dx);
    psx_gpu_gp0(((uint32_t)(uint16_t)h << 16) | (uint16_t)w);
    psx_note_progress();
    c->r[2] = 1u;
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
        psx_gpu_gp0(word);
    }
    psx_note_progress();
    c->r[2] = 0u;
}

void psx_libgpu_direct_draw_otag(psx_cpu *c, uint32_t pc) {
    psx_gpu_direct_otag(c->r[4]);
    invoke_draw_sync_cb(c, pc);
    c->r[2] = 0u;
}

void psx_libgpu_direct_put_draw_env(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr = c->r[4];
    uint8_t env[92];
    psx_guest_read(addr, env, sizeof env);
    memcpy(saved_draw_env, env, sizeof env);

    int16_t cx = rd_i16(env + 0), cy = rd_i16(env + 2);
    int16_t cw = rd_i16(env + 4), ch = rd_i16(env + 6);
    int16_t ox = rd_i16(env + 8), oy = rd_i16(env + 10);
    int16_t twx = rd_i16(env + 12), twy = rd_i16(env + 14);
    int16_t tww = rd_i16(env + 16), twh = rd_i16(env + 18);
    uint16_t tpage = rd_u16(env + 20);
    uint8_t dtd = env[22], dfe = env[23], isbg = env[24];
    uint8_t r0 = env[25], g0 = env[26], b0 = env[27];

    /* GP0(E1h): draw mode (tpage, dither, draw-to-display). */
    uint32_t e1 = 0xE1000000u | (tpage & 0x09FFu) | (dtd ? 0x0200u : 0u) | (dfe ? 0x0400u : 0u);
    /* GP0(E2h): texture window (psx-spx "Texture Window"). */
    uint32_t t0 = ((uint32_t)(uint8_t)twx) >> 3;
    uint32_t t1 = ((0u - (uint32_t)(uint16_t)tww) & 0xFFu) >> 3;
    uint32_t t2 = ((uint32_t)(uint8_t)twy) >> 3;
    uint32_t t3 = ((0u - (uint32_t)(uint16_t)twh) & 0xFFu) >> 3;
    uint32_t e2 = 0xE2000000u | (t0 << 10) | (t2 << 15) | (t3 << 5) | t1;
    /* GP0(E3h/E4h): drawing area top-left and bottom-right. */
    int32_t x1 = cx < 0 ? 0 : (cx > 1023 ? 1023 : cx);
    int32_t y1 = cy < 0 ? 0 : (cy > 511 ? 511 : cy);
    int32_t x2 = cx + cw - 1;
    int32_t y2 = cy + ch - 1;
    if (x2 < 0) x2 = 0; else if (x2 > 1023) x2 = 1023;
    if (y2 < 0) y2 = 0; else if (y2 > 511) y2 = 511;
    uint32_t e3 = 0xE3000000u | ((uint32_t)x1 & 0x3FFu) | (((uint32_t)y1 & 0x3FFu) << 10);
    uint32_t e4 = 0xE4000000u | ((uint32_t)x2 & 0x3FFu) | (((uint32_t)y2 & 0x3FFu) << 10);
    /* GP0(E5h): drawing offset. */
    uint32_t e5 = 0xE5000000u | ((uint32_t)(uint16_t)ox & 0x7FFu) | (((uint32_t)(uint16_t)oy & 0x7FFu) << 11);

    psx_gpu_gp0(e1);
    psx_gpu_gp0(e2);
    psx_gpu_gp0(e3);
    psx_gpu_gp0(e4);
    psx_gpu_gp0(e5);
    if (isbg && cw > 0 && ch > 0) {
        psx_gpu_gp0(0x02000000u | ((uint32_t)b0 << 16) | ((uint32_t)g0 << 8) | r0);
        psx_gpu_gp0(((uint32_t)(uint16_t)cy << 16) | (uint16_t)cx);
        psx_gpu_gp0(((uint32_t)(uint16_t)ch << 16) | (uint16_t)cw);
    }
    psx_note_progress();
    c->r[2] = addr;
}

void psx_libgpu_direct_put_disp_env(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr = c->r[4];
    uint8_t env[20];
    psx_guest_read(addr, env, sizeof env);
    memcpy(saved_disp_env, env, sizeof env);

    int16_t dx = rd_i16(env + 0), dy = rd_i16(env + 2);
    int16_t dw = rd_i16(env + 4), dh = rd_i16(env + 6);
    int16_t sx = rd_i16(env + 8), sy = rd_i16(env + 10);
    int16_t sw = rd_i16(env + 12), sh = rd_i16(env + 14);
    uint8_t isinter = env[16], isrgb24 = env[17];

    /* GP1(05h): display VRAM start. */
    psx_gpu_gp1(0x05000000u | ((uint32_t)(uint16_t)dx & 0x3FFu) | (((uint32_t)(uint16_t)dy & 0x3FFu) << 10));

    /* GP1(08h): display mode (psx-spx "GP1(08h) - Display mode"). */
    uint32_t mode = 0x08000000u;
    if (video_mode) mode |= 0x0008u;
    if (isrgb24) mode |= 0x0010u;
    if (isinter) mode |= 0x0020u;
    if (dw < 281) {
        /* 256: hres1=0 */
    } else if (dw < 353) {
        mode |= 0x0001u;   /* 320 */
    } else if (dw < 401) {
        mode |= 0x0040u;   /* 368 */
    } else if (dw < 561) {
        mode |= 0x0002u;   /* 512 */
    } else {
        mode |= 0x0003u;   /* 640 */
    }
    if ((video_mode && dh >= 289) || (!video_mode && dh >= 257)) mode |= 0x0024u;
    psx_gpu_gp1(mode);

    /* GP1(06h): horizontal display range. */
    int32_t left = 0x260 + sx * 8;
    int32_t spread = sw ? (sw * 10) : 0xA00;
    int32_t right = left + spread;
    if (left < 500) left = 500; else if (left > 3250) left = 3250;
    if (right < left + 32) right = left + 32; else if (right > 3290) right = 3290;
    psx_gpu_gp1(0x06000000u | ((uint32_t)left & 0xFFFu) | (((uint32_t)right & 0xFFFu) << 12));

    /* GP1(07h): vertical display range. */
    int32_t top = (video_mode ? 19 : 16) + sy;
    int32_t bottom = top + (sh ? sh : (video_mode ? 256 : 240));
    if (top < 16) top = 16; else if (top > 257) top = 257;
    if (bottom < top + 2) bottom = top + 2; else if (bottom > (video_mode ? 314 : 258)) bottom = video_mode ? 314 : 258;
    psx_gpu_gp1(0x07000000u | ((uint32_t)top & 0x3FFu) | (((uint32_t)bottom & 0x3FFu) << 10));

    psx_note_progress();
    c->r[2] = addr;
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
