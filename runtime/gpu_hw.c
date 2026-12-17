/* psyq-recomp runtime: SDL3 GPU hardware-accelerated PlayStation renderer (Phase 4).
 *
 * Architecture:
 * - Guest thread records compact per-frame commands via psx_gpu_hw_sink (zero SDL_GPU calls on guest).
 * - At vblank, psx_gpu_hw_submit_frame() swaps the recorded command list to the main thread under a
 *   mutex+condition (preserving every VRAM upload and draw order, even when --unthrottled).
 * - Main thread uploads raw VRAM rects into vram_raw (1024x512 R16_UINT), rasterizes all primitives
 *   natively at HD scale into vram_color (1024*S x 512*S R8G8B8A8_UNORM), and presents the active
 *   display area (15-bit HD vram_color or 24-bit byte-stream from vram_raw) to the swapchain.
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_hw.h"
#include "gpu_hw_shaders.h"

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
    FLAG_PASS_SHIFT = 8u,
};

typedef struct hw_vertex {
    float x, y;
    float u, v;
    uint8_t r, g, b, a;
    uint32_t tpage;
    uint32_t clut;
    uint32_t texwin;
    uint32_t flags;
} hw_vertex;

typedef enum hw_op_kind {
    OP_RESET = 0,
    OP_UPLOAD = 1,
    OP_FILL = 2,
    OP_DRAW = 3,
} hw_op_kind;

typedef struct hw_op {
    hw_op_kind kind;
    uint32_t x, y, w, h;
    uint32_t pix_off;            /* OP_UPLOAD: offset in frame->pixels (in uint16_t units) */
    uint8_t r, g, b;             /* OP_FILL */
    uint16_t fill_hw;            /* OP_FILL */
    int16_t clip_x1, clip_y1, clip_x2, clip_y2; /* OP_DRAW */
    uint8_t pipe;                /* OP_DRAW: PIPE_OPAQUE..PIPE_ABR3 */
    uint32_t vtx_first, vtx_count; /* OP_DRAW: range in frame->verts */
} hw_op;

typedef struct hw_frame {
    hw_op *ops;
    uint32_t op_count, op_cap;
    hw_vertex *verts;
    uint32_t vtx_count, vtx_cap;
    uint16_t *pixels;
    uint32_t pix_count, pix_cap;
    psx_gpu_hw_display_info disp;
} hw_frame;

typedef struct prim_uniforms {
    uint32_t res_scale;
    uint32_t filter_mode;
    uint32_t dither_mode;
    uint32_t pad;
} prim_uniforms;

typedef struct present_uniforms {
    uint32_t disp_x;
    uint32_t disp_y;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t res_scale;
    uint32_t rgb24;
    uint32_t disabled;
    uint32_t pad;
} present_uniforms;

typedef struct sub_rect {
    uint32_t sx, sy;     /* offset inside source (w, h) block */
    uint32_t dx, dy;     /* non-wrapping destination in 1024x512 VRAM */
    uint32_t w, h;
} sub_rect;

typedef struct pending_quad {
    uint32_t vtx_first, vtx_count;
} pending_quad;

struct psx_gpu_hw_ctx {
    SDL_Window *window;
    SDL_GPUDevice *dev;
    int has_swapchain;
    psx_gpu_hw_config cfg;
    psx_gpu_hw_display_info last_disp;
    int vram_color_inited;
    int vram_raw_inited;
    int pending_full_blit;
    int need_present;

    SDL_GPUTexture *vram_raw;        /* 1024x512 R16_UINT */
    SDL_GPUTexture *vram_color;      /* 1024*S x 512*S R8G8B8A8_UNORM */
    SDL_GPUSampler *samp_nearest;
    SDL_GPUSampler *samp_linear;

    SDL_GPUGraphicsPipeline *prim_pipes[PIPE_COUNT];
    SDL_GPUGraphicsPipeline *present_swap_pipe;
    SDL_GPUGraphicsPipeline *present_rgba_pipe;

    SDL_GPUBuffer *vbuf;
    SDL_GPUTransferBuffer *vbuf_tbuf;
    uint32_t vbuf_cap_bytes;

    SDL_GPUTransferBuffer *pix_tbuf;
    uint32_t pix_tbuf_cap_bytes;

    /* Staging scratch on main thread for op replay */
    pending_quad *blits;
    uint32_t blit_cap;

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
    f->vtx_count = 0;
    f->pix_count = 0;
}

static void frame_free(hw_frame *f) {
    free(f->ops);
    free(f->verts);
    free(f->pixels);
    memset(f, 0, sizeof *f);
}

/* Split a potentially-wrapping PS1 VRAM rect (x, y, w, h) into 1..4 non-wrapping sub-rects. */
static unsigned split_wrap_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, sub_rect out[4]) {
    x &= (HW_VRAM_W - 1u);
    y &= (HW_VRAM_H - 1u);
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > HW_VRAM_H) h = HW_VRAM_H;
    if (!w || !h) return 0;

    uint32_t w0 = (x + w <= HW_VRAM_W) ? w : (HW_VRAM_W - x);
    uint32_t w1 = w - w0;
    uint32_t h0 = (y + h <= HW_VRAM_H) ? h : (HW_VRAM_H - y);
    uint32_t h1 = h - h0;

    unsigned n = 0;
    out[n++] = (sub_rect){0, 0, x, y, w0, h0};
    if (w1) out[n++] = (sub_rect){w0, 0, 0, y, w1, h0};
    if (h1) out[n++] = (sub_rect){0, h0, x, 0, w0, h1};
    if (w1 && h1) out[n++] = (sub_rect){w0, h0, 0, 0, w1, h1};
    return n;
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

static void rec_vram_upload(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx || !w || !h) return;
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > HW_VRAM_H) h = HW_VRAM_H;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    uint32_t count = w * h;
    if (!grow_array((void **)&f->pixels, &f->pix_cap, f->pix_count + count, sizeof(uint16_t))) return;
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;

    uint32_t off = f->pix_count;
    uint16_t *dst = f->pixels + off;
    uint32_t x0 = x & (HW_VRAM_W - 1u);
    uint32_t y0 = y & (HW_VRAM_H - 1u);
    if (x0 + w <= HW_VRAM_W) {
        for (uint32_t row = 0; row < h; row++) {
            uint32_t sy = (y0 + row) & (HW_VRAM_H - 1u);
            memcpy(dst + (size_t)row * w, vram + (size_t)sy * HW_VRAM_W + x0, (size_t)w * 2u);
        }
    } else {
        uint32_t first = HW_VRAM_W - x0;
        uint32_t second = w - first;
        for (uint32_t row = 0; row < h; row++) {
            uint32_t sy = (y0 + row) & (HW_VRAM_H - 1u);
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
    op->x = x0; op->y = y0; op->w = w; op->h = h;
    op->pix_off = off;
}

static void rec_vram_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint8_t r, uint8_t g, uint8_t b, uint16_t hw) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx || !w || !h) return;
    if (w > HW_VRAM_W) w = HW_VRAM_W;
    if (h > HW_VRAM_H) h = HW_VRAM_H;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    if (!grow_array((void **)&f->ops, &f->op_cap, f->op_count + 1u, sizeof(hw_op))) return;
    hw_op *op = &f->ops[f->op_count++];
    memset(op, 0, sizeof *op);
    op->kind = OP_FILL;
    op->x = x & (HW_VRAM_W - 1u);
    op->y = y & (HW_VRAM_H - 1u);
    op->w = w; op->h = h;
    op->r = r; op->g = g; op->b = b;
    op->fill_hw = hw;
}

static void rec_vram_copy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                          uint8_t mask_set, uint8_t mask_check, const uint16_t *vram) {
    (void)sx; (void)sy; (void)mask_set; (void)mask_check;
    /* gpu.c has already applied the copy + mask rules into vram[]; upload the destination rect. */
    rec_vram_upload(dx, dy, w, h, vram);
}

static void rec_emit_tri_pass(hw_frame *f, const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st,
                              uint8_t pipe, uint32_t flags) {
    if (!grow_array((void **)&f->verts, &f->vtx_cap, f->vtx_count + 3u, sizeof(hw_vertex))) return;
    uint32_t first = f->vtx_count;
    for (int i = 0; i < 3; i++) {
        hw_vertex *dst = &f->verts[f->vtx_count++];
        dst->x = v[i].x; dst->y = v[i].y;
        dst->u = v[i].u; dst->v = v[i].v;
        dst->r = v[i].r; dst->g = v[i].g; dst->b = v[i].b; dst->a = 255u;
        dst->tpage = st->tpage;
        dst->clut = st->clut;
        dst->texwin = st->texwin;
        dst->flags = flags;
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

static void rec_tri(const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st) {
    psx_gpu_hw_ctx *ctx = active_ctx;
    if (!ctx) return;
    hw_frame *f = &ctx->frames[ctx->rec_idx];
    uint32_t base_flags =
        (st->textured ? FLAG_TEXTURED : 0u) |
        (st->raw      ? FLAG_RAW      : 0u) |
        (st->dither   ? FLAG_DITHER   : 0u) |
        (st->mask_set ? FLAG_MASK_SET : 0u) |
        (st->is_rect  ? FLAG_IS_RECT  : 0u);
    uint8_t abr_pipe = (uint8_t)(PIPE_ABR0 + ((st->tpage >> 5u) & 3u));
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

    SDL_GPUVertexAttribute attrs[4];
    memset(attrs, 0, sizeof attrs);
    attrs[0].location = 0; attrs[0].buffer_slot = 0;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2; attrs[0].offset = offsetof(hw_vertex, x);
    attrs[1].location = 1; attrs[1].buffer_slot = 0;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2; attrs[1].offset = offsetof(hw_vertex, u);
    attrs[2].location = 2; attrs[2].buffer_slot = 0;
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM; attrs[2].offset = offsetof(hw_vertex, r);
    attrs[3].location = 3; attrs[3].buffer_slot = 0;
    attrs[3].format = SDL_GPU_VERTEXELEMENTFORMAT_UINT4; attrs[3].offset = offsetof(hw_vertex, tpage);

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
    info.vertex_input_state.num_vertex_attributes = 4;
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

static int create_vram_color(psx_gpu_hw_ctx *ctx, int scale) {
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    SDL_GPUTextureCreateInfo ti;
    memset(&ti, 0, sizeof ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = (uint32_t)(HW_VRAM_W * scale);
    ti.height = (uint32_t)(HW_VRAM_H * scale);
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

/* ---- lifecycle -------------------------------------------------------------------------------- */
psx_gpu_hw_ctx *psx_gpu_hw_create(SDL_Window *window, const psx_gpu_hw_config *cfg) {
    psx_gpu_hw_ctx *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return NULL;
    ctx->window = window;
    if (cfg) ctx->cfg = *cfg;
    if (ctx->cfg.res_scale < 1) ctx->cfg.res_scale = 1;
    if (ctx->cfg.res_scale > 8) ctx->cfg.res_scale = 8;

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
                                           psx_shader_prim_frag_dxil, sizeof psx_shader_prim_frag_dxil, 1, 1);
    SDL_GPUShader *pres_vs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_VERTEX,
                                           psx_shader_present_vert_spv, sizeof psx_shader_present_vert_spv,
                                           psx_shader_present_vert_dxil, sizeof psx_shader_present_vert_dxil, 0, 0);
    SDL_GPUShader *pres_fs = create_shader(ctx->dev, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           psx_shader_present_frag_spv, sizeof psx_shader_present_frag_spv,
                                           psx_shader_present_frag_dxil, sizeof psx_shader_present_frag_dxil, 2, 1);
    if (!prim_vs || !prim_fs || !pres_vs || !pres_fs) {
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
    if (ctx->has_swapchain) {
        SDL_GPUTextureFormat sfmt = SDL_GetGPUSwapchainTextureFormat(ctx->dev, window);
        ctx->present_swap_pipe = create_present_pipeline(ctx->dev, pres_vs, pres_fs, sfmt);
        if (!ctx->present_swap_pipe) ok = 0;
    }

    SDL_ReleaseGPUShader(ctx->dev, prim_vs);
    SDL_ReleaseGPUShader(ctx->dev, prim_fs);
    SDL_ReleaseGPUShader(ctx->dev, pres_vs);
    SDL_ReleaseGPUShader(ctx->dev, pres_fs);

    /* Raw 1024x512 R16_UINT VRAM texture */
    SDL_GPUTextureCreateInfo rti;
    memset(&rti, 0, sizeof rti);
    rti.type = SDL_GPU_TEXTURETYPE_2D;
    rti.format = SDL_GPU_TEXTUREFORMAT_R16_UINT;
    rti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    rti.width = HW_VRAM_W;
    rti.height = HW_VRAM_H;
    rti.layer_count_or_depth = 1;
    rti.num_levels = 1;
    rti.sample_count = SDL_GPU_SAMPLECOUNT_1;
    ctx->vram_raw = SDL_CreateGPUTexture(ctx->dev, &rti);
    if (!ctx->vram_raw) ok = 0;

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
    if (!ctx->samp_nearest || !ctx->samp_linear) ok = 0;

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
        if (ctx->vbuf) SDL_ReleaseGPUBuffer(ctx->dev, ctx->vbuf);
        if (ctx->vbuf_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);
        if (ctx->pix_tbuf) SDL_ReleaseGPUTransferBuffer(ctx->dev, ctx->pix_tbuf);
        if (ctx->samp_nearest) SDL_ReleaseGPUSampler(ctx->dev, ctx->samp_nearest);
        if (ctx->samp_linear) SDL_ReleaseGPUSampler(ctx->dev, ctx->samp_linear);
        if (ctx->vram_raw) SDL_ReleaseGPUTexture(ctx->dev, ctx->vram_raw);
        if (ctx->vram_color) SDL_ReleaseGPUTexture(ctx->dev, ctx->vram_color);
        for (int i = 0; i < PIPE_COUNT; i++)
            if (ctx->prim_pipes[i]) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->prim_pipes[i]);
        if (ctx->present_swap_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->present_swap_pipe);
        if (ctx->present_rgba_pipe) SDL_ReleaseGPUGraphicsPipeline(ctx->dev, ctx->present_rgba_pipe);
        if (ctx->has_swapchain && ctx->window) SDL_ReleaseWindowFromGPUDevice(ctx->dev, ctx->window);
        SDL_DestroyGPUDevice(ctx->dev);
    }
    if (ctx->cond) SDL_DestroyCondition(ctx->cond);
    if (ctx->mu) SDL_DestroyMutex(ctx->mu);
    frame_free(&ctx->frames[0]);
    frame_free(&ctx->frames[1]);
    free(ctx->blits);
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

void psx_gpu_hw_submit_frame(psx_gpu_hw_ctx *ctx) {
    if (!ctx) return;
    psx_gpu_hw_display_info disp;
    psx_gpu_get_display_info(&disp);

    SDL_LockMutex(ctx->mu);
    while (ctx->has_pending && !ctx->shutting_down)
        SDL_WaitCondition(ctx->cond, ctx->mu);
    if (!ctx->shutting_down) {
        ctx->frames[ctx->rec_idx].disp = disp;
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
    }
    uint32_t c = *cursor;
    out[c + 0] = q[0]; out[c + 1] = q[1]; out[c + 2] = q[2];
    out[c + 3] = q[1]; out[c + 4] = q[2]; out[c + 5] = q[3];
    *cursor = c + 6u;
}

static SDL_GPURenderPass *open_vram_pass(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd) {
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
    SDL_GPUViewport vp = {0.0f, 0.0f, (float)(HW_VRAM_W * scale), (float)(HW_VRAM_H * scale), 0.0f, 1.0f};
    SDL_SetGPUViewport(rp, &vp);

    SDL_GPUBufferBinding vb = {ctx->vbuf, 0};
    SDL_BindGPUVertexBuffers(rp, 0, &vb, 1);

    SDL_GPUTextureSamplerBinding sb = {ctx->vram_raw, ctx->samp_nearest};
    SDL_BindGPUFragmentSamplers(rp, 0, &sb, 1);

    prim_uniforms pu = {scale, (uint32_t)(ctx->cfg.filter_linear ? 1u : 0u),
                        (uint32_t)(ctx->cfg.dither ? 1u : 0u), 0u};
    SDL_PushGPUFragmentUniformData(cmd, 0, &pu, sizeof pu);
    return rp;
}

static void flush_blits(psx_gpu_hw_ctx *ctx, SDL_GPURenderPass *rp, uint32_t *blit_count,
                        int *cur_pipe, int *cur_scissor_full) {
    if (!*blit_count) return;
    uint32_t scale = (uint32_t)ctx->cfg.res_scale;
    SDL_Rect full = {0, 0, (int)(HW_VRAM_W * scale), (int)(HW_VRAM_H * scale)};
    SDL_SetGPUScissor(rp, &full);
    *cur_scissor_full = 1;
    if (*cur_pipe != PIPE_OPAQUE) {
        SDL_BindGPUGraphicsPipeline(rp, ctx->prim_pipes[PIPE_OPAQUE]);
        *cur_pipe = PIPE_OPAQUE;
    }
    for (uint32_t i = 0; i < *blit_count; i++) {
        SDL_DrawGPUPrimitives(rp, ctx->blits[i].vtx_count, 1, ctx->blits[i].vtx_first, 0);
    }
    *blit_count = 0;
}

static void replay_frame(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd, const hw_frame *f) {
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
            extra_verts += 24u; /* up to 4 wrapped quads */
        } else if (op->kind == OP_FILL) {
            pix_bytes += op->w * op->h * 2u + 64u;
            extra_verts += 24u;
        }
    }
    if (need_zero_vram) pix_bytes += HW_VRAM_W * HW_VRAM_H * 2u + 16u;

    uint32_t max_verts = f->vtx_count + extra_verts;
    uint32_t vbuf_bytes = max_verts * (uint32_t)sizeof(hw_vertex);
    if (vbuf_bytes == 0) vbuf_bytes = sizeof(hw_vertex) * 6u;
    if (!ensure_vbuf(ctx, vbuf_bytes)) return;
    if (pix_bytes > 0 && !ensure_pix_tbuf(ctx, pix_bytes)) return;

    /* 2. Pack vertex buffer (recorded primitives + aux blit/fill quads) and pixel transfer buffer. */
    hw_vertex *vmap = SDL_MapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf, true);
    if (!vmap) return;
    if (f->vtx_count > 0)
        memcpy(vmap, f->verts, (size_t)f->vtx_count * sizeof(hw_vertex));
    uint32_t vcur = f->vtx_count;

    uint32_t full_blit_first = 0;
    if (ctx->pending_full_blit) {
        full_blit_first = vcur;
        append_quad(vmap, &vcur, 0.0f, 0.0f, (float)HW_VRAM_W, (float)HW_VRAM_H,
                    0.0f, 0.0f, (float)HW_VRAM_W, (float)HW_VRAM_H, 255, 255, 255, FLAG_VRAM_BLIT);
    }

    uint8_t *pmap = NULL;
    if (pix_bytes > 0) {
        pmap = SDL_MapGPUTransferBuffer(ctx->dev, ctx->pix_tbuf, true);
        if (!pmap) {
            SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);
            return;
        }
    }
    uint32_t pcur = 0;
    uint32_t zero_vram_off = 0;
    if (need_zero_vram) {
        zero_vram_off = pcur;
        memset(pmap + pcur, 0, HW_VRAM_W * HW_VRAM_H * 2u);
        pcur += HW_VRAM_W * HW_VRAM_H * 2u;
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
            st->rect_count = split_wrap_rect(op->x, op->y, op->w, op->h, st->rects);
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
                append_quad(vmap, &vcur,
                            (float)sr.dx, (float)sr.dy, (float)(sr.dx + sr.w), (float)(sr.dy + sr.h),
                            (float)sr.dx, (float)sr.dy, (float)(sr.dx + sr.w), (float)(sr.dy + sr.h),
                            255, 255, 255, FLAG_VRAM_BLIT);
            }
            st->quad_count = vcur - st->quad_first;
        } else if (op->kind == OP_FILL) {
            op_stage *st = &stages[i];
            st->rect_count = split_wrap_rect(op->x, op->y, op->w, op->h, st->rects);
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
                            0.0f, 0.0f, 0.0f, 0.0f, r5, g5, b5, 0u);
            }
            st->quad_count = vcur - st->quad_first;
        }
    }

    if (pmap) SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->pix_tbuf);
    SDL_UnmapGPUTransferBuffer(ctx->dev, ctx->vbuf_tbuf);

    /* 3. Upload vertex buffer (and initial zeroed vram_raw if needed). */
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    if (vcur > 0) {
        SDL_GPUTransferBufferLocation tbl = {ctx->vbuf_tbuf, 0};
        SDL_GPUBufferRegion br = {ctx->vbuf, 0, vcur * (uint32_t)sizeof(hw_vertex)};
        SDL_UploadToGPUBuffer(cp, &tbl, &br, true);
    }
    if (!ctx->vram_raw_inited) {
        SDL_GPUTextureTransferInfo ti = {ctx->pix_tbuf, zero_vram_off, HW_VRAM_W, HW_VRAM_H};
        SDL_GPUTextureRegion tr = {ctx->vram_raw, 0, 0, 0, 0, 0, HW_VRAM_W, HW_VRAM_H, 1};
        SDL_UploadToGPUTexture(cp, &ti, &tr, false);
        ctx->vram_raw_inited = 1;
    }

    /* 4. Replay ops in strict order, coalescing contiguous copy passes and render passes. */
    SDL_GPURenderPass *rp = NULL;
    uint32_t blit_count = 0;
    int cur_pipe = -1;
    int cur_scissor_full = 0;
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
                flush_blits(ctx, rp, &blit_count, &cur_pipe, &cur_scissor_full);
                SDL_EndGPURenderPass(rp);
                rp = NULL;
                cur_pipe = -1;
            }
            if (!cp) cp = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureTransferInfo ti = {ctx->pix_tbuf, zero_vram_off, HW_VRAM_W, HW_VRAM_H};
            SDL_GPUTextureRegion tr = {ctx->vram_raw, 0, 0, 0, 0, 0, HW_VRAM_W, HW_VRAM_H, 1};
            SDL_UploadToGPUTexture(cp, &ti, &tr, false);
            ctx->vram_color_inited = 0;
            blit_count = 0;
        } else if (op->kind == OP_UPLOAD || op->kind == OP_FILL) {
            if (rp) {
                flush_blits(ctx, rp, &blit_count, &cur_pipe, &cur_scissor_full);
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
        } else if (op->kind == OP_DRAW) {
            if (cp) { SDL_EndGPUCopyPass(cp); cp = NULL; }
            if (!rp) {
                rp = open_vram_pass(ctx, cmd);
                cur_pipe = -1;
                cur_scissor_full = 0;
            }
            if (!rp) continue;
            flush_blits(ctx, rp, &blit_count, &cur_pipe, &cur_scissor_full);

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
            SDL_DrawGPUPrimitives(rp, op->vtx_count, 1, op->vtx_first, 0);
        }
    }

    if (cp) { SDL_EndGPUCopyPass(cp); cp = NULL; }
    if (blit_count > 0 || !ctx->vram_color_inited) {
        if (!rp) {
            rp = open_vram_pass(ctx, cmd);
            cur_pipe = -1;
            cur_scissor_full = 0;
        }
        if (rp) flush_blits(ctx, rp, &blit_count, &cur_pipe, &cur_scissor_full);
    }
    if (rp) SDL_EndGPURenderPass(rp);
    free(stages);
}

static void encode_present(psx_gpu_hw_ctx *ctx, SDL_GPUCommandBuffer *cmd,
                           SDL_GPUTexture *target, uint32_t tw, uint32_t th,
                           SDL_GPUGraphicsPipeline *pipe, int apply_aspect) {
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
        float target_ar = 4.0f / 3.0f;
        if (ctx->cfg.aspect == PSX_ASPECT_16_9) target_ar = 16.0f / 9.0f;
        else if (ctx->cfg.aspect == PSX_ASPECT_NATIVE)
            target_ar = (float)ctx->last_disp.w / (float)ctx->last_disp.h;
        float win_ar = (float)tw / (float)th;
        if (win_ar > target_ar) {
            float vw = (float)th * target_ar;
            vp.x = ((float)tw - vw) * 0.5f;
            vp.w = vw;
        } else {
            float vh = (float)tw / target_ar;
            vp.y = ((float)th - vh) * 0.5f;
            vp.h = vh;
        }
    }
    SDL_SetGPUViewport(rp, &vp);
    SDL_BindGPUGraphicsPipeline(rp, pipe);

    SDL_GPUTextureSamplerBinding sbs[2] = {
        {ctx->vram_raw, ctx->samp_nearest},
        {ctx->vram_color, (ctx->cfg.filter_linear || apply_aspect) ? ctx->samp_linear : ctx->samp_nearest},
    };
    if (!apply_aspect) sbs[1].sampler = ctx->samp_nearest; /* exact 1:1 texel readback for PPM */
    SDL_BindGPUFragmentSamplers(rp, 0, sbs, 2);

    present_uniforms pu = {
        ctx->last_disp.x, ctx->last_disp.y, ctx->last_disp.w, ctx->last_disp.h,
        (uint32_t)ctx->cfg.res_scale, ctx->last_disp.rgb24, ctx->last_disp.disabled, 0u,
    };
    SDL_PushGPUFragmentUniformData(cmd, 0, &pu, sizeof pu);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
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
    }
    SDL_UnlockMutex(ctx->mu);

    if (work_idx < 0 && !ctx->pending_full_blit && !ctx->need_present) return 0;

    /* Fast path: nothing to replay on GPU and no swapchain present requested. */
    if (work_idx >= 0 && !present_now && !ctx->need_present &&
        ctx->frames[work_idx].op_count == 0 && ctx->vram_raw_inited &&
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
            encode_present(ctx, cmd, swap, sw, sh, ctx->present_swap_pipe, 1);
        }
    }

    ctx->fences[ctx->fence_idx] = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    ctx->fence_idx ^= 1;
    return work_idx >= 0 ? 1 : 0;
}

int psx_gpu_hw_write_ppm(psx_gpu_hw_ctx *ctx, FILE *out) {
    if (!ctx || !out) return 1;
    /* Drain any final recorded frame before readback. */
    psx_gpu_hw_step(ctx, 0);

    uint32_t w = ctx->last_disp.w ? ctx->last_disp.w : 320u;
    uint32_t h = ctx->last_disp.h ? ctx->last_disp.h : 240u;
    uint32_t scale = ctx->last_disp.rgb24 ? 1u : (uint32_t)ctx->cfg.res_scale;
    uint32_t pw = w * scale;
    uint32_t ph = h * scale;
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
    encode_present(ctx, cmd, rt, pw, ph, ctx->present_rgba_pipe, 0);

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

/* ---- live runtime setters --------------------------------------------------------------------- */
void psx_gpu_hw_set_res_scale(psx_gpu_hw_ctx *ctx, int scale) {
    if (!ctx) return;
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    if (scale == ctx->cfg.res_scale) return;
    if (create_vram_color(ctx, scale)) {
        ctx->pending_full_blit = 1;
        ctx->need_present = 1;
    }
}

void psx_gpu_hw_set_filter(psx_gpu_hw_ctx *ctx, int linear) {
    if (ctx) { ctx->cfg.filter_linear = linear ? 1 : 0; ctx->need_present = 1; }
}

void psx_gpu_hw_set_dither(psx_gpu_hw_ctx *ctx, int dither) {
    if (ctx) { ctx->cfg.dither = dither ? 1 : 0; ctx->need_present = 1; }
}

void psx_gpu_hw_set_aspect(psx_gpu_hw_ctx *ctx, psx_gpu_hw_aspect aspect) {
    if (ctx) { ctx->cfg.aspect = aspect; ctx->need_present = 1; }
}

const char *psx_gpu_hw_driver_name(const psx_gpu_hw_ctx *ctx) {
    return (ctx && ctx->dev) ? SDL_GetGPUDeviceDriver(ctx->dev) : "none";
}

int psx_gpu_hw_res_scale(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.res_scale : 1; }
int psx_gpu_hw_filter(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.filter_linear : 0; }
int psx_gpu_hw_dither(const psx_gpu_hw_ctx *ctx) { return ctx ? ctx->cfg.dither : 0; }
psx_gpu_hw_aspect psx_gpu_hw_aspect_mode(const psx_gpu_hw_ctx *ctx) {
    return ctx ? ctx->cfg.aspect : PSX_ASPECT_4_3;
}
