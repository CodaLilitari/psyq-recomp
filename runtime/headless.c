/* psyq-recomp runtime: run a recompiled PS-X EXE with no window and no sound.
 *
 *     headless GAME.EXE [--disc GAME.BIN] [--trace FILE] [--trace-reads] [--report FILE] [--stack ADDR]
 *                       [--waits N] [--frames N] [--budget CYCLES]
 *
 * Loads the executable's text into RAM as the BIOS's Exec would (psx-spx, "Executable Files"),
 * sets the registers, and calls the entry point's recompiled function, over the baseline's device
 * models (devices.h). The run stops at the first wait on something not modelled (or after --waits
 * more), at a BIOS function or GTE command not written yet, at an error, after --frames frames, or
 * when the program ends; the report says which, and where.
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

static int usage(void) {
    fprintf(stderr, "usage: headless GAME.EXE [--disc GAME.BIN] [--trace FILE] [--trace-reads] [--report FILE] "
                    "[--stack ADDR] [--waits N] [--frames N] [--budget CYCLES]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *exe = NULL, *trace = NULL, *report = NULL, *disc = NULL;
    uint32_t stack = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--trace") && i + 1 < argc) trace = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
        else if (!strcmp(argv[i], "--stack") && i + 1 < argc) stack = number(argv[++i]);
        else if (!strcmp(argv[i], "--waits") && i + 1 < argc) psx_waits_allowed = number(argv[++i]);
        else if (!strcmp(argv[i], "--budget") && i + 1 < argc) psx_loop_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) psx_frame_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--trace-reads")) psx_trace_reads = 1;
        else if (argv[i][0] == '-') return usage();
        else exe = argv[i];
    }
    if (!exe) return usage();

    FILE *f = fopen(exe, "rb");
    if (!f) { perror(exe); return 1; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE\n", exe);
        return 1;
    }
    uint32_t h[10];
    memcpy(h, header + 0x10, sizeof h);
    uint32_t pc0 = h[0], gp0 = h[1], t_addr = h[2], t_size = h[3], b_addr = h[6], b_size = h[7];
    uint32_t s_addr = h[8], s_size = h[9];

    psx_memory_reset();
    uint32_t text = t_addr & (PSX_RAM_SIZE - 1);
    if (text + t_size > PSX_RAM_SIZE || fread(psx_ram + text, 1, t_size, f) != t_size) {
        fprintf(stderr, "%s: text does not fit or is short\n", exe);
        return 1;
    }
    fclose(f);
    if (b_addr && b_size) memset(psx_ram + (b_addr & (PSX_RAM_SIZE - 1)), 0, b_size);
    psx_devices_reset();
    if (disc && psx_cdrom_open(disc)) { perror(disc); return 1; }

    if (trace) {
        psx_trace = fopen(trace, "w");
        if (!psx_trace) { perror(trace); return 1; }
    }

    static psx_cpu cpu;
    psx_cpu *c = &cpu;
    memset(c, 0, sizeof *c);
    if (!stack) stack = s_addr ? s_addr + s_size : 0x801FFF00u;
    c->r[29] = stack;
    c->r[30] = stack;
    c->r[28] = gp0;
    c->cop0[COP0_SR] = 0x00000401u;    /* interrupts enabled, hardware interrupt line unmasked */
    psx_register_functions(recomp_functions, recomp_function_count);
    psx_bios_init(c);
    psx_game_init(c);
    psx_trace_event(0, "start: %s entry %08x, text %08x+%x, gp %08x, sp %08x, SR %08x, %u functions, disc %s", exe,
                    pc0, t_addr, t_size, gp0, stack, c->cop0[COP0_SR], recomp_function_count, disc ? disc : "none");

    psx_stop_kind stop = psx_run_from(c, pc0);

    FILE *out = report ? fopen(report, "w") : stdout;
    if (!out) out = stdout;
    fprintf(out, "stop: %s at %08x (function %08x)\n  %s\n", psx_stop_name(stop), psx_last_run.stop_pc,
            psx_function_owner(psx_last_run.stop_pc), psx_last_run.message);
    if (psx_last_run.chain[0]) fprintf(out, "  called from: %s\n", psx_last_run.chain);
    fprintf(out, "virtual time: %llu cycles, %llu frames\n", (unsigned long long)c->cycles,
            (unsigned long long)psx_frames);
    fprintf(out, "registers:");
    for (int i = 0; i < 32; i++) fprintf(out, "%s r%-2d=%08x", i % 8 ? "" : "\n ", i, c->r[i]);
    fprintf(out, "\n  hi=%08x lo=%08x SR=%08x\n", c->hi, c->lo, c->cop0[COP0_SR]);
    psx_bios_report(out);
    psx_gpu_report(out);
    psx_cdrom_report(out);
    psx_memory_report(out);
    if (out != stdout) {
        fclose(out);
        printf("stop: %s at %08x: %s\n", psx_stop_name(stop), psx_last_run.stop_pc, psx_last_run.message);
        if (psx_last_run.chain[0]) printf("  called from: %s\n", psx_last_run.chain);
    }
    if (psx_trace) fclose(psx_trace);
    return (int)stop;
}
