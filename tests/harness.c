/* Test harness: run recompiled functions from a fixed start state and print what they leave.
 *
 *     harness IMAGE BASE REGS WINDOW_START WINDOW_LENGTH ENTRY...
 *
 * REGS is a file of 32 hexadecimal words. For each ENTRY the RAM is cleared, IMAGE loaded at
 * BASE, the registers set, and the function run; then one line "entry stop pc", one line of
 * r0..r31 hi lo, and one line of the RAM window in hex. tests/test_emit.py compares these with
 * tests/mips_ref.py. HARNESS_PAD sets the buttons held on the pad in slot 1 (tests/test_runtime.py).
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

int main(int argc, char **argv) {
    if (argc < 7) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    static uint8_t image[PSX_RAM_SIZE];
    size_t size = fread(image, 1, sizeof image, f);
    fclose(f);
    uint32_t base = (uint32_t)strtoul(argv[2], NULL, 0);
    uint32_t regs[32];
    f = fopen(argv[3], "r");
    if (!f) return 1;
    for (int i = 0; i < 32; i++)
        if (fscanf(f, "%x", &regs[i]) != 1) return 1;
    fclose(f);
    uint32_t window = (uint32_t)strtoul(argv[4], NULL, 0), length = (uint32_t)strtoul(argv[5], NULL, 0);

    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_poll_threshold = UINT64_MAX;
    if (getenv("HARNESS_TRACE")) psx_trace = fopen(getenv("HARNESS_TRACE"), "w");
    for (int e = 6; e < argc; e++) {
        uint32_t entry = (uint32_t)strtoul(argv[e], NULL, 0);
        static psx_cpu cpu;
        psx_cpu *c = &cpu;
        psx_memory_reset();
        memcpy(psx_ram + (base & (PSX_RAM_SIZE - 1)), image, size);
        psx_devices_reset();
        if (getenv("HARNESS_PAD")) psx_pad_buttons[0] = (uint16_t)strtoul(getenv("HARNESS_PAD"), NULL, 0);
        memset(c, 0, sizeof *c);
        memcpy(c->r, regs, sizeof regs);
        psx_bios_init(c);
        psx_stop_kind stop = psx_run_from(c, entry);
        printf("%08x %d %08x\n", entry, (int)stop, stop == PSX_STOP_EXIT ? 0 : psx_last_run.stop_pc);
        if (getenv("HARNESS_VERBOSE")) fprintf(stderr, "%08x: %s (%llu cycles, %llu frames)\n", entry,
                                               psx_last_run.message, (unsigned long long)c->cycles,
                                               (unsigned long long)psx_frames);
        for (int i = 0; i < 32; i++) printf("%08x ", c->r[i]);
        printf("%08x %08x\n", c->hi, c->lo);
        for (uint32_t i = 0; i < length; i++) printf("%02x", psx_ram[(window + i) & (PSX_RAM_SIZE - 1)]);
        printf("\n");
    }
    return 0;
}
