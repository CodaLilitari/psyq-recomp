/* psyq-recomp runtime: SDL3 GPU hardware-accelerated PlayStation renderer (Phase 4).
 *
 * Architecture:
 * - Guest thread records compact per-frame commands via psx_gpu_hw_sink (zero SDL_GPU calls on guest).
 * - At vblank, psx_gpu_hw_submit_frame() swaps the recorded command list to the main thread under a
 *   mutex+condition (preserving every VRAM upload and draw order, even when --unthrottled).
 * - Main thread uploads raw VRAM rects into vram_raw (1024x512 R16_UINT), rasterizes normal primitives
 *   at HD scale into vram_color (1024*S x 512*S R8G8B8A8_UNORM), and presents the active
 *   display area (15-bit HD vram_color or 24-bit byte-stream from vram_raw) to the swapchain.
 *   Destination-mask checks use native spans from gpu.c. Raw-only updates keep the sampler in
 *   sync with native drawing without flattening the HD presentation into 15-bit pixels.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_hw.h"
#include "gpu_hw_shaders.h"
#include "png_io.h"
#include "presentation.h"

enum {
    HW_VRAM_W = 1024,
    HW_VRAM_H = 512,
    PIPE_OPAQUE = 0,
    PIPE_ABR0 = 1,   /* 0.5*B + 0.5*F */
    PIPE_ABR1 = 2,   /* 1.0*B + 1.0*F */
    PIPE_ABR2 = 3,   /* 1.0*B - 1.0*F */
    PIPE_ABR3 = 4,   /* 1.0*B + 0.25*F */
    PIPE_COUNT = 5,
};

enum {
    FLAG_TEXTURED  = 1u << 0,
    FLAG_RAW       = 1u << 1,
    FLAG_DITHER    = 1u << 2,
    FLAG_VRAM_BLIT = 1u << 3,
    FLAG_MASK_SET  = 1u << 4,
    FLAG_IS_RECT   = 1u << 5,
    FLAG_VRAM_2MB  = 1u << 6,
    FLAG_IS_LINE   = 1u << 7,
    FLAG_PASS_SHIFT = 8u,        /* two bits */
    FLAG_LINE_SHIFT = 10u,       /* two bits, see stands_for_line */
    FLAG_LINE_UPRIGHT = 1u << 12,
};

typedef psx_render_vertex hw_vertex;

/* Some corners of the port's own triangles. */
typedef struct overlay_part {
    uint32_t first, count;
} overlay_part;

typedef enum hw_op_kind {
    OP_RESET = 0,
    OP_UPLOAD = 1,
    OP_FILL = 2,
    OP_DRAW = 3,
    OP_KEEP = 4,                 /* copy this part of the picture aside */
} hw_op_kind;

typedef struct hw_op {
    hw_op_kind kind;
    uint32_t x, y, w, h;
    uint32_t pix_off;            /* OP_UPLOAD: offset in frame->pixels (in uint16_t units) */
    uint8_t raw_only;            /* OP_UPLOAD: sampler refresh, no display blit or new texture bounds */
    uint8_t r, g, b;             /* OP_FILL */
    uint16_t fill_hw;            /* OP_FILL */
    int16_t clip_x1, clip_y1, clip_x2, clip_y2; /* OP_DRAW */
    uint8_t pipe;                /* OP_DRAW: PIPE_OPAQUE..PIPE_ABR3 */
    uint32_t vtx_first, vtx_count; /* OP_DRAW: range in frame->verts */
    overlay_part overlay;        /* OP_KEEP: what lies over that picture */
} hw_op;

/* Where a triangle's command came from, for the port's filter. */
typedef struct tri_source {
    uint32_t packet;
    int16_t origin[2];
} tri_source;

typedef struct hw_frame {
    hw_op *ops;
    uint32_t op_count, op_cap;
    hw_vertex *verts;
    uint32_t vtx_count, vtx_cap;
    tri_source *sources;         /* one per recorded triangle */
    uint32_t source_cap;
    psx_render_edit *edits;
    uint32_t edit_count, edit_cap;
    psx_render_patch *lines;     /* the second half of each whole line, see whole_line */
    uint32_t line_cap;
    uint16_t *pixels;
    uint32_t pix_count, pix_cap;
    psx_overlay_vertex *overlay; /* the port's own drawing, over kept pictures and over this frame */
    uint32_t overlay_count, overlay_cap;
    overlay_part over_frame;
    psx_gpu_hw_display_info disp;
    uint32_t vram_h;             /* 512 (1 MB) or 1024 (2 MB) active on guest when submitted */
    int had_3d;                  /* 1 if any GTE RTPS/RTPT executed during this frame */
    int fills_wide;              /* the port arranged this frame for a wide screen */
    int shows_kept;              /* at least one triangle shows the kept picture */
    int has_lines;               /* at least one triangle stands for a whole line */
} hw_frame;

typedef struct prim_uniforms {
    uint32_t res_scale;
    uint32_t filter_mode;
    uint32_t dither_mode;
    uint32_t hd_enabled;
    float hd_x0;
    float hd_y0;
    float hd_inv_w;
    float hd_inv_h;
} prim_uniforms;

typedef struct present_uniforms {
    uint32_t disp_x;
    uint32_t disp_y;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t res_scale;
    uint32_t rgb24;
    uint32_t disabled;
    uint32_t vram_h;
} present_uniforms;

typedef struct sub_rect {
    uint32_t sx, sy;     /* offset inside source (w, h) block */
    uint32_t dx, dy;     /* non-wrapping destination in 1024x512 VRAM */
    uint32_t w, h;
} sub_rect;

typedef struct pending_quad {
    uint32_t vtx_first, vtx_count;
} pending_quad;

/* ---- VRAM region tracking & HD texture pack structures ---------------------------------------- */
enum {
    VRAM_REGIONS_MAX = 2048,
    TEX_CACHE_SIZE   = 512,   /* power of 2 direct-mapped cache */
};

typedef struct vram_region {
    uint16_t x, y, w, h;
} vram_region;

typedef struct pack_alias {
    uint64_t hash;
    int index;
} pack_alias;

typedef struct pack_entry {
    uint64_t hash;
    char *path;
    SDL_GPUTexture *gpu_tex;
    uint32_t w, h;
    int load_failed;
    int upload_queued;
    uint8_t *staged_rgba;        /* temporary decoded RGBA awaiting copy-pass upload */
} pack_entry;

typedef struct tex_cache_entry {
    uint32_t gen;
    uint16_t tpage;
    uint16_t clut;
    uint16_t tx0, ty0, tw, th;
    uint64_t hash;
    int pack_idx;                /* -1 = no replacement in pack */
} tex_cache_entry;

enum { BIND_NATIVE = -1, BIND_KEPT = -2 };   /* PS1 native vram_raw; the kept picture */

typedef struct draw_hd_bind {
    int pack_idx;                /* index into pack_entries, or one of the above */
    float tx0, ty0, tw, th;      /* what the image covers on the page */
} draw_hd_bind;

struct psx_gpu_hw_ctx {
    SDL_Window *window;
    SDL_GPUDevice *dev;
    int has_swapchain;
    psx_gpu_hw_config cfg;
    uint32_t vram_h;                 /* 512 (1 MB default) or 1024 (2 MB System 12 VRAM) */
    psx_gpu_hw_display_info last_disp;
    int vram_color_inited;
    int vram_raw_inited;
    int pending_full_blit;
    int need_present;
    int frames_since_3d;         /* hysteresis counter for auto-pillarboxing 2D frames in wide mode */
    int fills_wide;              /* unless the port arranged the frame itself */
    uint64_t last_rtps_count;

    SDL_GPUTexture *vram_raw;        /* 1024 x vram_h R16_UINT */
    SDL_GPUTexture *vram_color;      /* 1024*S x vram_h*S R8G8B8A8_UNORM */
    SDL_GPUTexture *dummy_hd_tex;    /* 1x1 white RGBA8 bound to slot 1 when hd_enabled == 0 */
    SDL_GPUTexture *kept;            /* psx_render_keep's copy, or NULL */
    uint32_t kept_w, kept_h;         /* its size in real pixels */
    SDL_GPUSampler *samp_nearest;
    SDL_GPUSampler *samp_linear;
    SDL_GPUSampler *samp_linear_clamp;

    SDL_GPUGraphicsPipeline *prim_pipes[PIPE_COUNT];
    SDL_GPUGraphicsPipeline *present_swap_pipe;
    SDL_GPUGraphicsPipeline *present_rgba_pipe;
    SDL_GPUGraphicsPipeline *overlay_swap_pipe;
    SDL_GPUGraphicsPipeline *overlay_rgba_pipe;

    SDL_GPUBuffer *overlay_buf;      /* psx_render_overlay's triangles, as they go over the picture */
    SDL_GPUTransferBuffer *overlay_tbuf;
    uint32_t overlay_cap_bytes;
    overlay_part over_frame;         /* the part of it for the window */
    uint32_t shown_w, shown_h;       /* the last window's size in pixels */

    SDL_GPUBuffer *vbuf;
    SDL_GPUTransferBuffer *vbuf_tbuf;
    uint32_t vbuf_cap_bytes;

    SDL_GPUTransferBuffer *pix_tbuf;
    uint32_t pix_tbuf_cap_bytes;

    /* Staging scratch on main thread for op replay */
    pending_quad *blits;
    uint32_t blit_cap;

    /* Texture dumping & HD replacement pack state (main thread only) */
    uint16_t *vram_cpu;              /* 1024x512 exact CPU mirror (allocated only when dump/pack active) */
    uint32_t vram_gen;
    vram_region regions[VRAM_REGIONS_MAX];
    uint32_t region_count;
    tex_cache_entry tex_cache[TEX_CACHE_SIZE];

    char *dump_dir;
    uint64_t *dumped_hashes;         /* open-addressed hash set of already-dumped textures */
    uint32_t dumped_cap, dumped_count;

    pack_entry *pack_entries;
    uint32_t pack_count, pack_cap;
    int *pack_htab;                  /* open-addressed hash table -> index into pack_entries, -1 empty */
    uint32_t pack_hcap;
    pack_alias *pack_aliases;
    uint32_t alias_count;
    int pack_enabled;
    uint32_t pack_hits;

    draw_hd_bind *tri_binds;         /* per-triangle resolved HD binding during replay_frame */
    uint32_t tri_bind_cap;
    int *upload_queue;               /* indices into pack_entries queued for GPU upload this frame */
    uint32_t upload_queue_count, upload_queue_cap;

    /* 2-frame-in-flight fence ring (prevents unbounded CPU-ahead-of-GPU submissions) */
    SDL_GPUFence *fences[2];
    int fence_idx;

    /* Double-buffered frame handoff (guest -> main) */
    SDL_Mutex *mu;
    SDL_Condition *cond;
    hw_frame frames[2];
    int rec_idx;
    int has_pending;
    int shutting_down;
};

static psx_gpu_hw_ctx *active_ctx;

/* ---- dynamic array helpers -------------------------------------------------------------------- */
static int grow_array(void **ptr, uint32_t *cap, uint32_t need, size_t elem_size) {
    if (need <= *cap) return 1;
    uint32_t ncap = *cap ? *cap : 256u;
    while (ncap < need) {
        if (ncap > (1u << 28)) return 0;
        ncap *= 2u;
    }
    void *np = realloc(*ptr, (size_t)ncap * elem_size);
    if (!np) return 0;
    *ptr = np;
    *cap = ncap;
    return 1;
}

static void frame_clear(hw_frame *f) {
    f->op_count = 0;
    f->edit_count = 0;
    f->vtx_count = 0;
    f->pix_count = 0;
    f->shows_kept = 0;
    f->has_lines = 0;
    f->overlay_count = 0;
    f->over_frame.count = 0;
}

static void frame_free(hw_frame *f) {
    free(f->ops);
    free(f->sources);
    free(f->edits);
    free(f->lines);
    free(f->overlay);
    free(f->verts);
    free(f->pixels);
    memset(f, 0, sizeof *f);
}

/* Split a potentially-wrapping PS1/System 12 VRAM rect (x, y, w, h) into 1..4 non-wrapping sub-rects. */
static unsigned split_wrap_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                uint32_t vram_h, sub_rect out[4]) {
    x &= (HW_VRAM_W - 1u);
    y &= (vram_h - 1u);
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > vram_h) h = vram_h;
    if (!w || !h) return 0;

    uint32_t w0 = (x + w <= HW_VRAM_W) ? w : (HW_VRAM_W - x);
    uint32_t w1 = w - w0;
    uint32_t h0 = (y + h <= vram_h) ? h : (vram_h - y);
    uint32_t h1 = h - h0;

    unsigned n = 0;
    out[n++] = (sub_rect){0, 0, x, y, w0, h0};
    if (w1) out[n++] = (sub_rect){w0, 0, 0, y, w1, h0};
    if (h1) out[n++] = (sub_rect){0, h0, x, 0, w0, h1};
    if (w1 && h1) out[n++] = (sub_rect){w0, h0, 0, 0, w1, h1};
    return n;
}

/* The shape in which the window shows this picture. */
static float shown_shape(const psx_gpu_hw_ctx *ctx, const psx_gpu_hw_display_info *disp, int fills_wide) {
    float shape = psx_gpu_display_shape(disp);
    if (ctx->cfg.aspect == PSX_ASPECT_NATIVE) return disp->h ? (float)disp->w / (float)disp->h : shape;
    if (shape > 1.34f) return shape;     /* a movie in cinema format is wide already: as large as it fits, never stretched */
    if (ctx->cfg.aspect == PSX_ASPECT_16_9) return 16.0f / 9.0f;
    /* Bars beside 24-bit MDEC FMVs, and beside 2D menus and title screens the port did not arrange itself */
    if (ctx->cfg.aspect == PSX_ASPECT_16_9_WIDE && !disp->rgb24 && (ctx->frames_since_3d < 6 || fills_wide)) return 16.0f / 9.0f;
    return shape;
}

/* Ask the port for its own drawing over the picture at (x,y), and add that to the frame. It is for a kept picture of so
 * many lines, or for the window (0). */
static overlay_part ask_for_overlay(psx_gpu_hw_ctx *ctx, hw_frame *f, const psx_gpu_hw_display_info *disp,
                                    uint32_t x, uint32_t y, uint32_t lines) {
    overlay_part part = {f->overlay_count, 0};
    if (!psx_render_overlay || disp->rgb24 || disp->disabled || !disp->w || !disp->h) return part;
    SDL_LockMutex(ctx->mu);
    float shape = shown_shape(ctx, disp, psx_render_filter && psx_render_fills_wide);
    float tall = (float)ctx->shown_h, fits = (float)ctx->shown_w / shape;
    if (fits < tall) tall = fits;
    if (lines) tall = (float)lines * (float)ctx->cfg.res_scale;
    SDL_UnlockMutex(ctx->mu);
    psx_overlay_view view = {480.0f * shape, 480.0f, tall > 0.0f ? 480.0f / tall : 1.0f, (int32_t)x, (int32_t)y};
    const psx_overlay_vertex *v = NULL;
    uint32_t n = psx_render_overlay(&view, &v);
    if (!n || !v || n % 3u || n > 3u * 65536u ||
        !grow_array((void **)&f->overlay, &f->overlay_cap, f->overlay_count + n, sizeof *f->overlay)) return part;
    for (uint32_t i = 0; i < n; i++) {
        psx_overlay_vertex to = v[i];
        to.x = to.x / view.width * 2.0f - 1.0f;
        to.y = 1.0f - to.y / view.height * 2.0f;
        f->overlay[f->overlay_count++] = to;
    }
    part.count = n;
    return part;
}

/* ---- guest-thread recording callbacks (zero SDL_GPU calls) ------------------------------------ */
static void rec_reset(void) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx) return;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    frame_clear(f);
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;
    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_RESET;
}

static void record_pixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram, int raw_only) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx || !w || !h) return;
    uint32_t vh = psx_gpu_vram_2mb() ? 1024u : (uint32_t)HW_VRAM_H;
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > vh) h = vh;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    uint32_t count = w * h;
    if (!grow_array((void **)&f->pixels, &f->pix_cap, f->pix_count + count, sizeof(uint16_t))) return;
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;

    uint32_t off = f->pix_count;
    uint16_t *dst = f->pixels + off;
    uint32_t x0 = x & (HW_VRAM_W - 1u);
    uint32_t y0 = y & (vh - 1u);
    if (x0 + w <= HW_VRAM_W) {
        for (uint32_t row = 0; row < h; row++) {
            uint32_t sy = (y0 + row) & (vh - 1u);
            memcpy(dst + (size_t)row * w, vram + (size_t)sy * HW_VRAM_W + x0, (size_t)w * 2u);
        }
    } else {
        uint32_t first = HW_VRAM_W - x0;
        uint32_t second = w - first;
        for (uint32_t row = 0; row < h; row++) {
            uint32_t sy = (y0 + row) & (vh - 1u);
            const uint16_t *srow = vram + (size_t)sy * HW_VRAM_W;
            uint16_t *drow = dst + (size_t)row * w;
            memcpy(drow, srow + x0, (size_t)first * 2u);
            memcpy(drow + first, srow, (size_t)second * 2u);
        }
    }
    f->pix_count += count;

    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_UPLOAD;
    op->raw_only = (uint8_t)raw_only;
    op->x = x0; op->y = y0; op->w = w; op->h = h;
    op->pix_off = off;
}

static void rec_vram_upload(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram) {
    record_pixels(x, y, w, h, vram, 0);
}

static void rec_raw_upload(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram) {
    record_pixels(x, y, w, h, vram, 1);
}

static void rec_vram_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint8_t r, uint8_t g, uint8_t b, uint16_t hw) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx || !w || !h) return;
    uint32_t vh = psx_gpu_vram_2mb() ? 1024u : (uint32_t)HW_VRAM_H;
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > vh) h = vh;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;
    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_FILL;
    op->x = x & (HW_VRAM_W - 1u);
    op->y = y & (vh - 1u);
    op->w = w; op->h = h;
    op->r = r; op->g = g; op->b = b;
    op->fill_hw = hw;
}

static void rec_keep(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    uint32_t vh = psx_gpu_vram_2mb() ? 1024u : (uint32_t)HW_VRAM_H;
    if (!ctx || !w || !h || x >= HW_VRAM_W || y >= vh || w > HW_VRAM_W - x || h > vh - y) return;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;
    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_KEEP;
    op->x = x; op->y = y; op->w = w; op->h = h;
    if (!psx_render_overlay) return;
    psx_gpu_hw_display_info disp;
    psx_gpu_get_display_info(&disp);
    op->overlay = ask_for_overlay(ctx, f, &disp, x, y, h);
}

static void rec_vram_copy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                          uint8_t mask_set, uint8_t mask_check, const uint16_t *vram) {
    (void)sx; (void)sy; (void)mask_set; (void)mask_check;
    /* gpu.c has already applied the copy + mask rules into vram[]; upload the destination rect. */
    rec_vram_upload(dx, dy, w, h, vram);
}

static void rec_emit_tri_pass(hw_frame *f, const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st,
                              uint8_t pipe, uint32_t flags) {
    if (!grow_array((void **)&f->verts, &f->vtx_cap, f->vtx_count + 3u, sizeof(hw_vertex)) ||
        !grow_array((void **)&f->sources, &f->source_cap, f->vtx_count / 3u + 1u, sizeof *f->sources)) return;
    uint32_t first = f->vtx_count;
    f->sources[first / 3u] = (tri_source){st->packet, {st->origin_x, st->origin_y}};
    for (int i = 0; i < 3; i++) {
        hw_vertex *dst = &f->verts[f->vtx_count++];
        dst->x = v[i].x; dst->y = v[i].y;
        dst->u = v[i].u; dst->v = v[i].v;
        dst->r = v[i].r; dst->g = v[i].g; dst->b = v[i].b; dst->a = 255u;
        dst->tpage = st->tpage;
        dst->clut = st->clut;
        dst->texwin = st->texwin;
        dst->flags = flags;
        dst->w = 1.0f;
    }
    if (f->op_count > 0) {
        hw_op *prev = &f->ops[f->op_count - 1u];
        if (prev->kind == OP_DRAW && prev->pipe == pipe &&
            prev->clip_x1 == st->clip_x1 && prev->clip_y1 == st->clip_y1 &&
            prev->clip_x2 == st->clip_x2 && prev->clip_y2 == st->clip_y2 &&
            prev->vtx_first + prev->vtx_count == first) {
            prev->vtx_count += 3u;
            return;
        }
    }
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;
    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_DRAW;
    op->clip_x1 = st->clip_x1; op->clip_y1 = st->clip_y1;
    op->clip_x2 = st->clip_x2; op->clip_y2 = st->clip_y2;
    op->pipe = pipe;
    op->vtx_first = first;
    op->vtx_count = 3u;
}

/* A triangle that is one line high with a level upper edge, or one column wide with an upright left edge, covers that
 * whole line or column on the console, for the corners of its pixels lie on that edge. The answer names the corner
 * across from it, counted from 1. */
static uint32_t stands_for_line(const psx_gpu_hw_vtx v[3]) {
    for (uint32_t i = 0; i < 3; i++) {
        const psx_gpu_hw_vtx *a = &v[(i + 1u) % 3u], *b = &v[(i + 2u) % 3u];
        if (a->y == b->y && v[i].y == a->y + 1.0f) return (i + 1u) << FLAG_LINE_SHIFT;
        if (a->x == b->x && v[i].x == a->x + 1.0f) return (i + 1u) << FLAG_LINE_SHIFT | FLAG_LINE_UPRIGHT;
    }
    return 0;
}

static void rec_tri(const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx) return;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    uint32_t base_flags =
        (st->textured ? FLAG_TEXTURED : 0u) |
        (st->raw      ? FLAG_RAW      : 0u) |
        (st->dither   ? FLAG_DITHER   : 0u) |
        (st->mask_set ? FLAG_MASK_SET : 0u) |
        (st->is_rect  ? FLAG_IS_RECT  : 0u) |
        (st->is_line  ? FLAG_IS_LINE  : 0u) |
        (psx_gpu_vram_2mb() ? FLAG_VRAM_2MB : 0u);
    uint8_t abr_pipe = (uint8_t)(PIPE_ABR0 + ((st->tpage >> 5u) & 3u));
    if (!st->is_rect && !st->is_line && !st->is_half) {
        uint32_t line = stands_for_line(v);
        base_flags |= line;
        if (line) f->has_lines = 1;
    }
    if (!st->abe) {
        rec_emit_tri_pass(f, v, st, PIPE_OPAQUE, base_flags);
    } else if (!st->textured) {
        rec_emit_tri_pass(f, v, st, abr_pipe, base_flags);
    } else {
        /* Textured semi-transparent primitive: bit15==0 texels draw opaque, bit15==1 blend via abr. */
        rec_emit_tri_pass(f, v, st, PIPE_OPAQUE, base_flags | (1u << FLAG_PASS_SHIFT));
        rec_emit_tri_pass(f, v, st, abr_pipe,    base_flags | (2u << FLAG_PASS_SHIFT));
    }
}

static const psx_gpu_hw_sink hw_sink_table = {
    rec_reset,
    rec_vram_upload,
    rec_vram_fill,
    rec_vram_copy,
    rec_tri,
    rec_raw_upload,
    rec_keep,
};

/* ---- SDL_GPU shader & pipeline creation ------------------------------------------------------- */
static SDL_GPUShader *create_shader(SDL_GPUDevice *dev, SDL_GPUShaderStage stage,
                                    const uint8_t *spv, size_t spv_len,
                                    const uint8_t *dxil, size_t dxil_len,
                                    uint32_t num_samplers, uint32_t num_uniforms) {
    SDL_GPUShaderFormat avail = SDL_GetGPUShaderFormats(dev);
    SDL_GPUShaderCreateInfo info;
    memset(&info, 0, sizeof info);
    info.entrypoint = "main";
    info.stage = stage;
    info.num_samplers = num_samplers;
    info.num_uniform_buffers = num_uniforms;
    if (avail & SDL_GPU_SHADERFORMAT_SPIRV) {
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.code = spv;
        info.code_size = spv_len;
    } else if (avail & SDL_GPU_SHADERFORMAT_DXIL) {
        info.format = SDL_GPU_SHADERFORMAT_DXIL;
        info.code = dxil;
        info.code_size = dxil_len;
    } else {
        return NULL;
    }
    return SDL_CreateGPUShader(dev, &info);
}

static SDL_GPUGraphicsPipeline *create_prim_pipeline(SDL_GPUDevice *dev, SDL_GPUShader *vs,
                                                     SDL_GPUShader *fs, int pipe_kind) {
    SDL_GPUVertexBufferDescription vbd;
    memset(&vbd, 0, sizeof vbd);
    vbd.slot = 0;
    vbd.pitch = sizeof(hw_vertex);
    vbd.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

    SDL_GPUVertexAttribute attrs[5];
    memset(attrs, 0, sizeof attrs);
    attrs[0].location = 0; attrs[0].buffer_slot = 0;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2; attrs[0].offset = offsetof(hw_vertex, x);
    attrs[1].location = 1; attrs[1].buffer_slot = 0;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2; attrs[1].offset = offsetof(hw_vertex, u);
    attrs[2].location = 2; attrs[2].buffer_slot = 0;
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM; attrs[2].offset = offsetof(hw_vertex, r);
    attrs[3].location = 3; attrs[3].buffer_slot = 0;
    attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_UINT4; attrs[3].offset = offsetof(hw_vertex, tpage);
    attrs[4].location = 4; attrs[4].buffer_slot = 0;
    attrs[4].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT; attrs[4].offset = offsetof(hw_vertex, w);

    SDL_GPUColorTargetDescription ctd;
    memset(&ctd, 0, sizeof ctd);
    ctd.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ctd.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    ctd.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    ctd.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    switch (pipe_kind) {
    case PIPE_OPAQUE:
        ctd.blend_state.enable_blend = false;
        break;
    case PIPE_ABR0: /* 0.5*B + 0.5*F */
        ctd.blend_state.enable_blend = true;
        ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
        ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
        ctd.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case PIPE_ABR1: /* B + F */
        ctd.blend_state.enable_blend = true;
        ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ctd.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case PIPE_ABR2: /* B - F */
        ctd.blend_state.enable_blend = true;
        ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ctd.blend_state.color_blend_op = SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
        break;
    case PIPE_ABR3: /* B + 0.25*F */
        ctd.blend_state.enable_blend = true;
        ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
        ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ctd.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    }

    SDL_GPUGraphicsPipelineCreateInfo info;
    memset(&info, 0, sizeof info);
    info.vertex_shader = vs;
    info.fragment_shader = fs;
    info.vertex_input_state.vertex_buffer_descriptions = &vbd;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attrs;
    info.vertex_input_state.num_vertex_attributes = 5;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.target_info.color_target_descriptions = &ctd;
    info.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(dev, &info);
}

static SDL_GPUGraphicsPipeline *create_present_pipeline(SDL_GPUDevice *dev, SDL_GPUShader *vs,
                                                        SDL_GPUShader *fs, SDL_GPUTextureFormat fmt) {
    SDL_GPUColorTargetDescription ctd;
    memset(&ctd, 0, sizeof ctd);
    ctd.format = fmt;
    ctd.blend_state.enable_blend = false;

    SDL_GPUGraphicsPipelineCreateInfo info;
    memset(&info, 0, sizeof info);
    info.vertex_shader = vs;
    info.fragment_shader = fs;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.target_info.color_target_descriptions = &ctd;
    info.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(dev, &info);
}

/* The port's own drawing. Its colors are multiplied with their opacity already. */
static SDL_GPUGraphicsPipeline *create_overlay_pipeline(SDL_GPUDevice *dev, SDL_GPUShader *vs,
                                                        SDL_GPUShader *fs, SDL_GPUTextureFormat fmt) {
    SDL_GPUVertexBufferDescription vbd;
    memset(&vbd, 0, sizeof vbd);
    vbd.pitch = sizeof(psx_overlay_vertex);
    vbd.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

    SDL_GPUVertexAttribute attrs[2];
    memset(attrs, 0, sizeof attrs);
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attrs[0].offset = offsetof(psx_overlay_vertex, x);
    attrs[1].location = 1;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[1].offset = offsetof(psx_overlay_vertex, r);

    SDL_GPUColorTargetDescription ctd;
    memset(&ctd, 0, sizeof ctd);
    ctd.format = fmt;
    ctd.blend_state.enable_blend = true;
    ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    ctd.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
    ctd.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    ctd.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    ctd.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

    SDL_GPUGraphicsPipelineCreateInfo info;
    memset(&info, 0, sizeof info);
    info.vertex_shader = vs;
    info.fragment_shader = fs;
    info.vertex_input_state.vertex_buffer_descriptions = &vbd;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attrs;
    info.vertex_input_state.num_vertex_attributes = 2;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.target_info.color_target_descriptions = &ctd;
    info.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(dev, &info);
}

static int create_vram_color(psx_gpu_hw_ctx *ctx, int scale) {
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    SDL_GPUTextureCreateInfo ti;
    memset(&ti, 0, sizeof ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = (uint32_t)(HW_VRAM_W * scale);
    ti.height = ctx->vram_h * (uint32_t)scale;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *tex = SDL_CreateGPUTexture(ctx->dev, &ti);
    if (!tex) return 0;
    if (ctx->vram_color) SDL_ReleaseGPUTexture(ctx->dev, ctx->vram_color);
    ctx->vram_color = tex;
    ctx->cfg.res_scale = scale;
    ctx->vram_color_inited = 0;
    return 1;
}

static int ensure_vbuf(psx_gpu_hw_ctx *ctx, uint32_t need_bytes) {
    if (need_bytes <= ctx->vbuf_cap_bytes && ctx->vbuf && ctx->vbuf_tbuf) return 1;
    uint32_t cap = ctx->vbuf_cap_bytes ? ctx->vbuf_cap_bytes : (65536u * (uint32_t)sizeof(hw_vertex));
    while (cap < need_bytes) cap *= 2u;

    SDL_GPUBufferCreateInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
    bi.size = cap;
    SDL_GPUBuffer *nb = SDL_CreateGPUBuffer(ctx->dev, &bi);

    SDL_GPUTransferBufferCreateInfo tbi;
    memset(&tbi, 0, sizeof tbi);
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbi.size = cap;
    SDL_GPUTransferBuffer *nt = SDL_CreateGPUTransferBuffer(ctx->dev, &tbi);

    if (!nb || !nt) {
        if (nb) SDL_ReleaseGPUBuffer(ctx->dev, nb);
        if (nt) SDL_ReleaseGPUTransferBuffer(ctx->dev, nt);
        return 0;
    }
    if (ctx->vbuf) SDL_ReleaseGPUBuffer(ctx->dev, ctx->vbuf);
    if (ctx->vbuf_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);
    ctx->vbuf = nb;
    ctx->vbuf_tbuf = nt;
    ctx->vbuf_cap_bytes = cap;
    return 1;
}

static int ensure_pix_tbuf(psx_gpu_hw_ctx *ctx, uint32_t need_bytes) {
    if (need_bytes <= ctx->pix_tbuf_cap_bytes && ctx->pix_tbuf) return 1;
    uint32_t cap = ctx->pix_tbuf_cap_bytes ? ctx->pix_tbuf_cap_bytes : (2u * 1024u * 1024u);
    while (cap < need_bytes) cap *= 2u;

    SDL_GPUTransferBufferCreateInfo tbi;
    memset(&tbi, 0, sizeof tbi);
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbi.size = cap;
    SDL_GPUTransferBuffer *nt = SDL_CreateGPUTransferBuffer(ctx->dev, &tbi);
    if (!nt) return 0;
    if (ctx->pix_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->pix_tbuf);
    ctx->pix_tbuf = nt;
    ctx->pix_tbuf_cap_bytes = cap;
    return 1;
}

/* ---- texture dumping & HD texture replacement pack helpers (main thread only) ----------------- */
static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1u;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static uint16_t cpu_fetch_psx_texel(const uint16_t *vram, uint32_t vram_h, uint32_t uu, uint32_t vv,
                                    uint32_t tpage, uint32_t clut) {
    uint32_t ymask = vram_h - 1u;
    uint32_t base_x = (tpage & 15u) * 64u;
    uint32_t base_y = ((tpage >> 4u) & 1u) * 256u +
                      ((vram_h > 512u) ? (((tpage >> 11u) & 1u) * 512u) : 0u);
    uint32_t depth = (tpage >> 7u) & 3u;
    uint32_t y = (base_y + (vv & 255u)) & ymask;
    if (depth >= 2u) {
        uint32_t x = (base_x + (uu & 255u)) & (HW_VRAM_W - 1u);
        return vram[y * HW_VRAM_W + x];
    } else if (depth == 1u) {
        uint32_t x = (base_x + ((uu & 255u) >> 1u)) & (HW_VRAM_W - 1u);
        uint16_t hw = vram[y * HW_VRAM_W + x];
        uint32_t idx = (hw >> ((uu & 1u) * 8u)) & 255u;
        uint32_t cx = ((clut & 63u) * 16u + idx) & (HW_VRAM_W - 1u);
        uint32_t cy = (clut >> 6u) & ymask;
        return vram[cy * HW_VRAM_W + cx];
    } else {
        uint32_t x = (base_x + ((uu & 255u) >> 2u)) & (HW_VRAM_W - 1u);
        uint16_t hw = vram[y * HW_VRAM_W + x];
        uint32_t idx = (hw >> ((uu & 3u) * 4u)) & 15u;
        uint32_t cx = ((clut & 63u) * 16u + idx) & (HW_VRAM_W - 1u);
        uint32_t cy = (clut >> 6u) & ymask;
        return vram[cy * HW_VRAM_W + cx];
    }
}

static void regions_remove_overlap(psx_gpu_hw_ctx *ctx, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh) {
    uint32_t dst = 0;
    for (uint32_t i = 0; i < ctx->region_count; i++) {
        vram_region r = ctx->regions[i];
        int overlap = (rx < (uint32_t)r.x + r.w) && ((uint32_t)r.x < rx + rw) &&
                      (ry < (uint32_t)r.y + r.h) && ((uint32_t)r.y < ry + rh);
        if (!overlap) ctx->regions[dst++] = r;
    }
    ctx->region_count = dst;
}

static void regions_add(psx_gpu_hw_ctx *ctx, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh) {
    regions_remove_overlap(ctx, rx, ry, rw, rh);
    if (rw < 2u || rh < 4u) return; /* ignore 1-2 row CLUT palette uploads as texture bounds */
    if (ctx->region_count >= VRAM_REGIONS_MAX) {
        /* Evict oldest quarter */
        uint32_t drop = VRAM_REGIONS_MAX / 4u;
        memmove(ctx->regions, ctx->regions + drop, (size_t)(ctx->region_count - drop) * sizeof(vram_region));
        ctx->region_count -= drop;
    }
    ctx->regions[ctx->region_count++] = (vram_region){(uint16_t)rx, (uint16_t)ry, (uint16_t)rw, (uint16_t)rh};
}

static void find_tex_subrect(const psx_gpu_hw_ctx *ctx, uint32_t tpage, uint32_t texwin,
                             const hw_vertex v[3],
                             uint16_t *out_x0, uint16_t *out_y0, uint16_t *out_w, uint16_t *out_h) {
    if (texwin != 0u) {
        *out_x0 = 0; *out_y0 = 0; *out_w = 256; *out_h = 256;
        return;
    }
    int umin = 256, umax = -1, vmin = 256, vmax = -1;
    for (int i = 0; i < 3; i++) {
        int iu = (int)v[i].u;
        int iv = (int)v[i].v;
        if (iu < 0) iu = 0;
        if (iu > 256) iu = 256;
        if (iv < 0) iv = 0;
        if (iv > 256) iv = 256;
        if (iu < umin) umin = iu;
        if (iu > umax) umax = iu;
        if (iv < vmin) vmin = iv;
        if (iv > vmax) vmax = iv;
    }
    if (umin >= 256) umin = 255;
    if (vmin >= 256) vmin = 255;

    uint32_t depth = (tpage >> 7u) & 3u;
    uint32_t shift = (depth == 0u) ? 2u : (depth == 1u ? 1u : 0u);
    uint32_t page_hw_w = 256u >> shift;
    uint32_t base_x = (tpage & 15u) * 64u;
    uint32_t base_y = ((tpage >> 4u) & 1u) * 256u +
                      ((ctx->vram_h > 512u) ? (((tpage >> 11u) & 1u) * 512u) : 0u);

    uint32_t best_area = 0xFFFFFFFFu;
    uint16_t bx = 0, by = 0, bw = 256, bh = 256;
    for (uint32_t i = 0; i < ctx->region_count; i++) {
        vram_region r = ctx->regions[i];
        if ((uint32_t)r.x < base_x || (uint32_t)r.x >= base_x + page_hw_w) continue;
        if ((uint32_t)r.y < base_y || (uint32_t)r.y >= base_y + 256u) continue;
        int tx0 = (int)(((uint32_t)r.x - base_x) << shift);
        int ty0 = (int)((uint32_t)r.y - base_y);
        int tw = (int)((uint32_t)r.w << shift);
        int th = (int)r.h;
        if (tx0 + tw > 256) tw = 256 - tx0;
        if (ty0 + th > 256) th = 256 - ty0;
        if (tw <= 0 || th <= 0) continue;
        if (umin >= tx0 && vmin >= ty0 && umax <= tx0 + tw && vmax <= ty0 + th &&
            umin < tx0 + tw && vmin < ty0 + th) {
            uint32_t area = (uint32_t)tw * (uint32_t)th;
            if (area < best_area) {
                best_area = area;
                bx = (uint16_t)tx0; by = (uint16_t)ty0;
                bw = (uint16_t)tw; bh = (uint16_t)th;
            }
        }
    }
    *out_x0 = bx; *out_y0 = by; *out_w = bw; *out_h = bh;
}

static int dumped_set_contains_or_insert(psx_gpu_hw_ctx *ctx, uint64_t hash) {
    if (hash == 0u) hash = 1u;
    if (ctx->dumped_count * 2u >= ctx->dumped_cap) {
        uint32_t ncap = ctx->dumped_cap ? ctx->dumped_cap * 2u : 256u;
        uint64_t *nt = calloc(ncap, sizeof(uint64_t));
        if (!nt) return 1;
        uint32_t nmask = ncap - 1u;
        for (uint32_t i = 0; i < ctx->dumped_cap; i++) {
            uint64_t h = ctx->dumped_hashes[i];
            if (!h) continue;
            uint32_t s = (uint32_t)(h ^ (h >> 32)) & nmask;
            while (nt[s]) s = (s + 1u) & nmask;
            nt[s] = h;
        }
        free(ctx->dumped_hashes);
        ctx->dumped_hashes = nt;
        ctx->dumped_cap = ncap;
    }
    uint32_t mask = ctx->dumped_cap - 1u;
    uint32_t s = (uint32_t)(hash ^ (hash >> 32)) & mask;
    while (ctx->dumped_hashes[s]) {
        if (ctx->dumped_hashes[s] == hash) return 1;
        s = (s + 1u) & mask;
    }
    ctx->dumped_hashes[s] = hash;
    ctx->dumped_count++;
    return 0;
}

static int pack_find_file(const psx_gpu_hw_ctx *ctx, uint64_t hash) {
    if (!ctx->pack_htab || !ctx->pack_hcap) return -1;
    uint32_t mask = ctx->pack_hcap - 1u;
    uint32_t s = (uint32_t)(hash ^ (hash >> 32)) & mask;
    while (ctx->pack_htab[s] >= 0) {
        int idx = ctx->pack_htab[s];
        if (ctx->pack_entries[idx].hash == hash) return idx;
        s = (s + 1u) & mask;
    }
    return -1;
}

static void pack_rebuild_htab(psx_gpu_hw_ctx *ctx) {
    uint32_t cap = 64u;
    while (cap < ctx->pack_count * 2u) cap *= 2u;
    int *ht = malloc((size_t)cap * sizeof(int));
    if (!ht) return;
    for (uint32_t i = 0; i < cap; i++) ht[i] = -1;
    uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < ctx->pack_count; i++) {
        uint64_t h = ctx->pack_entries[i].hash;
        uint32_t s = (uint32_t)(h ^ (h >> 32)) & mask;
        while (ht[s] >= 0) s = (s + 1u) & mask;
        ht[s] = (int)i;
    }
    free(ctx->pack_htab);
    ctx->pack_htab = ht;
    ctx->pack_hcap = cap;
}

static int parse_hex64(const char *name, uint64_t *out_hash) {
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        char c = name[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return 0;
        h = (h << 4) | d;
    }
    *out_hash = h;
    return 1;
}

static int parse_hex64_prefix(const char *name, uint64_t *out_hash) {
    if (!parse_hex64(name, out_hash) || (name[16] != '_' && name[16] != '.')) return 0;
    size_t len = strlen(name);
    if (len < 20u) return 0;
    const char *ext = name + len - 4u;
    if ((ext[0] != '.') || ((ext[1] | 0x20) != 'p') || ((ext[2] | 0x20) != 'n') || ((ext[3] | 0x20) != 'g'))
        return 0;
    return 1;
}

/* Small and optional. A tile hash can point at another tile's PNG, never
 * another alias or a path. Resolve each target against the physical index
 * once, so all users share the decoded pixels and the same GPU texture. */
static int alias_compare(const void *a, const void *b) {
    const pack_alias *x = a, *y = b;
    return (x->hash > y->hash) - (x->hash < y->hash);
}

static void pack_read_aliases(psx_gpu_hw_ctx *ctx, const char *dir) {
    static const char suffix[] = "/texture-aliases.tsv";
    size_t len = strlen(dir);
    char *file = malloc(len + sizeof suffix);
    if (!file) return;
    memcpy(file, dir, len);
    memcpy(file + len, suffix, sizeof suffix);
    FILE *fp = fopen(file, "rb");
    free(file);
    if (!fp) return;

    char row[128];
    uint32_t capacity = 0;
    for (unsigned line = 0; line < 65536u && fgets(row, sizeof row, fp); line++) {
        uint64_t hash, target;
        if (!strchr(row, '\n') && !feof(fp)) break;
        size_t end = strcspn(row, "\r\n");
        if (end != 33u || (row[end] && strcmp(row + end, "\n") && strcmp(row + end, "\r\n")) ||
            row[16] != '\t' ||
            !parse_hex64(row, &hash) || !parse_hex64(row + 17, &target)) continue;
        int index = pack_find_file(ctx, target);
        if (index < 0 || pack_find_file(ctx, hash) >= 0) continue;
        if (!grow_array((void **)&ctx->pack_aliases, &capacity, ctx->alias_count + 1u, sizeof(pack_alias))) break;
        ctx->pack_aliases[ctx->alias_count++] = (pack_alias){hash, index};
    }
    fclose(fp);
    if (ctx->alias_count < 2u) return;
    pack_alias *rows = ctx->pack_aliases;
    qsort(rows, ctx->alias_count, sizeof(pack_alias), alias_compare);
    /* Drop ambiguous keys so file order and library sort order never decide a picture. */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ctx->alias_count; ) {
        uint32_t end = i + 1u;
        while (end < ctx->alias_count && rows[i].hash == rows[end].hash) end++;
        if (end == i + 1u) rows[kept++] = rows[i];
        i = end;
    }
    ctx->alias_count = kept;
}

static int pack_find(const psx_gpu_hw_ctx *ctx, uint64_t hash) {
    int found = pack_find_file(ctx, hash);
    if (found >= 0 || !ctx->alias_count) return found;
    pack_alias key = {hash, 0};
    const pack_alias *alias = bsearch(&key, ctx->pack_aliases, ctx->alias_count, sizeof(pack_alias), alias_compare);
    return alias ? alias->index : -1;
}

static SDL_EnumerationResult SDLCALL scan_pack_dir_cb(void *userdata, const char *dirname, const char *fname) {
    psx_gpu_hw_ctx *ctx = (psx_gpu_hw_ctx *)userdata;
    if (!fname || fname[0] == '.') return SDL_ENUM_CONTINUE;
    size_t dlen = strlen(dirname);
    int has_sep = (dlen > 0 && (dirname[dlen - 1] == '/' || dirname[dlen - 1] == '\\'));
    size_t flen = strlen(fname);
    char *full = malloc(dlen + (has_sep ? 0u : 1u) + flen + 1u);
    if (!full) return SDL_ENUM_CONTINUE;
    memcpy(full, dirname, dlen);
    size_t pos = dlen;
    if (!has_sep) full[pos++] = '/';
    memcpy(full + pos, fname, flen + 1u);

    SDL_PathInfo info;
    if (SDL_GetPathInfo(full, &info) && info.type == SDL_PATHTYPE_DIRECTORY) {
        SDL_EnumerateDirectory(full, scan_pack_dir_cb, ctx);
        free(full);
        return SDL_ENUM_CONTINUE;
    }
    uint64_t hash = 0;
    if (parse_hex64_prefix(fname, &hash)) {
        if (grow_array((void **)&ctx->pack_entries, &ctx->pack_cap, ctx->pack_count + 1u, sizeof(pack_entry))) {
            pack_entry *e = &ctx->pack_entries[ctx->pack_count++];
            memset(e, 0, sizeof *e);
            e->hash = hash;
            e->path = full;
            return SDL_ENUM_CONTINUE;
        }
    }
    free(full);
    return SDL_ENUM_CONTINUE;
}

static uint64_t hash_and_maybe_dump_tex(psx_gpu_hw_ctx *ctx, uint32_t tpage, uint32_t clut,
                                        uint16_t tx0, uint16_t ty0, uint16_t tw, uint16_t th) {
    uint8_t hdr[5] = {
        (uint8_t)(tw & 0xFFu), (uint8_t)(tw >> 8),
        (uint8_t)(th & 0xFFu), (uint8_t)(th >> 8),
        (uint8_t)((tpage >> 7u) & 3u),
    };
    uint64_t h = fnv1a_bytes(0xCBF29CE484222325ull, hdr, sizeof hdr);
    static uint16_t decoded[256 * 256];
    uint32_t idx = 0;
    for (uint32_t y = 0; y < th; y++) {
        for (uint32_t x = 0; x < tw; x++) {
            decoded[idx++] = cpu_fetch_psx_texel(ctx->vram_cpu, ctx->vram_h, tx0 + x, ty0 + y, tpage, clut);
        }
    }
    h = fnv1a_bytes(h, decoded, (size_t)tw * th * 2u);

    if (ctx->dump_dir && !dumped_set_contains_or_insert(ctx, h)) {
        static uint8_t rgba[256 * 256 * 4];
        for (uint32_t i = 0; i < (uint32_t)tw * th; i++) {
            uint16_t hw = decoded[i];
            if (hw == 0u) {
                rgba[i * 4u + 0] = 0u; rgba[i * 4u + 1] = 0u;
                rgba[i * 4u + 2] = 0u; rgba[i * 4u + 3] = 0u;
            } else {
                uint8_t r = (uint8_t)(hw & 31u);
                uint8_t g = (uint8_t)((hw >> 5u) & 31u);
                uint8_t b = (uint8_t)((hw >> 10u) & 31u);
                rgba[i * 4u + 0] = (uint8_t)((r << 3u) | (r >> 2u));
                rgba[i * 4u + 1] = (uint8_t)((g << 3u) | (g >> 2u));
                rgba[i * 4u + 2] = (uint8_t)((b << 3u) | (b >> 2u));
                rgba[i * 4u + 3] = 255u;
            }
        }
        size_t dlen = strlen(ctx->dump_dir);
        char *out_path = malloc(dlen + 64u);
        if (out_path) {
            snprintf(out_path, dlen + 64u, "%s/%016llx_%ux%u.png",
                     ctx->dump_dir, (unsigned long long)h, (unsigned)tw, (unsigned)th);
            psx_png_write_rgba(out_path, rgba, tw, th);
            free(out_path);
        }
    }
    return h;
}

static draw_hd_bind resolve_tri_texture(psx_gpu_hw_ctx *ctx, const hw_vertex v[3],
                                        const psx_render_tile *tile) {
    draw_hd_bind none = {BIND_NATIVE, 0, 0, 256, 256};
    if (!(v[0].flags & FLAG_TEXTURED) || (v[0].flags & FLAG_VRAM_BLIT)) return none;
    uint32_t tpage = v[0].tpage & (ctx->vram_h > 512u ? 0x9FFu : 0x1FFu);
    uint32_t depth = (tpage >> 7u) & 3u;
    uint32_t clut = (depth < 2u) ? (v[0].clut & (ctx->vram_h > 512u ? 0xFFFFu : 0x7FFFu)) : 0u;

    uint16_t tx0, ty0, tw, th;
    /* A game may know the original bounds of an image sent as several strips.
     * The actual decoded pixels must still match a full pack hash. */
    if (tile && !v[0].texwin && tile->w && tile->h &&
        tile->u + tile->w <= 256 && tile->v + tile->h <= 256) {
        tx0 = tile->u; ty0 = tile->v; tw = tile->w; th = tile->h;
    } else {
        tile = NULL;
        find_tex_subrect(ctx, tpage, v[0].texwin, v, &tx0, &ty0, &tw, &th);
    }

    /* Adjacent atlas tiles often differ only in X or width. Mix those bits
     * before indexing the direct-mapped cache to avoid rehashing every draw. */
    uint32_t key = (tpage * 2654435761u) ^ (clut * 2246822519u) ^
                   (((uint32_t)tx0 << 16) | ty0) ^ (((uint32_t)tw << 8) | th);
    key = (key ^ (key >> 16)) * 0x9e3779b1u;
    key ^= key >> 16;
    tex_cache_entry *ce = &ctx->tex_cache[key & (TEX_CACHE_SIZE - 1u)];
    if (ce->gen != ctx->vram_gen || ce->tpage != (uint16_t)tpage || ce->clut != (uint16_t)clut ||
        ce->tx0 != tx0 || ce->ty0 != ty0 || ce->tw != tw || ce->th != th) {
        uint64_t hash = hash_and_maybe_dump_tex(ctx, tpage, clut, tx0, ty0, tw, th);
        ce->gen = ctx->vram_gen;
        ce->tpage = (uint16_t)tpage;
        ce->clut = (uint16_t)clut;
        ce->tx0 = tx0; ce->ty0 = ty0; ce->tw = tw; ce->th = th;
        ce->hash = hash;
        ce->pack_idx = pack_find(ctx, hash);
    }

    if (ce->pack_idx >= 0) {
        pack_entry *pe = &ctx->pack_entries[ce->pack_idx];
        if (!pe->gpu_tex && !pe->load_failed && !pe->upload_queued) {
            uint8_t *rgba = NULL;
            uint32_t pw = 0, ph = 0;
            if (psx_png_read_rgba(pe->path, &rgba, &pw, &ph) == 0 && pw > 0 && ph > 0) {
                pe->staged_rgba = rgba;
                pe->w = pw;
                pe->h = ph;
                pe->upload_queued = 1;
                if (grow_array((void **)&ctx->upload_queue, &ctx->upload_queue_cap,
                               ctx->upload_queue_count + 1u, sizeof(int))) {
                    ctx->upload_queue[ctx->upload_queue_count++] = ce->pack_idx;
                }
            } else {
                pe->load_failed = 1;
            }
        }
        if (!pe->load_failed) {
            return (draw_hd_bind){ce->pack_idx, tx0, ty0, tw, th};
        }
    }
    return tile ? resolve_tri_texture(ctx, v, NULL) : none;
}

static void upload_queued_hd_textures(psx_gpu_hw_ctx *ctx, SDL_GPUCopyPass *cp) {
    for (uint32_t i = 0; i < ctx->upload_queue_count; i++) {
        pack_entry *pe = &ctx->pack_entries[ctx->upload_queue[i]];
        pe->upload_queued = 0;
        if (!pe->staged_rgba) continue;

        SDL_GPUTextureCreateInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = pe->w;
        ti.height = pe->h;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
        SDL_GPUTexture *tex = SDL_CreateGPUTexture(ctx->dev, &ti);

        uint32_t bytes = pe->w * pe->h * 4u;
        SDL_GPUTransferBufferCreateInfo tbi;
        memset(&tbi, 0, sizeof tbi);
        tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tbi.size = bytes;
        SDL_GPUTransferBuffer *tb = tex ? SDL_CreateGPUTransferBuffer(ctx->dev, &tbi) : NULL;
        if (tex && tb) {
            void *dst = SDL_MapGPUTransferBuffer(ctx->dev, tb, false);
            if (dst) {
                memcpy(dst, pe->staged_rgba, bytes);
                SDL_UnmapGPUTransferBuffer(ctx->dev, tb);
                SDL_GPUTextureTransferInfo tti = {tb, 0, pe->w, pe->h};
                SDL_GPUTextureRegion tr = {tex, 0, 0, 0, 0, 0, pe->w, pe->h, 1};
                SDL_UploadToGPUTexture(cp, &tti, &tr, false);
                pe->gpu_tex = tex;
                tex = NULL;
            }
        }
        if (tb) SDL_ReleaseGPUTransferBuffer(ctx->dev, tb);
        if (tex) SDL_ReleaseGPUTexture(ctx->dev, tex);
        if (!pe->gpu_tex) pe->load_failed = 1;
        free(pe->staged_rgba);
        pe->staged_rgba = NULL;
    }
    ctx->upload_queue_count = 0;
}

/* ---- lifecycle -------------------------------------------------------------------------------- */
psx_gpu_hw_ctx *psx_gpu_hw_create(SDL_Window *window, const psx_gpu_hw_config *cfg) {
    psx_gpu_hw_ctx *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return NULL;
    ctx->window = window;
    if (cfg) ctx->cfg = *cfg;
    if (ctx->cfg.res_scale < 1) ctx->cfg.res_scale = 1;
    if (ctx->cfg.res_scale > 8) ctx->cfg.res_scale = 8;
    ctx->vram_h = psx_gpu_vram_2mb() ? 1024u : (uint32_t)HW_VRAM_H;

    ctx->dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL,
                                   false, ctx->cfg.driver);
    if (!ctx->dev) {
        free(ctx);
        return NULL;
    }

    if (window && SDL_ClaimWindowForGPUDevice(ctx->dev, window)) {
        ctx->has_swapchain = 1;
        if (ctx->cfg.unthrottled &&
            SDL_WindowSupportsGPUPresentMode(ctx->dev, window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
            SDL_SetGPUSwapchainParameters(ctx->dev, window,
                                          SDL_GPU_SWAPCHAINCOMPOSITION_SDR,
                                          SDL_GPU_PRESENTMODE_IMMEDIATE);
        }
    }

    SDL_GPUShader *prim_vs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_VERTEX,
                                           psx_shader_prim_vert_spv, sizeof psx_shader_prim_vert_spv,
                                           psx_shader_prim_vert_dxil, sizeof psx_shader_prim_vert_dxil, 0, 0);
    SDL_GPUShader *prim_fs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           psx_shader_prim_frag_spv, sizeof psx_shader_prim_frag_spv,
                                           psx_shader_prim_frag_dxil, sizeof psx_shader_prim_frag_dxil, 2, 1);
    SDL_GPUShader *pres_vs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_VERTEX,
                                           psx_shader_present_vert_spv, sizeof psx_shader_present_vert_spv,
                                           psx_shader_present_vert_dxil, sizeof psx_shader_present_vert_dxil, 0, 0);
    SDL_GPUShader *pres_fs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           psx_shader_present_frag_spv, sizeof psx_shader_present_frag_spv,
                                           psx_shader_present_frag_dxil, sizeof psx_shader_present_frag_dxil, 2, 1);
    SDL_GPUShader *over_vs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_VERTEX,
                                           psx_shader_overlay_vert_spv, sizeof psx_shader_overlay_vert_spv,
                                           psx_shader_overlay_vert_dxil, sizeof psx_shader_overlay_vert_dxil, 0, 0);
    SDL_GPUShader *over_fs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           psx_shader_overlay_frag_spv, sizeof psx_shader_overlay_frag_spv,
                                           psx_shader_overlay_frag_dxil, sizeof psx_shader_overlay_frag_dxil, 0, 0);
    if (!prim_vs || !prim_fs || !pres_vs || !pres_fs || !over_vs || !over_fs) {
        if (over_vs) SDL_ReleaseGPUShader(ctx->dev, over_vs);
        if (over_fs) SDL_ReleaseGPUShader(ctx->dev, over_fs);
        if (prim_vs) SDL_ReleaseGPUShader(ctx->dev, prim_vs);
        if (prim_fs) SDL_ReleaseGPUShader(ctx->dev, prim_fs);
        if (pres_vs) SDL_ReleaseGPUShader(ctx->dev, pres_vs);
        if (pres_fs) SDL_ReleaseGPUShader(ctx->dev, pres_fs);
        psx_gpu_hw_destroy(ctx);
        return NULL;
    }

    int ok = 1;
    for (int i = 0; i < PIPE_COUNT; i++) {
        ctx->prim_pipes[i] = create_prim_pipeline(ctx->dev, prim_vs, prim_fs, i);
        if (!ctx->prim_pipes[i]) ok = 0;
    }
    ctx->present_rgba_pipe = create_present_pipeline(ctx->dev, pres_vs, pres_fs,
                                                     SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    if (!ctx->present_rgba_pipe) ok = 0;
    ctx->overlay_rgba_pipe = create_overlay_pipeline(ctx->dev, over_vs, over_fs, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    if (!ctx->overlay_rgba_pipe) ok = 0;
    ctx->shown_w = ctx->cfg.shown_w ? ctx->cfg.shown_w : 1280u;
    ctx->shown_h = ctx->cfg.shown_h ? ctx->cfg.shown_h : 720u;
    if (ctx->has_swapchain) {
        SDL_GPUTextureFormat sfmt = SDL_GetGPUSwapchainTextureFormat(ctx->dev, window);
        ctx->present_swap_pipe = create_present_pipeline(ctx->dev, pres_vs, pres_fs, sfmt);
        if (!ctx->present_swap_pipe) ok = 0;
        ctx->overlay_swap_pipe = create_overlay_pipeline(ctx->dev, over_vs, over_fs, sfmt);
        if (!ctx->overlay_swap_pipe) ok = 0;
    }

    SDL_ReleaseGPUShader(ctx->dev, over_vs);
    SDL_ReleaseGPUShader(ctx->dev, over_fs);
    SDL_ReleaseGPUShader(ctx->dev, prim_vs);
    SDL_ReleaseGPUShader(ctx->dev, prim_fs);
    SDL_ReleaseGPUShader(ctx->dev, pres_vs);
    SDL_ReleaseGPUShader(ctx->dev, pres_fs);

    /* Raw 1024 x vram_h R16_UINT VRAM texture */
    SDL_GPUTextureCreateInfo rti;
    memset(&rti, 0, sizeof rti);
    rti.type = SDL_GPU_TEXTURETYPE_2D;
    rti.format = SDL_GPU_TEXTUREFORMAT_R16_UINT;
    rti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    rti.width = HW_VRAM_W;
    rti.height = ctx->vram_h;
    rti.layer_count_or_depth = 1;
    rti.num_levels = 1;
    rti.sample_count = SDL_GPU_SAMPLECOUNT_1;
    ctx->vram_raw = SDL_CreateGPUTexture(ctx->dev, &rti);
    if (!ctx->vram_raw) ok = 0;

    /* 1x1 white dummy RGBA8 texture bound to fragment sampler slot 1 when hd_enabled == 0 */
    SDL_GPUTextureCreateInfo dti;
    memset(&dti, 0, sizeof dti);
    dti.type = SDL_GPU_TEXTURETYPE_2D;
    dti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    dti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    dti.width = 1;
    dti.height = 1;
    dti.layer_count_or_depth = 1;
    dti.num_levels = 1;
    dti.sample_count = SDL_GPU_SAMPLECOUNT_1;
    ctx->dummy_hd_tex = SDL_CreateGPUTexture(ctx->dev, &dti);
    if (!ctx->dummy_hd_tex) ok = 0;

    if (!create_vram_color(ctx, ctx->cfg.res_scale)) ok = 0;

    SDL_GPUSamplerCreateInfo si;
    memset(&si, 0, sizeof si);
    si.min_filter = SDL_GPU_FILTER_NEAREST;
    si.mag_filter = SDL_GPU_FILTER_NEAREST;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    si.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    ctx->samp_nearest = SDL_CreateGPUSampler(ctx->dev, &si);
    si.min_filter = SDL_GPU_FILTER_LINEAR;
    si.mag_filter = SDL_GPU_FILTER_LINEAR;
    ctx->samp_linear = SDL_CreateGPUSampler(ctx->dev, &si);
    si.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    ctx->samp_linear_clamp = SDL_CreateGPUSampler(ctx->dev, &si);
    if (!ctx->samp_nearest || !ctx->samp_linear || !ctx->samp_linear_clamp) ok = 0;

    /* Initialize 1x1 dummy_hd_tex with white so slot 1 is always valid on Vulkan & D3D12 */
    if (ok && ctx->dummy_hd_tex) {
        SDL_GPUTransferBufferCreateInfo tbi;
        memset(&tbi, 0, sizeof tbi);
        tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tbi.size = 4;
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(ctx->dev, &tbi);
        SDL_GPUCommandBuffer *cmd = tb ? SDL_AcquireGPUCommandBuffer(ctx->dev) : NULL;
        if (tb && cmd) {
            uint8_t *dst = SDL_MapGPUTransferBuffer(ctx->dev, tb, false);
            if (dst) {
                dst[0] = dst[1] = dst[2] = dst[3] = 255u;
                SDL_UnmapGPUTransferBuffer(ctx->dev, tb);
                SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
                SDL_GPUTextureTransferInfo tti = {tb, 0, 1, 1};
                SDL_GPUTextureRegion tr = {ctx->dummy_hd_tex, 0, 0, 0, 0, 0, 1, 1, 1};
                SDL_UploadToGPUTexture(cp, &tti, &tr, false);
                SDL_EndGPUCopyPass(cp);
                SDL_SubmitGPUCommandBuffer(cmd);
            } else {
                SDL_CancelGPUCommandBuffer(cmd);
            }
        }
        if (tb) SDL_ReleaseGPUTransferBuffer(ctx->dev, tb);
    }

    if (ctx->cfg.dump_textures_dir && ctx->cfg.dump_textures_dir[0]) {
        ctx->dump_dir = dup_str(ctx->cfg.dump_textures_dir);
        if (ctx->dump_dir) SDL_CreateDirectory(ctx->dump_dir);
    }
    if (ctx->cfg.texture_pack_dir && ctx->cfg.texture_pack_dir[0]) {
        SDL_EnumerateDirectory(ctx->cfg.texture_pack_dir, scan_pack_dir_cb, ctx);
        if (ctx->pack_count > 0) {
            pack_rebuild_htab(ctx);
            pack_read_aliases(ctx, ctx->cfg.texture_pack_dir);
            ctx->pack_enabled = 1;
        }
    }
    if (ctx->dump_dir || ctx->pack_count > 0) {
        ctx->vram_cpu = calloc((size_t)HW_VRAM_W * ctx->vram_h, sizeof(uint16_t));
        ctx->vram_gen = 1u;
    }

    /* Sync GTE widescreen projection scale with configured aspect mode */
    if (ctx->cfg.aspect == PSX_ASPECT_16_9_WIDE) psx_gte_set_widescreen(3, 4);
    else psx_gte_set_widescreen(1, 1);

    ctx->mu = SDL_CreateMutex();
    ctx->cond = SDL_CreateCondition();
    if (!ctx->mu || !ctx->cond) ok = 0;

    if (!ok) {
        psx_gpu_hw_destroy(ctx);
        return NULL;
    }
    return ctx;
}

void psx_gpu_hw_destroy(psx_gpu_hw_ctx *ctx) {
    if (!ctx) return;
    if (active_ctx == ctx) psx_gpu_hw_detach(ctx);
    if (ctx->dev) {
        for (int i = 0; i < 2; i++) {
            if (ctx->fences[i]) {
                SDL_WaitForGPUFences(ctx->dev, true, &ctx->fences[i], 1);
                SDL_ReleaseGPUFence(ctx->dev, ctx->fences[i]);
                ctx->fences[i] = NULL;
            }
        }
        if (ctx->overlay_buf) SDL_ReleaseGPUBuffer(ctx->dev, ctx->overlay_buf);
        if (ctx->overlay_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->overlay_tbuf);
        if (ctx->vbuf) SDL_ReleaseGPUBuffer(ctx->dev, ctx->vbuf);
        if (ctx->vbuf_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);
        if (ctx->pix_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->pix_tbuf);
        if (ctx->samp_nearest) SDL_ReleaseGPUSampler(ctx->dev, ctx->samp_nearest);
        if (ctx->samp_linear) SDL_ReleaseGPUSampler(ctx->dev, ctx->samp_linear);
        if (ctx->samp_linear_clamp) SDL_ReleaseGPUSampler(ctx->dev, ctx->samp_linear_clamp);
        if (ctx->vram_raw) SDL_ReleaseGPUTexture(ctx->dev, ctx->vram_raw);
        if (ctx->vram_color) SDL_ReleaseGPUTexture(ctx->dev, ctx->vram_color);
        if (ctx->dummy_hd_tex) SDL_ReleaseGPUTexture(ctx->dev, ctx->dummy_hd_tex);
        if (ctx->kept) SDL_ReleaseGPUTexture(ctx->dev, ctx->kept);
        for (uint32_t i = 0; i < ctx->pack_count; i++) {
            if (ctx->pack_entries[i].gpu_tex)
                SDL_ReleaseGPUTexture(ctx->dev, ctx->pack_entries[i].gpu_tex);
            free(ctx->pack_entries[i].staged_rgba);
            free(ctx->pack_entries[i].path);
        }
        for (int i = 0; i < PIPE_COUNT; i++)
            if (ctx->prim_pipes[i]) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->prim_pipes[i]);
        if (ctx->present_swap_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->present_swap_pipe);
        if (ctx->present_rgba_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->present_rgba_pipe);
        if (ctx->overlay_swap_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->overlay_swap_pipe);
        if (ctx->overlay_rgba_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->overlay_rgba_pipe);
        if (ctx->has_swapchain && ctx->window) SDL_ReleaseWindowFromGPUDevice(ctx->dev, ctx->window);
        SDL_DestroyGPUDevice(ctx->dev);
    } else {
        for (uint32_t i = 0; i < ctx->pack_count; i++) {
            free(ctx->pack_entries[i].staged_rgba);
            free(ctx->pack_entries[i].path);
        }
    }
    if (ctx->cond) SDL_DestroyCondition(ctx->cond);
    if (ctx->mu) SDL_DestroyMutex(ctx->mu);
    frame_free(&ctx->frames[0]);
    frame_free(&ctx->frames[1]);
    free(ctx->blits);
    free(ctx->vram_cpu);
    free(ctx->dump_dir);
    free(ctx->dumped_hashes);
    free(ctx->pack_entries);
    free(ctx->pack_aliases);
    free(ctx->pack_htab);
    free(ctx->tri_binds);
    free(ctx->upload_queue);
    free(ctx);
}

void psx_gpu_hw_attach(psx_gpu_hw_ctx *ctx) {
    active_ctx = ctx;
    psx_gpu_hw = &hw_sink_table;
}

void psx_gpu_hw_detach(psx_gpu_hw_ctx *ctx) {
    if (active_ctx == ctx) {
        psx_gpu_hw = NULL;
        active_ctx = NULL;
    }
}

void psx_gpu_hw_shutdown(psx_gpu_hw_ctx *ctx) {
    if (!ctx) return;
    SDL_LockMutex(ctx->mu);
    ctx->shutting_down = 1;
    SDL_SignalCondition(ctx->cond);
    SDL_UnlockMutex(ctx->mu);
}

/* Edit only the recorded display list, before handing it to the presentation thread.
 * Work backwards so expansion needs no second vertex buffer. */
static void split_triangle(hw_vertex *out, const hw_vertex in[3], const float edge[3][2]) {
    hw_vertex v[6] = {in[0], in[1], in[2]};
    for (int i = 0; i < 3; ++i) {
        hw_vertex a = in[(i + 1) % 3], b = in[(i + 2) % 3], mid = a;
        mid.x = edge[i][0]; mid.y = edge[i][1];
        mid.u = .5f * (a.u + b.u); mid.v = .5f * (a.v + b.v);
        mid.w = .5f * (a.w + b.w);
        mid.r = (uint8_t)((a.r + b.r + 1) / 2);
        mid.g = (uint8_t)((a.g + b.g + 1) / 2);
        mid.b = (uint8_t)((a.b + b.b + 1) / 2);
        v[3 + i] = mid;
    }
    static const int order[] = {0,5,4, 5,1,3, 4,3,2, 3,4,5};
    for (int i = 0; i < 12; ++i) out[i] = v[order[i]];
}

/* A triangle with a corner at or behind the viewer cannot be textured in perspective. */
static void in_front(hw_vertex v[3]) {
    if (v[0].w > 0.0f && v[1].w > 0.0f && v[2].w > 0.0f) return;
    v[0].w = v[1].w = v[2].w = 1.0f;
}

/* Enlarged, a triangle that stands for a whole line would be a wedge. It becomes one half of the rectangle that the
 * console shows, and `rest` the other. Holograms are drawn that way, with one triangle for each line. A triangle
 * that the filter gave exact corners keeps them. */
static int whole_line(hw_vertex v[3], psx_render_patch *rest) {
    uint32_t across = v[0].flags >> FLAG_LINE_SHIFT & 3u;
    if (!across || v[0].w != 1.0f || v[1].w != 1.0f || v[2].w != 1.0f) return 0;
    int upright = (v[0].flags & FLAG_LINE_UPRIGHT) != 0;
    hw_vertex a = v[across % 3u], b = v[(across + 1u) % 3u], a2 = a, b2 = b;
    if (upright ? a.x != b.x : a.y != b.y) return 0;
    if (!rest) return 1;
    if (upright) a2.x = b2.x = v[across - 1u].x;
    else a2.y = b2.y = v[across - 1u].y;
    v[0] = a; v[1] = b; v[2] = a2;
    memset(rest, 0, sizeof *rest);
    rest->corner[0] = b; rest->corner[1] = a2; rest->corner[2] = b2;
    return 1;
}

static void complete_lines(hw_frame *f, uint32_t n) {
    uint32_t count = 0, next = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (!f->edits[i].split && !f->edits[i].before) count += (uint32_t)whole_line(f->verts + i * 3u, NULL);
    if (!count || !grow_array((void **)&f->lines, &f->line_cap, count, sizeof *f->lines)) return;
    for (uint32_t i = 0; i < n; ++i) {
        psx_render_edit *e = &f->edits[i];
        if (e->split || e->before || !whole_line(f->verts + i * 3u, &f->lines[next])) continue;
        f->lines[next].tile = e->tile;
        e->before = &f->lines[next++];
    }
}

/* Between recording a frame and handing it over: the port's filter, if there is one, and whole lines. */
static void arrange_frame(hw_frame *f) {
    uint32_t n = f->vtx_count / 3u, next = 0;
    /* A failed command allocation can leave vertices without a draw. Never modify
     * such a list. Cap the extra scratch storage even for a runaway guest. */
    for (uint32_t i = 0; i < f->op_count; ++i) {
        hw_op *op = &f->ops[i];
        if (op->kind != OP_DRAW) continue;
        if (op->vtx_first != next || op->vtx_count % 3u != 0 || op->vtx_count > f->vtx_count - next) {
            if (psx_render_filter) psx_render_filter(NULL, NULL, 0);
            return;
        }
        next += op->vtx_count;
    }
    if (!n || n > 65536 || next != f->vtx_count ||
        !grow_array((void **)&f->edits, &f->edit_cap, n * 4u, sizeof *f->edits) ||
        !grow_array((void **)&f->verts, &f->vtx_cap, n * 12u, sizeof *f->verts)) {
        if (psx_render_filter) psx_render_filter(NULL, NULL, 0);
        return;
    }
    memset(f->edits, 0, n * sizeof *f->edits);
    for (uint32_t k = 0; k < f->op_count; ++k) {
        const hw_op *op = &f->ops[k];
        if (op->kind != OP_DRAW) continue;
        for (uint32_t i = op->vtx_first / 3u; i < (op->vtx_first + op->vtx_count) / 3u; ++i) {
            psx_render_edit *e = &f->edits[i];
            e->packet = f->sources[i].packet;
            memcpy(e->origin, f->sources[i].origin, sizeof e->origin);
            e->area[0] = op->clip_x1; e->area[1] = op->clip_y1; e->area[2] = op->clip_x2; e->area[3] = op->clip_y2;
        }
    }
    if (psx_render_filter) psx_render_filter(f->verts, f->edits, n);
    for (uint32_t i = 0; i < n; ++i) {
        in_front(f->verts + i * 3u);
        if (f->edits[i].kept.w > 0.0f) f->shows_kept = 1;
    }
    if (f->has_lines) complete_lines(f, n);
    uint32_t end = n, extra = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (f->edits[i].split) end += 3;
        if (f->edits[i].before) extra += f->edits[i].split ? 4 : 1;
    }
    /* Reserve space for optional neighboring faces as a group. If memory is
     * tight, keep the already reserved edits and discard all additions. */
    if (extra && (!grow_array((void **)&f->edits, &f->edit_cap, end + extra, sizeof *f->edits) ||
                  !grow_array((void **)&f->verts, &f->vtx_cap, (end + extra) * 3u, sizeof *f->verts)))
        extra = 0;
    end += extra;
    f->edit_count = end;
    if (end == n) return;
    f->vtx_count = end * 3u;
    for (uint32_t k = f->op_count; k; --k) {
        hw_op *op = &f->ops[k - 1];
        if (op->kind != OP_DRAW) continue;
        uint32_t start = op->vtx_first / 3u, limit = end;
        for (uint32_t i = start + op->vtx_count / 3u; i > start; --i) {
            psx_render_edit edit = f->edits[i - 1];
            hw_vertex *src = f->verts + (i - 1) * 3u;
            hw_vertex state = src[0];
            if (edit.split) {
                end -= 4;
                split_triangle(f->verts + end * 3u, src, edit.edge);
                for (unsigned j = 0; j < 4; ++j) { f->edits[end + j].tile = edit.tile; f->edits[end + j].kept = edit.kept; }
            } else {
                --end;
                if (end != i - 1) {
                    memcpy(f->verts + end * 3u, src, 3 * sizeof *src);
                    f->edits[end].tile = edit.tile;
                    f->edits[end].kept = edit.kept;
                }
            }
            if (extra && edit.before) {
                const psx_render_patch *p = edit.before;
                hw_vertex face[3];
                for (unsigned j = 0; j < 3; ++j) {
                    face[j] = state;
                    face[j].x = p->corner[j].x; face[j].y = p->corner[j].y;
                    face[j].u = p->corner[j].u; face[j].v = p->corner[j].v;
                    face[j].r = p->corner[j].r; face[j].g = p->corner[j].g; face[j].b = p->corner[j].b;
                    face[j].w = p->corner[j].w;
                }
                in_front(face);
                unsigned size = edit.split ? 4u : 1u;
                end -= size;
                if (edit.split) split_triangle(f->verts + end * 3u, face, p->edge);
                else memcpy(f->verts + end * 3u, face, sizeof face);
                for (unsigned j = 0; j < size; ++j) { f->edits[end + j].tile = p->tile; f->edits[end + j].kept = edit.kept; }
            }
        }
        op->vtx_first = end * 3u;
        op->vtx_count = (limit - end) * 3u;
    }
}

void psx_gpu_hw_submit_frame(psx_gpu_hw_ctx *ctx) {
    if (!ctx) return;
    psx_gpu_flush_draws();
    psx_gpu_hw_display_info disp;
    psx_gpu_get_display_info(&disp);
    uint64_t rtps_now = psx_gte_rtps_count();
    int had_3d = (rtps_now != ctx->last_rtps_count);
    ctx->last_rtps_count = rtps_now;
    if (psx_render_filter || ctx->frames[ctx->rec_idx].has_lines) arrange_frame(&ctx->frames[ctx->rec_idx]);
    ctx->frames[ctx->rec_idx].over_frame = ask_for_overlay(ctx, &ctx->frames[ctx->rec_idx], &disp, disp.x, disp.y, 0);

    SDL_LockMutex(ctx->mu);
    while (ctx->has_pending && !ctx->shutting_down)
        SDL_WaitCondition(ctx->cond, ctx->mu);
    if (!ctx->shutting_down) {
        ctx->frames[ctx->rec_idx].disp = disp;
        ctx->frames[ctx->rec_idx].vram_h = psx_gpu_vram_2mb() ? 1024u : (uint32_t)HW_VRAM_H;
        ctx->frames[ctx->rec_idx].had_3d = had_3d;
        ctx->frames[ctx->rec_idx].fills_wide = psx_render_filter && psx_render_fills_wide;
        ctx->rec_idx ^= 1;
        frame_clear(&ctx->frames[ctx->rec_idx]);
        ctx->has_pending = 1;
    }
    SDL_UnlockMutex(ctx->mu);
}

/* ---- GPU command replay & presentation (main thread only) ------------------------------------- */
static void append_quad(hw_vertex *out, uint32_t *cursor,
                        float x0, float y0, float x1, float y1,
                        float u0, float v0, float u1, float v1,
                        uint8_t r, uint8_t g, uint8_t b, uint32_t flags) {
    hw_vertex q[4];
    memset(q, 0, sizeof q);
    q[0].x = x0; q[0].y = y0; q[0].u = u0; q[0].v = v0;
    q[1].x = x1; q[1].y = y0; q[1].u = u1; q[1].v = v0;
    q[2].x = x0; q[2].y = y1; q[2].u = u0; q[2].v = v1;
    q[3].x = x1; q[3].y = y1; q[3].u = u1; q[3].v = v1;
    for (int i = 0; i < 4; i++) {
        q[i].r = r; q[i].g = g; q[i].b = b; q[i].a = 255u;
        q[i].flags = flags;
        q[i].w = 1.0f;
    }
    uint32_t c = *cursor;
    out[c + 0] = q[0]; out[c + 1] = q[1]; out[c + 2] = q[2];
    out[c + 3] = q[1]; out[c + 4] = q[2]; out[c + 5] = q[3];
    *cursor = c + 6u;
}

static void bind_prim_hd_state(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *rp,
                               const draw_hd_bind *bind) {
    uint32_t scale = (uint32_t)ctx->cfg.res_scale;
    SDL_GPUTexture *hd_tex = ctx->dummy_hd_tex;
    SDL_GPUSampler *hd_samp = ctx->samp_nearest;
    prim_uniforms pu;
    pu.res_scale = scale;
    pu.filter_mode = (uint32_t)(ctx->cfg.filter_linear ? 1u : 0u);
    pu.dither_mode = (uint32_t)(ctx->cfg.dither ? 1u : 0u);
    pu.hd_enabled = 0u;
    pu.hd_x0 = 0.0f; pu.hd_y0 = 0.0f; pu.hd_inv_w = 1.0f / 256.0f; pu.hd_inv_h = 1.0f / 256.0f;

    if (bind && bind->pack_idx >= 0 && (uint32_t)bind->pack_idx < ctx->pack_count &&
        ctx->pack_entries[bind->pack_idx].gpu_tex && bind->tw > 0 && bind->th > 0) {
        hd_tex = ctx->pack_entries[bind->pack_idx].gpu_tex;
    } else if (bind && bind->pack_idx == BIND_KEPT && ctx->kept && bind->tw > 0 && bind->th > 0) {
        hd_tex = ctx->kept;
    }
    if (hd_tex != ctx->dummy_hd_tex) {
        hd_samp = ctx->samp_linear_clamp;
        pu.hd_enabled = 1u;
        pu.hd_x0 = bind->tx0;
        pu.hd_y0 = bind->ty0;
        pu.hd_inv_w = 1.0f / bind->tw;
        pu.hd_inv_h = 1.0f / bind->th;
    }
    SDL_GPUTextureSamplerBinding sbs[2] = {
        {ctx->vram_raw, ctx->samp_nearest},
        {hd_tex, hd_samp},
    };
    SDL_BindGPUFragmentSamplers(rp, 0, sbs, 2);
    SDL_PushGPUFragmentUniformData(cmd, 0, &pu, sizeof pu);
}

static SDL_GPURenderPass *open_vram_pass(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd,
                                         draw_hd_bind *cur_hd) {
    SDL_GPUColorTargetInfo cti;
    memset(&cti, 0, sizeof cti);
    cti.texture = ctx->vram_color;
    cti.load_op = ctx->vram_color_inited ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
    cti.store_op = SDL_GPU_STOREOP_STORE;
    cti.clear_color = (SDL_FColor){0.0f, 0.0f, 0.0f, 0.0f};
    ctx->vram_color_inited = 1;

    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &cti, 1, NULL);
    if (!rp) return NULL;

    uint32_t scale = (uint32_t)ctx->cfg.res_scale;
    SDL_GPUViewport vp = {0.0f, 0.0f, (float)(HW_VRAM_W * scale), (float)(ctx->vram_h * scale), 0.0f, 1.0f};
    SDL_SetGPUViewport(rp, &vp);

    SDL_GPUBufferBinding vb = {ctx->vbuf, 0};
    SDL_BindGPUVertexBuffers(rp, 0, &vb, 1);

    *cur_hd = (draw_hd_bind){BIND_NATIVE, 0, 0, 256, 256};
    bind_prim_hd_state(ctx, cmd, rp, cur_hd);
    return rp;
}

static void flush_blits(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *rp,
                        uint32_t *blit_count, int *cur_pipe, int *cur_scissor_full,
                        draw_hd_bind *cur_hd) {
    if (!*blit_count) return;
    uint32_t scale = (uint32_t)ctx->cfg.res_scale;
    SDL_Rect full = {0, 0, (int)(HW_VRAM_W * scale), (int)(ctx->vram_h * scale)};
    SDL_SetGPUScissor(rp, &full);
    *cur_scissor_full = 1;
    if (cur_hd->pack_idx != BIND_NATIVE) {
        *cur_hd = (draw_hd_bind){BIND_NATIVE, 0, 0, 256, 256};
        bind_prim_hd_state(ctx, cmd, rp, cur_hd);
    }
    if (*cur_pipe != PIPE_OPAQUE) {
        SDL_BindGPUGraphicsPipeline(rp, ctx->prim_pipes[PIPE_OPAQUE]);
        *cur_pipe = PIPE_OPAQUE;
    }
    for (uint32_t i = 0; i < *blit_count; i++) {
        SDL_DrawGPUPrimitives(rp, ctx->blits[i].vtx_count, 1, ctx->blits[i].vtx_first, 0);
    }
    *blit_count = 0;
}

static int same_bind(const draw_hd_bind *a, const draw_hd_bind *b) {
    return a->pack_idx == b->pack_idx &&
           (a->pack_idx == BIND_NATIVE || (a->tx0 == b->tx0 && a->ty0 == b->ty0 && a->tw == b->tw && a->th == b->th));
}

/* Paint the shown part of video memory on a target. Its alpha becomes 1. */
static void paint_part(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *rp, SDL_GPUGraphicsPipeline *pipe,
                       SDL_GPUSampler *sampler, const psx_gpu_hw_display_info *part) {
    SDL_BindGPUGraphicsPipeline(rp, pipe);
    SDL_GPUTextureSamplerBinding sbs[2] = {{ctx->vram_raw, ctx->samp_nearest}, {ctx->vram_color, sampler}};
    SDL_BindGPUFragmentSamplers(rp, 0, sbs, 2);
    present_uniforms pu = {
        part->x, part->y, part->w, part->h,
        (uint32_t)ctx->cfg.res_scale, part->rgb24, part->disabled, ctx->vram_h,
    };
    SDL_PushGPUFragmentUniformData(cmd, 0, &pu, sizeof pu);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
}

static void draw_overlay(psx_gpu_hw_ctx *ctx, SDL_GPURenderPass *rp, SDL_GPUGraphicsPipeline *pipe, overlay_part part) {
    if (!part.count) return;
    SDL_GPUBufferBinding vb = {ctx->overlay_buf, 0};
    SDL_BindGPUGraphicsPipeline(rp, pipe);
    SDL_BindGPUVertexBuffers(rp, 0, &vb, 1);
    SDL_DrawGPUPrimitives(rp, part.count, 1, part.first, 0);
}

/* OP_KEEP, between two passes: copy a part of the picture, exactly. */
static void keep_picture(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, const hw_op *op) {
    uint32_t w = op->w * (uint32_t)ctx->cfg.res_scale, h = op->h * (uint32_t)ctx->cfg.res_scale;
    if (!ctx->kept || ctx->kept_w != w || ctx->kept_h != h) {
        SDL_GPUTextureCreateInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = w;
        ti.height = h;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
        if (ctx->kept) SDL_ReleaseGPUTexture(ctx->dev, ctx->kept);
        ctx->kept = SDL_CreateGPUTexture(ctx->dev, &ti);
        ctx->kept_w = w;
        ctx->kept_h = h;
        if (!ctx->kept) return;                      /* the game's own copy is shown */
    }
    SDL_GPUColorTargetInfo cti;
    memset(&cti, 0, sizeof cti);
    cti.texture = ctx->kept;
    cti.load_op = SDL_GPU_LOADOP_CLEAR;
    cti.store_op = SDL_GPU_STOREOP_STORE;
    cti.clear_color = (SDL_FColor){0.0f, 0.0f, 0.0f, 1.0f};
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &cti, 1, NULL);
    if (!rp) return;
    psx_gpu_hw_display_info part = {.x = op->x, .y = op->y, .w = op->w, .h = op->h};
    paint_part(ctx, cmd, rp, ctx->present_rgba_pipe, ctx->samp_nearest, &part);
    draw_overlay(ctx, rp, ctx->overlay_rgba_pipe, op->overlay);
    SDL_EndGPURenderPass(rp);
}

/* At the console's own size a polygon is sampled where the console does it: at the upper left corner of each pixel,
 * and to the nearest texel. The shader samples in the middle and cuts, so the polygon moves by half a pixel and its
 * texture by half a texel, and by a little more to keep exact halves on the console's side. Enlarged, both stay in
 * place: a picture that is not stretched then has square texels, and an edge runs where the game put it. The kept
 * picture has pixels of its own, which are sampled in their middle. */
static void sample_corners(hw_vertex *v, const hw_frame *f) {
    for (uint32_t t = 0; t < f->vtx_count / 3u; t++, v += 3) {
        if ((v->flags & (FLAG_IS_RECT | FLAG_IS_LINE)) || (t < f->edit_count && f->edits[t].kept.w > 0.0f)) continue;
        for (int i = 0; i < 3; i++) {
            v[i].x += 0.5f; v[i].y += 0.5f;
            v[i].u += 0.5f + 1.0f / 512.0f; v[i].v += 0.5f + 1.0f / 512.0f;
        }
    }
}

static void replay_frame(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, const hw_frame *f) {
    /* Support late 512 -> 1024 upgrade when psx_game_init() enables 2 MB VRAM after psx_gpu_hw_create(). */
    SDL_GPUTexture *preserve_old_raw = NULL;
    uint32_t preserve_old_h = 0u;
    if (f->vram_h > ctx->vram_h) {
        uint32_t old_h = ctx->vram_h;
        uint32_t new_h = f->vram_h;
        SDL_GPUTextureCreateInfo rti;
        memset(&rti, 0, sizeof rti);
        rti.type = SDL_GPU_TEXTURETYPE_2D;
        rti.format = SDL_GPU_TEXTUREFORMAT_R16_UINT;
        rti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        rti.width = HW_VRAM_W;
        rti.height = new_h;
        rti.layer_count_or_depth = 1;
        rti.num_levels = 1;
        rti.sample_count = SDL_GPU_SAMPLECOUNT_1;
        SDL_GPUTexture *new_raw = SDL_CreateGPUTexture(ctx->dev, &rti);
        if (new_raw) {
            SDL_GPUTexture *old_raw = ctx->vram_raw;
            int had_raw = ctx->vram_raw_inited;
            int has_initial_reset = (f->op_count > 0 && f->ops[0].kind == OP_RESET);
            ctx->vram_h = new_h;
            ctx->vram_raw = new_raw;
            if (!create_vram_color(ctx, ctx->cfg.res_scale)) {
                /* Roll back raw texture if color target allocation failed. */
                SDL_ReleaseGPUTexture(ctx->dev, new_raw);
                ctx->vram_raw = old_raw;
                ctx->vram_h = old_h;
            } else {
                if (ctx->vram_cpu) {
                    uint16_t *ncpu = calloc((size_t)HW_VRAM_W * new_h, sizeof(uint16_t));
                    if (ncpu) {
                        memcpy(ncpu, ctx->vram_cpu, (size_t)HW_VRAM_W * old_h * sizeof(uint16_t));
                        free(ctx->vram_cpu);
                        ctx->vram_cpu = ncpu;
                    }
                }
                ctx->vram_gen++;
                ctx->vram_raw_inited = 0;
                ctx->vram_color_inited = 0;
                ctx->need_present = 1;
                if (had_raw && !has_initial_reset && old_raw) {
                    preserve_old_raw = old_raw;
                    preserve_old_h = old_h;
                    ctx->pending_full_blit = 1;
                } else if (old_raw) {
                    SDL_ReleaseGPUTexture(ctx->dev, old_raw);
                }
            }
        }
    }

    if (f->op_count == 0 && ctx->vram_raw_inited && ctx->vram_color_inited && !ctx->pending_full_blit)
        return;

    /* 1. Compute staging sizes for pixel uploads and auxiliary blit/fill quads. */
    uint32_t pix_bytes = 0;
    uint32_t extra_verts = 6u; /* reserve 6 for optional full-VRAM re-blit after res-scale change */
    int need_zero_vram = !ctx->vram_raw_inited;
    for (uint32_t i = 0; i < f->op_count; i++) {
        const hw_op *op = &f->ops[i];
        if (op->kind == OP_RESET) {
            need_zero_vram = 1;
        } else if (op->kind == OP_UPLOAD) {
            pix_bytes += op->w * op->h * 2u + 64u; /* up to 4 sub-rects aligned to 16 bytes */
            if (!op->raw_only) extra_verts += 24u; /* up to 4 wrapped quads */
        } else if (op->kind == OP_FILL) {
            pix_bytes += op->w * op->h * 2u + 64u;
            extra_verts += 24u;
        }
    }
    if (need_zero_vram) pix_bytes += HW_VRAM_W * ctx->vram_h * 2u + 16u;

    uint32_t max_verts = f->vtx_count + extra_verts;
    uint32_t vbuf_bytes = max_verts * (uint32_t)sizeof(hw_vertex);
    if (vbuf_bytes == 0) vbuf_bytes = sizeof(hw_vertex) * 6u;
    if (!ensure_vbuf(ctx, vbuf_bytes)) {
        if (preserve_old_raw) SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
        return;
    }
    if (pix_bytes > 0 && !ensure_pix_tbuf(ctx, pix_bytes)) {
        if (preserve_old_raw) SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
        return;
    }

    /* 2. Pack vertex buffer (recorded primitives + aux blit/fill quads) and pixel transfer buffer. */
    hw_vertex *vmap = SDL_MapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf, true);
    if (!vmap) {
        if (preserve_old_raw) SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
        return;
    }
    uint32_t vram_flag = (ctx->vram_h > 512u) ? FLAG_VRAM_2MB : 0u;
    if (f->vtx_count > 0) {
        memcpy(vmap, f->verts, (size_t)f->vtx_count * sizeof(hw_vertex));
        if (vram_flag) {
            for (uint32_t i = 0; i < f->vtx_count; i++) vmap[i].flags |= vram_flag;
        }
        if (ctx->cfg.res_scale == 1) sample_corners(vmap, f);
    }
    uint32_t vcur = f->vtx_count;

    uint32_t full_blit_first = 0;
    if (ctx->pending_full_blit) {
        full_blit_first = vcur;
        append_quad(vmap, &vcur, 0.0f, 0.0f, (float)HW_VRAM_W, (float)ctx->vram_h,
                    0.0f, 0.0f, (float)HW_VRAM_W, (float)ctx->vram_h,
                    255, 255, 255, FLAG_VRAM_BLIT | vram_flag);
    }

    uint8_t *pmap = NULL;
    if (pix_bytes > 0) {
        pmap = SDL_MapGPUTransferBuffer(ctx->dev, ctx->pix_tbuf, true);
        if (!pmap) {
            SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);
            if (preserve_old_raw) SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
            return;
        }
    }
    uint32_t pcur = 0;
    uint32_t zero_vram_off = 0;
    if (need_zero_vram) {
        zero_vram_off = pcur;
        memset(pmap + pcur, 0, HW_VRAM_W * ctx->vram_h * 2u);
        pcur += HW_VRAM_W * ctx->vram_h * 2u;
    }

    /* Pre-pack each OP_UPLOAD / OP_FILL into pix_tbuf & aux vertices, recording offsets. */
    typedef struct op_stage {
        uint32_t pix_byte_off[4];
        sub_rect rects[4];
        unsigned rect_count;
        uint32_t quad_first, quad_count;
    } op_stage;
    op_stage *stages = f->op_count ? calloc(f->op_count, sizeof *stages) : NULL;

    for (uint32_t i = 0; i < f->op_count; i++) {
        const hw_op *op = &f->ops[i];
        if (op->kind == OP_UPLOAD) {
            op_stage *st = &stages[i];
            st->rect_count = split_wrap_rect(op->x, op->y, op->w, op->h, ctx->vram_h, st->rects);
            st->quad_first = vcur;
            const uint16_t *src = f->pixels + op->pix_off;
            for (unsigned r = 0; r < st->rect_count; r++) {
                sub_rect sr = st->rects[r];
                st->pix_byte_off[r] = pcur;
                uint16_t *dst = (uint16_t *)(pmap + pcur);
                for (uint32_t row = 0; row < sr.h; row++) {
                    memcpy(dst + (size_t)row * sr.w,
                           src + (size_t)(sr.sy + row) * op->w + sr.sx,
                           (size_t)sr.w * 2u);
                }
                pcur = (pcur + sr.w * sr.h * 2u + 15u) & ~15u;
                if (op->raw_only) continue;
                append_quad(vmap, &vcur,
                            (float)sr.dx, (float)sr.dy, (float)(sr.dx + sr.w), (float)(sr.dy + sr.h),
                            (float)sr.dx, (float)sr.dy, (float)(sr.dx + sr.w), (float)(sr.dy + sr.h),
                            255, 255, 255, FLAG_VRAM_BLIT | vram_flag);
            }
            st->quad_count = vcur - st->quad_first;
        } else if (op->kind == OP_FILL) {
            op_stage *st = &stages[i];
            st->rect_count = split_wrap_rect(op->x, op->y, op->w, op->h, ctx->vram_h, st->rects);
            st->quad_first = vcur;
            for (unsigned r = 0; r < st->rect_count; r++) {
                sub_rect sr = st->rects[r];
                st->pix_byte_off[r] = pcur;
                uint16_t *dst = (uint16_t *)(pmap + pcur);
                uint32_t cnt = sr.w * sr.h;
                for (uint32_t k = 0; k < cnt; k++) dst[k] = op->fill_hw;
                pcur = (pcur + cnt * 2u + 15u) & ~15u;
                /* Exact 5-bit colour matching PS1 quick fill (zero alpha = mask bit 0). */
                uint8_t r5 = (uint8_t)((op->fill_hw & 31u) << 3u | (op->fill_hw & 31u) >> 2u);
                uint8_t g5 = (uint8_t)(((op->fill_hw >> 5u) & 31u) << 3u | ((op->fill_hw >> 5u) & 31u) >> 2u);
                uint8_t b5 = (uint8_t)(((op->fill_hw >> 10u) & 31u) << 3u | ((op->fill_hw >> 10u) & 31u) >> 2u);
                append_quad(vmap, &vcur,
                            (float)sr.dx, (float)sr.dy, (float)(sr.dx + sr.w), (float)(sr.dy + sr.h),
                            0.0f, 0.0f, 0.0f, 0.0f, r5, g5, b5, vram_flag);
            }
            st->quad_count = vcur - st->quad_first;
        }
    }

    if (pmap) SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->pix_tbuf);
    SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);

    /* 2b. When texture dumping or HD pack is active, mirror VRAM ops in strict order & resolve draws. */
    int use_hd_split = (ctx->vram_cpu != NULL && ctx->pack_enabled && ctx->pack_count > 0);
    if (ctx->vram_cpu) {
        uint32_t num_tris = f->vtx_count / 3u;
        if (num_tris > 0 && !grow_array((void **)&ctx->tri_binds, &ctx->tri_bind_cap,
                                        num_tris, sizeof(draw_hd_bind))) {
            use_hd_split = 0;
        }
        for (uint32_t i = 0; i < f->op_count; i++) {
            const hw_op *op = &f->ops[i];
            if (op->kind == OP_RESET) {
                memset(ctx->vram_cpu, 0, (size_t)HW_VRAM_W * ctx->vram_h * sizeof(uint16_t));
                ctx->region_count = 0;
                ctx->vram_gen++;
            } else if (op->kind == OP_UPLOAD) {
                const op_stage *st = &stages[i];
                const uint16_t *src = f->pixels + op->pix_off;
                for (unsigned r = 0; r < st->rect_count; r++) {
                    sub_rect sr = st->rects[r];
                    for (uint32_t row = 0; row < sr.h; row++) {
                        memcpy(ctx->vram_cpu + (size_t)(sr.dy + row) * HW_VRAM_W + sr.dx,
                               src + (size_t)(sr.sy + row) * op->w + sr.sx,
                               (size_t)sr.w * 2u);
                    }
                    if (!op->raw_only) regions_add(ctx, sr.dx, sr.dy, sr.w, sr.h);
                }
                ctx->vram_gen++;
            } else if (op->kind == OP_FILL) {
                const op_stage *st = &stages[i];
                for (unsigned r = 0; r < st->rect_count; r++) {
                    sub_rect sr = st->rects[r];
                    for (uint32_t row = 0; row < sr.h; row++) {
                        uint16_t *d = ctx->vram_cpu + (size_t)(sr.dy + row) * HW_VRAM_W + sr.dx;
                        for (uint32_t col = 0; col < sr.w; col++) d[col] = op->fill_hw;
                    }
                    regions_remove_overlap(ctx, sr.dx, sr.dy, sr.w, sr.h);
                }
                ctx->vram_gen++;
            } else if (op->kind == OP_DRAW) {
                uint32_t t0 = op->vtx_first / 3u;
                uint32_t tc = op->vtx_count / 3u;
                for (uint32_t t = 0; t < tc; t++) {
                    const psx_render_tile *tile = t0 + t < f->edit_count ? &f->edits[t0 + t].tile : NULL;
                    draw_hd_bind b = resolve_tri_texture(ctx, &f->verts[(t0 + t) * 3u], tile);
                    if (ctx->tri_binds && (t0 + t) < ctx->tri_bind_cap)
                        ctx->tri_binds[t0 + t] = b;
                    if (use_hd_split && b.pack_idx >= 0) ctx->pack_hits++;
                }
            }
        }
    }

    /* 2c. Triangles that show the kept picture. */
    if (f->shows_kept && grow_array((void **)&ctx->tri_binds, &ctx->tri_bind_cap, f->vtx_count / 3u, sizeof(draw_hd_bind))) {
        for (uint32_t t = 0; t < f->vtx_count / 3u; t++) {
            const psx_render_kept *k = &f->edits[t].kept;
            int kept = t < f->edit_count && k->w > 0.0f && (f->verts[t * 3u].flags & FLAG_TEXTURED);
            if (kept) ctx->tri_binds[t] = (draw_hd_bind){BIND_KEPT, k->x, k->y, k->w, k->h};
            else if (!use_hd_split) ctx->tri_binds[t] = (draw_hd_bind){BIND_NATIVE, 0, 0, 256, 256};
        }
        use_hd_split = 1;
    }

    /* 3. Upload vertex buffer, lazy-loaded HD textures, and initial zeroed vram_raw if needed. */
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    if (vcur > 0) {
        SDL_GPUTransferBufferLocation tbl = {ctx->vbuf_tbuf, 0};
        SDL_GPUBufferRegion br = {ctx->vbuf, 0, vcur * (uint32_t)sizeof(hw_vertex)};
        SDL_UploadToGPUBuffer(cp, &tbl, &br, true);
    }
    if (ctx->upload_queue_count > 0) {
        upload_queued_hd_textures(ctx, cp);
    }
    if (!ctx->vram_raw_inited) {
        SDL_GPUTextureTransferInfo ti = {ctx->pix_tbuf, zero_vram_off, HW_VRAM_W, ctx->vram_h};
        SDL_GPUTextureRegion tr = {ctx->vram_raw, 0, 0, 0, 0, 0, HW_VRAM_W, ctx->vram_h, 1};
        SDL_UploadToGPUTexture(cp, &ti, &tr, false);
        if (preserve_old_raw) {
            SDL_GPUTextureLocation src_loc = {preserve_old_raw, 0, 0, 0, 0, 0};
            SDL_GPUTextureLocation dst_loc = {ctx->vram_raw, 0, 0, 0, 0, 0};
            SDL_CopyGPUTextureToTexture(cp, &src_loc, &dst_loc, HW_VRAM_W, preserve_old_h, 1, false);
            SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
            preserve_old_raw = NULL;
        }
        ctx->vram_raw_inited = 1;
    } else if (preserve_old_raw) {
        SDL_ReleaseGPUTexture(ctx->dev, preserve_old_raw);
        preserve_old_raw = NULL;
    }

    /* 4. Replay ops in strict order, coalescing contiguous copy passes and render passes. */
    SDL_GPURenderPass *rp = NULL;
    uint32_t blit_count = 0;
    int cur_pipe = -1;
    int cur_scissor_full = 0;
    draw_hd_bind cur_hd = {BIND_NATIVE, 0, 0, 256, 256};
    uint32_t scale = (uint32_t)ctx->cfg.res_scale;

    if (ctx->pending_full_blit) {
        ctx->pending_full_blit = 0;
        if (grow_array((void **)&ctx->blits, &ctx->blit_cap, blit_count + 1u, sizeof(pending_quad)))
            ctx->blits[blit_count++] = (pending_quad){full_blit_first, 6u};
    }

    for (uint32_t i = 0; i < f->op_count; i++) {
        const hw_op *op = &f->ops[i];
        if (op->kind == OP_RESET) {
            if (rp) {
                flush_blits(ctx, cmd, rp, &blit_count, &cur_pipe, &cur_scissor_full, &cur_hd);
                SDL_EndGPURenderPass(rp);
                rp = NULL;
                cur_pipe = -1;
            }
            if (!cp) cp = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureTransferInfo ti = {ctx->pix_tbuf, zero_vram_off, HW_VRAM_W, ctx->vram_h};
            SDL_GPUTextureRegion tr = {ctx->vram_raw, 0, 0, 0, 0, 0, HW_VRAM_W, ctx->vram_h, 1};
            SDL_UploadToGPUTexture(cp, &ti, &tr, false);
            ctx->vram_color_inited = 0;
            blit_count = 0;
        } else if (op->kind == OP_UPLOAD || op->kind == OP_FILL) {
            if (rp) {
                flush_blits(ctx, cmd, rp, &blit_count, &cur_pipe, &cur_scissor_full, &cur_hd);
                SDL_EndGPURenderPass(rp);
                rp = NULL;
                cur_pipe = -1;
            }
            if (!cp) cp = SDL_BeginGPUCopyPass(cmd);
            const op_stage *st = &stages[i];
            for (unsigned r = 0; r < st->rect_count; r++) {
                sub_rect sr = st->rects[r];
                SDL_GPUTextureTransferInfo ti = {ctx->pix_tbuf, st->pix_byte_off[r], sr.w, sr.h};
                SDL_GPUTextureRegion tr = {ctx->vram_raw, 0, 0, sr.dx, sr.dy, 0, sr.w, sr.h, 1};
                SDL_UploadToGPUTexture(cp, &ti, &tr, false);
            }
            if (st->quad_count > 0 &&
                grow_array((void **)&ctx->blits, &ctx->blit_cap, blit_count + 1u, sizeof(pending_quad))) {
                ctx->blits[blit_count++] = (pending_quad){st->quad_first, st->quad_count};
            }
        } else if (op->kind == OP_KEEP) {
            if (cp) { SDL_EndGPUCopyPass(cp); cp = NULL; }
            if (!rp && (blit_count || !ctx->vram_color_inited)) {
                rp = open_vram_pass(ctx, cmd, &cur_hd);
                cur_scissor_full = 0;
            }
            if (rp) {
                flush_blits(ctx, cmd, rp, &blit_count, &cur_pipe, &cur_scissor_full, &cur_hd);
                SDL_EndGPURenderPass(rp);
                rp = NULL;
            }
            cur_pipe = -1;
            keep_picture(ctx, cmd, op);
        } else if (op->kind == OP_DRAW) {
            if (cp) { SDL_EndGPUCopyPass(cp); cp = NULL; }
            if (!rp) {
                rp = open_vram_pass(ctx, cmd, &cur_hd);
                cur_pipe = -1;
                cur_scissor_full = 0;
            }
            if (!rp) continue;
            flush_blits(ctx, cmd, rp, &blit_count, &cur_pipe, &cur_scissor_full, &cur_hd);

            int sx = op->clip_x1 * (int)scale;
            int sy = op->clip_y1 * (int)scale;
            int sw = (op->clip_x2 - op->clip_x1 + 1) * (int)scale;
            int sh = (op->clip_y2 - op->clip_y1 + 1) * (int)scale;
            if (sw <= 0 || sh <= 0) continue;
            SDL_Rect sc = {sx, sy, sw, sh};
            SDL_SetGPUScissor(rp, &sc);
            cur_scissor_full = 0;

            if (cur_pipe != (int)op->pipe) {
                SDL_BindGPUGraphicsPipeline(rp, ctx->prim_pipes[op->pipe]);
                if (op->pipe == PIPE_ABR0)
                    SDL_SetGPUBlendConstants(rp, (SDL_FColor){0.5f, 0.5f, 0.5f, 1.0f});
                else if (op->pipe == PIPE_ABR3)
                    SDL_SetGPUBlendConstants(rp, (SDL_FColor){0.25f, 0.25f, 0.25f, 1.0f});
                cur_pipe = (int)op->pipe;
            }
            if (!use_hd_split) {
                if (cur_hd.pack_idx != BIND_NATIVE) {
                    cur_hd = (draw_hd_bind){BIND_NATIVE, 0, 0, 256, 256};
                    bind_prim_hd_state(ctx, cmd, rp, &cur_hd);
                }
                SDL_DrawGPUPrimitives(rp, op->vtx_count, 1, op->vtx_first, 0);
            } else {
                uint32_t t0 = op->vtx_first / 3u;
                uint32_t tc = op->vtx_count / 3u;
                uint32_t run_start = 0;
                while (run_start < tc) {
                    draw_hd_bind b = ctx->tri_binds[t0 + run_start];
                    uint32_t run_end = run_start + 1u;
                    while (run_end < tc) {
                        draw_hd_bind nb = ctx->tri_binds[t0 + run_end];
                        if (!same_bind(&nb, &b)) break;
                        run_end++;
                    }
                    if (!same_bind(&b, &cur_hd)) {
                        cur_hd = b;
                        bind_prim_hd_state(ctx, cmd, rp, &cur_hd);
                    }
                    SDL_DrawGPUPrimitives(rp, (run_end - run_start) * 3u, 1,
                                          (t0 + run_start) * 3u, 0);
                    run_start = run_end;
                }
            }
        }
    }

    if (cp) { SDL_EndGPUCopyPass(cp); cp = NULL; }
    if (blit_count > 0 || !ctx->vram_color_inited) {
        if (!rp) {
            rp = open_vram_pass(ctx, cmd, &cur_hd);
            cur_pipe = -1;
            cur_scissor_full = 0;
        }
        if (rp) flush_blits(ctx, cmd, rp, &blit_count, &cur_pipe, &cur_scissor_full, &cur_hd);
    }
    if (rp) SDL_EndGPURenderPass(rp);
    free(stages);
}

/* The port's drawing goes to the card once for each frame. A window may show it more often. */
static void take_overlay(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, hw_frame *f) {
    ctx->over_frame.count = 0;
    if (!f->overlay_count) return;
    uint32_t bytes = f->overlay_count * (uint32_t)sizeof *f->overlay;
    if (bytes > ctx->overlay_cap_bytes || !ctx->overlay_buf || !ctx->overlay_tbuf) {
        uint32_t cap = ctx->overlay_cap_bytes ? ctx->overlay_cap_bytes : 65536u;
        while (cap < bytes) cap *= 2u;
        SDL_GPUBufferCreateInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        bi.size = cap;
        SDL_GPUTransferBufferCreateInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        ti.size = cap;
        if (ctx->overlay_buf) SDL_ReleaseGPUBuffer(ctx->dev, ctx->overlay_buf);
        if (ctx->overlay_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->overlay_tbuf);
        ctx->overlay_buf = SDL_CreateGPUBuffer(ctx->dev, &bi);
        ctx->overlay_tbuf = SDL_CreateGPUTransferBuffer(ctx->dev, &ti);
        ctx->overlay_cap_bytes = ctx->overlay_buf && ctx->overlay_tbuf ? cap : 0u;
    }
    void *to = ctx->overlay_cap_bytes ? SDL_MapGPUTransferBuffer(ctx->dev, ctx->overlay_tbuf, true) : NULL;
    if (to) {
        memcpy(to, f->overlay, bytes);
        SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->overlay_tbuf);
    }
    SDL_GPUCopyPass *cp = to ? SDL_BeginGPUCopyPass(cmd) : NULL;
    if (!cp) {                                       /* without it, rather than with an old one */
        for (uint32_t i = 0; i < f->op_count; i++) f->ops[i].overlay.count = 0;
        return;
    }
    SDL_GPUTransferBufferLocation src = {ctx->overlay_tbuf, 0};
    SDL_GPUBufferRegion dst = {ctx->overlay_buf, 0, bytes};
    SDL_UploadToGPUBuffer(cp, &src, &dst, true);
    SDL_EndGPUCopyPass(cp);
    ctx->over_frame = f->over_frame;
}

static void encode_present(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd,
                           SDL_GPUTexture *target, uint32_t tw, uint32_t th,
                           SDL_GPUGraphicsPipeline *pipe, SDL_GPUGraphicsPipeline *overlay, int apply_aspect) {
    SDL_GPUColorTargetInfo cti;
    memset(&cti, 0, sizeof cti);
    cti.texture = target;
    cti.load_op = SDL_GPU_LOADOP_CLEAR;
    cti.store_op = SDL_GPU_STOREOP_STORE;
    cti.clear_color = (SDL_FColor){0.0f, 0.0f, 0.0f, 1.0f};

    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &cti, 1, NULL);
    if (!rp) return;

    SDL_GPUViewport vp = {0.0f, 0.0f, (float)tw, (float)th, 0.0f, 1.0f};
    if (apply_aspect && ctx->last_disp.w > 0 && ctx->last_disp.h > 0) {
        /* In whole pixels. Some graphics cards also draw a pixel that is only partly in the viewport, and it shows what lies
         * beside the picture in video memory. */
        float target_ar = shown_shape(ctx, &ctx->last_disp, ctx->fills_wide);
        float win_ar = (float)tw / (float)th;
        if (win_ar > target_ar) {
            vp.w = SDL_max(1.0f, SDL_floorf((float)th * target_ar + 0.5f));
            vp.x = SDL_floorf(((float)tw - vp.w) * 0.5f);
        } else {
            vp.h = SDL_max(1.0f, SDL_floorf((float)tw / target_ar + 0.5f));
            vp.y = SDL_floorf(((float)th - vp.h) * 0.5f);
        }
    }
    SDL_SetGPUViewport(rp, &vp);
    /* exact 1:1 texel readback for PPM */
    paint_part(ctx, cmd, rp, pipe, apply_aspect ? ctx->samp_linear : ctx->samp_nearest, &ctx->last_disp);
    if (apply_aspect && !ctx->last_disp.rgb24 && !ctx->last_disp.disabled) draw_overlay(ctx, rp, overlay, ctx->over_frame);
    SDL_EndGPURenderPass(rp);
}

int psx_gpu_hw_step(psx_gpu_hw_ctx *ctx, int present_now) {
    if (!ctx) return 0;

    /* Grab pending frame index without holding lock across GPU submission. */
    int work_idx = -1;
    SDL_LockMutex(ctx->mu);
    if (ctx->has_pending) {
        work_idx = ctx->rec_idx ^ 1;
        ctx->last_disp = ctx->frames[work_idx].disp;
        ctx->fills_wide = ctx->frames[work_idx].fills_wide;
        if (ctx->frames[work_idx].had_3d) ctx->frames_since_3d = 0;
        else if (ctx->frames_since_3d < 60) ctx->frames_since_3d++;
    }
    SDL_UnlockMutex(ctx->mu);

    if (work_idx < 0 && !ctx->pending_full_blit && !ctx->need_present) return 0;

    /* Fast path: nothing to replay on GPU and no swapchain present requested. */
    if (work_idx >= 0 && !present_now && !ctx->need_present &&
        ctx->frames[work_idx].op_count == 0 && !ctx->frames[work_idx].overlay_count && !ctx->over_frame.count && ctx->vram_raw_inited &&
        ctx->vram_color_inited && !ctx->pending_full_blit) {
        SDL_LockMutex(ctx->mu);
        ctx->has_pending = 0;
        SDL_SignalCondition(ctx->cond);
        SDL_UnlockMutex(ctx->mu);
        return 1;
    }

    /* Cap in-flight submissions to 2 frames so unbounded --unthrottled runs cannot outrun the GPU. */
    if (ctx->fences[ctx->fence_idx]) {
        SDL_WaitForGPUFences(ctx->dev, true, &ctx->fences[ctx->fence_idx], 1);
        SDL_ReleaseGPUFence(ctx->dev, ctx->fences[ctx->fence_idx]);
        ctx->fences[ctx->fence_idx] = NULL;
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(ctx->dev);
    if (!cmd) {
        if (work_idx >= 0) {
            SDL_LockMutex(ctx->mu);
            ctx->has_pending = 0;
            SDL_SignalCondition(ctx->cond);
            SDL_UnlockMutex(ctx->mu);
        }
        return 0;
    }

    if (work_idx >= 0) {
        take_overlay(ctx, cmd, &ctx->frames[work_idx]);
        replay_frame(ctx, cmd, &ctx->frames[work_idx]);
        SDL_LockMutex(ctx->mu);
        ctx->has_pending = 0;
        SDL_SignalCondition(ctx->cond);
        SDL_UnlockMutex(ctx->mu);
    } else if (ctx->pending_full_blit) {
        hw_frame empty;
        memset(&empty, 0, sizeof empty);
        replay_frame(ctx, cmd, &empty);
    }

    if ((present_now || ctx->need_present) && ctx->has_swapchain && ctx->present_swap_pipe) {
        ctx->need_present = 0;
        SDL_GPUTexture *swap = NULL;
        uint32_t sw = 0, sh = 0;
        if (SDL_WaitAndAcquireGPUSwapchainTexture(cmd, ctx->window, &swap, &sw, &sh) &&
            swap && sw > 0 && sh > 0) {
            SDL_LockMutex(ctx->mu);
            ctx->shown_w = sw;
            ctx->shown_h = sh;
            SDL_UnlockMutex(ctx->mu);
            encode_present(ctx, cmd, swap, sw, sh, ctx->present_swap_pipe, ctx->overlay_swap_pipe, 1);
        }
    }

    ctx->fences[ctx->fence_idx] = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    ctx->fence_idx ^= 1;
    return work_idx >= 0 ? 1 : 0;
}

/* The picture as it is drawn, or in a window of pw x ph pixels. */
static int write_picture(psx_gpu_hw_ctx *ctx, FILE *out, uint32_t pw, uint32_t ph, int in_window) {
    uint32_t bytes = pw * ph * 4u;

    SDL_GPUTextureCreateInfo ti;
    memset(&ti, 0, sizeof ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    ti.width = pw;
    ti.height = ph;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *rt = SDL_CreateGPUTexture(ctx->dev, &ti);

    SDL_GPUTransferBufferCreateInfo tbi;
    memset(&tbi, 0, sizeof tbi);
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbi.size = bytes;
    SDL_GPUTransferBuffer *dl = SDL_CreateGPUTransferBuffer(ctx->dev, &tbi);
    if (!rt || !dl) {
        if (rt) SDL_ReleaseGPUTexture(ctx->dev, rt);
        if (dl) SDL_ReleaseGPUTransferBuffer(ctx->dev, dl);
        return 1;
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(ctx->dev);
    if (!cmd) {
        SDL_ReleaseGPUTexture(ctx->dev, rt);
        SDL_ReleaseGPUTransferBuffer(ctx->dev, dl);
        return 1;
    }
    encode_present(ctx, cmd, rt, pw, ph, ctx->present_rgba_pipe, ctx->overlay_rgba_pipe, in_window);

    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion src = {rt, 0, 0, 0, 0, 0, pw, ph, 1};
    SDL_GPUTextureTransferInfo dst = {dl, 0, pw, ph};
    SDL_DownloadFromGPUTexture(cp, &src, &dst);
    SDL_EndGPUCopyPass(cp);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        SDL_ReleaseGPUTexture(ctx->dev, rt);
        SDL_ReleaseGPUTransferBuffer(ctx->dev, dl);
        return 1;
    }
    SDL_WaitForGPUFences(ctx->dev, true, &fence, 1);
    SDL_ReleaseGPUFence(ctx->dev, fence);

    const uint8_t *rgba = SDL_MapGPUTransferBuffer(ctx->dev, dl, false);
    int rc = 1;
    if (rgba) {
        fprintf(out, "P6\n%u %u\n255\n", pw, ph);
        uint8_t *rowbuf = malloc((size_t)pw * 3u);
        if (rowbuf) {
            for (uint32_t y = 0; y < ph; y++) {
                const uint8_t *s = rgba + (size_t)y * pw * 4u;
                uint8_t *d = rowbuf;
                for (uint32_t x = 0; x < pw; x++) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                    s += 4; d += 3;
                }
                fwrite(rowbuf, 1, (size_t)pw * 3u, out);
            }
            free(rowbuf);
            rc = 0;
        }
        SDL_UnmapGPUTransferBuffer(ctx->dev, dl);
    }

    SDL_ReleaseGPUTexture(ctx->dev, rt);
    SDL_ReleaseGPUTransferBuffer(ctx->dev, dl);
    return rc;
}

int psx_gpu_hw_write_ppm(psx_gpu_hw_ctx *ctx, FILE *out) {
    if (!ctx || !out) return 1;
    psx_gpu_hw_step(ctx, 0);                         /* drain any final recorded frame before readback */
    uint32_t w = ctx->last_disp.w ? ctx->last_disp.w : 320u;
    uint32_t h = ctx->last_disp.h ? ctx->last_disp.h : 240u;
    uint32_t scale = ctx->last_disp.rgb24 ? 1u : (uint32_t)ctx->cfg.res_scale;
    return write_picture(ctx, out, w * scale, h * scale, 0);
}

int psx_gpu_hw_write_window(psx_gpu_hw_ctx *ctx, FILE *out, uint32_t w, uint32_t h) {
    if (!ctx || !out || !w || !h || w > 8192u || h > 8192u) return 1;
    psx_gpu_hw_step(ctx, 0);
    return write_picture(ctx, out, w, h, 1);
}

/* ---- live runtime setters --------------------------------------------------------------------- */
void psx_gpu_hw_set_res_scale(psx_gpu_hw_ctx *ctx, int scale) {
    if (!ctx) return;
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    if (scale == ctx->cfg.res_scale) return;
    SDL_LockMutex(ctx->mu);
    if (create_vram_color(ctx, scale)) {
        ctx->pending_full_blit = 1;
        ctx->need_present = 1;
    }
    SDL_UnlockMutex(ctx->mu);
}

void psx_gpu_hw_set_filter(psx_gpu_hw_ctx *ctx, int linear) {
    if (ctx) { ctx->cfg.filter_linear = linear ? 1 : 0; ctx->need_present = 1; }
}

void psx_gpu_hw_set_dither(psx_gpu_hw_ctx *ctx, int dither) {
    if (ctx) { ctx->cfg.dither = dither ? 1 : 0; ctx->need_present = 1; }
}

void psx_gpu_hw_set_aspect(psx_gpu_hw_ctx *ctx, psx_gpu_hw_aspect aspect) {
    if (!ctx) return;
    SDL_LockMutex(ctx->mu);
    ctx->cfg.aspect = aspect;
    SDL_UnlockMutex(ctx->mu);
    if (aspect == PSX_ASPECT_16_9_WIDE) psx_gte_set_widescreen(3, 4);
    else psx_gte_set_widescreen(1, 1);
    ctx->need_present = 1;
}

void psx_gpu_hw_set_texture_pack_enabled(psx_gpu_hw_ctx *ctx, int enabled) {
    if (ctx && ctx->pack_count > 0) {
        ctx->pack_enabled = enabled ? 1 : 0;
        ctx->need_present = 1;
    }
}

const char *psx_gpu_hw_driver_name(const psx_gpu_hw_ctx *ctx) {
    return (ctx && ctx->dev) ? SDL_GetGPUDeviceDriver(ctx->dev) : "none";
}

void psx_gpu_hw_card(const psx_gpu_hw_ctx *ctx, char *out, size_t size) {
    const char *name = "", *version = "";
#if SDL_VERSION_ATLEAST(3, 4, 0)
    SDL_PropertiesID props = ctx && ctx->dev ? SDL_GetGPUDeviceProperties(ctx->dev) : 0;
    if (props) {
        name = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "");
        version = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, "");
        if (!version[0]) version = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, "");
    }
#else
    (void)ctx;
#endif
    snprintf(out, size, "%s%s%s%s", name, version[0] ? " (" : "", version, version[0] ? ")" : "");
    for (char *c = out; *c; c++)
        if (*c == '\n' || *c == '\r') *c = ' ';
}

int psx_gpu_hw_res_scale(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.res_scale : 1; }
int psx_gpu_hw_filter(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.filter_linear : 0; }
int psx_gpu_hw_dither(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.dither : 0; }
psx_gpu_hw_aspect psx_gpu_hw_aspect_mode(const psx_gpu_hw_ctx *ctx) {
    return ctx ? ctx->cfg.aspect : PSX_ASPECT_4_3;
}
int psx_gpu_hw_texture_pack_enabled(const psx_gpu_hw_ctx *ctx) {
    return (ctx && ctx->pack_count > 0 && ctx->pack_enabled) ? 1 : 0;
}
uint32_t psx_gpu_hw_dumped_count(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->dumped_count : 0u; }
uint32_t psx_gpu_hw_pack_count(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->pack_count : 0u; }
uint32_t psx_gpu_hw_pack_hits(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->pack_hits : 0u; }
