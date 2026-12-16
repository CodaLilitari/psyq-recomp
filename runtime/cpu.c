/* psyq-recomp runtime: calls between recompiled functions, COP0, exceptions, stopping, the trace. */
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

#if defined(__GLIBC__)
#include <execinfo.h>
#endif

uint64_t psx_loop_check_at = 1u << 22;
FILE *psx_trace;
psx_run psx_last_run;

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

void psx_trace_event(uint32_t pc, const char *fmt, ...) {
    char line[LINE];
    int n = snprintf(line, sizeof line, "%08x ", pc);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    uint32_t h = line_hash(line);
    unsigned i;
    for (i = 0; i < sizeof recent / sizeof recent[0]; i++)
        if (recent[i] == h) break;
    if (i == sizeof recent / sizeof recent[0]) {
        recent[recent_next++ % (sizeof recent / sizeof recent[0])] = h;
        progress_generation++;
    }
    if (!psx_trace) return;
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
    }
    return "?";
}

/* The recompiled functions on the host stack, innermost first: f_XXXXXXXX names, where the
 * C library can name frames (glibc; the program linked with -rdynamic). */
static void call_chain(char *out, size_t size) {
    out[0] = 0;
#if defined(__GLIBC__)
    void *frames[64];
    int n = backtrace(frames, 64);
    char **names = backtrace_symbols(frames, n);
    if (!names) return;
    size_t used = 0;
    for (int i = 0; i < n && used + 12 < size; i++) {
        const char *f = strstr(names[i], "(f_");
        if (!f) continue;
        used += (size_t)snprintf(out + used, size - used, "%s%.8s", used ? " < " : "", f + 3);
    }
    free(names);
#else
    (void)size;
#endif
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
    longjmp(stop_jump, 1);
}

psx_stop_kind psx_run_from(psx_cpu *c, uint32_t entry) {
    memset(&psx_last_run, 0, sizeof psx_last_run);
    running = 1;
    if (setjmp(stop_jump) == 0) {
        psx_call(c, entry, 0);
        psx_last_run.stop = PSX_STOP_EXIT;
        psx_last_run.stop_pc = entry;
        snprintf(psx_last_run.message, sizeof psx_last_run.message, "the entry function at %08x returned", entry);
        psx_trace_event(entry, "STOP (%s): %s", psx_stop_name(PSX_STOP_EXIT), psx_last_run.message);
    }
    running = 0;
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

void psx_call(psx_cpu *c, uint32_t target, uint32_t pc) {
    c->pc = pc;
    /* KUSEG, KSEG0 and KSEG1 name the same code; functions are registered at their KSEG0 address. */
    uint32_t physical = target & 0x1FFFFFFFu;
    slot *s = find_slot(target, 0);
    if (!s && physical < 0x00800000u) s = find_slot(0x80000000u | physical, 0);
    if (!s) s = find_slot(physical, 0);
    if (s && s->native) { s->native(c, target, pc); return; }
    if (s && s->func) { s->func(c); return; }
    psx_stop(PSX_STOP_ERROR, pc, "call to %08x, where no function is known (from %08x)", target, pc);
}

/* ---- exceptions that the recompiled code raises --------------------------------------------- */
void psx_break(psx_cpu *c, uint32_t pc, uint32_t code) {
    c->pc = pc;
    const char *why = code == 7 ? " (divide by zero check)" : code == 6 ? " (overflow check)" : "";
    psx_stop(PSX_STOP_ERROR, pc, "break %u%s in function %08x", code, why, psx_function_owner(pc));
}

void psx_overflow(psx_cpu *c, uint32_t pc) {
    c->pc = pc;
    psx_stop(PSX_STOP_ERROR, pc, "integer overflow exception in function %08x", psx_function_owner(pc));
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
    if (reg == COP0_SR) psx_cache_isolated = (value >> 16) & 1;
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
    case 1:
        c->r[2] = (sr & 0x404u) == 0x404u;
        c->cop0[COP0_SR] = sr & ~0x404u;
        psx_trace_event(pc, "syscall EnterCriticalSection() -> %u", c->r[2]);
        return;
    case 2:
        c->cop0[COP0_SR] = sr | 0x404u;
        psx_trace_event(pc, "syscall ExitCriticalSection()");
        return;
    default:
        psx_stop(PSX_STOP_MISSING, pc, "syscall %u (a1=%08x) is not answered yet", function, c->r[5]);
    }
}

/* ---- loops: wait detection without I/O -------------------------------------------------------- */
uint64_t psx_loop_budget;
static uint64_t checked_generation;
static uint32_t spin_pc;
static unsigned spin_checks;

void psx_loop_check(psx_cpu *c, uint32_t pc) {
    psx_loop_check_at = c->loops + (1u << 22);
    if (psx_loop_budget && c->loops >= psx_loop_budget)
        psx_stop(PSX_STOP_BUDGET, pc, "%llu backward branches", (unsigned long long)c->loops);
    spin_pc = pc;
    if (progress_generation != checked_generation) {
        checked_generation = progress_generation;
        spin_checks = 0;
        return;
    }
    if (++spin_checks >= 8) {
        spin_checks = 0;
        psx_stop(PSX_STOP_SPIN, pc, "about %u million backward branches with nothing new: no new I/O access, BIOS "
                 "call or COP0 change (last loop at %08x, function %08x; a long computation would look the same)",
                 8u * 4u, spin_pc, psx_function_owner(spin_pc));
    }
}
