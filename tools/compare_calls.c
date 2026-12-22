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
    printf("    @%u", n + 1);
    for (unsigned i = 0; i < callback_arguments[n]; i++) printf(" %x", c->r[4 + i]);
    print_time();
    printf("\n");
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

static void print_state(void) {
    static char irq[64], dma[64], timers[128], gpu[64], sound[64];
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
    if (watched & WATCH_GPU) {                       /* bits 13, 25-28 and 31 follow the time, not the calls */
        snprintf(now, sizeof now, "GPU %08x VRAM and state %016" PRIx64, psx_gpu_stat(cpu.cycles) & 0x61FFDFFFu, psx_gpu_vram_hash());
        changed(gpu, sizeof gpu, now);
    }
    if (watched & WATCH_SOUND) {
        static uint8_t ram[0x80000];
        uint64_t h = 0xCBF29CE484222325u;
        psx_spu_direct_read_ram(0, ram, sizeof ram);
        for (size_t i = 0; i < sizeof ram; i++) h = (h ^ ram[i]) * 0x100000001B3u;
        for (uint32_t r = 0; r < 0x1C0; r += 2)      /* the voices' volume and envelope now follow the time */
            if (r >= 0x180 || (r & 15) != 12) h = (h ^ psx_spu_direct_read_reg(r)) * 0x100000001B3u;
        snprintf(now, sizeof now, "SPU registers and RAM %016" PRIx64, h);
        changed(sound, sizeof sound, now);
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
    char text[1024];
    while (fgets(text, sizeof text, script)) {
        char *line = text, *verb = word(&line);
        if (!verb) continue;
        if (!strcmp(verb, "watch")) {
            watched = number(&line);
        } else if (!strcmp(verb, "arguments")) {
            unsigned n = number(&line) - 1;
            if (n < CALLBACK_COUNT) callback_arguments[n] = number(&line);
        } else if (!strcmp(verb, "gp")) {
            cpu.r[28] = number(&line);
        } else if (!strcmp(verb, "load")) {
            uint32_t address = number(&line);
            line[strcspn(line, "\r\n")] = 0;
            load(line, 0, address);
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
        } else if (!strcmp(verb, "frames")) {
            idle_until = psx_frames + number(&line);
            printf("frames\n");
            if (!run(IDLE)) return 1;
            print_state();
        } else if (!strcmp(verb, "call") || !strcmp(verb, "test")) {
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
            if (verb[0] == 't') printf("    = %s", cpu.r[2] ? "not 0" : "0");
            else printf("    = %x", cpu.r[2]);
            print_time();
            printf("\n");
            print_state();
        } else fail("unknown command", verb);
    }
    fclose(script);
    return 0;
}
