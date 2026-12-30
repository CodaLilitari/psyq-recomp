/* psyq-recomp runtime: what is said if the program itself fails. The last part of fiber.c, on the same macros and headers.
 *
 * Recompiled code stops with a message before it can do any harm (psx_stop). The C of a port is a program like any other: an
 * address that is none, or a division by 0, ends it. Whoever sees that can only pass on the log, so the log gets the place:
 * which function it was, who had called it, and in which frame of the game.
 *
 * A place has the name of a function of the game only if it lies in that function. Where each function begins is in the tables
 * that a program has for unwinding its stack. Any other place is given as a distance into its file and, if a function of the
 * game lies shortly before it, as "behind" that one: a part that the compiler has moved away, or a helper next to it.
 */
#ifndef PSX_FAILURE_H
#define PSX_FAILURE_H

#include <signal.h>
#include <string.h>

#include "devices.h"

enum { MOST_CALLERS = 48, SHORTLY = 0x10000 };

typedef struct code_place {
    uintptr_t place;
    uintptr_t base, start;                              /* where its file and its function begin in memory; 0: not known */
    char file[48];
} code_place;

#if defined(_WIN32)
#include <io.h>

static void look_up(code_place *p) {
    const DWORD how = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    HMODULE file = NULL;
    char path[MAX_PATH];
    if (GetModuleHandleExA(how, (LPCSTR)p->place, &file) && GetModuleFileNameA(file, path, sizeof path)) {
        const char *name = strrchr(path, '\\');
        p->base = (uintptr_t)file;
        snprintf(p->file, sizeof p->file, "%s", name ? name + 1 : path);
    }
#if defined(__x86_64__)
    DWORD64 base;
    const RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(p->place, &base, NULL);
    if (function) p->start = (uintptr_t)(base + function->BeginAddress);
#endif
}

/* The places that the calls go back to, from the state of a processor. */
static unsigned way_back(CONTEXT c, uintptr_t *way, unsigned most) {
    unsigned count = 0;
#if defined(__x86_64__)
    while (count < most && (c.Rip || !count)) {
        way[count++] = (uintptr_t)c.Rip;
        DWORD64 base, frame;
        void *data;
        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (function) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, function, &c, &data, &frame, NULL);
        } else {                                        /* no function: the way back is on top of the stack */
            c.Rip = *(const DWORD64 *)(uintptr_t)c.Rsp;
            c.Rsp += sizeof(DWORD64);
        }
    }
#else
    (void)c, (void)way, (void)most;
#endif
    return count;
}

static unsigned callers(uintptr_t *way, unsigned most) {
    CONTEXT here;
    RtlCaptureContext(&here);
    return way_back(here, way, most);
}

static void say_text(const char *text, size_t length) { if (_write(_fileno(stderr), text, (unsigned)length) < 0) return; }
#else
#include <unistd.h>

#if defined(__linux__)
#include <link.h>

/* A file's .eh_frame_hdr (Linux Standard Base, "Exception Frames") begins with its version and three encodings. As linkers
 * write it, 32-bit words follow: where .eh_frame is, how many functions there are, and for each of them, in order, where it
 * begins and where its entry is, both counted from the header. */
static int is_here(struct dl_phdr_info *file, size_t size, void *wanted) {
    code_place *p = wanted;
    const uint8_t *header = NULL;
    int is_in = 0;
    (void)size;
    for (int i = 0; i < file->dlpi_phnum; i++) {
        const uintptr_t start = (uintptr_t)file->dlpi_addr + file->dlpi_phdr[i].p_vaddr;
        if (file->dlpi_phdr[i].p_type == PT_LOAD && p->place - start < file->dlpi_phdr[i].p_memsz) is_in = 1;
        if (file->dlpi_phdr[i].p_type == PT_GNU_EH_FRAME) header = (const uint8_t *)start;
    }
    if (!is_in) return 0;
    const char *name = strrchr(file->dlpi_name, '/');
    p->base = (uintptr_t)file->dlpi_addr;
    snprintf(p->file, sizeof p->file, "%s", name ? name + 1 : file->dlpi_name[0] ? file->dlpi_name : "player");
    if (!header || header[0] != 1 || (header[1] & 0x0F) != 0x0B || header[2] != 0x03 || header[3] != 0x3B) return 1;
    const int32_t *words = (const int32_t *)(const void *)(header + 4);
    uint32_t low = 0, high = (uint32_t)words[1];
    while (low < high) {
        const uint32_t middle = low + (high - low) / 2;
        if ((uintptr_t)header + (uintptr_t)(intptr_t)words[2 + 2 * middle] <= p->place) low = middle + 1;
        else high = middle;
    }
    if (low) p->start = (uintptr_t)header + (uintptr_t)(intptr_t)words[2 * low];
    return 1;
}
static void look_up(code_place *p) { dl_iterate_phdr(is_here, p); }
#else
static void look_up(code_place *p) { (void)p; }
#endif

static unsigned callers(uintptr_t *way, unsigned most) {
#if defined(HAS_BACKTRACE)
    void *found[MOST_CALLERS + 8];
    const int all = backtrace(found, (int)(sizeof found / sizeof found[0]));
    unsigned count = 0;
    for (int i = 0; i < all && count < most; i++) way[count++] = (uintptr_t)found[i];
    return count;
#else
    (void)way, (void)most;
    return 0;
#endif
}

static void say_text(const char *text, size_t length) { if (write(STDERR_FILENO, text, length) < 0) return; }
#endif

/* Straight to where stderr goes: what fails may have been in the middle of writing. */
static void say(const char *format, ...) {
    char line[320];
    va_list values;
    va_start(values, format);
    const int length = vsnprintf(line, sizeof line, format, values);
    va_end(values);
    if (length > 0) say_text(line, (size_t)length < sizeof line ? (size_t)length : sizeof line - 1);
}

/* The place `way` in the program, and the function of the game that it lies in or shortly behind. A way back is what follows a
 * call, and that can be where the next function begins. */
typedef struct named_place { code_place at; psx_code code; uintptr_t into; int is_in; char name[96]; } named_place;

static named_place name_place(uintptr_t way, int is_way_back) {
    named_place p = {.at = {.place = way - (uintptr_t)(is_way_back != 0), .file = "?"}};
    look_up(&p.at);
    p.code = psx_code_at((const void *)p.at.place);
    p.into = way - (uintptr_t)p.code.start;
    if (p.into > SHORTLY || (uintptr_t)p.code.start < p.at.base) p.code = (psx_code){0};
    p.is_in = p.code.start && (!p.at.start || p.at.start == (uintptr_t)p.code.start);
    if (p.code.name) snprintf(p.name, sizeof p.name, "%s", p.code.name);
    else if (p.code.start) snprintf(p.name, sizeof p.name, "%08x", (unsigned)p.code.address);
    return p;
}

/* "this < that < main_loop": the functions of the game that are being called, for a stop (cpu.c). */
void psx_name_callers(char *out, size_t size) {
    uintptr_t way[MOST_CALLERS];
    const unsigned count = callers(way, MOST_CALLERS);
    uint32_t last = 0;
    size_t used = 0;
    out[0] = 0;
    for (unsigned i = 0; i < count; i++) {
        const named_place p = name_place(way[i], 1);
        if (!p.is_in || p.code.address == last) continue;           /* a function in C has a second one that calls it */
        last = p.code.address;
        const int length = snprintf(out + used, size - used, "%s%s", used ? " < " : "", p.name);
        if (length < 0 || (size_t)length >= size - used) { out[used] = 0; return; }
        used += (size_t)length;
    }
}

static void tell_failure(const char *what, const uintptr_t *way, unsigned count) {
    char where[96] = "";
    say("failure: %s\n", what);
    for (unsigned i = 0; i < count; i++) {
        const named_place p = name_place(way[i], i > 0);
        const unsigned long long offset = way[i] - p.at.base, into = p.into;
        const char *word = i ? "from" : "in";
        if (p.is_in) say("  %s %s+0x%llx (%s+0x%llx)\n", word, p.name, into, p.at.file, offset);
        else if (p.code.start) say("  %s %s+0x%llx, 0x%llx behind the beginning of %s\n", word, p.at.file, offset, into, p.name);
        else say("  %s %s+0x%llx\n", word, p.at.file, offset);
        if (p.is_in && !where[0]) snprintf(where, sizeof where, "%s", p.name);
    }
    say("The game failed in %s, in frame %llu: %s. Please report it with this log.\n", where[0] ? where : "the player's own code",
        (unsigned long long)psx_frames, what);
}

static int is_first_failure(void) {                     /* and not one that comes of telling it */
    static volatile sig_atomic_t told;
    if (told) return 0;
    told = 1;
    return 1;
}

#if defined(_WIN32)
static LONG WINAPI failed(EXCEPTION_POINTERS *about) {
    if (is_first_failure()) {
        const EXCEPTION_RECORD *record = about->ExceptionRecord;
        uintptr_t way[MOST_CALLERS];
        char what[96];
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
            snprintf(what, sizeof what, "no memory is at %#llx", (unsigned long long)record->ExceptionInformation[1]);
        else if (record->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO) snprintf(what, sizeof what, "a division by 0");
        else if (record->ExceptionCode == EXCEPTION_STACK_OVERFLOW) snprintf(what, sizeof what, "too many calls inside each other");
        else snprintf(what, sizeof what, "exception %08lx", (unsigned long)record->ExceptionCode);
        tell_failure(what, way, way_back(*about->ContextRecord, way, MOST_CALLERS));
    }
    return EXCEPTION_EXECUTE_HANDLER;                   /* the end, without a window that says so */
}

static void gave_up(int signal_number) {
    (void)signal_number;
    if (is_first_failure()) {
        uintptr_t way[MOST_CALLERS];
        tell_failure("it gave up", way, callers(way, MOST_CALLERS));
    }
    _exit(3);
}

void psx_watch_failures(void) {
    SetUnhandledExceptionFilter(failed);
    signal(SIGABRT, gave_up);
}
#else
static void failed(int signal_number, siginfo_t *about, void *context) {
    if (is_first_failure()) {
        uintptr_t all[MOST_CALLERS + 8], place = 0, stack = 0;
        const uintptr_t *way = all;
        unsigned count = callers(all, MOST_CALLERS + 8);
        char what[96];
#if defined(__linux__) && defined(__x86_64__)
        const ucontext_t *state = context;
        place = (uintptr_t)state->uc_mcontext.gregs[REG_RIP];
        stack = (uintptr_t)state->uc_mcontext.gregs[REG_RSP];
#elif defined(__linux__) && defined(__aarch64__)
        const ucontext_t *state = context;
        place = (uintptr_t)state->uc_mcontext.pc;
#else
        (void)context;
#endif
        while (count && place && *way != place) way++, count--;     /* what lies before it is this very report */
        if (!count && place) {                          /* no function, or none that can be followed back: the last call at least */
            all[count++] = place;
            if (stack) all[count++] = *(const uintptr_t *)stack;
            way = all;
        }
        if (signal_number == SIGSEGV || signal_number == SIGBUS)
            snprintf(what, sizeof what, "no memory is at %#llx", (unsigned long long)(uintptr_t)about->si_addr);
        else snprintf(what, sizeof what, "%s", signal_number == SIGFPE ? "a division by 0" : signal_number == SIGILL ? "no such instruction" : "it gave up");
        tell_failure(what, way, count);
    }
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

void psx_watch_failures(void) {
    enum { ROOM = 128 * 1024 };                         /* a stack to stand on if the thread's own is full */
    static const int signals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
    uintptr_t once[1];
    stack_t other = {.ss_sp = malloc(ROOM), .ss_size = ROOM};
    if (other.ss_sp) sigaltstack(&other, NULL);
    callers(once, 1);                                   /* loads what it needs, for which there is no time later */
    struct sigaction action = {.sa_sigaction = failed, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    for (unsigned i = 0; i < sizeof signals / sizeof signals[0]; i++) sigaction(signals[i], &action, NULL);
}
#endif
#endif
