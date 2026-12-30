/* psyq-recomp runtime: host fibers for games that switch stacks (docs/architecture.md, section 1).
 *
 * One host fiber per guest thread: ucontext on Linux and macOS, Windows fibers on Windows. A
 * fiber's entry runs the first time it is switched to; when the entry returns, control goes back
 * to whoever switched to it last. Switching is cooperative only — a fiber runs until it switches
 * away — so nothing here can reorder a run.
 *
 * Stopping: psx_stop (cpu.c) on a fiber records the stop and switches here to the main fiber
 * instead of longjmp-ing across stacks; psx_fiber_switch, finding itself back on the main fiber
 * with a stop pending, leaves the run through psx_stop_leave.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1            /* for failure.h: the state of the processor, the program's files */
#endif
#if !defined(_WIN32)
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700        /* ucontext on glibc and macOS */
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

#include <stdlib.h>

#include "runtime.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <ucontext.h>
#if defined(__has_include)
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define HAS_BACKTRACE 1
#endif
#endif
#endif

enum { PSX_FIBER_STACK_BYTES = 512 * 1024 };

struct psx_fiber {
    psx_fiber_entry entry;
    void *arg;
    psx_fiber *caller;           /* who switched to it last: where a finished entry goes back to */
    int finished;
    int is_main;
#if defined(_WIN32)
    void *handle;                /* the Windows fiber */
#else
    ucontext_t ctx;
    void *stack;                 /* NULL for the main fiber, whose stack is the thread's */
#endif
};

static psx_fiber main_fiber;
static psx_fiber *current_fiber;

static void fiber_fail(const char *what) {
    fprintf(stderr, "psx_fiber: %s\n", what);
    abort();
}

/* The one call that changes stacks. `current_fiber` already names `to` when this runs. */
static void fiber_switch_os(psx_fiber *from, psx_fiber *to) {
#if defined(_WIN32)
    (void)from;
    SwitchToFiber(to->handle);
#else
    if (swapcontext(&from->ctx, &to->ctx) != 0) fiber_fail("swapcontext failed");
#endif
}

static void fiber_run(psx_fiber *fiber) {
    fiber->entry(fiber->arg);
    fiber->finished = 1;
    psx_fiber *back = fiber->caller ? fiber->caller : psx_fiber_main();
    current_fiber = back;
    fiber_switch_os(fiber, back);
    fiber_fail("a finished fiber was resumed");
}

#if defined(_WIN32)
static void WINAPI fiber_start(void *param) { fiber_run(param); }
#else
static void fiber_start(unsigned high, unsigned low) {
    fiber_run((psx_fiber *)(uintptr_t)(((uintptr_t)high << 32) | (uintptr_t)low));
}
#endif

psx_fiber *psx_fiber_main(void) {
    if (!main_fiber.is_main) {
        main_fiber.is_main = 1;
#if defined(_WIN32)
        main_fiber.handle = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(NULL);
        if (!main_fiber.handle) fiber_fail("ConvertThreadToFiber failed");
#endif
        /* On POSIX the main fiber's context is filled in by the first switch away from it. */
        if (!current_fiber) current_fiber = &main_fiber;
    }
    return &main_fiber;
}

psx_fiber *psx_fiber_current(void) {
    if (!current_fiber) return psx_fiber_main();
    return current_fiber;
}

psx_fiber *psx_fiber_create(psx_fiber_entry entry, void *arg) {
    if (!entry) fiber_fail("create with no entry");
    psx_fiber_main();            /* the main fiber must exist before any other can go back to it */
    psx_fiber *fiber = calloc(1, sizeof *fiber);
    if (!fiber) fiber_fail("out of memory");
    fiber->entry = entry;
    fiber->arg = arg;
#if defined(_WIN32)
    fiber->handle = CreateFiberEx(4096, PSX_FIBER_STACK_BYTES, 0, fiber_start, fiber);
    if (!fiber->handle) fiber_fail("CreateFiberEx failed");
#else
    fiber->stack = malloc(PSX_FIBER_STACK_BYTES);
    if (!fiber->stack) fiber_fail("out of memory");
    if (getcontext(&fiber->ctx) != 0) fiber_fail("getcontext failed");
    fiber->ctx.uc_stack.ss_sp = fiber->stack;
    fiber->ctx.uc_stack.ss_size = PSX_FIBER_STACK_BYTES;
    fiber->ctx.uc_stack.ss_flags = 0;
    fiber->ctx.uc_link = NULL;   /* fiber_run switches away itself; it never falls off the end */
    uintptr_t self = (uintptr_t)fiber;
    makecontext(&fiber->ctx, (void (*)(void))fiber_start, 2,
                (unsigned)(self >> 32), (unsigned)(self & 0xFFFFFFFFu));
#endif
    return fiber;
}

void psx_fiber_destroy(psx_fiber *fiber) {
    if (!fiber) return;
    if (fiber->is_main || fiber == current_fiber) fiber_fail("destroy of the main or current fiber");
#if defined(_WIN32)
    DeleteFiber(fiber->handle);
#else
    free(fiber->stack);
#endif
    free(fiber);
}

void psx_fiber_switch(psx_fiber *to) {
    psx_fiber *from = psx_fiber_current();
    if (!to) fiber_fail("switch to no fiber");
    if (to == from) return;
    if (to->finished) fiber_fail("switch to a finished fiber");
    to->caller = from;
    current_fiber = to;
    fiber_switch_os(from, to);
    /* Resumed here on `from`: a stop raised on another fiber leaves the run from the main one. */
    if (psx_stop_pending && current_fiber == psx_fiber_main()) psx_stop_leave();
}

int psx_fiber_finished(const psx_fiber *fiber) { return fiber && fiber->finished; }

#include "failure.h"
