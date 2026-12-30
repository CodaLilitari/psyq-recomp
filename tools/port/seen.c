/* Notes which parts of a game's own functions a run goes through: a quick look at what a run is good for, before its calls
 * are captured (capture.c). Built with the headless runner and the watched game.
 *
 *     PORT_SEEN   where to write: a line for each function that was called, with its number and the parts it went through
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#define PSX_SPY
#include <stdlib.h>

#include "devices.h"
#include "spy.h"

extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

int psx_spying = 1;
uint8_t psx_blocks_seen[0x200000 / 4];
static const char *name;

void psx_spy_read(uint32_t address, uint32_t offset, int size, uint32_t pc) { (void)address; (void)offset; (void)size; (void)pc; }
void psx_spy_write(psx_cpu *c, uint32_t address, uint32_t offset, int size) { (void)c; (void)address; (void)offset; (void)size; }

/* Which overlay an address belongs to right now: 0 for none */
static unsigned module_of(uint32_t address) {
    static uint64_t frame = UINT64_MAX;
    static unsigned module;
    static const psx_overlay *last;
    if (!spy_overlay_regions[0] || address < spy_overlay_regions[0]) return 0;
    if (frame != psx_frames || !last || address < last->base || address >= last->base + last->size) {
        last = psx_overlay_loaded(address);
        frame = psx_frames;
        module = 0;
        for (unsigned i = 0; last && i < recomp_overlay_count; i++) if (recomp_overlays[i] == last) module = i + 1;
    }
    return module;
}

/* Overlays share their addresses, so every one has marks of its own. */
static uint8_t *marks[256];
void psx_spy_block(uint32_t address) {
    unsigned module = module_of(address);
    if (module >= sizeof marks / sizeof marks[0]) return;
    if (!marks[module] && !(marks[module] = calloc(0x200000 / 4, 1))) abort();
    marks[module][(address & 0x1FFFFFu) / 4] = 1;
}

void spy_enter(psx_cpu *c, psx_func original, unsigned which) {
    spy_function *f = &spy_functions[which];
    if (f->hook) f->hook(c);
    f->calls++;
    if (f->wrapper) f->wrapper(c, original, f->address);
    else original(c);
}

void spy_call_native(psx_cpu *c, unsigned which) { spy_natives[which].func(c); }

static void write_down(void) {
    FILE *f = fopen(name, "w");
    if (!f) { perror(name); return; }
    for (unsigned i = 0; i < spy_function_count; i++) {
        const spy_function *s = &spy_functions[i];
        const uint8_t *seen = s->module < sizeof marks / sizeof marks[0] ? marks[s->module] : NULL;
        if (!s->calls) continue;
        fprintf(f, "%u %lu", i, s->calls);
        for (uint32_t a = spy_shapes[i].low; seen && a < spy_shapes[i].high; a += 4)
            if (seen[(a & 0x1FFFFFu) / 4]) fprintf(f, " %x", a);
        fputc('\n', f);
    }
    fclose(f);
}

__attribute__((constructor)) static void begin(void) {
    name = getenv("PORT_SEEN");
    if (name) atexit(write_down);
}
