/* psyq-recomp runtime: the GPU's registers and video timing (psx-spx, "GPU").
 *
 * Not a renderer yet. GP0 commands are parsed for their length, the draw mode (E1h, E6h) that
 * GPUSTAT reports, VRAM transfers and the GPU interrupt (1Fh), and counted; nothing is drawn.
 * GP1 commands set what GPUSTAT shows. The GPU is always ready for commands and DMA. The vblank
 * interrupt comes at line 240 of every 263-line NTSC frame.
 */
#include <string.h>

#include "devices.h"

static uint32_t stat_bits;        /* the GPUSTAT bits that commands set; the rest is worked out */
static uint32_t read_latch;       /* GPUREAD outside a VRAM transfer */
static uint32_t display[8];       /* GP1(05h..07h) and the rest, as written */
static uint32_t draw_env[8];      /* GP0(E1h..E6h) as written, for GP1(10h) */

/* GP0 command parser */
static uint32_t command[16];
static unsigned command_words, command_need;
static int polyline;
static uint64_t transfer_words;   /* CPU to VRAM data still to come */
static uint64_t readback_words;   /* VRAM to CPU data still to read (reads 0: no VRAM yet) */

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
    transfer_words = readback_words = 0;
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
    if (readback_words) s |= 1u << 27;
    unsigned direction = (s >> 29) & 3;
    if (direction == 1 || direction == 2) s |= 1u << 25;
    else if (direction == 3 && readback_words) s |= 1u << 25;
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

static void execute(void) {
    uint32_t op = command[0] >> 24;
    if (op >= 0x20 && op < 0x40) counts[COUNT_POLYGON]++;
    else if (op >= 0x40 && op < 0x60) counts[COUNT_LINE]++;
    else if (op >= 0x60 && op < 0x80) counts[COUNT_RECT]++;
    else if (op == 0x02) counts[COUNT_FILL]++;
    else if (op >= 0x80 && op < 0xA0) counts[COUNT_COPY]++;
    else if (op >= 0xA0 && op < 0xE0) {
        uint32_t w = command[2] & 0xFFFF, h = command[2] >> 16;
        uint64_t words = ((uint64_t)(w ? w : 0x400) * (h ? h : 0x200) + 1) / 2;
        if (op < 0xC0) transfer_words = words; else readback_words = words;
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
    if (transfer_words) {
        transfer_words--;
        counts[COUNT_TO_VRAM_WORDS]++;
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
        command_words = 0; polyline = 0; transfer_words = readback_words = 0;
        memset(draw_env, 0, sizeof draw_env);
        break;
    case 0x01: command_words = 0; polyline = 0; transfer_words = 0; break;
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
    if (readback_words) {
        readback_words--;
        counts[COUNT_FROM_VRAM_WORDS]++;
        return 0;
    }
    return read_latch;
}

void psx_gpu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c; (void)size;
    if ((physical & ~3u) == 0x1F801814u) gp1(value);
    else psx_gpu_gp0(value);
}

void psx_gpu_report(FILE *out) {
    fprintf(out, "GPU (commands parsed and counted, nothing drawn yet): %llu polygons, %llu lines, %llu rectangles, "
            "%llu fills, %llu VRAM copies, %llu words to VRAM, %llu words read back, %llu other\n",
            (unsigned long long)counts[COUNT_POLYGON], (unsigned long long)counts[COUNT_LINE],
            (unsigned long long)counts[COUNT_RECT], (unsigned long long)counts[COUNT_FILL],
            (unsigned long long)counts[COUNT_COPY], (unsigned long long)counts[COUNT_TO_VRAM_WORDS],
            (unsigned long long)counts[COUNT_FROM_VRAM_WORDS], (unsigned long long)counts[COUNT_OTHER]);
    fprintf(out, "  GPUSTAT bits set by commands %08x, frames %llu\n", stat_bits, (unsigned long long)psx_frames);
}
