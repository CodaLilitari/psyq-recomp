/* Writes down all that a game does to the outside in a run: every call of a native function with what it is given, and the
 * GPU's memory as each frame of the picture begins. Two builds of a game that write the same do the same (docs/port.md,
 * "Whole runs"). Built with the headless runner; the recompiled code costs no time in it, as C does not either.
 *
 *     PORT_FOLLOW    where to write: records of struct note
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "spy.h"

/* `where`: 0 the game itself, 1 what an interrupt or a callback runs, 2 a frame */
typedef struct note { uint32_t where, what, frame, hash; } note;

static FILE *notes;
static unsigned in_native, in_callback;

static FILE *open_notes(void) {
    static int tried;
    const char *name = getenv("PORT_FOLLOW");
    if (!tried && name) {
        notes = fopen(name, "wb");
        if (!notes) { perror(name); exit(64); }
        setvbuf(notes, NULL, _IOFBF, 1 << 20);
    }
    tried = 1;
    return notes;
}

static uint32_t mix(uint32_t h, uint32_t v) {
    h = (h ^ v) * 0x9E3779B1u;
    return h ^ h >> 15;
}

static uint32_t hash_bytes(uint32_t h, const uint8_t *p, uint32_t n) {
    for (; n >= 4; n -= 4, p += 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        h = mix(h, w);
    }
    while (n--) h = mix(h, *p++);
    return h;
}

static void put(uint32_t where, uint32_t what, uint32_t hash) {
    if (!open_notes()) return;
    note n = {where, what, (uint32_t)psx_frames, hash};
    fwrite(&n, sizeof n, 1, notes);
}

static const port_shape *shape_at(uint32_t address, unsigned module) {
    for (unsigned i = 0; i < port_shape_count; i++)
        if (port_shapes[i].address == address && port_shapes[i].module == module) return &port_shapes[i];
    return NULL;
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
        if (s && i < s->count && s->bytes[i] & PORT_STRING) bytes = a ? (uint32_t)strnlen((const char *)psx_ram + (a & 0x1FFFFFu), 80) : 0;
        if (!bytes || !a) h = mix(h, a);
        else if (s->bytes[i] & PORT_CONSTANT && (a & 0x1FFFFFu) + bytes <= 0x200000u) h = hash_bytes(h, psx_ram + (a & 0x1FFFFFu), bytes);
    }
    return h;
}

void spy_call_native(psx_cpu *c, unsigned which) {
    const spy_native *n = &spy_natives[which];
    if (n->switches) { n->func(c); return; }
    put(in_callback != 0, n->address, given(c, which));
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
    if (physical < PSX_KERNEL_END) put(in_callback != 0, physical << 8 | (c->r[9] & 0xFF), 0);
    if (outer) in_callback++;
    in_native = 0;
    __real_psx_call(c, target, pc);
    in_native = outer;
    if (outer) in_callback--;
}

/* At every vertical blank */
void __real_psx_libpad_vblank(void);
void __wrap_psx_libpad_vblank(void);
void __wrap_psx_libpad_vblank(void) {
    uint64_t h = psx_gpu_vram_hash();
    put(2, 0, (uint32_t)(h ^ h >> 32));
    __real_psx_libpad_vblank();
}
