/* psyq-recomp runtime: SDL3 GPU hardware-accelerated PlayStation renderer (Phase 4).
 *
 * Plugs into runtime/gpu.c via psx_gpu_hw_sink on the guest thread and replays recorded
 * per-frame VRAM uploads, fills, copies, and primitives on the main thread via SDL_GPUDevice
 * (Vulkan on Linux/Windows, Direct3D 12 on Windows). Renders into an upscaled (1024*S x 512*S)
 * RGBA8 VRAM target while sampling raw 1024x512 R16_UINT VRAM for exact PS1 4/8/15-bit CLUT,
 * texture-window, semi-transparency, and 24-bit MDEC FMV presentation, with optional true
 * expanded-FOV 16:9 widescreen, texture dumping (--dump-textures), and HD texture replacement
 * packs (--texture-pack).
 */
#ifndef PSX_GPU_HW_H
#define PSX_GPU_HW_H

#include <SDL3/SDL.h>
#include <stdio.h>

#include "devices.h"

typedef enum psx_gpu_hw_aspect {
    PSX_ASPECT_4_3 = 0,
    PSX_ASPECT_16_9_WIDE = 1,   /* true expanded-FOV 16:9 (auto-pillarboxes 24-bit FMVs & 2D-only frames) */
    PSX_ASPECT_16_9 = 2,        /* 16:9 stretch */
    PSX_ASPECT_NATIVE = 3,
} psx_gpu_hw_aspect;

typedef struct psx_gpu_hw_config {
    int res_scale;                  /* internal VRAM multiplier 1..8 (default 1) */
    int filter_linear;              /* 0 = nearest texels, 1 = transparency-aware bilinear */
    int dither;                     /* 0 = true 24-bit colour, 1 = PS1 4x4 Bayer dither + 5-bit quantize */
    psx_gpu_hw_aspect aspect;
    const char *driver;             /* NULL = auto, or "vulkan" / "direct3d12" */
    int unthrottled;                /* 1 = prefer IMMEDIATE present mode (no vsync cap) */
    const char *dump_textures_dir;  /* NULL = off; dump unique PS1 textures as RGBA PNGs */
    const char *texture_pack_dir;   /* NULL = off; load HD replacement PNGs (<hash>[_*].png) */
    uint32_t shown_w, shown_h;      /* the window's size until there is one, for an overlay; 0 = 1280 x 720 */
} psx_gpu_hw_config;

typedef struct psx_gpu_hw_ctx psx_gpu_hw_ctx;

/* Create the GPU device, shaders, pipelines, and VRAM textures on the main thread.
 * window may be NULL (or unclaimed under dummy video driver) for offscreen GPU rendering.
 * Returns NULL if no supported SDL_GPU backend is available. */
psx_gpu_hw_ctx *psx_gpu_hw_create(SDL_Window *window, const psx_gpu_hw_config *cfg);
void psx_gpu_hw_destroy(psx_gpu_hw_ctx *ctx);

/* Install/uninstall this context as gpu.c's active psx_gpu_hw sink (call before starting guest). */
void psx_gpu_hw_attach(psx_gpu_hw_ctx *ctx);
void psx_gpu_hw_detach(psx_gpu_hw_ctx *ctx);

/* Called from guest thread at each vblank (on_frame): hands off the recorded frame's command list
 * and current display rectangle to the main thread (blocks briefly if previous frame is unconsumed). */
void psx_gpu_hw_submit_frame(psx_gpu_hw_ctx *ctx);

/* Called from main thread before stopping/destroying so a blocked guest thread wakes up immediately. */
void psx_gpu_hw_shutdown(psx_gpu_hw_ctx *ctx);

/* Called from main thread in the event loop: replays any pending frame onto the GPU and optionally
 * presents to the window swapchain. Returns 1 if a new frame was consumed. */
int psx_gpu_hw_step(psx_gpu_hw_ctx *ctx, int present_now);

/* Read back the current display output from the GPU and write a binary P6 PPM (at disp_w*S x disp_h*S,
 * or disp_w x disp_h in 24-bit mode). Returns 0 on success. */
int psx_gpu_hw_write_ppm(psx_gpu_hw_ctx *ctx, FILE *out);

/* The same as a window of w x h pixels shows it: in its shape on a television or in the wide view, with black bars. */
int psx_gpu_hw_write_window(psx_gpu_hw_ctx *ctx, FILE *out, uint32_t w, uint32_t h);

/* Live configuration controls (call on main thread). */
void psx_gpu_hw_set_res_scale(psx_gpu_hw_ctx *ctx, int scale);
void psx_gpu_hw_set_filter(psx_gpu_hw_ctx *ctx, int linear);
void psx_gpu_hw_set_dither(psx_gpu_hw_ctx *ctx, int dither);
void psx_gpu_hw_set_aspect(psx_gpu_hw_ctx *ctx, psx_gpu_hw_aspect aspect);
void psx_gpu_hw_set_texture_pack_enabled(psx_gpu_hw_ctx *ctx, int enabled);
const char *psx_gpu_hw_driver_name(const psx_gpu_hw_ctx *ctx);
/* The card's name and its driver's version on one line. Empty when SDL cannot say: it needs 3.4. */
void psx_gpu_hw_card(const psx_gpu_hw_ctx *ctx, char *out, size_t size);
int psx_gpu_hw_res_scale(const psx_gpu_hw_ctx *ctx);
int psx_gpu_hw_filter(const psx_gpu_hw_ctx *ctx);
int psx_gpu_hw_dither(const psx_gpu_hw_ctx *ctx);
psx_gpu_hw_aspect psx_gpu_hw_aspect_mode(const psx_gpu_hw_ctx *ctx);
int psx_gpu_hw_texture_pack_enabled(const psx_gpu_hw_ctx *ctx);
uint32_t psx_gpu_hw_dumped_count(const psx_gpu_hw_ctx *ctx);
uint32_t psx_gpu_hw_pack_count(const psx_gpu_hw_ctx *ctx);
uint32_t psx_gpu_hw_pack_hits(const psx_gpu_hw_ctx *ctx);

#endif /* PSX_GPU_HW_H */
