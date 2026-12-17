/* psyq-recomp runtime: the virtual clock, the event scheduler and the wait detectors.
 *
 * Recompiled code adds each basic block's estimated cycles to c->cycles as it runs, and checks
 * psx_next_event at every backward branch and on every slow-path memory access. Device events
 * (vblank, timers, the CD controller) are scheduled in those cycles, so runs are deterministic.
 */
#include <string.h>

#include "devices.h"

uint64_t psx_next_event;
uint64_t psx_frames, psx_frame_budget, psx_loop_budget;
void (*psx_frame_hook)(uint64_t frame);
static uint64_t at[PSX_EVENT_COUNT];

enum { CHECK_QUANTUM = 1 << 22 };   /* about 4.2 million cycles, an eighth of a second */

static void recompute(void) {
    uint64_t next = UINT64_MAX;
    for (int i = 0; i < PSX_EVENT_COUNT; i++)
        if (at[i] < next) next = at[i];
    psx_next_event = next;
}

void psx_schedule(psx_event_id id, uint64_t when) {
    at[id] = when;
    recompute();
}

uint64_t psx_scheduled(psx_event_id id) { return at[id]; }

void psx_events_reset(void) {
    for (int i = 0; i < PSX_EVENT_COUNT; i++) at[i] = UINT64_MAX;
    at[PSX_EVENT_CHECK] = CHECK_QUANTUM;
    psx_frames = 0;
    recompute();
}

/* ---- waits without I/O ----------------------------------------------------------------------- */
extern uint64_t psx_progress_generation(void);
static uint64_t checked_generation;
static unsigned quiet_checks;

static void check(psx_cpu *c, uint32_t pc) {
    if (psx_loop_budget && c->cycles >= psx_loop_budget)
        psx_stop(PSX_STOP_BUDGET, pc, "%llu cycles run", (unsigned long long)c->cycles);
    uint64_t generation = psx_progress_generation();
    if (generation != checked_generation) {
        checked_generation = generation;
        quiet_checks = 0;
        return;
    }
    if (++quiet_checks >= 8) {
        quiet_checks = 0;
        psx_stop(PSX_STOP_SPIN, pc, "about %u million cycles (%u frames) with nothing new: no new I/O access, BIOS "
                 "call, interrupt or COP0 change (last check in function %08x; a long computation, or a game "
                 "idling until input, would look the same)", 8u * CHECK_QUANTUM / 1000000u,
                 8u * CHECK_QUANTUM / PSX_CYCLES_PER_FRAME, psx_function_owner(pc));
    }
}

/* For native replacements: what recompiled code reaches by burning block cycles until an
 * event lands. Hop the clock to the next scheduled event (or one check quantum, when the
 * only thing scheduled is the check itself far ahead), then run what is due. */
void psx_wait_event(psx_cpu *c, uint32_t pc) {
    if (psx_next_event == UINT64_MAX)
        c->cycles += CHECK_QUANTUM;
    else if (psx_next_event > c->cycles)
        c->cycles = psx_next_event;
    psx_events(c, pc);
}

void psx_events(psx_cpu *c, uint32_t pc) {
    c->pc = pc;
    for (;;) {
        int due = -1;
        uint64_t when = UINT64_MAX;
        for (int i = 0; i < PSX_EVENT_COUNT; i++)
            if (at[i] <= c->cycles && at[i] < when) { due = i; when = at[i]; }
        if (due < 0) break;
        at[due] = UINT64_MAX;
        switch ((psx_event_id)due) {
        case PSX_EVENT_VBLANK:
            psx_gpu_vblank_event(c, when);
            psx_timers_vblank(c, when);
            if (psx_frame_hook) psx_frame_hook(psx_frames);
            psx_libpad_vblank();
            if (psx_frame_budget && psx_frames >= psx_frame_budget)
                psx_stop(PSX_STOP_BUDGET, pc, "%llu frames run", (unsigned long long)psx_frames);
            break;
        case PSX_EVENT_TIMER0: psx_timers_event(c, 0, when); break;
        case PSX_EVENT_TIMER1: psx_timers_event(c, 1, when); break;
        case PSX_EVENT_TIMER2: psx_timers_event(c, 2, when); break;
        case PSX_EVENT_CDROM: psx_cdrom_event(c, when); break;
        case PSX_EVENT_SIO0: psx_sio0_event(c, when); break;
        case PSX_EVENT_SPU: psx_spu_event(c, when); break;
        case PSX_EVENT_LIBCD: psx_libcd_direct_event(c, when); break;
        case PSX_EVENT_CHECK:
            at[PSX_EVENT_CHECK] = c->cycles + CHECK_QUANTUM;
            check(c, pc);
            break;
        case PSX_EVENT_COUNT: break;
        }
    }
    recompute();
    psx_irq_check(c, pc);
}
