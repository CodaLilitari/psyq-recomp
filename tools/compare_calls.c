/* The program tools/compare_calls.py builds twice, over the recompiled original and over the native
 * replacements: it makes a script's calls and prints everything that can be seen from outside.
 *
 *   calls GAME.EXE SCRIPT [DISC.BIN]
 *
 * The script is already resolved by compare_calls.py, whose description has the commands.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "devices.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

enum { STACK = 0x801FFF00, IDLE = 0x80008EFC, CALLBACKS = 0x80008F00, CALLBACK_COUNT = 9 };
enum { WATCH_TIME = 1, WATCH_IRQ = 2, WATCH_DMA = 4, WATCH_TIMERS = 8, WATCH_GPU = 16, WATCH_SOUND = 32 };

static psx_cpu cpu;
static unsigned watched;
static unsigned callback_arguments[CALLBACK_COUNT];
static int counted[CALLBACK_COUNT];
static unsigned runs[CALLBACK_COUNT];
static uint64_t idle_until;

static void fail(const char *what, const char *detail) {
    fprintf(stderr, "compare_calls: %s: %s\n", what, detail);
    exit(2);
}

static uint32_t load(const char *path, uint32_t skip, uint32_t address) {
    FILE *f = fopen(path, "rb");
    if (!f) fail("cannot open", path);
    static uint8_t data[PSX_RAM_SIZE];
    fseek(f, (long)skip, SEEK_SET);
    uint32_t size = (uint32_t)fread(data, 1, sizeof data, f);
    fclose(f);
    psx_guest_write(address, data, size);
    return size;
}

static void print_time(void) {
    if (watched & WATCH_TIME) printf("  [vblank %" PRIu64 "]", psx_frames);
}

/* A callback the script passed. It logs, then spoils every register a function may spoil. */
static void callback(psx_cpu *c, uint32_t address, uint32_t pc) {
    (void)pc;
    unsigned n = (address - CALLBACKS) / 4;
    runs[n]++;
    if (!counted[n]) {
        printf("    @%u", n + 1);
        for (unsigned i = 0; i < callback_arguments[n]; i++) printf(" %x", c->r[4 + i]);
        print_time();
        printf("\n");
    }
    for (int r = 1; r < 16; r++) c->r[r] = 0xBAD00000u + (uint32_t)r;
    c->r[24] = c->r[25] = c->hi = c->lo = 0xBAD0BAD0u;
}

static void idle(psx_cpu *c, uint32_t address, uint32_t pc) {
    (void)address;
    while (psx_frames < idle_until) psx_wait_event(c, pc);
}

/* ---- the devices' state, printed when a call changes it ------------------------------------------ */
static void changed(char *last, size_t size, const char *now) {
    if (strcmp(last, now)) { printf("    %s\n", now); snprintf(last, size, "%s", now); }
}

static uint64_t hash(const void *data, size_t size) {
    const uint8_t *p = data;
    uint64_t h = 0xCBF29CE484222325u;
    for (size_t i = 0; i < size; i++) h = (h ^ p[i]) * 0x100000001B3u;
    return h;
}

static uint16_t vram[1024 * 512];

static uint32_t gpu_register(uint32_t n) {           /* GP1(10h): what the GPU was last told (psx-spx) */
    psx_gpu_gp1(0x10000000u | n);
    return psx_gpu_read_word() & 0xFFFFFFu;
}

static void print_state(void) {
    static char irq[64], dma[64], timers[128], mode[64], display[128], area[128], pixels[64], sound[64];
    char now[128];
    if (watched & WATCH_IRQ) { snprintf(now, sizeof now, "I_MASK %03x SR %x", psx_i_mask, cpu.cop0[COP0_SR]); changed(irq, sizeof irq, now); }
    if (watched & WATCH_DMA) {
        snprintf(now, sizeof now, "DPCR %08x DICR %08x", psx_dma_read(&cpu, 0x1F8010F0u, 4), psx_dma_read(&cpu, 0x1F8010F4u, 4));
        changed(dma, sizeof dma, now);
    }
    if (watched & WATCH_TIMERS) {
        int n = 0;
        for (uint32_t t = 0; t < 3; t++)
            n += snprintf(now + n, sizeof now - (size_t)n, "timer %u mode %03x target %04x ", t,
                          psx_timers_read(&cpu, 0x1F801104u + 16 * t, 4) & 0x3FFu, psx_timers_read(&cpu, 0x1F801108u + 16 * t, 4));
        changed(timers, sizeof timers, now);
    }
    if (watched & WATCH_GPU) {
        psx_gpu_hw_display_info d;
        psx_gpu_get_display_info(&d);
        uint32_t start = psx_gpu_display_control(5), across = psx_gpu_display_control(6), down = psx_gpu_display_control(7);
        uint32_t from = gpu_register(3), to = gpu_register(4), offset = gpu_register(5);
        snprintf(now, sizeof now, "GPU draw mode %03x mask %x", psx_gpu_stat(cpu.cycles) & 0x7FFu, (psx_gpu_stat(cpu.cycles) >> 11) & 3u);
        changed(mode, sizeof mode, now);
        snprintf(now, sizeof now, "GPU display %u,%u %ux%u mode %02x x %u-%u y %u-%u%s", start & 0x3FFu, start >> 10, d.w, d.h,
                 (psx_gpu_stat(cpu.cycles) >> 16) & 0x7Fu, across & 0xFFFu, across >> 12, down & 0x3FFu, down >> 10,
                 d.disabled ? " off" : "");
        changed(display, sizeof display, now);
        snprintf(now, sizeof now, "GPU draws in %u,%u to %u,%u offset %d,%d window %05x", from & 0x3FFu, from >> 10, to & 0x3FFu,
                 to >> 10, (int32_t)(offset << 21) >> 21, (int32_t)(offset << 10) >> 21, gpu_register(2));
        changed(area, sizeof area, now);
        psx_gpu_save_vram(vram);
        snprintf(now, sizeof now, "VRAM %016" PRIx64, hash(vram, sizeof vram));
        changed(pixels, sizeof pixels, now);
    }
    if (watched & WATCH_SOUND) {
        static uint8_t ram[0x80000];
        static uint16_t registers[0x100];
        psx_spu_direct_read_ram(0, ram, sizeof ram);
        snprintf(now, sizeof now, "sound RAM %016" PRIx64, hash(ram, sizeof ram));
        changed(sound, sizeof sound, now);
        for (uint32_t r = 0; r < 0x100; r++) {       /* 1F801C00h + 2r */
            uint16_t v = psx_spu_direct_read_reg(2 * r);
            /* These follow the time: each voice's envelope now, SPUSTAT, the main volume now. Key on and off
             * are strobes, and SPUCNT's transfer mode belongs to the DMA. */
            if ((r < 0xC0 && (r & 7) == 6) || r == 0xD7 || r == 0xDC || r == 0xDD || (r >= 0xC4 && r <= 0xC7)) continue;
            if (r == 0xD5) v &= 0xFFCFu;
            if (v == registers[r]) continue;
            printf("    SPU %03x = %04x\n", 0xC00 + 2 * r, v);
            registers[r] = v;
        }
    }
}

/* ---- the script --------------------------------------------------------------------------------- */
static int run(uint32_t entry) {
    uint32_t before[32];
    for (int r = 16; r < 24; r++) cpu.r[r] = 0x5AFE0000u + (uint32_t)r;
    cpu.r[29] = STACK; cpu.r[30] = 0x5AFE001Eu; cpu.r[31] = 0;
    memcpy(before, cpu.r, sizeof before);
    if (psx_run_from(&cpu, entry) != PSX_STOP_EXIT) {
        printf("    stopped: %s\n", psx_last_run.message);
        return 0;
    }
    for (int r = 16; r < 31; r++)
        if (r != 24 && r != 25 && r != 26 && r != 27 && cpu.r[r] != before[r]) printf("    r%d not preserved: %08x\n", r, cpu.r[r]);
    return 1;
}

static char *word(char **line) {
    char *w = *line;
    while (*w == ' ') w++;
    char *end = w;
    while (*end && *end != ' ' && *end != '\n' && *end != '\r') end++;
    *line = *end ? end + 1 : end;
    *end = 0;
    return *w ? w : NULL;
}

static uint32_t number(char **line) {
    char *w = word(line);
    if (!w) fail("missing number in", "script");
    return (uint32_t)strtoull(w, NULL, 0);
}

int main(int argc, char **argv) {
    if (argc < 3) fail("usage", "calls GAME.EXE SCRIPT [DISC.BIN]");
    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_poll_threshold = UINT64_MAX;
    psx_quiet_allowed = 1;                           /* a script may wait as long as it likes */
    psx_memory_reset();
    FILE *exe = fopen(argv[1], "rb");
    uint32_t header[13];
    if (!exe || fread(header, 4, 13, exe) != 13) fail("cannot read", argv[1]);
    fclose(exe);
    load(argv[1], 0x800, header[6]);                 /* t_addr (psx-spx, "PSX EXE") */
    psx_devices_reset();
    if (argc > 3 && psx_cdrom_open(argv[3])) fail("cannot open", argv[3]);
    psx_bios_init(&cpu);
    psx_register_native(IDLE, idle);
    for (uint32_t n = 0; n < CALLBACK_COUNT; n++) psx_register_native(CALLBACKS + 4 * n, callback);

    FILE *script = fopen(argv[2], "r");
    if (!script) fail("cannot open", argv[2]);
    setvbuf(stdout, NULL, _IOLBF, 1 << 16);
    char text[1024];
    while (fgets(text, sizeof text, script)) {
        char *line = text, *verb = word(&line);
        if (!verb) continue;
        if (!strcmp(verb, "watch")) {
            watched = number(&line);
        } else if (!strcmp(verb, "arguments")) {
            unsigned n = number(&line) - 1;
            if (n < CALLBACK_COUNT) callback_arguments[n] = number(&line);
        } else if (!strcmp(verb, "count")) {
            unsigned n = number(&line) - 1;
            if (n < CALLBACK_COUNT) counted[n] = 1;
        } else if (!strcmp(verb, "gp")) {
            cpu.r[28] = number(&line);
        } else if (!strcmp(verb, "load")) {
            uint32_t address = number(&line);
            line[strcspn(line, "\r\n")] = 0;
            load(line, 0, address);
        } else if (!strcmp(verb, "trace")) {
            psx_trace_flush();
            psx_trace = number(&line) ? stdout : NULL;
        } else if (!strcmp(verb, "card")) {          /* a new, formatted card; with a second word 0, a blank one */
            unsigned slot = number(&line) - 1;
            char path[32];
            snprintf(path, sizeof path, "card%u.mcd", slot + 1);
            remove(path);
            if (slot > 1 || psx_card_open(slot, path)) fail("cannot make", path);
            char *formatted = word(&line);
            if (formatted && !strtoul(formatted, NULL, 0)) {
                static const uint8_t blank[128];
                for (unsigned sector = 0; sector < 64; sector++) psx_card_sector_write(slot, sector, blank);
            }
        } else if (!strcmp(verb, "text")) {
            uint32_t address = number(&line);
            line[strcspn(line, "\r\n")] = 0;
            psx_guest_write(address, line, (uint32_t)strlen(line) + 1);
        } else if (!strcmp(verb, "poke")) {
            uint32_t address = number(&line);
            for (char *w; (w = word(&line)); address += 4) {
                uint32_t v = (uint32_t)strtoull(w, NULL, 0);
                psx_guest_write(address, &v, 4);
            }
        } else if (!strcmp(verb, "peek")) {
            uint32_t address = number(&line), count = number(&line);
            printf("peek %08x:", address);
            for (uint32_t i = 0; i < count; i++) { uint32_t v; psx_guest_read(address + 4 * i, &v, 4); printf(" %08x", v); }
            printf("\n");
        } else if (!strcmp(verb, "sound")) {
            uint32_t address = number(&line), count = number(&line);
            printf("sound %05x:", address);
            for (uint32_t i = 0; i < count; i++) { uint32_t v = 0; psx_spu_direct_read_ram(address + 4 * i, (uint8_t *)&v, 4); printf(" %08x", v); }
            printf("\n");
        } else if (!strcmp(verb, "pixels")) {
            uint32_t x = number(&line), y = number(&line), w = number(&line), h = number(&line);
            psx_gpu_save_vram(vram);
            for (uint32_t row = 0; row < h; row++) {
                printf("pixels %u,%u:", x, y + row);
                for (uint32_t i = 0; i < w; i++) printf(" %04x", vram[((y + row) & 511) * 1024 + ((x + i) & 1023)]);
                printf("\n");
            }
        } else if (!strcmp(verb, "frames")) {
            idle_until = psx_frames + number(&line);
            printf("frames\n");
            if (!run(IDLE)) return 1;
            for (unsigned n = 0; n < CALLBACK_COUNT; n++) {
                if (counted[n] && runs[n]) printf("    @%u ran %u time%s\n", n + 1, runs[n], runs[n] == 1 ? "" : "s");
                runs[n] = 0;
            }
            print_state();
        } else if (!strcmp(verb, "call") || !strcmp(verb, "test") || !strcmp(verb, "void")) {
            uint32_t entry = number(&line), args[8] = {0};
            char *name = word(&line);
            int count = 0;
            for (char *w; count < 8 && (w = word(&line)); count++) args[count] = (uint32_t)strtoull(w, NULL, 0);
            printf("%s", name ? name : "?");
            for (int i = 0; i < count; i++) printf(" %x", args[i]);
            printf("\n");
            memcpy(cpu.r + 4, args, 16);
            for (uint32_t i = 4; i < 8; i++) psx_guest_write(STACK + 4 * i, &args[i], 4);
            if (!run(entry)) return 1;
            if (verb[0] == 'v') printf("    returned");
            else if (verb[0] == 't') printf("    = %s", cpu.r[2] ? "not 0" : "0");
            else printf("    = %x", cpu.r[2]);
            print_time();
            printf("\n");
            print_state();
        } else fail("unknown command", verb);
    }
    fclose(script);
    return 0;
}
