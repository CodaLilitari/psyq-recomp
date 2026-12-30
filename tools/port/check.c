/* Runs captured calls of a game's functions (spy.h) again, by the recompiled code and by the port's C, and compares what
 * they do. Then it changes what the call got from outside, a little at a time, and compares again: with other values in
 * the words the function reads it goes other ways, and a change that leads somewhere new is kept to build on. A function
 * that no run calls gets arguments that others were called with, in the memory they were called in.
 *
 *     check [-n TRIALS] [-s SEED] [-w WISH]... CALLS FUNCTION...      compare these; FUNCTION is a number in spy_functions
 *     check -d OUT CALLS...                                   keep the calls that show the most, for all functions
 *
 * Compared: every word of memory that either of them changed, at the end and wherever a native function is called; which
 * native functions are called, in which order and with what; the result, if somebody reads it; the GTE's control registers,
 * and those of its data registers that somebody reads. Not compared: the stack, and time; nor what the original only has
 * from leftovers. Where the two differ, the original runs once more with something else on the unused part of the stack and
 * in the registers that nobody has set, and what differs then as well does not count.
 *
 * What it writes is for check.py to read.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#define _GNU_SOURCE
#define PSX_SPY                                     /* kernel.h is watched as well */
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "devices.h"
#include "kernel.h"
#include "port.h"
#include "spy.h"

enum {
    MOST_BOUNDS = 160,                              /* native calls after which a trial has gone on for long enough */
    MOST_CHANGES = 5, SEEDS = 64, SPOTS = 4096, MOST_SHOWN = 6, MOST_FOUND = 4096,
    POINTED = 4096,                                  /* bytes kept of what an argument leads to */
    DEEP = 12 * 1024 / 4,                           /* words of the stack that a call may use */
};

/* ---- what the generated code and the GTE need of the runtime -------------------------------------------------------- */
__attribute__((aligned(4096))) uint8_t psx_ram[PSX_RAM_MAX_SIZE];
uint8_t psx_scratchpad[PSX_SCRATCH_SIZE];
uint32_t psx_ram_mask = 0x1FFFFFu;
int psx_cache_isolated;
uint64_t psx_next_event;
int psx_spying;
uint8_t psx_blocks_seen[0x200000 / 4];
FILE *psx_trace;
extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

static enum { IDLE, THEIRS, OURS } who;
static sigjmp_buf out_of_it;
enum { DONE = 1, NONSENSE, CRASHED, DIFFERENT };
static char why[160];
static int plain_trial;                             /* a captured call, and nothing is changed: what the game did, it did */
static int littered;                                /* the original runs in place of ours, with other leftovers */

PSX_NORETURN static void leave(int code, const char *what, uint32_t address) {
    snprintf(why, sizeof why, "%s %08x", what, address);
    siglongjmp(out_of_it, code);
}

static uint32_t chance = 88172645u, seed = 1;
static uint32_t random_word(void) { chance ^= chance << 13; chance ^= chance >> 17; chance ^= chance << 5; return chance; }
static uint32_t random_below(uint32_t n) { return n ? random_word() % n : 0; }

/* A leftover for the original. Every other time all are 0: what asks whether one is small seldom gets that from chance. */
enum { LITTER_TIMES = 8 };
static unsigned litter_time;                        /* how often the original has got others for the trial at hand */
static uint32_t litter_word(void) { return litter_time & 1 ? 0 : random_word(); }

/* ---- memory ------------------------------------------------------------------------------------------------------------ */
static uint8_t mirror[4 * SPY_WORDS];               /* the memory as it should be but for what ours has just changed */
static uint8_t image_now[4 * SPY_WORDS];            /* the image the calls start from */
static uint32_t *live(uint32_t w) {
    return (uint32_t *)(void *)(w < SPY_RAM_WORDS ? psx_ram + 4 * w : psx_scratchpad + 4 * (w - SPY_RAM_WORDS));
}
static uint32_t *kept(uint32_t w) { return (uint32_t *)(void *)(mirror + 4 * w); }
static uint32_t address_of(uint32_t w) { return w < SPY_RAM_WORDS ? 0x80000000u + 4 * w : 0x1F800000u + 4 * (w - SPY_RAM_WORDS); }
static uint32_t word_at(uint32_t address) { return spy_word(address); }
/* A game may put the stack near the top of any of the RAM mirrors.
 * Keep the virtual address for the call. spy_word folds it when comparing memory. */
static int is_pointer(uint32_t v) {
    return v >= 0x80000000u && v < 0x80800000u && (v & (PSX_RAM_SIZE - 1u)) >= PSX_KERNEL_END;
}

typedef struct pair { uint32_t word, value; } pair;
typedef struct list { pair *at; uint32_t count, room; } list;
static void add(list *l, uint32_t word, uint32_t value) {
    if (l->count == l->room) {
        l->room = l->room ? 2 * l->room : 1024;
        l->at = realloc(l->at, l->room * sizeof *l->at);
        if (!l->at) abort();
    }
    l->at[l->count++] = (pair){word, value};
}

static list touched;                                /* by theirs, or put there while it ran: to be put back */
static list undo;                                   /* of the mirror */
static list wrote;                                  /* by theirs, stretch by stretch, with the value at its end */
static uint32_t touched_in[SPY_WORDS], wrote_in[SPY_WORDS], read_in[SPY_WORDS];     /* the trial or stretch it was noted for */
static uint8_t read_parts[SPY_WORDS];
static uint32_t seen_in[SPY_WORDS], changed_in[SPY_WORDS];      /* since the rest of the game last ran; by a native function */
static uint32_t seen_mark;
static unsigned since;                              /* the stretch that began after the last native call that may have changed memory */
enum { BIOS_RAND = 0xA02F };                        /* it changes nothing, and gives 0 to 7FFF */
static uint32_t trial_mark, stretch_mark;
static uint32_t stretch_start;                      /* in wrote */

typedef struct bound {
    uint32_t kind, which, arguments[4 + SPY_STACKED], before[4 + SPY_STACKED], after[4 + SPY_STACKED];
    uint32_t first, count, control[32];
} bound;
static bound bounds[MOST_BOUNDS + 2];
static unsigned bound_count, bound_next, cut_at;
static uint8_t pointed[MOST_BOUNDS * (4 + SPY_STACKED) * 2 * POINTED + POINTED];     /* what arguments on the stack lead to */
static uint32_t pointed_count;
static uint32_t stack_top, stack_low;               /* what a call has of the stack, by number of the word */

/* Unless the game's port says something else (port.h) */
__attribute__((weak)) int port_never_changes(uint32_t address) { (void)address; return 0; }
__attribute__((weak)) int port_is_stack(uint32_t address) { (void)address; return 0; }
__attribute__((weak)) int port_may_differ(uint32_t address) { (void)address; return 0; }
__attribute__((weak)) int port_never_returns(uint32_t function) { (void)function; return 0; }
__attribute__((weak)) uint32_t port_looks_at(uint32_t function, unsigned argument, uint32_t first, uint32_t bytes) {
    (void)function; (void)argument; (void)first;
    return bytes;
}
__attribute__((weak)) uint64_t port_ignores(uint32_t function, unsigned argument, const void *what) {
    (void)function; (void)argument; (void)what;
    return 0;
}

static int is_stack(uint32_t w) { return (w >= stack_low && w < stack_top) || port_is_stack(address_of(w)); }
static int counts(uint32_t w) { return !is_stack(w) && 4 * w >= PSX_KERNEL_END && !port_may_differ(address_of(w)); }
static void see_stack(const psx_cpu *c) {
    uint32_t sp = word_at(c->r[29]);
    if (sp >= stack_low || (sp < SPY_RAM_WORDS) != (stack_low < SPY_RAM_WORDS)) return;
    if (sp + DEEP > stack_top) stack_low = sp;
    else if (who == THEIRS && !plain_trial && sp + 2 * DEEP > stack_top) leave(NONSENSE, "a stack without an end", c->r[29]);
    if (who == THEIRS && !plain_trial && sp >= SPY_RAM_WORDS && sp < SPY_RAM_WORDS + 128) leave(NONSENSE, "a stack that fills the scratchpad", c->r[29]);
}

/* ---- what a call gets from outside, as far as it is seen ------------------------------------------------------------------ */
enum { ARGUMENT = 0x1000000, RESULT = 0x2000000 };  /* besides words of memory: a register from a0 on, what a native returned */
typedef struct spot {
    uint32_t word, value;
    uint16_t stretch;
    uint8_t size, part, address;                    /* `address`: it is one */
    unsigned leads, field;                          /* to what, by the headers, and which field of which structure this is */
} spot;
static spot spots[SPOTS];
static unsigned spot_count;
static uint16_t spot_slots[4 * SPOTS];

/* ---- which addresses lead to what ------------------------------------------------------------------------------------- */
enum { MOST_TYPED = 256 };
static struct { uint32_t address; unsigned type; } typed[MOST_TYPED];       /* those that the call at hand has met */
static unsigned typed_count;

static void meet(uint32_t address, unsigned type) {
    if (!type || !is_pointer(address)) return;
    for (unsigned i = 0; i < typed_count; i++) if (typed[i].address == address && typed[i].type == type) return;
    if (typed_count < MOST_TYPED) { typed[typed_count].address = address; typed[typed_count++].type = type; }
}

static int is_met(uint32_t address) {
    for (unsigned i = 0; i < typed_count; i++) if (address - typed[i].address < port_types[typed[i].type].size) return 1;
    return 0;
}

static unsigned module_now;                         /* the overlay that the memory has, by its number, or 0 */

/* The data with a name that the address is in, or NULL */
static const port_datum *datum_at(uint32_t address) {
    unsigned module = module_now && address - recomp_overlays[module_now - 1]->base < recomp_overlays[module_now - 1]->size ? module_now : 0;
    unsigned lo = 0, hi = port_datum_count;
    while (lo < hi) {                               /* the last one that begins at or before the address */
        unsigned mid = (lo + hi) / 2;
        const port_datum *d = &port_data[mid];
        if (d->module < module || (d->module == module && d->address <= address)) lo = mid + 1; else hi = mid;
    }
    const port_datum *d = lo ? &port_data[lo - 1] : NULL;
    return d && d->module == module && address - d->address < d->step * d->count ? d : NULL;
}

/* What the address leads to that is `offset` bytes into something */
static unsigned leads_from(unsigned type, uint32_t offset) {
    const port_type *t = &port_types[type];
    for (unsigned i = 0; i < t->count; i++) if (port_fields[t->first + i].offset == offset) return port_fields[t->first + i].leads;
    return 0;
}

/* The same for a word of memory; `field` gets a number that is the same for the same field of another thing of this type. */
static unsigned leads_at(uint32_t w, unsigned *field) {
    uint32_t address = address_of(w);
    *field = 0;
    for (unsigned i = 0; i < typed_count; i++) {
        uint32_t offset = address - typed[i].address;
        if (offset >= port_types[typed[i].type].size) continue;
        *field = typed[i].type << 16 | offset;
        unsigned leads = leads_from(typed[i].type, offset);
        if (leads) return leads;
    }
    const port_datum *d = datum_at(address);
    if (!d) return 0;
    uint32_t offset = address - d->address;
    if (!d->type) return offset % 4 ? 0 : d->leads;
    *field = d->type << 16 | offset % d->step;
    return leads_from(d->type, offset % d->step);
}

/* A text of the program's that no name covers is one between quotes in C. */
static int is_text(uint32_t w) {
    uint32_t address = address_of(w), v = *live(w);
    const psx_overlay *o = module_now ? recomp_overlays[module_now - 1] : NULL;
    if ((address < spy_image[0] || address >= spy_image[1]) && !(o && address - o->base < o->size)) return 0;
    uint32_t last = 0;                              /* the text may end in this word, with something else behind it */
    for (; last < 4; last++, v >>= 8) {
        if (!(v & 0xFF)) break;
        if ((v & 0xFF) != '\n' && ((v & 0xFF) < ' ' || (v & 0xFF) > '~')) return 0;
    }
    return !datum_at(address) && !datum_at(address + (last < 4 ? last : 3));
}

static int loads_address(uint32_t pc) {
    unsigned lo = 0, hi = spy_address_load_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (spy_address_loads[mid] < pc) lo = mid + 1; else hi = mid;
    }
    return lo < spy_address_load_count && spy_address_loads[lo] == pc;
}

/* What a function's callees read for themselves is mostly their business, and each has trials of its own: so a trial leaves
 * alone what is read three calls down, and addresses from the second on. Else half of them would only show how the list of
 * free memory looks when it makes no sense. */
static unsigned depth;

static void add_spot(uint32_t word, unsigned stretch, unsigned size, unsigned part, uint32_t value, int address) {
    unsigned field = 0, leads = size == 4 && word < SPY_WORDS ? leads_at(word, &field) : 0;
    meet(value, leads);
    if (spot_count == SPOTS || depth >= 3 || (depth == 2 && (address || leads))) return;
    uint32_t h = (word * 2654435761u ^ (stretch * 64 + size * 4 + part) * 40503u) >> 7;
    for (;; h++) {
        uint16_t *slot = &spot_slots[h % (4 * SPOTS)];
        if (!*slot) {
            spots[spot_count] = (spot){word, value, (uint16_t)stretch, (uint8_t)size, (uint8_t)part, (uint8_t)(address || leads),
                                       leads, field};
            *slot = (uint16_t)++spot_count;
            return;
        }
        spot *s = &spots[*slot - 1];
        if (s->word != word || s->stretch != stretch || s->size != size || s->part != part) continue;
        s->address |= (uint8_t)address;
        return;
    }
}
static void forget_spots(void) { spot_count = 0; memset(spot_slots, 0, sizeof spot_slots); }

/* An address that only leads into the memory because the console leaves its upper bits out comes from a number that never
 * was one. But the lists for the GPU have addresses of 24 bits, and what goes through them uses those as they are. */
static int short_addresses;
static void look_at(uint32_t address) {
    if (plain_trial || is_pointer(address) || (address & 0x1FFFFC00u) == 0x1F800000u) return;
    if (!short_addresses || address < PSX_KERNEL_END || address >= 0x200000u) leave(NONSENSE, "an access to", address);
}

/* The place where a function goes on after a call: only what puts it back into its register has any business with it. Whoever
 * reads it as data has got off the end of something, into the stack. */
static int is_way_back(uint32_t v) {
    if (v % 4 || v < spy_image[0] + 8 || v >= spy_image[1]) return 0;
    uint32_t call = *live(word_at(v - 8));
    return call >> 26 == 3 || (!(call >> 26) && (call & 0x3F) == 9);        /* jal, jalr */
}
static const uint32_t *registers;                   /* of the call at its start */
static uint32_t made_up[SPY_HEAD + SPY_REGISTERS + 1 + 2 * 12 + SPY_BOUND];         /* a call that no run made, see borrow */
static const uint32_t *const made_up_registers = made_up + SPY_HEAD;
static int in_gone;                                 /* a function that C has no use for runs: some are there to look at just that */
static int lenient;                                 /* The original always finds a way back where it forgets to set something. */
static int is_gone(uint32_t address) {
    for (unsigned i = 0; i < port_gone_count; i++) if (port_gone[i] == address) return 1;
    return 0;
}
static int loads_way_back(uint32_t pc) {
    uint32_t insn = *live(word_at(pc));
    return insn >> 26 == 0x23 && (insn >> 16 & 31) == 31;
}

void psx_spy_read(uint32_t address, uint32_t offset, int size, uint32_t pc) {
    if (who != THEIRS) return;
    look_at(address);
    uint32_t w = offset >> 2, part = offset & 3;
    /* A process that has gone to sleep keeps its registers in a place that may differ. If something else that this call was given
     * is at the same place, the two cannot both be there. */
    if (registers == made_up_registers && touched_in[w] == trial_mark && !is_stack(w) && port_may_differ(address_of(w)) && is_met(address))
        leave(NONSENSE, "what may differ is read at", address);
    if (is_stack(w)) {
        if (!plain_trial && !lenient && w >= stack_low && w < stack_top && is_way_back(*live(w)) && !loads_way_back(pc) && !in_gone)
            leave(NONSENSE, "data from its own stack at", address);
        return;
    }
    if (wrote_in[w] == stretch_mark) return;
    uint8_t bit = (uint8_t)(1u << (size == 4 ? 6 : size == 2 ? 4 + part / 2 : part));
    /* What the function has seen before, only a native function can have changed since: C may keep it in a variable. */
    int same = seen_in[w] == seen_mark && read_in[w] != stretch_mark && changed_in[w] != trial_mark;
    seen_in[w] = seen_mark;
    if (same) return;
    if (read_in[w] != stretch_mark) { read_in[w] = stretch_mark; read_parts[w] = 0; }
    int is_address = size == 4 && loads_address(pc);
    if (read_parts[w] & bit && !is_address) return;
    read_parts[w] |= bit;
    if (port_never_changes(address_of(w)) || is_text(w)) return;
    add_spot(w, since, (unsigned)size, part, *live(w), is_address);
}
void psx_spy_write(psx_cpu *c, uint32_t address, uint32_t offset, int size) {
    (void)size;
    see_stack(c);
    if (who != THEIRS) return;
    look_at(address);
    uint32_t w = offset >> 2;
    seen_in[w] = seen_mark;
    if (touched_in[w] != trial_mark) { touched_in[w] = trial_mark; add(&touched, w, 0); }
    if (wrote_in[w] != stretch_mark) { wrote_in[w] = stretch_mark; add(&wrote, w, 0); }
}

/* ---- blocks -------------------------------------------------------------------------------------------------------------- */
static uint32_t block_in[0x200000 / 4];             /* the trial that saw it last */
static uint32_t blocks_now[8192], block_count;
static uint32_t path[600], path_count;              /* in order, to show the way */
static int keep_path;
int port_visited(uint32_t pc) {
    uint32_t i = word_at(pc);
    return trial_mark && i < sizeof block_in / sizeof block_in[0] && block_in[i] == trial_mark;
}

void psx_spy_block(uint32_t address) {
    if (who != THEIRS) return;
    uint32_t i = word_at(address);
    if (keep_path && path_count < sizeof path / sizeof path[0]) path[path_count++] = address;
    if (block_in[i] == trial_mark) return;
    block_in[i] = trial_mark;
    if (block_count < sizeof blocks_now / sizeof blocks_now[0]) blocks_now[block_count++] = i;
}

/* ---- the calls ---------------------------------------------------------------------------------------------------------------- */
typedef struct stretch { const uint32_t *reads, *bound; uint32_t count, first; } stretch;     /* first: among all reads of the call */
typedef struct corpus {
    const uint32_t *calls; size_t call_words;
    const uint8_t *images, *pages;
    uint32_t image_count;
} corpus;
typedef struct sample { const uint32_t *words; const corpus *from; } sample;    /* from the magic number on */
static corpus files[64];
static unsigned file_count;

static const void *map(const char *name, const char *kind, size_t *size) {
    char full[4096];
    snprintf(full, sizeof full, "%s.%s", name, kind);
    int f = open(full, O_RDONLY);
    struct stat st;
    if (f < 0 || fstat(f, &st)) { perror(full); exit(64); }
    *size = (size_t)st.st_size;
    void *p = st.st_size ? mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, f, 0) : NULL;
    if (p == MAP_FAILED) { perror(full); exit(64); }
    close(f);
    return p;
}

enum { IMAGE_BYTES = 4 * SPY_PAGES + PSX_SCRATCH_SIZE };
static void open_corpus(const char *name) {
    if (file_count == sizeof files / sizeof files[0]) { fprintf(stderr, "check: too many files\n"); exit(64); }
    corpus *f = &files[file_count++];
    size_t n;
    f->calls = map(name, "calls", &n);
    f->call_words = n / 4;
    f->images = map(name, "images", &n);
    f->image_count = (uint32_t)(n / IMAGE_BYTES);
    f->pages = map(name, "pages", &n);
}

/* The overlay that the memory of an image has, by its number, or 0 */
static unsigned module_of(const corpus *f, uint32_t number) {
    const uint32_t *pages = (const uint32_t *)(const void *)(f->images + (size_t)number * IMAGE_BYTES);
    for (unsigned i = 0; i < recomp_overlay_count; i++) {
        const psx_overlay *o = recomp_overlays[i];
        unsigned k = 0;
        for (; k < o->sample_count; k++) {
            uint32_t at = o->samples[2 * k] & 0x1FFFFFu, there;
            memcpy(&there, f->pages + (size_t)pages[at / SPY_PAGE] * SPY_PAGE + at % SPY_PAGE, 4);
            if (there != o->samples[2 * k + 1]) break;
        }
        if (o->sample_count && k == o->sample_count) return i + 1;
    }
    return 0;
}

static void load_image(const corpus *f, uint32_t number) {
    static const corpus *had;
    static uint32_t had_number;
    if (had != f || had_number != number) {
        const uint32_t *pages = (const uint32_t *)(const void *)(f->images + (size_t)number * IMAGE_BYTES);
        for (unsigned p = 0; p < SPY_PAGES; p++) memcpy(image_now + p * SPY_PAGE, f->pages + (size_t)pages[p] * SPY_PAGE, SPY_PAGE);
        memcpy(image_now + 4 * SPY_RAM_WORDS, pages + SPY_PAGES, PSX_SCRATCH_SIZE);
        module_now = module_of(f, number);
        had = f;
        had_number = number;
    }
    memcpy(mirror, image_now, sizeof mirror);
    memcpy(psx_ram, image_now, 4 * SPY_RAM_WORDS);
    memcpy(psx_scratchpad, image_now + 4 * SPY_RAM_WORDS, PSX_SCRATCH_SIZE);
}

static stretch stretches[256];
static unsigned stretch_count, stretch_next;
static uint8_t *by_native;                          /* for each read of the call: a native function had changed the word */

static void take_apart(const uint32_t *w) {
    registers = w + SPY_HEAD;
    const uint32_t *p = registers + SPY_REGISTERS, *end = w + 2 + w[1];
    static uint32_t room;
    uint32_t all = 0;
    stretch_count = 0;
    while (p < end && stretch_count < sizeof stretches / sizeof stretches[0]) {
        stretch *s = &stretches[stretch_count++];
        s->count = *p++;
        s->first = all;
        all += s->count;
        s->reads = p;
        p += 2 * (size_t)s->count;
        s->bound = p;
        p += SPY_BOUND + (p[SPY_BOUND - 1] ? 64 : 0);
    }
    if (all > room) {
        by_native = realloc(by_native, all);
        if (!by_native) abort();
        room = all;
    }
    memset(by_native, 1, all);
}

/* ---- changes to what a call gets --------------------------------------------------------------------------------------------- */
typedef struct plan { spot at[MOST_CHANGES]; unsigned count; } plan;
static const plan *now;
static const plan nothing;

static uint32_t changed(uint32_t word, uint32_t value) {
    for (unsigned i = 0; i < now->count; i++)
        if (now->at[i].word == word) return now->at[i].value;
    return value;
}

static void put(uint32_t w, uint32_t value, int both) {
    if (both) {
        if (*kept(w) != value) { add(&undo, w, *kept(w)); *kept(w) = value; }
    } else {
        if (touched_in[w] != trial_mark) { touched_in[w] = trial_mark; add(&touched, w, 0); }
        if (*live(w) != value) changed_in[w] = trial_mark;
    }
    *live(w) = value;
}

/* What the last native function could write to on the stack: only what a pointer led it to, if its prototype is known */
static struct { uint32_t from, to; } handed[4 + SPY_STACKED];
static unsigned handed_count;
static int handed_known;

static int was_handed(uint32_t w) {
    for (unsigned i = 0; i < handed_count; i++) if (w >= handed[i].from && w < handed[i].to) return 1;
    return !handed_known;
}

/* What a stretch finds in memory: what was captured, if it follows a captured call, and what the plan changes. The first
 * time, with nothing changed, shows what a native function has left there. The rest is the function's own doing, and in a
 * trial that may be something else. The stack is another one for ours: what a native function leaves there for whoever calls
 * it is seen to in `boundary`. */
/* ---- a state of somebody's choice, for what no recorded run has been in (check.py --with) ---- */
/* WHERE=VALUE, WHERE|=VALUE or WHERE&=VALUE, or @aN=VALUE for an argument. WHERE and VALUE are a number, aN for an argument, or
 * [WHERE] for the word that lies there, with +NUMBER behind; WHERE may end with :1 or :2 for its size. Numbers are hexadecimal. */
static const char *wishes[64], *usual[16];          /* and what is usual, for calls that nobody captured (Edition.usual) */
static unsigned wish_count, usual_count, wished_arguments;
static int only_captured;                           /* no calls with what others were called with (check.py: CHECK_CAPTURED) */
static uint32_t wished_argument[4];

static uint32_t wished(const char **at) {
    uint32_t v;
    char *end;
    if (**at == '[') {
        ++*at;
        v = wished(at);
        if (*(*at)++ != ']') goto unclear;
        v = (v & 0x1FFFFFFFu) >= PSX_KERNEL_END ? *live(word_at(v)) : 0;
    } else if (**at == 'a' && (*at)[1] >= '0' && (*at)[1] <= '3' && !strchr("0123456789abcdefABCDEF", (*at)[2] ? (*at)[2] : ' ')) {
        v = registers[4 + (*at)[1] - '0'];
        *at += 2;
    } else {
        v = (uint32_t)strtoul(*at, &end, 16);
        if (end == *at) goto unclear;
        *at = end;
    }
    while (**at == '+') { v += (uint32_t)strtoul(*at + 1, &end, 16); *at = end; }
    return v;
unclear:
    fprintf(stderr, "check: what is `%s`?\n", *at);
    exit(64);
}

static void grant(const char *const *all, unsigned count, int both) {
    for (unsigned i = 0; i < count; i++) {
        const char *at = all[i];
        int argument = *at == '@' ? at[2] - '0' : -1;
        uint32_t where = argument < 0 ? wished(&at) : 0, size = 4;
        if (argument >= 0) at += 3;
        if (*at == ':') { size = (uint32_t)(at[1] - '0'); at += 2; }
        char how = *at;
        at += how == '=' ? 1 : 2;
        uint32_t v = wished(&at);
        if (argument >= 0) { wished_argument[argument & 3] = v; wished_arguments |= 1u << (argument & 3); continue; }
        if ((where & 0x1FFFFFFFu) < PSX_KERNEL_END) continue;
        uint32_t w = word_at(where), part = where & 3, mask = size == 4 ? 0xFFFFFFFFu : (size == 2 ? 0xFFFFu : 0xFFu) << 8 * part;
        uint32_t old = (*live(w) & mask) >> 8 * part;
        v = how == '|' ? v | old : how == '&' ? v & old : v;
        put(w, (*live(w) & ~mask) | (v << 8 * part & mask), both);
    }
}

static void prepare(const stretch *s, unsigned number, int both) {
    for (uint32_t i = 0; s && i < s->count; i++) {
        uint32_t w = s->reads[2 * i] & 0xFFFFFFu, v = s->reads[2 * i + 1];
        if (number && is_stack(w) && ((who == OURS && !littered) || !was_handed(w))) continue;
        if (number && port_may_differ(address_of(w))) continue;         /* the original's own, which C keeps somewhere else */
        if (number && who == THEIRS && !now->count) by_native[s->first + i] = *live(w) != v;
        if (by_native[s->first + i]) put(w, v, both);
    }
    if (!number) {
        wished_arguments = 0;
        if (registers == made_up_registers) grant(usual, usual_count, both);
        grant(wishes, wish_count, both);
    }
    for (unsigned i = 0; i < now->count; i++) {
        const spot *p = &now->at[i];
        if (p->word >= SPY_WORDS || p->stretch != number) continue;
        uint32_t mask = p->size == 4 ? 0xFFFFFFFFu : (p->size == 2 ? 0xFFFFu : 0xFFu) << 8 * p->part;
        put(p->word, (*live(p->word) & ~mask) | (p->value << 8 * p->part & mask), both);
    }
}

/* ---- where ours has written ------------------------------------------------------------------------------------------------------------ */
/* Its writes are not watched one by one. The memory is locked while it runs, and a page is opened as something is written
 * there: then only those few are looked through, not all of the memory. */
static uint8_t opened[SPY_PAGES];

static void lock_memory(int locked) {
    memset(opened, 0, sizeof opened);
    if (mprotect(psx_ram, 4 * SPY_RAM_WORDS, locked ? PROT_READ : PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(71); }
}
static int open_page(const void *at) {
    size_t offset = (size_t)((const uint8_t *)at - psx_ram);
    if ((const uint8_t *)at < psx_ram || offset >= 4 * SPY_RAM_WORDS) return 0;
    opened[offset / SPY_PAGE] = 1;
    return !mprotect(psx_ram + offset / SPY_PAGE * SPY_PAGE, SPY_PAGE, PROT_READ | PROT_WRITE);
}
static void lock_page(uint32_t page) {
    opened[page] = 0;
    mprotect(psx_ram + page * SPY_PAGE, SPY_PAGE, PROT_READ);
}

/* ---- comparing ---------------------------------------------------------------------------------------------------------------------- */
static unsigned differences, current_sample;        /* of the function at hand */
static unsigned long current_trial;
typedef struct difference { const char *what; unsigned at; uint32_t place, theirs, mine; } difference;
static difference found[MOST_FOUND];                /* in the trial at hand */
static unsigned found_count;

static void differs(const char *what, uint32_t place, uint32_t theirs, uint32_t mine) {
    if (found_count < MOST_FOUND) found[found_count++] = (difference){what, bound_next, place, theirs, mine};
}

/* A trial may put a number where an address belongs. A pointer in C drops the bits that no address has. And what a function
 * has on the stack is somewhere else in ours. */
static int same_place(uint32_t theirs, uint32_t mine) {
    if (is_pointer(theirs) && is_pointer(mine) && is_stack(word_at(theirs)) && is_stack(word_at(mine))) return 1;
    return !plain_trial && mine && port_address(port_at(theirs)) == mine;
}

/* The mirror follows what ours has changed. What theirs left alone differs then, if anybody wants to know. */
static void follow(uint32_t mark, int say) {
    for (uint32_t p = 0; p < SPY_WORDS; p += SPY_PAGE / 4) {
        uint32_t words = p + SPY_PAGE / 4 <= SPY_WORDS ? SPY_PAGE / 4 : SPY_WORDS - p, page = 4 * p / SPY_PAGE;
        if (p < SPY_RAM_WORDS && !opened[page]) continue;
        for (uint32_t w = p; w < p + words; w++) {
            if (*live(w) == *kept(w)) continue;
            if (say && wrote_in[w] != mark && counts(w)) differs("untouched", address_of(w), *kept(w), *live(w));
            add(&undo, w, *kept(w));
            *kept(w) = *live(w);
        }
        if (p < SPY_RAM_WORDS) lock_page(page);
    }
}

static void compare_memory(void) {
    const bound *b = &bounds[bound_next];
    uint32_t mark = 0x80000000u | ++stretch_mark;
    for (uint32_t i = b->first; i < b->first + b->count; i++) {
        uint32_t w = wrote.at[i].word, v = wrote.at[i].value;
        wrote_in[w] = mark;
        if (*live(w) != v && counts(w) && !same_place(v, *live(w))) differs("memory", address_of(w), v, *live(w));
    }
    follow(mark, 1);
}

static void compare_control(const psx_cpu *c, uint32_t which) {
    static const uint32_t halves = 1u << 4 | 1u << 12 | 1u << 20 | 1u << 26 | 1u << 27 | 1u << 29 | 1u << 30;   /* 16 bits, psx-spx */
    for (int i = 0; i < 31; i++) {
        uint32_t theirs = bounds[bound_next].control[i], mine = c->gte_ctrl[i], count = halves >> i & 1 ? 0xFFFFu : 0xFFFFFFFFu;
        if (which >> i & 1 && (theirs ^ mine) & count) differs("control", (uint32_t)i, theirs, mine);
    }
}

/* ---- what ends a stretch ------------------------------------------------------------------------------------------------------------ */
static const port_shape *shape_at(uint32_t address, unsigned module) {
    unsigned lo = 0, hi = port_shape_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        const port_shape *s = &port_shapes[mid];
        if (s->module < module || (s->module == module && s->address < address)) lo = mid + 1; else hi = mid;
    }
    return lo < port_shape_count && port_shapes[lo].address == address && port_shapes[lo].module == module ? &port_shapes[lo] : NULL;
}

/* How a bound is written in a file of calls */
static int is_bound(const uint32_t *b, uint32_t kind, uint32_t which) {
    if (kind != SPY_NATIVE) return b[0] == kind && b[1] == which;
    return b[0] == (kind | spy_natives[which].module << 8) && b[1] == spy_natives[which].address;
}

static const uint32_t *next_result(uint32_t kind, uint32_t which) {
    /* what the captured call got back from this native function: the next one of its kind, if there is one */
    for (unsigned i = stretch_next; i < stretch_count; i++)
        if (is_bound(stretches[i].bound, kind, which)) {
            stretch_next = i + 1;
            return stretches[i].bound + 7 + SPY_STACKED;
        }
    return NULL;
}

static uint32_t stacked(const psx_cpu *c, unsigned i) { return *live(word_at(c->r[29] + 0x10u + 4u * i)); }

/* Memory at an address if there is that much of it, else NULL */
static uint8_t *bytes_at(uint32_t address, uint32_t bytes) {
    if ((address & 0x1FFFFC00u) == 0x1F800000u) return (address & 0x3FFu) + bytes <= PSX_SCRATCH_SIZE ? psx_scratchpad + (address & 0x3FFu) : NULL;
    return is_pointer(address) && (address & 0x1FFFFFu) + bytes <= 0x200000u ? psx_ram + (address & 0x1FFFFFu) : NULL;
}

static uint32_t keep_pointed(uint32_t address, uint32_t bytes) {
    uint32_t at = pointed_count;
    const uint8_t *from = bytes_at(address, bytes);
    if (!from || at + bytes > sizeof pointed) return 0;
    memcpy(pointed + at, from, bytes);
    pointed_count += (bytes + 3) & ~3u;
    return at;
}

/* An argument that is a pointer may lead somewhere else in ours if the same is there, and, on the stack, if it is only
 * for an answer. */
static void compare_argument(unsigned i, uint32_t theirs, uint32_t mine, uint32_t how, uint32_t kept_at, uint64_t pads) {
    uint32_t n = how & 0xFFFFu, k = 0;
    const uint8_t *a = kept_at ? pointed + kept_at : NULL, *b = n ? bytes_at(mine, n) : NULL;
    if (how & PORT_CONSTANT && a && b) {
        while (k < n && (a[k] == b[k] || (k < 64 && pads >> k & 1)) && !(how & PORT_STRING && !a[k])) k++;
        if (k == n || a[k] == b[k]) return;
        uint32_t x, y;
        k &= ~3u;
        memcpy(&x, a + k, 4);
        memcpy(&y, b + k, 4);
        differs("argument-to", i << 16 | k, x, y);
    } else if (theirs != mine && !same_place(theirs, mine) && !(n && is_stack(word_at(theirs)) && is_stack(word_at(mine)))) {
        differs("argument", i, theirs, mine);
    }
}

/* Registers that hold nothing for whoever begins to run: all but the arguments it `takes`. After a call those stay that a
 * function has to leave as they were. */
static void litter_registers(psx_cpu *c, unsigned takes) {
    for (int i = 1; i <= 30; i++) {
        if (i >= 26 && i <= 29) continue;
        int is_argument = i >= 4 && i < 8 && takes >> (i - 4) & 1, stays = i == 2 || i == 3 || (i >= 16 && i < 24) || i == 30;
        if (takes ? !is_argument : !stays) c->r[i] = litter_word();
    }
}

static int gave_up;                                 /* the original: it asked the BIOS to stop the game */

static void boundary(psx_cpu *c, uint32_t kind, uint32_t which, int switches, unsigned takes) {
    int ends = kind == SPY_KERNEL && kernel_ends(which >> 8, which & 0xFF);
    if (who == THEIRS) gave_up |= ends;
    const port_shape *shape = kind == SPY_NATIVE ? shape_at(spy_natives[which].address, spy_natives[which].module) : NULL;
    bound *b = &bounds[who == THEIRS ? bound_count : bound_next];
    uint32_t arguments[4 + SPY_STACKED], bytes[4 + SPY_STACKED];
    see_stack(c);
    if (shape) takes = (1u << shape->count) - 1u;
    for (unsigned i = 0; i < 4 + SPY_STACKED; i++) {
        arguments[i] = !(takes >> i & 1) ? 0 : i < 4 ? c->r[4 + i] : stacked(c, i - 4);
        bytes[i] = shape && i < shape->count ? shape->bytes[i] : 0;
        uint32_t how = bytes[i] & (PORT_CONSTANT | PORT_STRING), n = bytes[i] & ~how;
        /* For output buffers too: replay the native write at the C
         * caller's new stack location, not just the first element. */
        if (n) n = port_looks_at(spy_natives[which].address, i, arguments[0], n);
        bytes[i] = how | (how & PORT_STRING ? 80 : n > POINTED ? POINTED : n);
    }
    if (who == THEIRS) {
        b->kind = kind;
        b->which = which;
        for (unsigned i = 0; i < 4 + SPY_STACKED; i++) {
            b->arguments[i] = arguments[i];
            b->before[i] = bytes[i] & PORT_CONSTANT ? keep_pointed(arguments[i], bytes[i] & 0xFFFFu) : 0;
            b->after[i] = 0;
        }
        memcpy(b->control, c->gte_ctrl, sizeof b->control);
        b->first = stretch_start;
        b->count = wrote.count - stretch_start;
        for (uint32_t i = stretch_start; i < wrote.count; i++) wrote.at[i].value = *live(wrote.at[i].word);
        stretch_start = wrote.count;
        stretch_mark++;
        if (switches) seen_mark++;
        if (kind != SPY_KERNEL || which != BIOS_RAND) since = bound_count + 1;
        if (++bound_count == MOST_BOUNDS || ends) { cut_at = bound_count; leave(DONE, "cut", 0); }
    } else {
        if (bound_next >= bound_count || b->kind != kind || b->which != which) {
            differs("call", bound_next, bound_next < bound_count ? b->kind << 24 | b->which : 0, kind << 24 | which);
            leave(DIFFERENT, "another call", which);
        }
        for (unsigned i = 0; i < 4 + SPY_STACKED; i++) {
            uint64_t pads = shape && i < shape->count ? shape->pads[i] : 0;
            if (b->before[i]) pads |= port_ignores(spy_natives[which].address, i, pointed + b->before[i]);
            compare_argument(i, b->arguments[i], arguments[i], bytes[i], b->before[i], pads);
        }
        compare_memory();
        if (++bound_next == cut_at) leave(DONE, "cut", 0);
    }
    psx_next_event = c->cycles + (who == THEIRS ? 4000000 : 40000000);
    if (littered) litter_registers(c, 0);
    unsigned number = who == THEIRS ? bound_count : bound_next;             /* the stretch that begins */
    const uint32_t *r = next_result(kind, which);
    c->r[2] = changed(RESULT + number - 1, r ? r[0] : 0);
    c->r[3] = r ? r[1] : 0;
    if (r && r[2] && switches) {
        memcpy(c->gte_data, r + 3, sizeof c->gte_data);
        memcpy(c->gte_ctrl, r + 3 + 32, sizeof c->gte_ctrl);
    }
    const stretch *after = r && stretch_next < stretch_count ? &stretches[stretch_next] : NULL;
    if (after && after->bound[0] == SPY_CUT) {
        if (who == THEIRS) cut_at = number;
        leave(DONE, "cut", 0);
    }
    handed_known = shape || kind != SPY_NATIVE;     /* the BIOS has nothing of the kind that a game's function would ask for */
    handed_count = 0;
    for (unsigned i = 0; shape && i < shape->count && i < 4 + SPY_STACKED; i++)
        if (shape->bytes[i] && !(shape->bytes[i] & PORT_CONSTANT)) {
            uint32_t w = word_at(arguments[i]);
            handed[handed_count].from = w;
            handed[handed_count++].to = w + ((bytes[i] & 0xFFFFu) + (arguments[i] & 3) + 3) / 4;
        }
    prepare(after, number, who == OURS);
    if (who == THEIRS) add_spot(RESULT + number - 1, number, 4, kind == SPY_KERNEL && which == BIOS_RAND, c->r[2], shape && shape->returns);
    for (unsigned i = 0; i < 4 + SPY_STACKED; i++) {                        /* what it left in a variable of the caller's */
        if (!bytes[i] || bytes[i] & PORT_CONSTANT || !is_stack(word_at(arguments[i]))) continue;
        uint8_t *to = bytes_at(arguments[i], bytes[i]);
        if (who == THEIRS) b->after[i] = keep_pointed(arguments[i], bytes[i]);
        else if (b->after[i] && to) memcpy(to, pointed + b->after[i], bytes[i]);
    }
}

void spy_call_native(psx_cpu *c, unsigned which) {
    boundary(c, SPY_NATIVE, which, spy_natives[which].switches, spy_natives[which].takes);
}

/* ---- calls, and what must not happen ---------------------------------------------------------------------------------------------- */
static psx_func *port_of;                           /* by number in spy_functions: the C, or 0 */

void spy_enter(psx_cpu *c, psx_func original, unsigned which) {
    see_stack(c);
    if (littered)                                   /* what a function finds there may be from one before it in the same call */
        for (uint32_t w = stack_low, top = word_at(c->r[29]); w < top; w++) put(w, litter_word(), 1);
    const unsigned gives_memory = spy_shapes[which].gives_memory;
    const uint32_t bytes = gives_memory ? c->r[3 + gives_memory] : 0;
    int before = in_gone;
    depth++;
    in_gone = who == THEIRS && !plain_trial && is_gone(spy_functions[which].address);
    if (who == OURS && !littered && port_of[which]) port_of[which](c);
    else original(c);
    in_gone = before;
    depth--;
    if (littered && gives_memory && is_pointer(c->r[2]))    /* and what is in a new piece of memory is from whoever had it before */
        for (uint32_t w = word_at(c->r[2]), n = (bytes + 3) / 4; n && w < SPY_RAM_WORDS; w++, n--) put(w, litter_word(), 1);
    if (who == THEIRS && bound_count && port_never_returns(spy_functions[which].address)) {
        cut_at = bound_count;                       /* in the game its last native call was the end */
        leave(DONE, "cut", 0);
    }
}

static psx_func find(uint32_t address) {
    for (unsigned i = 0; i < recomp_overlay_count; i++) {
        const psx_overlay *o = recomp_overlays[i];
        if (address < o->base || address >= o->base + o->size) continue;
        unsigned k = 0;
        while (k < o->sample_count && *live(word_at(o->samples[2 * k])) == o->samples[2 * k + 1]) k++;
        if (k < o->sample_count) continue;
        unsigned lo = 0, hi = o->function_count;
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            if (o->functions[mid].address < address) lo = mid + 1; else hi = mid;
        }
        if (lo < o->function_count && o->functions[lo].address == address) return o->functions[lo].func;
    }
    unsigned lo = 0, hi = recomp_function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (recomp_functions[mid].address < address) lo = mid + 1; else hi = mid;
    }
    return lo < recomp_function_count && recomp_functions[lo].address == address ? recomp_functions[lo].func : NULL;
}

PSX_NORETURN static void wrong(const char *what, uint32_t address) { leave(who == THEIRS ? NONSENSE : CRASHED, what, address); }

void psx_call(psx_cpu *c, uint32_t target, uint32_t pc) {
    uint32_t physical = target & 0x1FFFFFFFu;
    (void)pc;
    if (physical == 0xA0 && kernel_memory(c, c->r[9])) return;
    if (physical == 0xA0 || physical == 0xB0 || physical == 0xC0) {         /* the BIOS's functions have no other way in */
        boundary(c, SPY_KERNEL, physical << 8 | (c->r[9] & 0xFF), 0, (1u << kernel_arguments(physical, c->r[9])) - 1u);
        return;
    }
    psx_func f = find(0x80000000u | (physical & 0x1FFFFFu));
    if (!f) wrong("a call to where no function is:", target);
    f(c);                                           /* its wrapper takes ours where there is one */
}
void psx_syscall(psx_cpu *c, uint32_t pc) { (void)pc; boundary(c, SPY_SYSCALL, c->r[4], 0, 0); }
void psx_break(psx_cpu *c, uint32_t pc, uint32_t code) { (void)c; (void)code; wrong("a division by 0 at", pc); }
void psx_overflow(psx_cpu *c, uint32_t pc) { (void)c; wrong("a sum that is too large at", pc); }
void psx_invalid(psx_cpu *c, uint32_t pc, const char *what) { (void)c; (void)what; wrong("no code at", pc); }
void psx_bad_jump(psx_cpu *c, uint32_t pc, uint32_t target) { (void)c; (void)pc; wrong("a jump to", target); }
void psx_events(psx_cpu *c, uint32_t pc) { (void)c; wrong("it goes on for ever at", pc); }
uint32_t psx_mfc0(psx_cpu *c, int reg, uint32_t pc) { (void)pc; return c->cop0[reg]; }
void psx_mtc0(psx_cpu *c, int reg, uint32_t value, uint32_t pc) { (void)pc; c->cop0[reg] = value; }
void psx_rfe(psx_cpu *c, uint32_t pc) { (void)c; (void)pc; }
void psx_stop(psx_stop_kind kind, uint32_t pc, const char *fmt, ...) { (void)kind; (void)fmt; wrong("a stop at", pc); }
void psx_trace_event(uint32_t pc, const char *fmt, ...) { (void)pc; (void)fmt; }
void psx_overlay_is_loaded(const char *name) { (void)name; }    /* The memory that a call was captured with has its overlay. */
uint32_t psx_function_owner(uint32_t address) { return address; }

/* The scratchpad, and the first 64 KB, which are the BIOS's: a game that follows a pointer that is 0 reads there, and
 * nothing happens to it. */
static uint8_t *off_the_path(uint32_t a, int size, const char *what) {
    if ((a & 0x1FFFFC00u) == 0x1F800000u && !(a & (uint32_t)(size - 1))) return psx_scratchpad + (a & 0x3FFu);
    if ((a & 0x1FFFFFFFu) >= PSX_KERNEL_END || a & (uint32_t)(size - 1) || (who == THEIRS && !plain_trial)) wrong(what, a);
    return psx_ram + (a & 0xFFFFu);
}
uint32_t psx_read_slow(psx_cpu *c, uint32_t a, int size, uint32_t pc) {
    (void)c;
    uint32_t v = 0;
    const uint8_t *from = off_the_path(a, size, "a read from");
    if (psx_spying && from >= psx_scratchpad && from < psx_scratchpad + PSX_SCRATCH_SIZE) psx_spy_read(a, 4 * SPY_RAM_WORDS + (a & 0x3FFu), size, pc);
    memcpy(&v, from, (size_t)size);
    return v;
}
void psx_write_slow(psx_cpu *c, uint32_t a, uint32_t value, int size, uint32_t pc) {
    (void)pc;
    uint8_t *to = off_the_path(a, size, "a write to");
    if (psx_spying) psx_spy_write(c, 0x80000000u, (a & 0x1FFFFC00u) == 0x1F800000u ? 4 * SPY_RAM_WORDS + (a & 0x3FFu) : (uint32_t)(to - psx_ram), size);
    memcpy(to, &value, (size_t)size);
}

static volatile sig_atomic_t ticks;
static void on_signal(int number, siginfo_t *info, void *context) {
    (void)context;
    if (number == SIGSEGV && who == OURS && open_page(info->si_addr)) return;
    if (number == SIGPROF) {
        if (who == IDLE || ++ticks < 10) return;
        leave(CRASHED, "it goes on for ever", 0);
    }
    if (who == IDLE) { signal(number, SIG_DFL); raise(number); return; }
    leave(CRASHED, number == SIGFPE ? "a division by 0" : "an access to memory that is not the game's", 0);
}

/* ---- one trial -------------------------------------------------------------------------------------------------------------------------- */
static psx_cpu cpu;

static void start_registers(void) {
    memset(&cpu, 0, sizeof cpu);
    for (unsigned i = 0; i < 32; i++) cpu.r[i] = registers[i];
    for (unsigned i = 0; i < 4; i++) cpu.r[4 + i] = changed(ARGUMENT + 4 + i, wished_arguments >> i & 1 ? wished_argument[i] : registers[4 + i]);
    cpu.hi = registers[32];
    cpu.lo = registers[33];
    memcpy(cpu.gte_data, registers + 34, sizeof cpu.gte_data);
    memcpy(cpu.gte_ctrl, registers + 66, sizeof cpu.gte_ctrl);
    stretch_next = 0;
    ticks = 0;
}

static void put_back_theirs(void) {
    for (uint32_t i = 0; i < touched.count; i++) *live(touched.at[i].word) = *kept(touched.at[i].word);
}
static void put_back_all(void) {
    while (undo.count) {
        pair p = undo.at[--undo.count];
        *kept(p.word) = *live(p.word) = p.value;
    }
}

static uint32_t end_result, end_data[32];

/* What a function is given, by its code and by its prototype: it may only hand something on, through a pointer. */
static unsigned takes_of(unsigned which) {
    const port_shape *s = shape_at(spy_functions[which].address, spy_functions[which].module);
    return spy_shapes[which].takes | (s ? (1u << s->count) - 1u : 0);
}

/* Is its result anybody's business? What calls through pointers read is not known one by one, so there the prototype counts. */
static int gives_result(unsigned which) {
    const port_shape *s = shape_at(spy_functions[which].address, spy_functions[which].module);
    return s ? s->gives : spy_shapes[which].gives != 0;
}

static int run_theirs(psx_func original, unsigned which) {
    trial_mark++;
    stretch_mark++;
    seen_mark++;
    depth = 0;
    in_gone = is_gone(spy_functions[which].address);
    touched.count = wrote.count = 0;
    stretch_start = bound_count = block_count = cut_at = gave_up = since = 0;
    pointed_count = 4;
    stack_low = word_at(registers[29]);
    stack_top = stack_low + spy_shapes[which].stacked / 4;
    plain_trial = !now->count && !wish_count && registers != made_up_registers;
    prepare(&stretches[0], 0, 1);
    start_registers();
    typed_count = 0;
    const port_shape *types = shape_at(spy_functions[which].address, spy_functions[which].module);
    for (unsigned i = 0; types && i < types->count && i < 4; i++) meet(cpu.r[4 + i], types->types[i]);
    for (unsigned i = 0, takes = takes_of(which); i < 4; i++) if (takes >> i & 1) add_spot(ARGUMENT + 4 + i, 0, 4, 0, cpu.r[4 + i], spy_shapes[which].addresses >> i & 1);
    psx_next_event = 4000000;
    who = THEIRS;
    psx_spying = 1;
    int code = sigsetjmp(out_of_it, 1);
    if (!code) {
        original(&cpu);
        code = DONE;
        bound *b = &bounds[bound_count++];
        b->kind = SPY_END;
        b->which = 0;
        b->first = stretch_start;
        b->count = wrote.count - stretch_start;
        for (uint32_t i = stretch_start; i < wrote.count; i++) wrote.at[i].value = *live(wrote.at[i].word);
        end_result = cpu.r[2];
        for (int i = 0; i < 32; i++) end_data[i] = gte_read_data(&cpu, i);
        memcpy(b->control, cpu.gte_ctrl, sizeof b->control);
    }
    who = IDLE;
    psx_spying = 0;
    put_back_theirs();
    return code;
}

/* An address in the part of the stack that the call is going to use for itself, which nobody could have given it */
static int not_there_yet(uint32_t address) {
    uint32_t w = word_at(address), top = word_at(registers[29]) + 4;            /* it may keep its first four arguments there */
    return (is_pointer(address) || (address & 0x1FFFFC00u) == 0x1F800000u) && w < top && w + DEEP > top &&
           (top >= SPY_RAM_WORDS) == (w >= SPY_RAM_WORDS);
}

/* Two arguments that lead to structures which begin at different places and lie over each other */
static int half_over(unsigned which) {
    const port_shape *s = shape_at(spy_functions[which].address, spy_functions[which].module);
    uint32_t at[4], bytes[4];
    for (unsigned i = 0; s && i < s->count && i < 4; i++) {
        at[i] = changed(ARGUMENT + 4 + i, registers[4 + i]);
        bytes[i] = is_pointer(at[i]) ? s->bytes[i] & 0xFFFFu : 0;
        for (unsigned k = 0; k < i; k++)
            if (at[i] != at[k] && at[i] < at[k] + bytes[k] && at[k] < at[i] + bytes[i] &&
                (registers == made_up_registers || at[i] != registers[4 + i] || at[k] != registers[4 + k])) return 1;
    }
    return 0;
}

static int makes_no_sense(unsigned which) {
    if (plain_trial) return 0;
    if (half_over(which)) return 1;
    for (unsigned i = 0; i < now->count; i++) if (now->at[i].size == 4 && not_there_yet(now->at[i].value)) return 1;
    for (unsigned i = 0, takes = takes_of(which); i < 4; i++) if (takes >> i & 1 && not_there_yet(changed(ARGUMENT + 4 + i, registers[4 + i]))) return 1;
    for (uint32_t i = 0; registers == made_up_registers && i < stretches[0].count; i++) if (not_there_yet(stretches[0].reads[2 * i + 1])) return 1;
    return 0;                                       /* those were the arguments on the stack */
}

/* Ours, or, if it is given, the original once more, with other leftovers. 0, or -1 if the memory has to be made again. */
static int run_ours(unsigned which, psx_func original) {
    enum { TAKES_NOTHING = 1 << 30 };
    start_registers();
    found_count = 0;
    littered = original != NULL;
    if (littered) {
        litter_registers(&cpu, takes_of(which) | TAKES_NOTHING);
        for (uint32_t w = stack_low; w < word_at(registers[29]); w++) put(w, litter_word(), 1);
    }
    psx_next_event = 40000000;
    bound_next = 0;
    lock_memory(1);
    who = OURS;
    psx_spying = 1;
    int code = sigsetjmp(out_of_it, 1);
    if (!code) {
        (original ? original : port_of[which])(&cpu);
        code = DONE;
        if (bound_next >= bound_count || bounds[bound_next].kind != SPY_END) {
            const bound *b = &bounds[bound_next];
            differs("call", bound_next, bound_next < bound_count ? b->kind << 24 | b->which : 0, (uint32_t)SPY_END << 24);
        } else {
            compare_memory();
            const spy_shape *s = &spy_shapes[which];
            if (gives_result(which) && cpu.r[2] != end_result && !same_place(end_result, cpu.r[2])) differs("result", 0, end_result, cpu.r[2]);
            for (int i = 0; i < 32; i++)
                if (s->gives_gte >> i & 1 && gte_read_data(&cpu, i) != end_data[i]) differs("data", (uint32_t)i, end_data[i], gte_read_data(&cpu, i));
            compare_control(&cpu, s->gives_control);
        }
    }
    who = IDLE;
    psx_spying = littered = 0;
    if (code == DIFFERENT) follow(0, 0);
    lock_memory(0);
    if (code == CRASHED || code == NONSENSE) {
        differs("stop", 0, 0, 0);
        undo.count = 0;
        return -1;
    }
    put_back_all();
    return 0;
}

/* ---- other values ------------------------------------------------------------------------------------------------------------------------- */
static uint32_t some_value(const spy_shape *s, uint32_t v, unsigned bits) {
    uint32_t mask = bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1u;
    uint32_t constant = s->constants ? spy_constants[s->first_constant + random_below(s->constants)] : random_below(64);
    switch (random_below(16)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return mask;
    case 3: return v + 1;
    case 4: return v - 1;
    case 5: case 6: return constant;
    case 7: return constant + 1;
    case 8: return constant - 1;
    case 9: return v ^ constant;
    case 10: return v ^ 1u << random_below(bits);
    case 11: return random_below(8);
    case 12: return random_below(256);
    case 13: return 0u - v;
    case 14: return v + random_below(128) - 64;
    default: return random_word() >> random_below(bits);
    }
}

/* Numbers in a game are small, most of them not below 0, and a very large one mostly only leads out of an array. */
static uint32_t other_value(const spy_shape *s, uint32_t v, unsigned bits) {
    uint32_t value = 0;
    for (int tries = 0; tries < 8; tries++) {
        value = some_value(s, v, bits);
        int32_t is = (int32_t)(value << (32 - bits)) >> (32 - bits), was = (int32_t)(v << (32 - bits)) >> (32 - bits);
        uint32_t far = is < 0 ? 0u - (uint32_t)is : (uint32_t)is, before = was < 0 ? 0u - (uint32_t)was : (uint32_t)was;
        if ((is >= 0 || was < 0 || is == -1) && (far < 0x10000 || far <= 4 * before)) return value;
        if (far < 0x1000000 && !random_below(8)) return value;
    }
    return value;
}

static psx_func find(uint32_t address);

/* The memory an address leads to is another one for a function and for what it works on. */
static int same_sort(uint32_t a, uint32_t b) { return !find(a) == !find(b); }

typedef struct lent { const sample *from; uint32_t value; } lent;
static struct { lent *at; unsigned count, room; } *lent_of;     /* by type: the values that calls had */
static const sample *current;

/* Could something of that type be there? What was there when another call had the address may be gone, or not have been made yet.
 * Then numbers lie where the headers say that addresses are. */
static int looks_like(unsigned type, uint32_t address) {
    const port_type *t = &port_types[type];
    const uint32_t none = 0xFFFFFFFFu;
    if (!type || !t->size || !is_pointer(address) || address & 3) return 1;
    for (unsigned i = 0; i < t->count; i++) {
        const uint32_t w = word_at(address + port_fields[t->first + i].offset);
        if (w < SPY_RAM_WORDS && *live(w) && *live(w) != none && !is_pointer(*live(w))) return 0;
    }
    return 1;
}

/* Another address that leads to the same type of thing: one that the call has met itself, else one that another call had while
 * the memory was as it is now, or none */
static uint32_t another_of(unsigned type, uint32_t but) {
    if (!random_below(8)) return 0;
    for (int tries = 0; tries < 24 && typed_count; tries++) {
        unsigned i = random_below(typed_count);
        if (typed[i].type == type && typed[i].address != but) return typed[i].address;
    }
    for (int tries = 0; tries < 60 && lent_of[type].count; tries++) {
        const lent *l = &lent_of[type].at[random_below(lent_of[type].count)];
        if (l->from->from == current->from && l->from->words[4] == current->words[4] && l->value != but && looks_like(type, l->value)) return l->value;
    }
    return 0;
}

/* Does the header say what this argument can be? */
static int is_limited(const port_shape *s, unsigned argument) {
    return s && argument < s->count && (s->least[argument] || s->most[argument]);
}

/* And what this place in memory can be? The place is one with a name, or a field of something that the call has met. */
typedef struct range { int known; int32_t least, most; } range;

static range range_in(unsigned type, uint32_t offset, unsigned size) {
    for (unsigned i = 0; i < port_limit_count; i++) {
        const port_limit *l = &port_limits[i];
        if (l->type == type && l->offset == offset && l->size == size) return (range){1, l->least, l->most};
    }
    return (range){0};
}

static range range_of(const spot *c) {
    range found = {0};
    if (c->word >= SPY_WORDS) return c->word >= RESULT && c->part ? (range){1, 0, 0x7FFF} : found;      /* a random number */
    const uint32_t address = address_of(c->word) + c->part;
    const unsigned module = module_now && address - recomp_overlays[module_now - 1]->base < recomp_overlays[module_now - 1]->size ? module_now : 0;
    for (unsigned i = 0; i < port_range_count; i++) {
        const port_range *r = &port_ranges[i];
        if (r->module == module && r->step == c->size && address - r->address < r->step * r->count) return (range){1, r->least, r->most};
    }
    for (unsigned i = 0; i < typed_count && !found.known; i++)
        if (address - typed[i].address < port_types[typed[i].type].size) found = range_in(typed[i].type, address - typed[i].address, c->size);
    const port_datum *d = found.known ? NULL : datum_at(address);
    return d && d->type ? range_in(d->type, (address - d->address) % d->step, c->size) : found;
}

static int change_something(plan *p, const spy_shape *s, const port_shape *types) {
    if (!spot_count) return 0;
    uint32_t n = random_below(20), at = n < 10 ? random_below(spot_count) : n < 16 && spot_count > 48 ? spot_count - 1 - random_below(48)
               : random_below(spot_count < 24 ? spot_count : 24);
    spot c = spots[at];
    c.value >>= c.word < SPY_WORDS ? 8 * c.part : 0;
    if (c.size == 1) c.value &= 0xFF;
    if (c.size == 2) c.value &= 0xFFFF;
    unsigned same = 0;
    while (same < p->count && !(p->at[same].word == c.word && p->at[same].stretch == c.stretch && p->at[same].size == c.size &&
                                p->at[same].part == c.part)) same++;
    if (same < p->count) c.value = p->at[same].value;
    unsigned argument = c.word >= ARGUMENT + 4 && c.word < ARGUMENT + 8 ? c.word - ARGUMENT - 4 : 99;
    unsigned type = types && argument < types->count ? types->types[argument] : 0;
    int limited = is_limited(types, argument);
    if (c.size == 4 && !limited && (type || c.address || is_pointer(c.value))) {    /* none, or another one it knows */
        uint32_t other = 0;
        if (type || c.leads) other = another_of(type ? type : c.leads, c.value);
        else if (c.field || find(c.value)) {                    /* one that is in the same field somewhere else */
            for (int tries = 24; tries && !other; tries--) {
                const spot *o = &spots[random_below(spot_count)];
                if (o->field == c.field && o->size == 4 && o->value != c.value && is_pointer(o->value)) other = o->value;
            }
            if (!other && random_below(4)) return 0;
        } else for (int tries = random_below(4) ? 24 : 0; tries && !other; tries--) {
            const spot *o = &spots[random_below(spot_count)];
            if (o->size == 4 && is_pointer(o->value) && o->value != c.value &&
                (c.word >= SPY_WORDS || o->value != address_of(c.word)) && (!is_pointer(c.value) || same_sort(o->value, c.value))) other = o->value;
        }
        c.value = other;
    } else if (c.size == 4 && c.value >> 16 && c.value >> 16 != 0xFFFF && !random_below(2)) {           /* two halves, perhaps */
        unsigned half = random_below(2) * 16;
        c.value = (c.value & ~(0xFFFFu << half)) | (other_value(s, c.value >> half & 0xFFFFu, 16) & 0xFFFFu) << half;
    } else {
        c.value = other_value(s, c.size == 4 ? c.value : c.size == 2 && random_below(2) ? (uint32_t)(int16_t)c.value : c.value, 8u * c.size);
        if (c.size == 1) c.value &= 0xFF;
        if (c.size == 2) c.value &= 0xFFFF;
    }
    if (limited && ((int32_t)c.value < types->least[argument] || (int32_t)c.value > types->most[argument]))
        c.value = (uint32_t)types->least[argument] + random_below((uint32_t)(types->most[argument] - types->least[argument]) + 1u);
    const range r = range_of(&c);
    const int32_t whole = c.size == 1 ? (r.least < 0 ? (int8_t)c.value : (uint8_t)c.value)
                        : c.size == 2 ? (r.least < 0 ? (int16_t)c.value : (uint16_t)c.value) : (int32_t)c.value;
    if (r.known && (whole < r.least || whole > r.most)) c.value = (uint32_t)r.least + random_below((uint32_t)(r.most - r.least) + 1u);
    if (same < p->count) p->at[same] = c;
    else if (p->count == MOST_CHANGES) p->at[random_below(MOST_CHANGES)] = c;
    else p->at[p->count++] = c;
    return 1;
}

/* ---- captured calls by function, and what others were called with --------------------------------------------------------------------- */
static sample *samples;
static unsigned *first_sample, *sample_count, sample_total;
static uint32_t highest_stack;                      /* where the main program's stack is nearly empty */

static unsigned number_of(uint32_t address, unsigned module) {
    unsigned lo = 0, hi = spy_function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        const spy_function *f = &spy_functions[mid];
        if (f->module < module || (f->module == module && f->address < address)) lo = mid + 1; else hi = mid;
    }
    return lo < spy_function_count && spy_functions[lo].address == address && spy_functions[lo].module == module ? lo : UINT32_MAX;
}

static void sort_samples(void) {
    first_sample = calloc(spy_function_count + 1, sizeof *first_sample);
    sample_count = calloc(spy_function_count + 1, sizeof *sample_count);
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned f = 0; f < file_count; f++)
            for (size_t i = 0; i + 2 < files[f].call_words; i += 2 + files[f].calls[i + 1]) {
                const uint32_t *w = files[f].calls + i;
                if (w[0] != SPY_MAGIC || w[4] >= files[f].image_count) {
                    fprintf(stderr, "check: a damaged file of calls\n");
                    exit(65);
                }
                unsigned which = number_of(w[2], w[3]);
                if (which == UINT32_MAX) continue;                      /* none of the game's own any more */
                if (!pass) {
                    sample_count[which]++;
                    sample_total++;
                    if (is_pointer(w[SPY_HEAD + 29]) && w[SPY_HEAD + 29] > highest_stack) highest_stack = w[SPY_HEAD + 29];
                    continue;
                }
                samples[first_sample[which] + sample_count[which]++] = (sample){w, &files[f]};
            }
        if (!pass) {
            samples = calloc(sample_total + 1, sizeof *samples);
            for (unsigned i = 0, n = 0; i < spy_function_count; i++) { first_sample[i] = n; n += sample_count[i]; sample_count[i] = 0; }
        }
    }
}

static void lend(unsigned type, const sample *from, uint32_t value) {
    if (!type || !is_pointer(value)) return;
    if (lent_of[type].count == lent_of[type].room) {
        lent_of[type].room = lent_of[type].room ? 2 * lent_of[type].room : 64;
        lent_of[type].at = realloc(lent_of[type].at, lent_of[type].room * sizeof(lent));
        if (!lent_of[type].at) abort();
    }
    lent_of[type].at[lent_of[type].count++] = (lent){from, value};
}

static void collect_lent(void) {
    lent_of = calloc(port_type_count + 1u, sizeof *lent_of);
    for (unsigned which = 0; which < spy_function_count; which++) {
        const port_shape *s = shape_at(spy_functions[which].address, spy_functions[which].module);
        if (!s) continue;
        for (unsigned n = 0; n < sample_count[which]; n++) {
            const sample *from = &samples[first_sample[which] + n];
            const uint32_t *r = from->words + SPY_HEAD;
            for (unsigned i = 0; i < s->count && i < 4; i++) lend(s->types[i], from, r[4 + i]);
            if (s->returns) {
                take_apart(from->words);
                if (stretch_count && stretches[stretch_count - 1].bound[0] == SPY_END)
                    lend(s->returns, from, stretches[stretch_count - 1].bound[7 + SPY_STACKED]);
            }
        }
    }
}

/* The calls whose memory has this overlay */
static unsigned *with_module, with_module_count;
static int has_module(const sample *s, unsigned module) { return !module || module_of(s->from, s->words[4]) == module; }
static void find_module(unsigned module) {
    static unsigned had;
    if (had == module) return;
    had = module;
    if (!with_module) with_module = calloc(sample_total + 1, sizeof *with_module);
    with_module_count = 0;
    const corpus *file = NULL;
    uint32_t image = 0;
    for (unsigned i = 0, fits = 0; i < sample_total && module; i++) {
        if (samples[i].from != file || samples[i].words[4] != image || !i) fits = (unsigned)has_module(&samples[i], module);
        file = samples[i].from;
        image = samples[i].words[4];
        if (fits) with_module[with_module_count++] = i;
    }
}

/* A call that no run made: the memory and registers of another one, with arguments that calls had there. It gets the stack of
 * the main program: that of a process may be only as large as that process needs it. */
static sample borrow(unsigned which) {
    const port_shape *s = shape_at(spy_functions[which].address, spy_functions[which].module);
    const unsigned module = spy_functions[which].module;
    find_module(module);
    const sample *base = &samples[with_module_count ? with_module[random_below(with_module_count)] : random_below(sample_total)];
    for (unsigned i = 0, n = 0; s && i < s->count; i++) {
        if (!lent_of[s->types[i]].count || random_below(++n)) continue;
        const sample *other = lent_of[s->types[i]].at[random_below(lent_of[s->types[i]].count)].from;
        if (!with_module_count || has_module(other, module)) base = other;
    }
    memcpy(made_up, base->words, (SPY_HEAD + SPY_REGISTERS) * 4);
    made_up[2] = spy_functions[which].address;
    made_up[3] = spy_functions[which].module;
    uint32_t *r = made_up + SPY_HEAD, *p = r + SPY_REGISTERS, *count = p++;
    unsigned takes = takes_of(which);
    *count = 0;
    r[29] = highest_stack - 64;                     /* room for arguments, even if it was at the very end of the memory */
    for (unsigned i = 0; i < 12; i++) {
        if (!(takes >> i & 1)) continue;
        unsigned type = s && i < s->count ? s->types[i] : 0;
        uint32_t value;
        if (type && lent_of[type].count) {
            const lent *l = NULL;
            int fits = 0;                           /* from the same memory, and nothing that another argument leads to already */
            for (int tries = 0; tries < 60 && !fits; tries++) {
                l = &lent_of[type].at[random_below(lent_of[type].count)];
                fits = l->from->from == base->from && l->from->words[4] == base->words[4];
                for (unsigned k = 0; k < i && k < 4 && tries < 50; k++) if ((takes >> k & 1) && r[4 + k] == l->value) fits = 0;
            }
            value = l->value;
        } else if (type || spy_shapes[which].addresses >> i & 1) {
            value = 0;
            for (int tries = 0; tries < 40 && !is_pointer(value); tries++) value = samples[random_below(sample_total)].words[SPY_HEAD + 4 + random_below(4)];
        } else {
            value = other_value(&spy_shapes[which], random_below(16), 32);
        }
        if (is_limited(s, i) && ((int32_t)value < s->least[i] || (int32_t)value > s->most[i]))
            value = (uint32_t)s->least[i] + random_below((uint32_t)(s->most[i] - s->least[i]) + 1u);
        if (i < 4) r[4 + i] = value;
        else { *p++ = word_at(r[29] + 4 * i) | 4u << 26; *p++ = value; ++*count; }
    }
    memset(p, 0, SPY_BOUND * 4);
    p[0] = SPY_END;
    made_up[1] = (uint32_t)(p + SPY_BOUND - made_up) - 2;
    return (sample){made_up, base->from};
}

static void load_sample(const sample *s) {
    load_image(s->from, s->words[4]);
    undo.count = 0;
    /* The image is a little older than the call. What never changes is seen to at once, wherever the call reads it: in a trial
     * the function may ask for it sooner. */
    for (unsigned i = stretch_count; i--;)
        for (uint32_t k = 0; k < stretches[i].count; k++) {
            uint32_t w = stretches[i].reads[2 * k] & 0xFFFFFFu;
            if (port_never_changes(address_of(w))) *kept(w) = *live(w) = stretches[i].reads[2 * k + 1];
        }
}

static void begin_sample(const sample *s) {
    current = s;
    take_apart(s->words);
    load_sample(s);
}

/* ---- trials ------------------------------------------------------------------------------------------------------------------------------- */
static uint8_t covered[0x200000 / 4];
static unsigned cover(void) {
    unsigned fresh = 0;
    for (uint32_t i = 0; i < block_count; i++)
        if (!covered[blocks_now[i]]) { covered[blocks_now[i]] = 1; fresh++; }
    return fresh;
}

static psx_func original_of(unsigned which) {
    const spy_function *f = &spy_functions[which];
    if (!f->module) {
        for (unsigned i = 0; i < recomp_function_count; i++)
            if (recomp_functions[i].address == f->address) return recomp_functions[i].func;
        return NULL;
    }
    const psx_overlay *o = recomp_overlays[f->module - 1];
    for (unsigned i = 0; i < o->function_count; i++)
        if (o->functions[i].address == f->address) return o->functions[i].func;
    return NULL;
}

static void show_failure(psx_func original, unsigned which, const sample *s, const plan *p) {
    printf("I %u %u", current_sample, s->words[5]);
    for (unsigned i = 4; i < 8; i++) printf(" %08x", changed(ARGUMENT + i, registers[i]));
    printf("\n");
    for (unsigned i = 0; i < p->count; i++)
        printf("M %u %08x %u %u %08x\n", p->at[i].stretch, p->at[i].word < SPY_WORDS ? address_of(p->at[i].word) : p->at[i].word,
               p->at[i].size, p->at[i].part, p->at[i].value);
    keep_path = 1;
    path_count = 0;
    int code = run_theirs(original, which);
    keep_path = 0;
    (void)code;
    put_back_all();
    printf("P");
    for (uint32_t i = 0; i < path_count; i++) printf(" %08x", path[i]);
    printf("\n");
}

static uint32_t leftovers[8];                       /* words that the original makes of them */
static unsigned leftover_count;

static int is_memory(const difference *d) { return !strcmp(d->what, "memory") || !strcmp(d->what, "untouched"); }

/* Of what was found, only that stays which the original does not make of leftovers. What it makes of them may be the same by
 * chance, if it only asks whether they are larger than something: so it gets others several times. 1 if it even goes another
 * way with others. */
static int without_leftovers(psx_func original, unsigned which, const sample *from) {
    int goes_by_them = 0;
    static difference ours[MOST_FOUND];
    static char ours_stopped[sizeof why];
    unsigned count = found_count;
    memcpy(ours, found, count * sizeof *ours);
    memcpy(ours_stopped, why, sizeof why);
    for (litter_time = 0; litter_time < LITTER_TIMES && count; litter_time++) {
        prepare(&stretches[0], 0, 1);
        if (run_ours(which, original)) load_sample(from);
        unsigned k = 0;
        int other_way = 0;
        for (unsigned i = 0; i < found_count; i++) other_way |= !strcmp(found[i].what, "call") || !strcmp(found[i].what, "stop");
        goes_by_them |= other_way;
        for (unsigned i = 0; i < count && !other_way; i++) {
            const difference d = ours[i];
            unsigned e = 0;
            while (e < found_count && !(found[e].at == d.at && found[e].place == d.place &&
                                        (is_memory(&d) ? is_memory(&found[e]) : !strcmp(d.what, found[e].what)))) e++;
            if (e == found_count) { ours[k++] = d; continue; }
            if (!is_memory(&d)) continue;
            unsigned l = 0;
            while (l < leftover_count && leftovers[l] != d.place) l++;
            if (l == leftover_count && l < sizeof leftovers / sizeof leftovers[0]) leftovers[leftover_count++] = d.place;
        }
        count = k;
    }
    memcpy(found, ours, count * sizeof *ours);
    found_count = count;
    memcpy(why, ours_stopped, sizeof why);
    return goes_by_them;
}

/* Is there a difference with these changes? What is found stays noted. */
static int differs_with(psx_func original, unsigned which, const sample *from, const plan *p) {
    now = p;
    found_count = 0;
    plain_trial = !p->count && !wish_count && registers != made_up_registers;
    if (makes_no_sense(which)) return 0;
    if (run_theirs(original, which) != DONE) { put_back_all(); return 0; }
    if (run_ours(which, NULL)) load_sample(from);
    if (found_count) without_leftovers(original, which, from);
    return found_count != 0;
}

/* Leaves out every change that the difference does not need. */
static void only_needed(psx_func original, unsigned which, const sample *from, plan *p) {
    for (unsigned i = 0; i < p->count;) {
        plan fewer = *p;
        memmove(&fewer.at[i], &fewer.at[i + 1], (fewer.count - i - 1) * sizeof fewer.at[0]);
        fewer.count--;
        if (differs_with(original, which, from, &fewer)) *p = fewer; else i++;
    }
    now = p;
    plain_trial = !p->count && !wish_count && registers != made_up_registers;
}

/* An address that a change has set to one that the call has met somewhere else: two characters with the same body, say. What
 * then comes out depends on the order in which things are written, and the game never gets there. */
static int joins_two(const plan *p) {
    for (unsigned i = 0; i < p->count; i++) {
        const spot *c = &p->at[i];
        if (c->size != 4 || !is_pointer(c->value)) continue;
        for (unsigned k = 0; k < spot_count; k++) if (spots[k].size == 4 && spots[k].value == c->value && spots[k].word != c->word) return 1;
    }
    return 0;
}

static void show_found(void) {
    for (unsigned i = 0; i < found_count; i++, differences++) {
        const difference *d = &found[i];
        if (differences >= MOST_SHOWN) continue;
        if (!strcmp(d->what, "stop")) printf("X %u %lu %u %s\n", current_sample, current_trial, d->at, why);
        else printf("D %u %lu %u %s %08x %08x %08x\n", current_sample, current_trial, d->at, d->what, d->place, d->theirs, d->mine);
    }
}

/* The memory that goes with a captured call is a little older than that. If most of what the call found was not there yet, as
 * when a level has just been loaded, what it did not look at is not there either: then it only shows itself, and nothing can be
 * made of it. */
static int is_from_before(void) {
    enum { ENOUGH = 24 };
    uint32_t others = 0, all = 0;
    for (unsigned n = 0; n < stretch_count; n++)
        for (uint32_t i = 0; i < stretches[n].count; i++) {
            const uint32_t w = stretches[n].reads[2 * i] & 0xFFFFFFu;
            if (is_stack(w) || w >= SPY_WORDS) continue;
            uint32_t then;
            memcpy(&then, image_now + 4 * (size_t)w, sizeof then);
            all++;
            others += then != stretches[n].reads[2 * i + 1];
        }
    return all >= ENOUGH && others > all / 2;
}

static void check_function(unsigned which, unsigned long trials) {
    const spy_shape *s = &spy_shapes[which];
    psx_func original = original_of(which);
    unsigned count = sample_count[which], borrowed = !trials || only_captured ? 0 : count >= 12 ? 6 : 30, strange = 0;
    unsigned long compared = 0, senseless = 0, from_runs = 0, joined = 0, by_chance = 0;
    static plan seeds[SEEDS];
    const port_shape *types = shape_at(spy_functions[which].address, spy_functions[which].module);
    memset(covered, 0, sizeof covered);
    differences = leftover_count = 0;
    chance = (seed * 2654435761u ^ spy_functions[which].address * 40503u ^ spy_functions[which].module) | 1u;      /* not what others left */
    short_addresses = 0;
    for (unsigned i = 0; i < s->constants; i++) short_addresses |= spy_constants[s->first_constant + i] == 0xFF0000u;
    if (!port_of[which] || !original) { printf("N %u\n", which); return; }
    for (unsigned n = 0; n < count + borrowed && differences < MOST_SHOWN; n++) {
        unsigned seed_count = 1;
        sample from = {0};
        seeds[0] = nothing;
        current_sample = n;
        lenient = 0;
        forget_spots();
        if (n < count) {
            from = samples[first_sample[which] + n];
            begin_sample(&from);
        } else {                                            /* one that makes sense to the original */
            enum { STILL_CHOOSY = 40 };                     /* one in which it finds a fault at once is only better than none */
            int tries = 0;
            now = &nothing;
            for (int code = 0; code != DONE && tries < 60; tries++) {
                if (code) put_back_all();
                forget_spots();
                lenient = tries >= STILL_CHOOSY;
                from = borrow(which);
                begin_sample(&from);
                int all_there = 1;
                for (unsigned i = 0; types && i < types->count && i < 4; i++) all_there &= looks_like(types->types[i], registers[4 + i]);
                if (!all_there && tries < STILL_CHOOSY) { code = NONSENSE; continue; }
                code = run_theirs(original, which);
                put_back_all();
                if (code == DONE && gave_up && tries < STILL_CHOOSY) code = NONSENSE;
                if (code == DONE) break;
            }
            if (tries == 60) {
                if (!compared && n == count + borrowed - 1) printf("W %u %s\n", which, why);
                continue;
            }
        }
        const unsigned long share = !trials || (n < count && is_from_before()) ? 0 : trials / (count + borrowed) + 1;
        for (unsigned long t = 0; t <= share && differences < MOST_SHOWN; t++) {
            plan p = seeds[t ? random_below(seed_count) : 0];
            if (t) for (unsigned k = 1 + random_below(3); k--;) change_something(&p, s, types);
            if (t && !p.count) { if (spot_count) continue; break; }
            now = &p;
            current_trial = t;
            plain_trial = !p.count && !wish_count && registers != made_up_registers;
            if (makes_no_sense(which)) { senseless++; continue; }
            int code = run_theirs(original, which);
            if (code != DONE) {
                senseless++;
                put_back_all();
                if (!t && n < count) { strange++; printf("O %u %u %s\n", which, n, why); break; }
                continue;
            }
            if (cover() && t) seeds[seed_count < SEEDS ? seed_count++ : 1 + random_below(SEEDS - 1)] = p;
            if (run_ours(which, NULL)) load_sample(&from);
            compared++;
            if (!t && n < count) from_runs++;
            /* In a state that is made up, where the original's way depends on leftovers, there is nothing to go by. */
            if (found_count && without_leftovers(original, which, &from) && found_count && (p.count || n >= count)) { by_chance++; continue; }
            if (found_count && p.count) {
                only_needed(original, which, &from, &p);
                if (joins_two(&p)) { joined++; continue; }
                differs_with(original, which, &from, &p);
            }
            if (found_count) {
                show_found();
                show_failure(original, which, &from, &p);
            }
        }
    }
    printf("F %u %u %lu %lu %lu %u %u\n", which, count, from_runs, compared, senseless, strange, differences);
    if (joined || by_chance) printf("J %u %lu %lu\n", which, joined, by_chance);
    if (leftover_count) {
        printf("L %u", which);
        for (unsigned i = 0; i < leftover_count; i++) printf(" %08x", leftovers[i]);
        printf("\n");
    }
    printf("C %u", which);
    for (uint32_t i = word_at(s->low); i < word_at(s->high); i++)
        if (covered[i]) printf(" %x", 4 * i);
    printf("\n");
    fflush(stdout);
}

/* ---- keeping the calls that show the most ----------------------------------------------------------------------------------------------------- */
static struct { uint64_t hash; uint32_t page; } page_slots[1 << 20];
static uint32_t pages_out;
static uint32_t page_out(const uint8_t *page, FILE *to) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < SPY_PAGE; i += 8) {
        uint64_t v;
        memcpy(&v, page + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    if (!h) h = 1;
    uint32_t i = (uint32_t)h & ((1u << 20) - 1);
    while (page_slots[i].hash && page_slots[i].hash != h) i = (i + 1) & ((1u << 20) - 1);
    if (!page_slots[i].hash) {
        page_slots[i].hash = h;
        page_slots[i].page = pages_out++;
        fwrite(page, SPY_PAGE, 1, to);
    }
    return page_slots[i].page;
}

static void distill(const char *out) {
    enum { FEW = 8, MANY = 60 };
    char name[4096];
    FILE *to[3];
    static const char *const kinds[3] = {"calls", "images", "pages"};
    for (int i = 0; i < 3; i++) {
        snprintf(name, sizeof name, "%s.%s", out, kinds[i]);
        to[i] = fopen(name, "wb");
        if (!to[i]) { perror(name); exit(64); }
    }
    uint32_t *image_at[64], images = 0;
    for (unsigned f = 0; f < file_count; f++) {
        image_at[f] = malloc(4 * (files[f].image_count + 1u));
        memset(image_at[f], 0xFF, 4 * (files[f].image_count + 1u));
    }
    unsigned long kept_calls = 0, strange = 0, all = 0, called = 0;
    now = &nothing;
    for (unsigned which = 0; which < spy_function_count; which++) {
        psx_func original = original_of(which);
        unsigned have = 0, odd = 0, count = sample_count[which];
        if (!original || !count) continue;
        called++;
        memset(covered, 0, sizeof covered);
        for (unsigned k = 0; k < count && have < MANY; k++) {
            unsigned n = count % 7919 ? (unsigned)(k * 7919ull % count) : k;    /* not in the order of the runs */
            const sample *s = &samples[first_sample[which] + n];
            begin_sample(s);
            forget_spots();
            all++;
            int code = run_theirs(original, which);
            /* It has to go the way it went then, or what it got from outside is not all there. */
            int cut = stretches[stretch_count - 1].bound[0] == SPY_CUT, same = code == DONE;
            if (same && bound_count < MOST_BOUNDS) same = bound_count == stretch_count - (unsigned)cut;
            for (unsigned i = 0; same && i < bound_count && i < stretch_count; i++)
                same = is_bound(stretches[i].bound, bounds[i].kind, bounds[i].which);
            put_back_all();
            if (!same) {
                if (!odd++) printf("S %u %u %d %s %u %u\n", which, n, code, code == DONE ? "another way" : why, bound_count, stretch_count);
                strange++;
                continue;
            }
            if (!cover() && have >= FEW) continue;
            have++;
            kept_calls++;
            uint32_t *number = &image_at[s->from - files][s->words[4]];
            if (*number == 0xFFFFFFFFu) {
                *number = images++;
                const uint32_t *pages = (const uint32_t *)(const void *)(s->from->images + (size_t)s->words[4] * IMAGE_BYTES);
                for (unsigned p = 0; p < SPY_PAGES; p++) {
                    uint32_t page = page_out(s->from->pages + (size_t)pages[p] * SPY_PAGE, to[2]);
                    fwrite(&page, 4, 1, to[1]);
                }
                fwrite(pages + SPY_PAGES, PSX_SCRATCH_SIZE, 1, to[1]);
            }
            fwrite(s->words, 4, 4, to[0]);
            fwrite(number, 4, 1, to[0]);
            fwrite(s->words + 5, 4, s->words[1] - 3, to[0]);
        }
    }
    for (int i = 0; i < 3; i++) if (fclose(to[i])) { perror(out); exit(74); }
    printf("%lu calls of %lu functions kept; of %lu tried, %lu did not go the same way again; %u images, %u pages\n",
           kept_calls, called, all, strange, images, pages_out);
}

int main(int argc, char **argv) {
    unsigned long trials = 600;
    const char *out = NULL;
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (argv[i][1] == 'n') trials = strtoul(argv[i + 1], NULL, 10);
        else if (argv[i][1] == 's') seed = (uint32_t)strtoul(argv[i + 1], NULL, 10);
        else if (argv[i][1] == 'd') out = argv[i + 1];
        else if (argv[i][1] == 'w' && wish_count < sizeof wishes / sizeof wishes[0]) wishes[wish_count++] = argv[i + 1];
        else if (argv[i][1] == 'o') only_captured = atoi(argv[i + 1]);
        else if (argv[i][1] == 'u' && usual_count < sizeof usual / sizeof usual[0]) usual[usual_count++] = argv[i + 1];
    }
    if (i == argc) { fprintf(stderr, "check: which file of calls?\n"); return 64; }
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    port_cpu = &cpu;
    stack_t alternative = {.ss_sp = malloc(1 << 16), .ss_size = 1 << 16};
    sigaltstack(&alternative, NULL);
    struct sigaction act = {.sa_sigaction = on_signal, .sa_flags = SA_ONSTACK | SA_NODEFER | SA_SIGINFO};
    static const int caught[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGPROF};
    for (unsigned k = 0; k < sizeof caught / sizeof caught[0]; k++) sigaction(caught[k], &act, NULL);
    struct itimerval tick = {{0, 100000}, {0, 100000}};
    setitimer(ITIMER_PROF, &tick, NULL);
    port_of = calloc(spy_function_count + 1, sizeof *port_of);
    for (unsigned e = 0; e < port_entry_count; e++)
        for (unsigned k = 0; k < spy_function_count; k++)
            if (spy_functions[k].address == port_entries[e].address && spy_functions[k].module == port_entries[e].module)
                port_of[k] = port_entries[e].func;
    if (out) {
        for (; i < argc; i++) open_corpus(argv[i]);
        sort_samples();
        distill(out);
        return 0;
    }
    open_corpus(argv[i++]);
    sort_samples();
    if (!sample_total) { fprintf(stderr, "check: no calls\n"); return 65; }
    collect_lent();
    for (; i < argc; i++) check_function((unsigned)strtoul(argv[i], NULL, 10), trials);
    return 0;
}
