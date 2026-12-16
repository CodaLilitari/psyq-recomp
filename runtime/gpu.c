/* psyq-recomp runtime: the GPU's registers, VRAM, transfers and video timing (psx-spx, "GPU").
 *
 * VRAM is real: the transfer commands and the quick fill land in it halfword by halfword, with
 * the parameter masking, wrapping and mask-bit rules psx-spx gives ("GPU Memory Transfer
 * Commands"), and a frame can be written out from the display area for checks. The rendering
 * primitives are still only parsed and counted; drawing them is the next piece. GP1 commands
 * set what GPUSTAT shows. The GPU is always ready for commands and DMA. The vblank interrupt
 * comes at line 240 of every 263-line NTSC frame.
 */
#include <string.h>

#include "devices.h"

static uint32_t stat_bits;        /* the GPUSTAT bits that commands set; the rest is worked out */
static uint32_t read_latch;       /* GPUREAD outside a VRAM transfer */
static uint32_t display[8];       /* GP1(05h..07h) and the rest, as written */
static uint32_t draw_env[8];      /* GP0(E1h..E6h) as written, for GP1(10h) */

/* VRAM: 1024x512 halfwords (1 MB). Coordinates wrap at both edges, with no carry from X to Y. */
enum { VRAM_W = 1024, VRAM_H = 512 };
static uint16_t vram[VRAM_W * VRAM_H];

static uint16_t *vram_at(uint32_t x, uint32_t y) { return &vram[(y & (VRAM_H - 1)) * VRAM_W + (x & (VRAM_W - 1))]; }

/* One of the two halfword streams (in or out): left counts halfwords, the position walks rows. */
typedef struct xfer {
    uint32_t x, y;        /* where the next halfword goes */
    uint32_t x0, w;       /* each row restarts at x0 after w halfwords */
    uint64_t left;
} xfer;
static xfer xfer_in, xfer_out;

static void xfer_begin(xfer *t, uint32_t coord, uint32_t size) {
    t->x = t->x0 = coord & 0x3FF;
    t->y = (coord >> 16) & 0x1FF;
    t->w = (((size & 0xFFFF) - 1) & 0x3FF) + 1;
    uint32_t h = ((((size >> 16) & 0xFFFF) - 1) & 0x1FF) + 1;
    t->left = (uint64_t)t->w * h;
}

static void xfer_next(xfer *t) {
    if (++t->x - t->x0 >= t->w) { t->x = t->x0; t->y++; }
}

static int mask_set(void) { return (stat_bits >> 11) & 1; }     /* GP0(E6h) bit 0, via GPUSTAT */
static int mask_check(void) { return (stat_bits >> 12) & 1; }   /* GP0(E6h) bit 1 */

/* A transferred halfword, under the mask rules transfers obey (the quick fill does not). */
static void put_halfword(uint32_t x, uint32_t y, uint16_t value) {
    uint16_t *at = vram_at(x, y);
    if (mask_check() && (*at & 0x8000)) return;
    *at = mask_set() ? (uint16_t)(value | 0x8000) : value;
}

/* GP0 command parser */
static uint32_t command[16];
static unsigned command_words, command_need;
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
    memset(&xfer_in, 0, sizeof xfer_in);
    memset(&xfer_out, 0, sizeof xfer_out);
    memset(vram, 0, sizeof vram);
    memset(counts, 0, sizeof counts);
    psx_schedule(PSX_EVENT_VBLANK, (uint64_t)PSX_VBLANK_FIRST_LINE * PSX_CYCLES_PER_LINE);
}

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

void psx_gpu_vblank_event(psx_cpu *c, uint64_t now) {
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

/* The quick fill (GP0(02h)): its own masking (X in steps of 16, sizes rounded up), no mask bit. */
static void fill_rect(void) {
    uint32_t rgb = command[0] & 0xFFFFFFu;
    uint16_t pixel = (uint16_t)(((rgb >> 3) & 0x1F) | (((rgb >> 8) >> 3 & 0x1F) << 5) | (((rgb >> 16) >> 3 & 0x1F) << 10));
    uint32_t x = command[1] & 0x3F0, y = (command[1] >> 16) & 0x1FF;
    uint32_t w = ((command[2] & 0x3FF) + 0xF) & ~0xFu, h = (command[2] >> 16) & 0x1FF;
    for (uint32_t row = 0; row < h; row++)
        for (uint32_t col = 0; col < w; col++) *vram_at(x + col, y + row) = pixel;
}

/* VRAM to VRAM, halfword by halfword in order, under the mask rules. */
static void copy_vram(void) {
    uint32_t sx = command[1] & 0x3FF, sy = (command[1] >> 16) & 0x1FF;
    uint32_t dx = command[2] & 0x3FF, dy = (command[2] >> 16) & 0x1FF;
    uint32_t w = (((command[3] & 0xFFFF) - 1) & 0x3FF) + 1;
    uint32_t h = ((((command[3] >> 16) & 0xFFFF) - 1) & 0x1FF) + 1;
    for (uint32_t row = 0; row < h; row++)
        for (uint32_t col = 0; col < w; col++)
            put_halfword(dx + col, dy + row, *vram_at(sx + col, sy + row));
}

static void execute(void) {
    uint32_t op = command[0] >> 24;
    if (op >= 0x20 && op < 0x40) counts[COUNT_POLYGON]++;
    else if (op >= 0x40 && op < 0x60) counts[COUNT_LINE]++;
    else if (op >= 0x60 && op < 0x80) counts[COUNT_RECT]++;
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

void psx_gpu_gp0(uint32_t word) {
    if (xfer_in.left) {
        counts[COUNT_TO_VRAM_WORDS]++;
        put_halfword(xfer_in.x, xfer_in.y, (uint16_t)word);
        xfer_next(&xfer_in);
        if (--xfer_in.left) {
            put_halfword(xfer_in.x, xfer_in.y, (uint16_t)(word >> 16));
            xfer_next(&xfer_in);
            xfer_in.left--;
        }
        return;
    }
    if (polyline) {
        if ((word & 0xF000F000u) == 0x50005000u) { polyline = 0; counts[COUNT_LINE]++; }
        return;
    }
    if (command_words == 0) command_need = command_length(word);
    command[command_words++] = word;
    if (command_words < command_need) return;
    command_words = 0;
    uint32_t op = command[0] >> 24;
    if (op >= 0x48 && op < 0x60 && (op & 0x08)) { polyline = 1; return; }
    execute();
}

static void gp1(uint32_t value) {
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

uint32_t psx_gpu_read(psx_cpu *c, uint32_t physical, int size) {
    (void)size;
    if ((physical & ~3u) == 0x1F801814u) return gpustat(c->cycles);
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

void psx_gpu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c; (void)size;
    if ((physical & ~3u) == 0x1F801814u) gp1(value);
    else psx_gpu_gp0(value);
}

/* The display area as a binary PPM, for looking at a run. The size is the display range when
 * GP1 set one, else the mode's usual height; 24-bit display reads VRAM as a byte stream. */
void psx_gpu_write_frame(FILE *out) {
    uint32_t start = display[5] & 0xFFFFFFu;
    uint32_t dx = start & 0x3FF, dy = (start >> 10) & 0x1FF;
    uint32_t w = psx_gpu_hres_dots();
    uint32_t range = display[7] & 0xFFFFFFu;
    uint32_t h = range ? ((range >> 10) & 0x3FF) - (range & 0x3FF) : 0;
    if (!h || h > VRAM_H) h = ((stat_bits >> 19) & 1) && ((stat_bits >> 22) & 1) ? 480 : 240;
    int depth24 = (stat_bits >> 21) & 1;
    fprintf(out, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t rgb[3];
            if (depth24) {
                size_t byte_at = ((size_t)((dy + y) & (VRAM_H - 1)) * VRAM_W + dx) * 2 + (size_t)x * 3;
                for (int i = 0; i < 3; i++) {
                    size_t at = (byte_at + i) % (sizeof vram);
                    rgb[i] = (uint8_t)(vram[at / 2] >> (8 * (at & 1)));
                }
            } else {
                uint16_t p = *vram_at(dx + x, dy + y);
                rgb[0] = (uint8_t)(((p & 0x1F) << 3) | ((p & 0x1F) >> 2));
                rgb[1] = (uint8_t)(((p >> 5 & 0x1F) << 3) | ((p >> 5 & 0x1F) >> 2));
                rgb[2] = (uint8_t)(((p >> 10 & 0x1F) << 3) | ((p >> 10 & 0x1F) >> 2));
            }
            fwrite(rgb, 1, 3, out);
        }
    }
}

void psx_gpu_report(FILE *out) {
    fprintf(out, "GPU (transfers and fills land in VRAM; primitives are counted, not drawn yet): %llu polygons, %llu lines, %llu rectangles, "
            "%llu fills, %llu VRAM copies, %llu words to VRAM, %llu words read back, %llu other\n",
            (unsigned long long)counts[COUNT_POLYGON], (unsigned long long)counts[COUNT_LINE],
            (unsigned long long)counts[COUNT_RECT], (unsigned long long)counts[COUNT_FILL],
            (unsigned long long)counts[COUNT_COPY], (unsigned long long)counts[COUNT_TO_VRAM_WORDS],
            (unsigned long long)counts[COUNT_FROM_VRAM_WORDS], (unsigned long long)counts[COUNT_OTHER]);
    fprintf(out, "  GPUSTAT bits set by commands %08x, frames %llu\n", stat_bits, (unsigned long long)psx_frames);
}
