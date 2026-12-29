/* Writes down all that a game does to the outside in a run: every call of a native function with what it is given, and the
 * GPU's memory whenever a new picture is shown. Two builds of a game that write the same do the same (docs/port.md, "Whole
 * runs"). Built with the headless runner. Only native functions take time here, always the same for a call, so interrupts
 * come at the same moments whatever the code between them is made of.
 *
 *     PORT_FOLLOW    where to write: records of struct note
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "kernel.h"
#include "port.h"
#include "spy.h"

enum { CALL_COST = 200 };                               /* cycles, besides what the native function takes itself */

/* `where`: 0 the game itself, 1 what an interrupt or a callback runs */
typedef struct note { uint32_t where, what, frame, hash; } note;

static FILE *notes;
static unsigned in_native, in_callback;
uint32_t psx_idle_loops;

/* For a loop that waits for an interrupt, in the recompiled code or in C (port_wait) */
void psx_idle(psx_cpu *c, uint32_t pc) {
    psx_idle_loops = 0;
    if (c->cycles < psx_next_event) c->cycles = psx_next_event;
    psx_events(c, pc);
}

static FILE *open_notes(void) {
    static int tried;
    if (tried) return notes;
    tried = 1;
    const char *name = getenv("PORT_FOLLOW");
    if (!name) return NULL;
    notes = fopen(name, "wb");
    if (!notes) { perror(name); exit(64); }
    setvbuf(notes, NULL, _IOFBF, 1 << 20);
    return notes;
}

static uint32_t mix(uint32_t h, uint32_t v) {
    h = (h ^ v) * 0x9E3779B1u;
    return h ^ h >> 15;
}

static uint32_t hash_bytes(uint32_t h, const uint8_t *p, uint32_t n, uint64_t pads) {
    for (uint32_t i = 0; i < n; i++) h = mix(h, i < 64 && pads >> i & 1 ? 0 : p[i]);
    return h;
}

/* A call that is repeated, as while something is waited for, is written down once. */
static void put(uint32_t where, uint32_t what, uint32_t hash) {
    static note last[2];
    if (!open_notes() || (last[where].what == what && last[where].hash == hash)) return;
    last[where] = (note){where, what, (uint32_t)psx_frames, hash};
    fwrite(&last[where], sizeof last[where], 1, notes);
}

static const port_shape *shape_at(uint32_t address, unsigned module) {
    for (unsigned i = 0; i < port_shape_count; i++)
        if (port_shapes[i].address == address && port_shapes[i].module == module) return &port_shapes[i];
    return NULL;
}

__attribute__((weak)) uint32_t port_looks_at(uint32_t function, unsigned argument, uint32_t first, uint32_t bytes) {
    (void)function; (void)argument; (void)first;
    return bytes;
}
__attribute__((weak)) uint64_t port_ignores(uint32_t function, unsigned argument, const void *what) {
    (void)function; (void)argument; (void)what;
    return 0;
}

/* What a native function is given: numbers as they are, and what pointers lead to as far as its size is known. A pointer
 * itself does not count then, since C has its variables somewhere else. */
static uint32_t given(const psx_cpu *c, unsigned which) {
    static const port_shape **shapes;
    if (!shapes) {
        shapes = calloc(spy_native_count + 1, sizeof *shapes);
        for (unsigned i = 0; shapes && i < spy_native_count; i++) shapes[i] = shape_at(spy_natives[i].address, spy_natives[i].module);
        if (!shapes) abort();
    }
    const port_shape *s = shapes[which];
    unsigned takes = s ? (1u << s->count) - 1u : spy_natives[which].takes;
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < 4 + SPY_STACKED; i++) {
        if (!(takes >> i & 1)) continue;
        uint32_t a = i < 4 ? c->r[4 + i] : *(const uint32_t *)(const void *)(psx_ram + ((c->r[29] + 4 * i) & 0x1FFFFCu));
        uint32_t bytes = s && i < s->count ? s->bytes[i] & 0xFFFFu : 0;
        if (s && i < s->count && s->bytes[i] & PORT_CONSTANT) bytes = port_looks_at(spy_natives[which].address, i, c->r[4], bytes);
        if (s && i < s->count && s->bytes[i] & PORT_STRING) bytes = a ? (uint32_t)strnlen((const char *)psx_ram + (a & 0x1FFFFFu), 80) : 0;
        if (!bytes || !a) h = mix(h, a);
        else if (s->bytes[i] & PORT_CONSTANT && (a & 0x1FFFFFu) + bytes <= 0x200000u) {
            const uint8_t *what = psx_ram + (a & 0x1FFFFFu);
            h = hash_bytes(h, what, bytes, s->pads[i] | port_ignores(spy_natives[which].address, i, what));
        }
    }
    return h;
}

static void let_time_pass(psx_cpu *c) {
    psx_idle_loops = 0;
    c->cycles += CALL_COST;
    if (c->cycles >= psx_next_event) psx_events(c, c->pc);
}

void spy_call_native(psx_cpu *c, unsigned which) {
    const spy_native *n = &spy_natives[which];
    if (n->switches) { n->func(c); return; }
    let_time_pass(c);
    uint32_t hash = given(c, which);
    if (n->shows) {
        uint64_t h = psx_gpu_vram_hash();
        hash = mix(mix(hash, (uint32_t)h), (uint32_t)(h >> 32));
    }
    put(in_callback != 0, n->address, hash);
    in_native++;
    n->func(c);
    in_native--;
}

/* Functions of the game's own are not of interest here. */
void spy_enter(psx_cpu *c, psx_func original, unsigned which) { (void)which; original(c); }

void __real_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc) {
    in_callback++;
    __real_psx_events(c, pc);
    in_callback--;
}

/* A native function calls the game's code: a callback, whoever waits in the native function. */
void __real_psx_call(psx_cpu *c, uint32_t target, uint32_t pc);
void __wrap_psx_call(psx_cpu *c, uint32_t target, uint32_t pc);
void __wrap_psx_call(psx_cpu *c, uint32_t target, uint32_t pc) {
    unsigned outer = in_native;
    uint32_t physical = target & 0x1FFFFFFFu;
    if (physical == 0xA0 && kernel_memory(c, c->r[9])) return;              /* C has memcpy and the like itself */
    if (physical < PSX_KERNEL_END) {
        let_time_pass(c);
        put(in_callback != 0, physical << 8 | (c->r[9] & 0xFF), 0);
    }
    if (outer) in_callback++;
    in_native = 0;
    __real_psx_call(c, target, pc);
    in_native = outer;
    if (outer) in_callback--;
}
