/* Captures calls of a game's functions while a recorded run plays (spy.h). Built with the headless runner and the
 * recompiled game, in which every function of the game's own goes through spy_enter.
 *
 *     PORT_CAPTURE          where to write: FILE.calls, FILE.images and FILE.pages
 *     PORT_CAPTURE_FRAMES   FIRST-LAST: every call in these frames instead of a choice of all, and then it ends
 *
 * With PSX_FREE the game plays as in follow.c, which compares whole runs: a frame is the same one there.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#define PSX_SPY                                         /* kernel.h is watched as well */
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "kernel.h"
#include "spy.h"

enum { MOST_STRETCHES = 40, MOST_WORDS = 400000, DEEPEST = 10, DEEPEST_OF_ALL = 60, BUDGET = 1200000, IMAGE_FRAMES = 400 };

typedef struct call {
    struct call *outer;                                 /* the call it was made from, on the same stack */
    struct call *before, *after;                        /* all that are open */
    uint32_t *words;
    size_t count, room, reads;                          /* where the number of the stretch's reads is */
    unsigned stretches;
    unsigned which;
    int maybe, fresh;                                   /* it is only kept if it goes somewhere new; it did */
    int waits;                                          /* in a native function that has not come back */
    int dead;                                           /* not wanted any more, or finished early */
    uint8_t known[SPY_WORDS / 8];
} call;

extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

int psx_spying;
uint8_t psx_blocks_seen[0x200000 / 4];
static call *active, *open_calls;
static unsigned depth;
static uint64_t next_event;                             /* the real one: none comes while a call is followed */
static FILE *calls_file, *images_file, *pages_file;
static uint32_t images, page_count, chance = 0x9E3779B9u;
static uint64_t image_frame;
static const psx_overlay *image_overlays[4];
static unsigned long kept, dropped, first_frame, last_frame;     /* the frames of which every call is kept, if there are any */

#ifdef PSX_FREE
#include "free.h"
static uint64_t event_after(void) { return active ? next_event : psx_next_event; }
#else
static void time_passes(psx_cpu *c) { (void)c; }
static void forget(const psx_cpu *c, const spy_shape *s) { (void)c, (void)s; }
static void make_fresh(const psx_cpu *c, const spy_shape *s, const uint32_t asked[4]) { (void)c, (void)s, (void)asked; }
#endif

static uint32_t random_below(uint32_t n) {
    chance ^= chance << 13; chance ^= chance >> 17; chance ^= chance << 5;
    return n ? chance % n : 0;
}

/* ---- images of the memory ------------------------------------------------------------------------------------ */
/* The same page is written once. */
enum { SLOTS = 1 << 17 };
static struct { uint64_t hash; uint32_t page; } *slots;

static uint32_t page_number(const uint8_t *page) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < SPY_PAGE; i += 8) {
        uint64_t v;
        memcpy(&v, page + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    if (!h) h = 1;
    if (!slots) slots = calloc(SLOTS, sizeof *slots);
    for (uint32_t i = (uint32_t)h & (SLOTS - 1);; i = (i + 1) & (SLOTS - 1)) {
        if (slots[i].hash == h) return slots[i].page;
        if (!slots[i].hash) {
            slots[i].hash = h;
            slots[i].page = page_count;
            fwrite(page, SPY_PAGE, 1, pages_file);
            return page_count++;
        }
    }
}

static void take_image(void) {
    for (unsigned p = 0; p < SPY_PAGES; p++) {
        uint32_t n = page_number(psx_ram + p * SPY_PAGE);
        fwrite(&n, 4, 1, images_file);
    }
    fwrite(psx_scratchpad, PSX_SCRATCH_SIZE, 1, images_file);
    images++;
    image_frame = psx_frames;
}

/* ---- a call's words ---------------------------------------------------------------------------------------------- */
static void push(call *s, uint32_t word) {
    if (s->count == s->room) {
        s->room = s->room ? 2 * s->room : 512;
        s->words = realloc(s->words, s->room * sizeof *s->words);
        if (!s->words) abort();
    }
    s->words[s->count++] = word;
}

static void begin_stretch(call *s) {
    memset(s->known, 0, sizeof s->known);
    s->reads = s->count;
    push(s, 0);
}

/* The blocks of an overlay are at the same addresses as those of another one: here, 0 or the overlay that is loaded. */
static unsigned module_of(uint32_t address) {
    static uint32_t base, size;
    static unsigned module;
    static uint64_t frame = UINT64_MAX;
    if (!spy_overlay_regions[0] || address < spy_overlay_regions[0]) return 0;
    if (frame != psx_frames || address < base || address >= base + size) {
        const psx_overlay *o = psx_overlay_loaded(address);
        frame = psx_frames;
        module = 0;
        base = size = 0;
        for (unsigned i = 0; o && i < recomp_overlay_count; i++)
            if (recomp_overlays[i] == o) { module = i + 1; base = o->base; size = o->size; }
    }
    return module;
}

static uint32_t *place(uint32_t word) {
    return (uint32_t *)(void *)(word < SPY_RAM_WORDS ? psx_ram + 4 * word : psx_scratchpad + 4 * (word - SPY_RAM_WORDS));
}

static void note(uint32_t offset, int size) {           /* size 0: only a part of the word is overwritten */
    uint32_t word = offset >> 2, bit = 1u << (word & 7);
    for (call *s = active; s; s = s->outer) {
        if (s->dead || s->known[word >> 3] & bit) continue;
        s->known[word >> 3] |= (uint8_t)bit;
        push(s, word | ((uint32_t)size << 2 | (offset & 3)) << 24);
        push(s, *place(word));
        s->words[s->reads]++;
        if (s->count > MOST_WORDS) { s->dead = 1; s->count = 0; dropped++; }
    }
}

static void note_whole_write(uint32_t offset) {
    uint32_t word = offset >> 2, bit = 1u << (word & 7);
    for (call *s = active; s; s = s->outer) s->known[word >> 3] |= (uint8_t)bit;
}

void psx_spy_read(uint32_t address, uint32_t offset, int size, uint32_t pc) { (void)address; (void)pc; note(offset, size); }
void psx_spy_write(psx_cpu *c, uint32_t address, uint32_t offset, int size) {
    (void)c;
    (void)address;
    if (size == 4) note_whole_write(offset);
    else note(offset, 0);
}

/* Which parts of a function its captured calls have been through */
void psx_spy_block(uint32_t address) {
    for (call *s = active; s; s = s->outer) {
        const spy_shape *shape = &spy_shapes[s->which];
        uint32_t i = (address - shape->low) / 4;
        if (address < shape->low || address >= shape->high || spy_functions[s->which].module != module_of(address)) continue;
        uint8_t *seen = spy_functions[s->which].seen;
        if (!seen[i]) { seen[i] = 1; s->fresh = 1; }
        return;
    }
}

/* The scratchpad is not on the fast path. */
uint32_t __real_psx_read_slow(psx_cpu *c, uint32_t a, int size, uint32_t pc);
void __real_psx_write_slow(psx_cpu *c, uint32_t a, uint32_t value, int size, uint32_t pc);
uint32_t __wrap_psx_read_slow(psx_cpu *c, uint32_t a, int size, uint32_t pc);
void __wrap_psx_write_slow(psx_cpu *c, uint32_t a, uint32_t value, int size, uint32_t pc);
static uint32_t in_pad(uint32_t a) { return (a & 0x1FFFFC00u) == 0x1F800000u ? 4 * SPY_RAM_WORDS + (a & 0x3FFu) : 0; }

uint32_t __wrap_psx_read_slow(psx_cpu *c, uint32_t a, int size, uint32_t pc) {
    if (psx_spying && in_pad(a)) note(in_pad(a), size);
    return __real_psx_read_slow(c, a, size, pc);
}
void __wrap_psx_write_slow(psx_cpu *c, uint32_t a, uint32_t value, int size, uint32_t pc) {
    if (psx_spying && in_pad(a)) psx_spy_write(c, a, in_pad(a), size);
    __real_psx_write_slow(c, a, value, size, pc);
}

/* ---- what ends a stretch -------------------------------------------------------------------------------------------- */
static void push_bound(call *s, const psx_cpu *c, uint32_t kind, uint32_t which) {
    push(s, kind == SPY_NATIVE ? kind | spy_natives[which].module << 8 : kind);
    if (kind == SPY_NATIVE) which = spy_natives[which].address;
    push(s, which);
    for (int i = 0; i < 4; i++) push(s, c->r[4 + i]);
    push(s, c->r[29]);
    for (unsigned i = 0; i < SPY_STACKED; i++) push(s, *place(spy_word(c->r[29] + 0x10u + 4u * i)));
    s->waits = 1;
}

static void push_result(call *s, const psx_cpu *c, int switches) {
    push(s, c->r[2]);
    push(s, c->r[3]);
    push(s, (uint32_t)switches);
    if (switches) {
        for (int i = 0; i < 32; i++) push(s, c->gte_data[i]);
        for (int i = 0; i < 32; i++) push(s, c->gte_ctrl[i]);
    }
    s->waits = 0;
}

static void write_call(call *s) {
    if (s->maybe && !s->fresh) return;
    s->words[1] = (uint32_t)(s->count - 2);
    fwrite(s->words, 4, s->count, calls_file);
    kept++;
}

/* Written up to the last stretch that ended, whatever came after it. A process that is ended while it sleeps leaves its
 * calls in the function that switches. */
static void cut(call *s) {
    static const psx_cpu none;
    if (s->dead) return;
    s->dead = 1;
    if (s->waits) {
        push_result(s, &none, 0);
        push(s, 0);
        s->stretches++;
    } else {
        s->count = s->reads + 1;
        s->words[s->reads] = 0;
    }
    if (!s->stretches) return;
    push_bound(s, &none, SPY_CUT, 0);
    push_result(s, &none, 0);
    write_call(s);
}

static void hold_events(const psx_cpu *c) {
    next_event = psx_next_event;
    psx_next_event = c->cycles + BUDGET;
}

static void boundary(psx_cpu *c, uint32_t kind, uint32_t which, int switches, void (*run)(psx_cpu *, uint32_t, uint32_t),
                     uint32_t a, uint32_t b) {
    call *mine = active;
    if (kind != SPY_SYSCALL && !switches) time_passes(c);
    if (!mine) {
        if (c->cycles >= psx_next_event) psx_events(c, c->pc);
        run(c, a, b);
        return;
    }
    for (call *s = mine; s; s = s->outer)
        if (!s->dead) push_bound(s, c, kind, which);
    active = NULL;
    psx_spying = 0;
    unsigned deep = depth;
    depth = 0;
    psx_next_event = next_event;
    if (c->cycles >= psx_next_event) psx_events(c, c->pc);          /* what has waited */
    run(c, a, b);
    active = mine;
    depth = deep;
    hold_events(c);
    int alive = 0;
    for (call *s = mine; s; s = s->outer) {
        if (s->dead) continue;
        push_result(s, c, switches);
        begin_stretch(s);
        if (++s->stretches >= MOST_STRETCHES) cut(s);
        alive |= !s->dead;
    }
    psx_spying = alive;
}

static void run_native(psx_cpu *c, uint32_t which, uint32_t unused) { (void)unused; spy_natives[which].func(c); }
void spy_call_native(psx_cpu *c, unsigned which) {
    boundary(c, SPY_NATIVE, which, spy_natives[which].switches, run_native, which, 0);
}

void __real_psx_call(psx_cpu *c, uint32_t target, uint32_t pc);
void __wrap_psx_call(psx_cpu *c, uint32_t target, uint32_t pc);
void __wrap_psx_call(psx_cpu *c, uint32_t target, uint32_t pc) {
    uint32_t physical = target & 0x1FFFFFFFu;
    if (psx_spying && physical == 0xA0 && kernel_memory(c, c->r[9])) return;
    if (physical < PSX_KERNEL_END) boundary(c, SPY_KERNEL, physical << 8 | (c->r[9] & 0xFF), 0, __real_psx_call, target, pc);
    else __real_psx_call(c, target, pc);
}

void __real_psx_syscall(psx_cpu *c, uint32_t pc);
void __wrap_psx_syscall(psx_cpu *c, uint32_t pc);
static void run_syscall(psx_cpu *c, uint32_t pc, uint32_t unused) { (void)unused; __real_psx_syscall(c, pc); }
void __wrap_psx_syscall(psx_cpu *c, uint32_t pc) { boundary(c, SPY_SYSCALL, c->r[4], 0, run_syscall, pc, 0); }

/* A loop that goes on for so long waits for something that only an event brings: such a call is not one to compare. */
void __real_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc);
void __wrap_psx_events(psx_cpu *c, uint32_t pc) {
    call *mine = active;
    if (!mine) { __real_psx_events(c, pc); return; }
    for (call *s = mine; s; s = s->outer)
        if (!s->dead) { s->dead = 1; dropped++; }
    psx_spying = 0;
    active = NULL;
    psx_next_event = next_event;
    if (c->cycles >= psx_next_event) __real_psx_events(c, pc);
    active = mine;
    next_event = psx_next_event;                                    /* events come as always from here on */
}

/* ---- one call ----------------------------------------------------------------------------------------------------------- */
static void finish(void) {
    for (call *s = open_calls; s; s = s->after) cut(s);
    fprintf(stderr, "captured %lu calls, left %lu that were too long; %u images, %u pages\n", kept, dropped, images, page_count);
    fclose(calls_file);
    fclose(images_file);
    fclose(pages_file);
    active = NULL;
    psx_spying = 0;
}

static FILE *open_file(const char *name, const char *kind) {
    char path[4096];
    snprintf(path, sizeof path, "%s.%s", name, kind);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(64); }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    return f;
}

static int ready(void) {
    static int state;
    if (!state) {
        const char *name = getenv("PORT_CAPTURE");
        state = name ? 1 : -1;
        if (name) {
            calls_file = open_file(name, "calls");
            images_file = open_file(name, "images");
            pages_file = open_file(name, "pages");
            for (const char *p = name; *p; p++) chance = (chance ^ (uint8_t)*p) * 16777619u;
            if (!chance) chance = 1;
            atexit(finish);
            const char *frames = getenv("PORT_CAPTURE_FRAMES");
            if (frames && sscanf(frames, "%lu-%lu", &first_frame, &last_frame) != 2) exit(64);
        }
    }
    return state > 0;
}

/* How many calls of a function are looked at in case they go somewhere new: all at first, then ever fewer. */
static int worth_a_look(spy_function *f, const spy_shape *shape) {
    if (!f->seen) {
        f->seen = calloc((shape->high - shape->low) / 4 + 1, 1);
        if (!f->seen) abort();
    }
    unsigned long n = f->calls;
    unsigned every = n < 256 ? 1 : n < 2048 ? 4 : n < 16384 ? 16 : 64;
    return n % every == 0;
}

void spy_enter(psx_cpu *c, psx_func original, unsigned which) {
    spy_function *f = &spy_functions[which];
    const uint32_t asked[4] = {c->r[4], c->r[5], c->r[6], c->r[7]};
    forget(c, &spy_shapes[which]);
    if (f->hook) f->hook(c);
    int sampled = ++f->calls >= f->next, look = ready() && worth_a_look(f, &spy_shapes[which]);
    if (last_frame) {
        if (psx_frames > last_frame && !active) exit(0);
        sampled = look = psx_frames >= first_frame && psx_frames <= last_frame;
    }
    if (!(sampled || look) || depth >= (last_frame ? DEEPEST_OF_ALL : DEEPEST) || !ready()) {
        if (f->wrapper) f->wrapper(c, original, f->address);
        else original(c);
        make_fresh(c, &spy_shapes[which], asked);
        return;
    }
    if (sampled) f->next = f->calls < 4 ? f->calls + 1 : f->calls + 1 + f->calls / 3 + random_below((uint32_t)(f->calls / 3));
    if (!active) {
        int other = !images || psx_frames - image_frame >= IMAGE_FRAMES;
        for (unsigned i = 0; i < 4 && spy_overlay_regions[i]; i++) {
            const psx_overlay *here = psx_overlay_loaded(spy_overlay_regions[i]);
            other |= here != image_overlays[i];
            image_overlays[i] = here;
        }
        if (other) take_image();
        hold_events(c);
    }
    call *s = malloc(sizeof *s);
    if (!s) abort();
    s->words = NULL;
    s->count = s->room = 0;
    s->stretches = 0;
    s->dead = s->waits = s->fresh = 0;
    s->maybe = !sampled;
    s->which = which;
    s->outer = active;
    s->before = NULL;
    s->after = open_calls;
    if (open_calls) open_calls->before = s;
    open_calls = s;
    push(s, SPY_MAGIC);
    push(s, 0);
    push(s, f->address);
    push(s, f->module);
    push(s, images - 1);
    push(s, (uint32_t)psx_frames);
    for (int i = 0; i < 32; i++) push(s, c->r[i]);
    push(s, c->hi);
    push(s, c->lo);
    for (int i = 0; i < 32; i++) push(s, c->gte_data[i]);
    for (int i = 0; i < 32; i++) push(s, c->gte_ctrl[i]);
    begin_stretch(s);
    active = s;
    depth++;
    psx_spying = 1;
    if (f->wrapper) f->wrapper(c, original, f->address);
    else original(c);
    depth--;
    active = s->outer;
    if (!s->dead) {
        push_bound(s, c, SPY_END, 0);
        push_result(s, c, 1);
        write_call(s);
    }
    make_fresh(c, &spy_shapes[which], asked);
    psx_spying = 0;
    for (call *o = active; o; o = o->outer) psx_spying |= !o->dead;
    if (!active) psx_next_event = next_event;
    if (s->before) s->before->after = s->after;
    else open_calls = s->after;
    if (s->after) s->after->before = s->before;
    free(s->words);
    free(s);
}
