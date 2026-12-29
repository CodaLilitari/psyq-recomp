/* Synthetic offscreen GPU scene. test_gpu_hw.py checks specific displayed pixels. */
#define SDL_MAIN_HANDLED
#include "gpu_hw.h"
#include "presentation.h"
#include "png_io.h"
#include <SDL3/SDL_main.h>
#include <stdlib.h>
#include <string.h>

/* No guest executable, scheduler or GTE needed. */
uint8_t psx_ram[PSX_RAM_MAX_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
uint64_t psx_frames;
void psx_irq_raise(unsigned bit) { (void)bit; }
void psx_schedule(psx_event_id id, uint64_t when) { (void)id; (void)when; }
void psx_note_progress(void) {}
void psx_trace_event(uint32_t pc, const char *fmt, ...) { (void)pc; (void)fmt; }
void psx_gte_set_widescreen(int num, int den) { (void)num; (void)den; }
uint64_t psx_gte_rtps_count(void) { return 0; }

static void scene(void) {
    psx_gpu_reset();
    psx_gpu_gp1(0x03000000);                 /* enable display */
    psx_gpu_gp0(0xe1000500);                 /* draw to display, 15-bit texture page at (0,0) */
    psx_gpu_gp0(0xe407ffff); psx_gpu_gp0(0xe5000000);
    psx_gpu_gp0(0x680000ff); psx_gpu_gp0(0x00080008);  /* red at (8,8) */

    /* Copy the rendered pixel to (16,8), then sample the original as a texture at (24,8). */
    psx_gpu_gp0(0x80000000); psx_gpu_gp0(0x00080008);
    psx_gpu_gp0(0x00080010); psx_gpu_gp0(0x00010001);
    psx_gpu_gp0(0x6d000000); psx_gpu_gp0(0x00080018); psx_gpu_gp0(0x0808);

    /* Protect red at (32,8), draw green over the three pixels from x=31 through 33. */
    psx_gpu_gp0(0xe6000001); psx_gpu_gp0(0x680000ff); psx_gpu_gp0(0x00080020);
    psx_gpu_gp0(0xe6000002);
    psx_gpu_gp0(0x6000ff00); psx_gpu_gp0(0x0008001f); psx_gpu_gp0(0x00010003);
    psx_gpu_gp0(0xe6000000);

    /* Low RGB bits are visible in true color even though guest VRAM quantizes them away. */
    psx_gpu_gp0(0x68030201); psx_gpu_gp0(0x00080030);
    psx_gpu_gp0(0x200000ff);
    psx_gpu_gp0(0x00100032); psx_gpu_gp0(0x0010004a); psx_gpu_gp0(0x00280032);
    /* A later draw call must keep its own indices after the split. */
    psx_gpu_gp0(0xe1000520);
    psx_gpu_gp0(0x6a00ff00); psx_gpu_gp0(0x00080040);

    /* Upload a 4x4 red page fragment, then sample its 2x2 left half twice.
     * The optional filter can identify the smaller tile inside the upload. */
    psx_gpu_gp0(0xa0000000); psx_gpu_gp0(0x01000140); psx_gpu_gp0(0x00040004);
    for (int i = 0; i < 8; ++i) psx_gpu_gp0(0x001f001f);
    psx_gpu_gp0(0xe1000515);
    for (unsigned x = 96; x <= 100; x += 4) {
        psx_gpu_gp0(0x65000000); psx_gpu_gp0(0x00080000 | x);
        psx_gpu_gp0(0); psx_gpu_gp0(0x00020002);
    }
}

static void bend(psx_render_vertex *v, psx_render_edit *edits, uint32_t n) {
    static const psx_render_patch patch = {
        .corner = {{.x=75,.y=16,.r=255,.g=255}, {.x=91,.y=16,.r=255,.g=255}, {.x=75,.y=32,.r=255,.g=255}},
        .edge = {{83,24},{75,24},{83,16}}
    };
    for (uint32_t i = 0; i < n; ++i, v += 3) {
        /* A valid hint finds the smaller green replacement. A three-column
         * hint has no corresponding PNG and must fall back to the blue one. */
        if (v->x >= 96 && v->x <= 102)
            edits[i].tile = (psx_render_tile){0, 0, v->x < 100 ? 2 : 3, 2};
        if (v->x != 50 || v->y != 16) continue;
        edits[i].split = 1;
        edits[i].before = &patch;
        for (int j = 0; j < 3; ++j) {
            edits[i].edge[j][0] = .5f * (v[(j+1)%3].x + v[(j+2)%3].x);
            edits[i].edge[j][1] = .5f * (v[(j+1)%3].y + v[(j+2)%3].y);
            v[j].r = 0; v[j].b = 255;
        }
        edits[i].edge[0][0] = 74;
        edits[i].edge[0][1] = 40;
    }
}

/* A drawing list in main RAM: one shaded quad, dark at the left, red at the right, and a second command in
 * the same packet. A direct command after it comes from nowhere. */
static uint32_t traced[8], trace_count;
static void listed(void) {
    static const uint32_t words[] = {
        0x0b000000u | 0xffffffu,
        0x38000000, 0x002b0006, 0x000000ff, 0x002b006a, 0x00000000, 0x00530006, 0x000000ff, 0x0053006a,
        0x6000ff00, 0x002b007c, 0x00080008,
    };
    memcpy(psx_ram + 0x1000, words, sizeof words);
    psx_gpu_gp0(0xe3000402); psx_gpu_gp0(0xe40642bc); psx_gpu_gp0(0xe53fe804);   /* area (2,1)-(700,400), offset (4,-3) */
    psx_gpu_direct_otag(0x80001000u);
    psx_gpu_gp0(0x680000ff); psx_gpu_gp0(0x002b008c);
}

static void lean(psx_render_vertex *v, psx_render_edit *edits, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i, v += 3) {
        if (trace_count < 8) traced[trace_count++] = edits[i].packet;
        static const int16_t origin[2] = {4, -3}, area[4] = {2, 1, 700, 400};
        if (memcmp(edits[i].origin, origin, sizeof origin) || memcmp(edits[i].area, area, sizeof area)) {
            fprintf(stderr, "wrong drawing offset or area\n");
            exit(1);
        }
        for (int j = 0; j < 3; ++j) {
            if (v[j].w != 1.0f) { fprintf(stderr, "a recorded corner has depth %g\n", v[j].w); exit(1); }
            if (edits[i].packet == 0x80001004u) v[j].w = v[j].x > 60 ? 4.0f : 1.0f;     /* the right edge is far away */
            else if (!edits[i].packet) v[j].w = j ? 2.0f : -1.0f;                       /* not usable: drawn plain */
        }
    }
}

/* A game that reads its screen back and shows it as a texture. Its own copy is plain white here, so that the
 * kept picture cannot be mistaken for it. The original gets painted over in the meantime. */
static void shown_again(int keep) {
    psx_gpu_reset();
    psx_gpu_gp1(0x03000000);
    psx_gpu_gp0(0xe1000500); psx_gpu_gp0(0xe407ffff); psx_gpu_gp0(0xe5000000);
    for (uint32_t i = 0; i < 4; ++i) {                                              /* 010203 090a0b 111213 191a1b */
        psx_gpu_gp0(0x60030201 + i * 0x080808); psx_gpu_gp0(0x006400c8 + i); psx_gpu_gp0(0x00020001);
    }
    if (keep) psx_render_keep(200, 100, 4, 2);
    psx_gpu_gp0(0x60ffffff); psx_gpu_gp0(0x006400c8); psx_gpu_gp0(0x00020004);
    psx_gpu_gp0(0xa0000000); psx_gpu_gp0(0x01000140); psx_gpu_gp0(0x00020004);
    for (int i = 0; i < 4; ++i) psx_gpu_gp0(0xffffffff);
    for (uint32_t x = 210; x <= 216; x += 6) {                                      /* added to black */
        psx_gpu_gp0(0x2e808080);
        psx_gpu_gp0(0x00640000 | x); psx_gpu_gp0(0x00000000);
        psx_gpu_gp0(0x00640002 + x); psx_gpu_gp0(0x01350002);
        psx_gpu_gp0(0x00660000 | x); psx_gpu_gp0(0x00000200);
        psx_gpu_gp0(0x00660002 + x); psx_gpu_gp0(0x00000202);
    }
}

/* The game shows only the right half of its picture. A neighbor at the left has the rest, off its texture page. */
static void again(psx_render_vertex *v, psx_render_edit *edits, uint32_t n) {
    static const psx_render_patch left[2] = {
        {.corner = {{.x=208,.y=100,.u=-2,.r=128,.g=128,.b=128}, {.x=210,.y=100,.r=128,.g=128,.b=128},
                    {.x=208,.y=102,.u=-2,.v=2,.r=128,.g=128,.b=128}}},
        {.corner = {{.x=210,.y=100,.r=128,.g=128,.b=128}, {.x=208,.y=102,.u=-2,.v=2,.r=128,.g=128,.b=128},
                    {.x=210,.y=102,.v=2,.r=128,.g=128,.b=128}}},
    };
    for (uint32_t i = 0; i < n; ++i, v += 3) {
        if (v->y < 100 || v->x < 210 || v->x > 212) continue;
        edits[i].kept = (psx_render_kept){-2, 0, 4, 2};
        edits[i].before = &left[v->x > 210];
    }
}

static int capture(psx_gpu_hw_ctx *ctx, const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) { perror(path); return 1; }
    int rc = psx_gpu_hw_write_ppm(ctx, out);
    return fclose(out) != 0 || rc != 0;
}

int main(void) {
    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO) ||
        !SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL, NULL)) {
        fprintf(stderr, "SDL GPU unavailable: %s\n", SDL_GetError());
        return 77;
    }
    scene();
    uint64_t reference = psx_gpu_vram_hash();
    if (psx_gpu_peek_vram(8, 8) != 31 || psx_gpu_peek_vram(1032, 520) != 31 ||
        psx_gpu_vram_hash() != reference) return 1;
    /* Pack keys for a 15-bit red rectangle, dimensions 2x2 and 4x4. */
    uint8_t green[] = {0,255,0,255}, blue[] = {0,0,255,255};
    if (psx_png_write_rgba("8762326be9dc40d5.png", green, 1, 1) ||
        psx_png_write_rgba("9a6bf92f86e8a495.png", blue, 1, 1)) return 1;
    psx_gpu_hw_config cfg = {.res_scale = 1, .texture_pack_dir = "."};
    psx_gpu_hw_ctx *ctx = psx_gpu_hw_create(NULL, &cfg);
    if (!ctx) { fprintf(stderr, "GPU creation failed: %s\n", SDL_GetError()); return 1; }
    printf("SDL3 GPU driver %s\n", psx_gpu_hw_driver_name(ctx));
    psx_gpu_hw_attach(ctx);
    scene();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "1x.ppm")) return 1;
    psx_render_filter = bend;
    scene();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "edited.ppm")) return 1;
    psx_render_filter = lean;
    listed();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "leaning.ppm")) return 1;
    static const uint32_t from[6] = {0x80001004u, 0x80001004u, 0x80001024u, 0x80001024u, 0, 0};
    if (trace_count != 6 || memcmp(traced, from, sizeof from)) {
        for (uint32_t i = 0; i < trace_count; ++i) fprintf(stderr, "triangle %u came from %08x\n", i, traced[i]);
        return 1;
    }
    psx_render_filter = again;
    shown_again(0);
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "unkept.ppm")) return 1;
    shown_again(1);
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "kept.ppm")) return 1;
    psx_render_filter = NULL;
    listed();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "upright.ppm")) return 1;
    scene();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "restored.ppm")) return 1;
    psx_gpu_hw_set_res_scale(ctx, 2);
    if (capture(ctx, "2x.ppm")) return 1;
    psx_render_filter = again;
    shown_again(1);
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "kept2x.ppm")) return 1;
    psx_render_filter = NULL;
    scene();
    psx_gpu_hw_destroy(ctx);
    SDL_Quit();
    if (psx_gpu_vram_hash() != reference) { fprintf(stderr, "guest VRAM mismatch\n"); return 1; }
    return 0;
}
