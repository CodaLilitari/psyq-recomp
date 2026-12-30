/* psyq-recomp runtime: calls between recompiled functions, COP0, exceptions, stopping, the trace. */
#include <ctype.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#include "devices.h"

#if defined(__GLIBC__)
#include <execinfo.h>
#endif

FILE *psx_trace;
psx_run psx_last_run;
int psx_stop_pending;

static jmp_buf stop_jump;
static int running;

/* ---- the trace -------------------------------------------------------------------------------- */
/* Every event is formatted, traced or not: a line not seen among the last few distinct lines is
 * progress, which is what the wait detectors look for. In the file, a block of up to 8 lines that
 * repeats is written twice and then counted. */
enum { RING = 32, LINE = 320, MAX_CYCLE = 8 };
static char ring[RING][LINE];
static unsigned ring_count;
static unsigned cycle_length;
static uint64_t cycle_suppressed;
static uint32_t recent[32];
static unsigned recent_next;
static uint64_t progress_generation;

void psx_note_progress(void) { progress_generation++; }
uint64_t psx_progress_generation(void) { return progress_generation; }

static const char *back(unsigned k) { return ring[(ring_count - k) % RING]; }   /* k = 1: the latest */

static void push(const char *line) {
    snprintf(ring[ring_count % RING], LINE, "%s", line);
    ring_count++;
}

static void end_cycle(void) {
    if (!cycle_length) return;
    uint64_t full = cycle_suppressed / cycle_length;
    unsigned rest = (unsigned)(cycle_suppressed % cycle_length);
    if (full)
        fprintf(psx_trace, "    ... the %u line%s above, %llu more time%s\n", cycle_length, cycle_length == 1 ? "" : "s",
                (unsigned long long)full, full == 1 ? "" : "s");
    for (unsigned k = rest; k >= 1; k--) fprintf(psx_trace, "%s\n", back(k));
    cycle_length = 0;
    cycle_suppressed = 0;
}

void psx_trace_flush(void) {
    if (!psx_trace) return;
    end_cycle();
    fflush(psx_trace);
}

static uint32_t line_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

int psx_trace_reads;

static uint32_t mix_word(uint32_t h, uint32_t v) { h = (h ^ v) * 2654435761u; return h ^ h >> 15; }

/* The same for the same line, without writing it: that took half of the time of a run that nobody traces. */
static uint32_t values_hash(uint32_t pc, const char *fmt, va_list ap) {
    uint32_t h = mix_word(mix_word(2166136261u, pc), (uint32_t)(uintptr_t)fmt);
    for (const char *f = fmt; (f = strchr(f, '%')) != NULL; f++) {
        int longs = 0;
        for (f++; *f && strchr("-+ #0123456789.lz", *f); f++) longs += *f == 'z' ? (sizeof(size_t) > 4 ? 2 : 1) : *f == 'l';
        if (*f == '%') continue;
        if (*f == 's') { h = mix_word(h, line_hash(va_arg(ap, const char *))); continue; }
        uint64_t v = longs > 1 ? va_arg(ap, unsigned long long) : longs ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
        h = mix_word(mix_word(h, (uint32_t)v), (uint32_t)(v >> 32));
        if (!*f) break;
    }
    return h;
}

static void trace_line(int write, uint32_t pc, const char *fmt, va_list ap) {
    char line[LINE];
    int written = psx_trace && write;
    if (written) {
        int n = snprintf(line, sizeof line, "%08x ", pc);
        vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    }
    uint32_t h = written ? line_hash(line) : values_hash(pc, fmt, ap);
    unsigned i;
    for (i = 0; i < sizeof recent / sizeof recent[0]; i++)
        if (recent[i] == h) break;
    if (i == sizeof recent / sizeof recent[0]) {
        recent[recent_next++ % (sizeof recent / sizeof recent[0])] = h;
        progress_generation++;
    }
    if (!written) return;
    if (cycle_length) {
        if (strcmp(line, back(cycle_length)) == 0) { push(line); cycle_suppressed++; return; }
        end_cycle();
    }
    for (unsigned p = 1; p <= MAX_CYCLE && ring_count >= 2 * p - 1; p++) {
        if (strcmp(line, back(p))) continue;
        unsigned k;
        for (k = 1; k < p; k++)
            if (strcmp(back(k), back(k + p))) break;
        if (k == p) {
            cycle_length = p;
            cycle_suppressed = 1;
            push(line);
            return;
        }
    }
    fprintf(psx_trace, "%s\n", line);
    push(line);
}

void psx_trace_event(uint32_t pc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    trace_line(1, pc, fmt, ap);
    va_end(ap);
}

void psx_trace_read_event(uint32_t pc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    trace_line(psx_trace_reads, pc, fmt, ap);
    va_end(ap);
}

/* ---- stopping --------------------------------------------------------------------------------- */
const char *psx_stop_name(psx_stop_kind kind) {
    switch (kind) {
    case PSX_STOP_NONE: return "none";
    case PSX_STOP_WAIT: return "waiting on a device";
    case PSX_STOP_SPIN: return "spinning on memory";
    case PSX_STOP_MISSING: return "not written yet";
    case PSX_STOP_ERROR: return "error";
    case PSX_STOP_EXIT: return "program ended";
    case PSX_STOP_BUDGET: return "budget used up";
    case PSX_STOP_EXEC: return "exec requested";
    }
    return "?";
}

/* The recompiled functions on the host stack, innermost first: f_XXXXXXXX names, where the
 * C library can name frames (glibc; the program linked with -rdynamic). Else what psx_name_callers finds. */
static void call_chain(char *out, size_t size) {
    out[0] = 0;
#if defined(__GLIBC__)
    void *frames[64];
    int n = backtrace(frames, 64);
    char **names = backtrace_symbols(frames, n);
    size_t used = 0;
    for (int i = 0; names && i < n && used + 40 < size; i++) {
        const char *f = strstr(names[i], "(f_");
        if (!f) continue;
        f += 3;                                   /* an overlay's functions are f_<overlay>_XXXXXXXX */
        size_t name = strcspn(f, "+)");
        if (name > 8 && f[name - 9] == '_')
            used += (size_t)snprintf(out + used, size - used, "%s%.8s (%.*s)", used ? " < " : "", f + name - 8,
                                     (int)(name - 9), f);
        else
            used += (size_t)snprintf(out + used, size - used, "%s%.8s", used ? " < " : "", f);
    }
    free(names);
#endif
    if (!out[0]) psx_name_callers(out, size);
}

void psx_stop(psx_stop_kind kind, uint32_t pc, const char *fmt, ...) {
    psx_last_run.stop = kind;
    psx_last_run.stop_pc = pc;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(psx_last_run.message, sizeof psx_last_run.message, fmt, ap);
    va_end(ap);
    call_chain(psx_last_run.chain, sizeof psx_last_run.chain);
    psx_trace_event(pc, "STOP (%s): %s", psx_stop_name(kind), psx_last_run.message);
    if (psx_last_run.chain[0]) psx_trace_event(pc, "  called from: %s", psx_last_run.chain);
    psx_trace_flush();
    if (!running) {
        fprintf(stderr, "psx_stop outside a run: %s\n", psx_last_run.message);
        abort();
    }
    if (psx_fiber_current() != psx_fiber_main()) {
        /* No longjmp across stacks: hand the recorded stop to the main fiber, whose
         * psx_fiber_switch leaves the run through psx_stop_leave. */
        psx_stop_pending = 1;
        psx_fiber_switch(psx_fiber_main());
        fprintf(stderr, "psx_stop: a stopped fiber was resumed\n");
        abort();
    }
    longjmp(stop_jump, 1);
}

void psx_stop_leave(void) {
    if (!running) abort();
    longjmp(stop_jump, 1);
}

/* Some platforms need game-specific files before any translated code runs.
 * Return a controlled startup error if the adapter rejects them. */
int psx_try_init(psx_cpu *c, void (*init)(psx_cpu *)) {
    if (running) return -1;
    psx_stop_pending = 0;
    running = 1;
    if (setjmp(stop_jump) != 0) {
        running = 0;
        psx_stop_pending = 0;
        fprintf(stderr, "Game initialization failed: %s\n", psx_last_run.message);
        return -1;
    }
    init(c);
    running = 0;
    return 0;
}

psx_stop_kind psx_run_from(psx_cpu *c, uint32_t entry) {
    memset(&psx_last_run, 0, sizeof psx_last_run);
    psx_stop_pending = 0;
    running = 1;
    if (setjmp(stop_jump) == 0) {
        psx_call(c, entry, 0);
        psx_last_run.stop = PSX_STOP_EXIT;
        psx_last_run.stop_pc = entry;
        snprintf(psx_last_run.message, sizeof psx_last_run.message, "the entry function at %08x returned", entry);
        psx_trace_event(entry, "STOP (%s): %s", psx_stop_name(PSX_STOP_EXIT), psx_last_run.message);
    }
    running = 0;
    psx_stop_pending = 0;
    psx_gpu_finish_list();
    psx_trace_flush();
    return psx_last_run.stop;
}

/* ---- functions -------------------------------------------------------------------------------- */
typedef struct slot {
    uint32_t address;
    psx_func func;
    psx_native native;
} slot;

static slot *slots;
static uint32_t slot_mask;
static uint32_t *sorted_starts;
static unsigned sorted_count;

static uint32_t hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16;
    return x;
}

static slot *find_slot(uint32_t address, int create) {
    if (!slots) {
        slot_mask = (1u << 14) - 1;
        slots = calloc(slot_mask + 1, sizeof *slots);
    }
    for (uint32_t i = hash32(address) & slot_mask;; i = (i + 1) & slot_mask) {
        if (slots[i].address == address && (slots[i].func || slots[i].native)) return &slots[i];
        if (!slots[i].func && !slots[i].native) {
            if (!create) return NULL;
            slots[i].address = address;
            return &slots[i];
        }
    }
}

static int compare_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

void psx_register_functions(const psx_function *table, unsigned count) {
    sorted_starts = realloc(sorted_starts, (sorted_count + count) * sizeof *sorted_starts);
    for (unsigned i = 0; i < count; i++) {
        find_slot(table[i].address, 1)->func = table[i].func;
        sorted_starts[sorted_count++] = table[i].address;
    }
    qsort(sorted_starts, sorted_count, sizeof *sorted_starts, compare_u32);
}

void psx_register_native(uint32_t address, psx_native native) {
    find_slot(address, 1)->native = native;
}

psx_func psx_find_function(uint32_t address) {
    slot *s = find_slot(address, 0);
    return s ? s->func : NULL;
}

uint32_t psx_function_owner(uint32_t address) {
    unsigned lo = 0, hi = sorted_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (sorted_starts[mid] <= address) lo = mid + 1; else hi = mid;
    }
    return lo ? sorted_starts[lo - 1] : 0;
}

/* ---- overlays ------------------------------------------------------------------------------- */
static const psx_overlay *const *overlay_list;
static unsigned overlay_list_count;

static const psx_code *known_code;
static unsigned known_code_count;
void psx_code_known(const psx_code *known, unsigned count) { known_code = known; known_code_count = count; }

static void nearer(psx_code *found, const void *place, psx_code code) {
    if (code.start && (uintptr_t)code.start <= (uintptr_t)place && (uintptr_t)code.start > (uintptr_t)found->start) *found = code;
}

psx_code psx_code_at(const void *place) {
    psx_code found = {0};
    for (unsigned i = 0; i < known_code_count; i++) nearer(&found, place, known_code[i]);
    for (uint32_t i = 0; slots && i <= slot_mask; i++)
        nearer(&found, place, (psx_code){(const void *)(uintptr_t)slots[i].func, slots[i].address, NULL});
    for (unsigned i = 0; i < overlay_list_count; i++)
        for (unsigned k = 0; k < overlay_list[i]->function_count; k++) {
            const psx_overlay_function *f = &overlay_list[i]->functions[k];
            nearer(&found, place, (psx_code){(const void *)(uintptr_t)f->func, f->address, NULL});
        }
    return found;
}

static const psx_overlay *overlay_in_use[16];    /* the last one seen in each region, for the trace */
static uint32_t overlay_region[16];
static unsigned overlay_regions;

/* A program with nothing recompiled in it has no samples. There the game's own C says what it has loaded, and what was loaded
 * last is what is there: up to its end, for a larger one that was there before goes on behind it. */
enum { MOST_OVERLAYS = 64 };
static unsigned overlay_loads, overlay_loaded_as[MOST_OVERLAYS];        /* 0: not yet */

void psx_register_overlays(const psx_overlay *const *overlays, unsigned count) {
    overlay_list = overlays;
    overlay_list_count = count;
    overlay_regions = 0;
    overlay_loads = 0;
    memset(overlay_loaded_as, 0, sizeof overlay_loaded_as);
}

static uint32_t ram_word(uint32_t address) {
    uint32_t v;
    memcpy(&v, psx_ram + (address & (psx_ram_mask & ~3u)), 4);
    return v;
}

static const psx_overlay_function *overlay_function(const psx_overlay *o, uint32_t address) {
    unsigned lo = 0, hi = o->function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (o->functions[mid].address < address) lo = mid + 1; else hi = mid;
    }
    return lo < o->function_count && o->functions[lo].address == address ? &o->functions[lo] : NULL;
}

/* Whether what the samples from number `first` on say of `o` is in memory. */
static int samples_match(const psx_overlay *o, unsigned first) {
    for (unsigned i = first; i < o->sample_count; i++)
        if (ram_word(o->samples[2 * i]) != o->samples[2 * i + 1]) return 0;
    return 1;
}

static int overlay_present(const psx_overlay *o) { return samples_match(o, 0); }

/* Whether `o` is there from `address` to its end. A smaller overlay leaves that much of the larger one before
 * it in memory, and may go on calling it. */
static int overlay_end_present(const psx_overlay *o, uint32_t address) {
    unsigned first = 0;
    while (first + 1 < o->sample_count && o->samples[2 * first] < address) first++;
    return samples_match(o, first);
}

/* Names on a disc are the same in capitals. */
static int same_name(const char *a, const char *b) {
    while (*a && toupper((unsigned char)*a) == toupper((unsigned char)*b)) a++, b++;
    return !*a && !*b;
}

void psx_overlay_is_loaded(const char *name) {
    for (unsigned i = 0; i < overlay_list_count && i < MOST_OVERLAYS; i++)
        if (same_name(overlay_list[i]->name, name)) overlay_loaded_as[i] = ++overlay_loads;
    psx_trace_event(0, "overlay %s loaded", name);
}

static const psx_overlay *overlay_told(uint32_t address) {
    unsigned last = 0;
    const psx_overlay *found = NULL;
    for (unsigned i = 0; i < overlay_list_count && i < MOST_OVERLAYS; i++) {
        const psx_overlay *o = overlay_list[i];
        if (o->sample_count || overlay_loaded_as[i] <= last || address - o->base >= o->size) continue;
        last = overlay_loaded_as[i];
        found = o;
    }
    return found;
}

const psx_overlay *psx_overlay_loaded(uint32_t address) {
    const psx_overlay *told = overlay_told(address);
    if (told) return told;
    for (unsigned i = 0; i < overlay_list_count; i++) {
        const psx_overlay *o = overlay_list[i];
        if (address - o->base < o->size && o->sample_count && overlay_present(o)) return o;
    }
    return NULL;
}

static psx_func overlay_lookup(uint32_t address, uint32_t pc) {
    const psx_overlay *told = overlay_told(address);
    if (told) {
        const psx_overlay_function *f = overlay_function(told, address);
        return f ? f->func : NULL;
    }
    for (unsigned i = 0; i < overlay_list_count; i++) {
        const psx_overlay *o = overlay_list[i];
        if (address - o->base >= o->size) continue;
        const psx_overlay_function *f = overlay_function(o, address);
        if (!f || ram_word(address) != f->first_word || !overlay_present(o)) continue;
        unsigned r = 0;
        while (r < overlay_regions && overlay_region[r] != o->base) r++;
        if (r == overlay_regions && r < sizeof overlay_region / sizeof overlay_region[0]) {
            overlay_region[r] = o->base;
            overlay_in_use[r] = NULL;
            overlay_regions++;
        }
        if (r < overlay_regions && overlay_in_use[r] != o) {
            overlay_in_use[r] = o;
            psx_trace_event(pc, "overlay %s in use at %08x", o->name, o->base);
        }
        return f->func;
    }
    for (unsigned i = 0; i < overlay_list_count; i++) {
        const psx_overlay *o = overlay_list[i];
        if (address - o->base >= o->size) continue;
        const psx_overlay_function *f = overlay_function(o, address);
        if (f && ram_word(address) == f->first_word && overlay_end_present(o, address)) return f->func;
    }
    return NULL;
}

void psx_call(psx_cpu *c, uint32_t target, uint32_t pc) {
    c->pc = pc;
    /* KUSEG, KSEG0 and KSEG1 name the same code; functions are registered at their KSEG0 address. */
    uint32_t physical = target & 0x1FFFFFFFu;
    slot *s = find_slot(target, 0);
    if (!s && physical < 0x00800000u) s = find_slot(0x80000000u | physical, 0);
    if (!s) s = find_slot(physical, 0);
    if (s && s->native) { s->native(c, target, pc); return; }
    if (s && s->func) { s->func(c); return; }
    if (physical < 0x00800000u) {
        psx_func f = overlay_lookup(0x80000000u | (physical & psx_ram_mask), pc);
        if (f) { f(c); return; }
    }
    psx_stop(PSX_STOP_ERROR, pc, "call to %08x, where no function is known (from %08x)", target, pc);
}

/* ---- exceptions that the recompiled code raises --------------------------------------------- */
void psx_break(psx_cpu *c, uint32_t pc, uint32_t code) {
    c->pc = pc;
    const char *why = code == 7 ? " (divide by zero check)" : code == 6 ? " (overflow check)" : "";
    psx_stop(PSX_STOP_ERROR, pc, "break %u%s in function %08x", code, why, psx_function_owner(pc));
}

int psx_overflow_wraps;
static unsigned long long overflow_count;
static uint32_t overflow_first;

void psx_overflow(psx_cpu *c, uint32_t pc) {
    c->pc = pc;
    if (!psx_overflow_wraps)
        psx_stop(PSX_STOP_ERROR, pc, "integer overflow exception in function %08x", psx_function_owner(pc));
    if (!overflow_count++) overflow_first = pc;
    psx_trace_event(pc, "integer overflow, wrapped");
}

void psx_overflow_report(FILE *out) {
    if (overflow_count)
        fprintf(out, "integer overflows wrapped: %llu, the first at %08x (function %08x)\n", overflow_count,
                overflow_first, psx_function_owner(overflow_first));
}

void psx_invalid(psx_cpu *c, uint32_t pc, const char *why) {
    c->pc = pc;
    psx_stop(PSX_STOP_ERROR, pc, "execution reached %08x: %s", pc, why);
}

void psx_bad_jump(psx_cpu *c, uint32_t pc, uint32_t target) {
    c->pc = pc;
    psx_stop(PSX_STOP_ERROR, pc, "jump to %08x, outside the code found for function %08x", target, psx_function_owner(pc));
}

/* ---- COP0 (psx-spx, "COP0 - Register Summary") -------------------------------------------- */
uint32_t psx_mfc0(psx_cpu *c, int reg, uint32_t pc) {
    uint32_t value = reg == COP0_PRID ? 0x00000002u : c->cop0[reg];
    psx_trace_event(pc, "mfc0 $%d -> %08x", reg, value);
    return value;
}

void psx_mtc0(psx_cpu *c, int reg, uint32_t value, uint32_t pc) {
    psx_trace_event(pc, "mtc0 $%d <- %08x", reg, value);
    if (reg == COP0_CAUSE) {
        c->cop0[reg] = (c->cop0[reg] & ~0x300u) | (value & 0x300u);   /* only the software interrupt bits */
        return;
    }
    if (reg == COP0_PRID || reg == COP0_BADVADDR || reg == COP0_EPC) return;
    c->cop0[reg] = value;
    if (reg == COP0_SR) {
        psx_cache_isolated = (value >> 16) & 1;
        psx_next_event = 0;            /* interrupts may have been enabled: look at once */
    }
}

void psx_rfe(psx_cpu *c, uint32_t pc) {
    uint32_t sr = c->cop0[COP0_SR];
    c->cop0[COP0_SR] = (sr & ~0x0Fu) | ((sr >> 2) & 0x0Fu);
    psx_trace_event(pc, "rfe: SR %08x -> %08x", sr, c->cop0[COP0_SR]);
}

/* SYSCALL (psx-spx, "BIOS Functions"): a0 = 1 EnterCriticalSection, 2 ExitCriticalSection, 3 ChangeThreadSubFunction. */
void psx_syscall(psx_cpu *c, uint32_t pc) {
    c->pc = pc;
    uint32_t function = c->r[4];
    uint32_t sr = c->cop0[COP0_SR];
    switch (function) {
    case 0:
        psx_trace_event(pc, "syscall NoFunction()");
        return;
    /* The BIOS clears or sets SR bits 2 and 10 inside the SYSCALL exception, where bit 2 holds the caller's
     * IEc until RFE moves it back; from the caller's side that is IEc (bit 0) and IM2 (bit 10). */
    case 1:
        c->r[2] = (sr & 0x401u) == 0x401u;
        c->cop0[COP0_SR] = sr & ~0x401u;
        psx_trace_event(pc, "syscall EnterCriticalSection() -> %u", c->r[2]);
        return;
    case 2:
        c->cop0[COP0_SR] = sr | 0x401u;
        psx_trace_event(pc, "syscall ExitCriticalSection()");
        psx_next_event = 0;            /* a pending interrupt is taken at the next check */
        return;
    default:
        psx_stop(PSX_STOP_MISSING, pc, "syscall %u (a1=%08x) is not answered yet", function, c->r[5]);
    }
}
