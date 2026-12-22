/* psyq-recomp runtime: the three root counters (psx-spx, "Timers").
 *
 * Each counter is worked out from the virtual clock when it is read, from the moment it was last
 * set: system clock, system clock / 8 (timer 2), hblanks (timer 1) or dot clock (timer 0).
 * Interrupts at the target or at FFFFh are scheduled for the cycle they happen. Synchronisation
 * modes are not modelled, except timer 2's "stop" modes; a game that uses one is told so.
 */
#include "devices.h"

typedef struct timer {
    uint32_t mode;           /* bits 0-9 as written, bit 10 interrupt request (0 = yes), 11-12 reached */
    uint32_t target;
    uint32_t start_value;    /* counter value at start_ticks */
    uint64_t start_ticks;
    int fired;               /* one-shot mode: the interrupt has happened */
    int stopped;             /* timer 2, sync modes 0 and 3 */
    uint64_t flags_ticks;    /* tick count when bits 11 and 12 were last brought up to date */
} timer;

static timer timers[3];
static uint64_t now_cycles;

enum { SRC_SYSTEM, SRC_SYSTEM8, SRC_HBLANK, SRC_DOT };

static int source(int n) {
    unsigned s = (timers[n].mode >> 8) & 3;
    if (n == 0) return (s & 1) ? SRC_DOT : SRC_SYSTEM;
    if (n == 1) return (s & 1) ? SRC_HBLANK : SRC_SYSTEM;
    return (s & 2) ? SRC_SYSTEM8 : SRC_SYSTEM;
}

static uint64_t dot_divider(void) {
    switch (psx_gpu_hres_dots()) {
    case 256: return 10;
    case 368: return 7;
    case 512: return 5;
    case 640: return 4;
    default: return 8;
    }
}

/* Ticks of the timer's clock from time 0 to `cycles`, and the first cycle at which `ticks` is reached. */
static uint64_t ticks_at(int n, uint64_t cycles) {
    switch (source(n)) {
    case SRC_SYSTEM8: return cycles / 8;
    case SRC_HBLANK: return cycles / PSX_CYCLES_PER_LINE;
    case SRC_DOT: return cycles * 53693175u / (33868800u * dot_divider());
    default: return cycles;
    }
}

static uint64_t cycle_of(int n, uint64_t ticks) {
    switch (source(n)) {
    case SRC_SYSTEM8: return ticks * 8;
    case SRC_HBLANK: return ticks * PSX_CYCLES_PER_LINE;
    case SRC_DOT: return (ticks * 33868800u * dot_divider() + 53693175u - 1) / 53693175u;
    default: return ticks;
    }
}

static uint32_t period(int n) {
    return (timers[n].mode & 0x08) ? timers[n].target + 1 : 0x10000u;
}

static uint32_t value_at(int n, uint64_t ticks) {
    timer *t = &timers[n];
    if (t->stopped) return t->start_value;
    uint64_t v = t->start_value + (ticks - t->start_ticks);
    uint32_t p = period(n);
    if (t->start_value >= p) {                         /* above the target: runs on to FFFFh first */
        if (v <= 0xFFFFu) return (uint32_t)v;
        v -= 0x10000u;
    }
    return (uint32_t)(v % p);
}

/* Ticks from `ticks` until the counter next equals `value` (at least 1). */
static uint64_t ticks_until(int n, uint64_t ticks, uint32_t value) {
    uint32_t p = period(n), now = value_at(n, ticks);
    if (value >= p && value != 0xFFFFu) return UINT64_MAX;
    if (value == 0xFFFFu && p != 0x10000u) return UINT64_MAX;   /* never reaches FFFFh */
    uint64_t d = (value + (uint64_t)p - now) % p;
    return d ? d : p;
}

static void update_flags(int n, uint64_t ticks) {
    timer *t = &timers[n];
    if (t->stopped || ticks <= t->flags_ticks) return;
    uint64_t passed = ticks - t->flags_ticks;
    if (ticks_until(n, t->flags_ticks, t->target) <= passed) t->mode |= 1u << 11;
    if (ticks_until(n, t->flags_ticks, 0xFFFFu) <= passed) t->mode |= 1u << 12;
    t->flags_ticks = ticks;
}

static void reschedule(int n) {
    timer *t = &timers[n];
    psx_event_id id = (psx_event_id)(PSX_EVENT_TIMER0 + n);
    if (t->stopped || !(t->mode & 0x30) || (t->fired && !(t->mode & 0x40))) {
        psx_schedule(id, UINT64_MAX);
        return;
    }
    uint64_t now = ticks_at(n, now_cycles), best = UINT64_MAX;
    if (t->mode & 0x10) { uint64_t d = ticks_until(n, now, t->target); if (d < best) best = d; }
    if (t->mode & 0x20) { uint64_t d = ticks_until(n, now, 0xFFFFu); if (d < best) best = d; }
    psx_schedule(id, best == UINT64_MAX ? UINT64_MAX : cycle_of(n, now + best));
}

void psx_timers_reset(void) {
    for (int n = 0; n < 3; n++) {
        timers[n] = (timer){0};
        timers[n].mode = 0x400u;
    }
    now_cycles = 0;
}

void psx_timers_event(psx_cpu *c, int n, uint64_t when) {
    timer *t = &timers[n];
    now_cycles = when;
    uint64_t ticks = ticks_at(n, when);
    update_flags(n, ticks);
    t->fired = 1;
    t->mode &= ~0x400u;                                 /* interrupt requested */
    if (!(t->mode & 0x80)) t->mode |= 0x400u;           /* pulse mode: back to 1 at once */
    psx_trace_event(c->pc, "timer%d interrupt (counter %04x)", n, value_at(n, ticks));
    psx_irq_raise((unsigned)(IRQ_TIMER0 + n));
    now_cycles = when + 1;
    reschedule(n);
}

void psx_timers_vblank(psx_cpu *c, uint64_t now) { (void)c; (void)now; }

uint32_t psx_timers_read(psx_cpu *c, uint32_t physical, int size) {
    (void)size;
    int n = (int)((physical - 0x1F801100u) >> 4);
    if (n > 2) return 0;
    now_cycles = c->cycles;
    timer *t = &timers[n];
    uint64_t ticks = ticks_at(n, c->cycles);
    switch (physical & 0xC) {
    case 0x0: return value_at(n, ticks);
    case 0x4: {
        update_flags(n, ticks);
        uint32_t mode = t->mode;
        t->mode &= ~(3u << 11);                         /* reading resets "reached target / FFFFh" */
        return mode;
    }
    case 0x8: return t->target;
    default: return 0;
    }
}

void psx_timers_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)size;
    int n = (int)((physical - 0x1F801100u) >> 4);
    if (n > 2) return;
    now_cycles = c->cycles;
    timer *t = &timers[n];
    switch (physical & 0xC) {
    case 0x0:
        t->start_value = value & 0xFFFFu;
        t->start_ticks = ticks_at(n, c->cycles);
        t->flags_ticks = t->start_ticks;
        break;
    case 0x4: {
        t->mode = (value & 0x3FFu) | 0x400u;            /* writing the mode resets the counter */
        t->fired = 0;
        t->start_value = 0;
        t->start_ticks = ticks_at(n, c->cycles);
        t->flags_ticks = t->start_ticks;
        unsigned sync = (value >> 1) & 3;
        t->stopped = n == 2 && (value & 1) && (sync == 0 || sync == 3);
        if ((value & 1) && !(n == 2))
            psx_trace_event(c->pc, "timer%d: synchronisation mode %u is not modelled; counting freely", n, sync);
        break;
    }
    case 0x8:
        update_flags(n, ticks_at(n, c->cycles));
        t->target = value & 0xFFFFu;
        break;
    }
    reschedule(n);
}

/* ---- the root counters, as the BIOS's timer functions use them ---------------------------------
 * psx-spx, "BIOS Timer Functions" (B(02h) init_timer to B(06h) restart_timer). bios.c answers the
 * BIOS calls with these and libapi.c the library calls with the same jobs, neither through a
 * register access. Counter 3 is the vblank: it can only be enabled and disabled. */
static uint32_t rcnt_register(unsigned n, uint32_t which) { return 0x1F801100u + n * 0x10u + which; }

int psx_rcnt_init(psx_cpu *c, unsigned n, uint32_t reload, uint32_t mode) {
    if (n > 2) return 0;
    psx_timers_write(c, rcnt_register(n, 4), 0, 4);
    psx_timers_write(c, rcnt_register(n, 8), reload, 4);
    psx_timers_write(c, rcnt_register(n, 4), mode, 4);
    return 1;
}

uint32_t psx_rcnt_get(psx_cpu *c, unsigned n) {
    return n > 2 ? 0 : psx_timers_read(c, rcnt_register(n, 0), 2);
}

int psx_rcnt_restart(psx_cpu *c, unsigned n) {
    if (n > 2) return 0;
    psx_timers_write(c, rcnt_register(n, 0), 0, 4);
    return 1;
}

static uint32_t rcnt_interrupt(unsigned n) {
    return n > 3 ? 0 : 1u << (n == 3 ? IRQ_VBLANK : IRQ_TIMER0 + n);
}

int psx_rcnt_enable(unsigned n) {
    psx_irq_set_mask(psx_i_mask | rcnt_interrupt(n));
    return n < 3;
}

int psx_rcnt_disable(unsigned n) {
    psx_irq_set_mask(psx_i_mask & ~rcnt_interrupt(n));
    return 1;
}
