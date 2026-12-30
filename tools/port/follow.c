/* Writes down all that a game does to the outside in a run: every call of a native function with what it is given, the GPU's
 * memory whenever a new picture is shown, and how the controllers' motors turn. Two builds of a game that write the same do the same (docs/port.md, "Whole
 * runs"). Built with the headless runner. Only native functions take time here, always the same for a call, so interrupts
 * come at the same moments whatever the code between them is made of.
 *
 *     PORT_FOLLOW       where to write: records of struct note
 *     PORT_FOLLOW_AT    WHERE:NUMBER: say on stderr who makes that call and with what, and end there
 *     PORT_FOLLOW_FRAME a frame: say that of every call in it, repeated ones too, and end after it
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#include <execinfo.h>
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "kernel.h"
#include "port.h"
#include "spy.h"

#include "free.h"

static uint64_t event_after(void) { return psx_next_event; }

/* `where`: 0 the game itself, 1 what an interrupt or a callback runs */
typedef struct note { uint32_t where, what, frame, hash, calls; } note;    /* calls: how many there were up to it, repeated ones too */

static FILE *notes;
static unsigned in_native, in_callback;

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

static const psx_cpu *caller;                           /* whose call is being written down */
static int native_now = -1;                             /* and of which native function, if it is one of ours */
static int telling;
static uint32_t given(const psx_cpu *c, unsigned which);

static void tell(uint32_t what) {
    void *way[64];
    fprintf(stderr, "AT %08x", what);
    for (int i = 4; caller && i < 8; i++) fprintf(stderr, " %08x", caller->r[i]);
    for (uint32_t i = 0; caller && i < 4; i++) fprintf(stderr, " %08x", *(const uint32_t *)(const void *)(psx_ram + ((caller->r[29] + 16 + 4 * i) & psx_ram_mask & ~3u)));
    fputs("\n", stderr);
    telling = 1;
    if (caller && native_now >= 0) given(caller, (unsigned)native_now);
    fflush(stderr);
    backtrace_symbols_fd(way, backtrace(way, 64), 2);
    telling = 0;
}

/* A call that is repeated, as while something is waited for, is written down once. How often it was shows at the next one that is
 * something else, by its number and by the random numbers that were drawn. */
static void put(uint32_t where, uint32_t what, uint32_t hash) {
    enum { RAND = 0xA02F };
    if (what != RAND) hash = mix(hash, psx_bios_random());
    static note last[2];
    static unsigned count[2], wanted, wanted_where = 2;
    static uint32_t calls[2];
    static const char *at, *frame;
    calls[where]++;
    if (!frame) {
        frame = getenv("PORT_FOLLOW_FRAME");
        if (!frame) frame = "";
    }
    if (*frame && psx_frames >= strtoul(frame, NULL, 10)) {
        if (psx_frames > strtoul(frame, NULL, 10)) exit(0);
        tell(what);
    }
    if (!open_notes() || (last[where].what == what && last[where].hash == hash)) return;
    if (!at) {
        at = getenv("PORT_FOLLOW_AT");
        if (!at) at = "";
        if (*at) sscanf(at, "%u:%u", &wanted_where, &wanted);
    }
    if (where == wanted_where && count[where]++ == wanted) {
        tell(what);
        exit(0);
    }
    last[where] = (note){where, what, (uint32_t)psx_frames, hash, calls[where]};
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
        uint32_t a = i < 4 ? c->r[4 + i] : *(const uint32_t *)(const void *)(psx_ram + ((c->r[29] + 4 * i) & psx_ram_mask & ~3u));
        uint32_t bytes = s && i < s->count ? s->bytes[i] & 0xFFFFu : 0;
        if (s && i < s->count && s->bytes[i] & PORT_CONSTANT) bytes = port_looks_at(spy_natives[which].address, i, c->r[4], bytes);
        /* A game may enable a second 2 MiB for added characters or levels.
         * Follow the same mapping the callee sees, even near the upper edge. */
        uint32_t offset = a & psx_ram_mask, available = psx_ram_size() - offset;
        if (s && i < s->count && s->bytes[i] & PORT_STRING)
            bytes = a ? (uint32_t)strnlen((const char *)psx_ram + offset, available < 80 ? available : 80) : 0;
        if (!bytes || !a) h = mix(h, a);
        else if (s->bytes[i] & PORT_CONSTANT && bytes <= available) {
            const uint8_t *what = psx_ram + offset;
            const uint64_t pads = s->pads[i] | port_ignores(spy_natives[which].address, i, what);
            h = hash_bytes(h, what, bytes, pads);
            if (telling) {
                fprintf(stderr, "GIVEN %u", i);
                for (uint32_t b = 0; b < bytes; b++) fprintf(stderr, b < 64 && pads >> b & 1 ? "%s.." : "%s%02x", b % 4 ? "" : " ", what[b]);
                fputs("\n", stderr);
            }
        }
    }
    return h;
}

static void let_time_pass(psx_cpu *c) {
    time_passes(c);
    if (c->cycles >= psx_next_event) psx_events(c, c->pc);
}

void spy_call_native(psx_cpu *c, unsigned which) {
    const spy_native *n = &spy_natives[which];
    if (n->switches) { n->func(c); return; }
    let_time_pass(c);
    caller = c;
    native_now = (int)which;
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

/* Around every function of the game's own, in the original's run. */
void spy_enter(psx_cpu *c, psx_func original, unsigned which) {
    const spy_function *f = &spy_functions[which];
    const spy_shape *s = &spy_shapes[which];
    const uint32_t asked[4] = {c->r[4], c->r[5], c->r[6], c->r[7]};
    forget(c, s);
    if (f->hook) f->hook(c);
    if (f->wrapper) f->wrapper(c, original, f->address); else original(c);
    make_fresh(c, s, asked);
}

/* Those the library reads by itself with every vblank. */
static void motors_turn(void) {
    static const uint32_t MOTORS = 0xFFFF0000u;             /* runs.py knows it too */
    static uint8_t before[4];
    uint8_t now[4];
    psx_libpad_motors(0, now);
    psx_libpad_motors(1, now + 2);
    if (!memcmp(now, before, sizeof now)) return;
    memcpy(before, now, sizeof now);
    put(1, MOTORS, hash_bytes(0, now, sizeof now, 0));
}

void __real_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc) {
    in_callback++;
    __real_psx_events(c, pc);
    motors_turn();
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
        caller = c;
        native_now = -1;
        put(in_callback != 0, physical << 8 | (c->r[9] & 0xFF), 0);
    }
    if (outer) in_callback++;
    in_native = 0;
    __real_psx_call(c, target, pc);
    in_native = outer;
    if (outer) in_callback--;
}
