/* psyq-recomp runtime: native libetc (Phase 4).
 *
 * The library's callback and vertical sync calls, answered from the runtime's own clock and
 * interrupt requests: ResetCallback, StopCallback, RestartCallback, CheckCallback,
 * InterruptCallback, DMACallback, VSyncCallback, VSyncCallbacks, GetIntrMask, SetIntrMask and
 * VSync. Written from psx-spx ("Interrupts", "DMA Channels", "Timers") and from what the calls do
 * when they are probed from outside: arguments in, results, callbacks and register writes out
 * (AGENTS.md, "How a replacement is written"). All state is kept here, so a game's glue names the
 * entry points and nothing else.
 *
 * With these in place the library's own interrupt handler never runs. When an interrupt is taken
 * the BIOS does its part first (bios.c); then psx_libetc_interrupt acknowledges what was pending and
 * calls the game's callbacks on the kernel's stack. The game's callbacks and its VSync then touch no
 * interrupt, DMA, timer or GPU register, so those models can be switched off (--disable-device, with
 * libapi.c for the root counters).
 *
 * DMA callbacks are still delivered while the DMA model is on, so this library can be checked with
 * the others on the baseline.
 */
#include <string.h>

#include "devices.h"

enum { INTERRUPTS = 11, DMA_CHANNELS = 7, VSYNC_SLOTS = 8, DELIVERIES = 16 };
enum { VSYNC_GAME_SLOT = 4 };          /* the slot VSyncCallback sets, between the libraries' own */
enum { DPCR = 0x1F8010F0u,             /* four bits a channel: priority, and bit 3 to enable it (psx-spx) */
       DICR = 0x1F8010F4u };           /* bits 16-22 enable a channel, 23 all, 24-30 its flag */

int psx_libetc_in_callback;

typedef struct delivery { unsigned interrupt; uint32_t function, a0; int has_result; uint8_t result[8]; } delivery;

static struct {
    int started, stopped;
    uint32_t stopped_mask;             /* what was enabled when StopCallback ran */
    uint32_t gp;                       /* the game's $gp, which its callbacks expect */
    uint32_t interrupt[INTERRUPTS], dma[DMA_CHANNELS], vsync[VSYNC_SLOTS];
    delivery waiting[DELIVERIES];      /* from the native libraries, until their interrupt is taken */
    unsigned deliveries;
    uint64_t first_frame;              /* the display's frame count when VSync's count was 0 */
    uint32_t waited_count, waited_line;  /* the count and the scanline when VSync last returned from a wait */
} etc;

void psx_libetc_reset(void) {
    memset(&etc, 0, sizeof etc);
    psx_libetc_in_callback = 0;
}

static uint32_t exchange(uint32_t *slot, uint32_t function) {
    uint32_t previous = *slot;
    *slot = function;
    return previous;
}

static int dma_modelled(void) { return !(psx_device_disabled_mask() & PSX_DEV_DMA); }

/* ---- the callbacks ---------------------------------------------------------------------------- */

/* ResetCallback(): the first call clears every callback, turns interrupts on and every DMA channel off,
 * and leaves root counter 1 counting scanlines, which a game may read; later ones only answer 0. */
void psx_libetc_reset_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    if (etc.started && !etc.stopped) { c->r[2] = 0; return; }
    psx_libetc_reset();
    etc.started = 1;
    etc.gp = c->r[28];
    etc.first_frame = psx_frames;
    psx_i_stat = 0;
    psx_irq_set_mask((1u << IRQ_VBLANK) | (1u << IRQ_DMA));
    psx_rcnt_init(c, 1, 0, 0x100u);
    if (dma_modelled()) {
        psx_dma_write(c, DPCR, 0x33333333u, 4);
        psx_dma_write(c, DICR, 0, 4);
    }
    c->cop0[COP0_SR] |= 0x401u;
    c->r[2] = 1;
}

/* StopCallback() and RestartCallback(): every interrupt off, at the controller and at the CPU, and what was
 * on back again. They answer 0 when there is nothing to do. In between, the masks are the controller's as it
 * is, InterruptCallback changes nothing, and the other callbacks can still be set. (The original's VSync
 * gives up after a while with interrupts off. This one goes on counting.) */
void psx_libetc_stop_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = etc.started && !etc.stopped;
    if (!c->r[2]) return;
    etc.stopped = 1;
    etc.stopped_mask = psx_i_mask;
    psx_irq_set_mask(0);
    c->cop0[COP0_SR] &= ~0x401u;
}

void psx_libetc_restart_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = (uint32_t)etc.stopped;
    if (!c->r[2]) return;
    etc.stopped = 0;
    psx_i_stat = 0;
    psx_irq_set_mask(etc.stopped_mask);
    c->cop0[COP0_SR] |= 0x401u;
}

/* CheckCallback(): 1 inside a callback. */
void psx_libetc_check_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = (uint32_t)psx_libetc_in_callback;
}

/* InterruptCallback(interrupt, function): a function enables its interrupt, 0 disables it. */
void psx_libetc_interrupt_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t n = c->r[4], function = c->r[5];
    if (n >= INTERRUPTS) { c->r[2] = 0; return; }
    if (etc.stopped) { c->r[2] = etc.interrupt[n]; return; }
    c->r[2] = exchange(&etc.interrupt[n], function);
    psx_irq_set_mask(function ? psx_i_mask | (1u << n) : psx_i_mask & ~(1u << n));
}

/* DMACallback(channel, function): a function enables the channel's interrupt, 0 disables it. */
void psx_libetc_dma_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t n = c->r[4], function = c->r[5];
    if (n >= DMA_CHANNELS) { c->r[2] = 0; return; }
    c->r[2] = exchange(&etc.dma[n], function);
    if (!dma_modelled()) return;                              /* no transfers, so no interrupts */
    uint32_t dicr = psx_dma_read(c, DICR, 4) & 0x00FFFFFFu;   /* a flag written as 1 would be cleared */
    dicr = function ? dicr | (1u << (16 + n)) | (1u << 23) : dicr & ~(1u << (16 + n));
    psx_dma_write(c, DICR, dicr, 4);
}

/* VSyncCallbacks(slot, function) and VSyncCallback(function), run at every vertical blank. */
void psx_libetc_vsync_callbacks(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = c->r[4] < VSYNC_SLOTS ? exchange(&etc.vsync[c->r[4]], c->r[5]) : 0;
}

void psx_libetc_vsync_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = exchange(&etc.vsync[VSYNC_GAME_SLOT], c->r[4]);
}

/* GetIntrMask() and SetIntrMask(mask), which answers the mask it replaces. */
void psx_libetc_get_intr_mask(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = psx_i_mask;
}

void psx_libetc_set_intr_mask(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = psx_i_mask;
    psx_irq_set_mask(c->r[4]);
}

/* ---- an interrupt ------------------------------------------------------------------------------ */
static void run(psx_cpu *c, uint32_t pc, uint32_t function) {
    if (!function) return;
    c->r[28] = etc.gp;
    c->r[29] = PSX_EXCEPTION_STACK;
    psx_call(c, function, pc);
}

static void run_dma(psx_cpu *c, uint32_t pc) {
    if (!dma_modelled()) return;
    for (unsigned n = 0; n < DMA_CHANNELS; n++) {
        uint32_t dicr = psx_dma_read(c, DICR, 4);
        if (!(dicr & (1u << (24 + n)))) continue;
        psx_dma_write(c, DICR, (dicr & 0x00FFFFFFu) | (1u << (24 + n)), 4);
        run(c, pc, etc.dma[n]);
    }
}

static void run_delivery(psx_cpu *c, uint32_t pc, const delivery *d) {
    c->r[29] -= 32;                                    /* argument space, with the result above it */
    if (d->has_result) psx_guest_write(c->r[29] + 16, d->result, sizeof d->result);
    c->r[4] = d->a0;
    c->r[5] = d->has_result ? c->r[29] + 16 : 0;
    psx_call(c, d->function, pc);
}

void psx_libetc_deliver(psx_cpu *c, uint32_t pc, unsigned interrupt, uint32_t function, uint32_t a0, const uint8_t *result) {
    delivery d = { interrupt, function, a0, result != NULL, {0} };
    if (!function) return;
    if (result) memcpy(d.result, result, sizeof d.result);
    if (!etc.started) {                                /* the recompiled libetc cannot be told */
        psx_cpu before = *c;
        c->r[29] &= ~7u;
        run_delivery(c, pc, &d);
        memcpy(c->r, before.r, sizeof c->r);
        c->hi = before.hi;
        c->lo = before.lo;
        c->pc = before.pc;
        return;
    }
    int known = 0;                                     /* with no result, asking twice before it runs is asking once */
    for (unsigned n = 0; n < etc.deliveries && !result; n++)
        known |= !etc.waiting[n].has_result && etc.waiting[n].interrupt == interrupt && etc.waiting[n].function == function;
    if (!known && etc.deliveries < DELIVERIES) etc.waiting[etc.deliveries++] = d;
    psx_irq_raise(interrupt);
}

/* What native libraries left for this interrupt. A callback may leave more, for the next one. */
static void run_deliveries(psx_cpu *c, uint32_t pc, unsigned interrupt) {
    delivery due[DELIVERIES];
    unsigned count = 0, kept = 0;
    for (unsigned n = 0; n < etc.deliveries; n++) {
        if (etc.waiting[n].interrupt == interrupt) due[count++] = etc.waiting[n];
        else etc.waiting[kept++] = etc.waiting[n];
    }
    etc.deliveries = kept;
    for (unsigned n = 0; n < count; n++) {
        c->r[28] = etc.gp;
        c->r[29] = PSX_EXCEPTION_STACK;
        run_delivery(c, pc, &due[n]);
    }
}

/* Called while the BIOS handles an interrupt, after its own handlers. The interrupted registers are
 * saved and restored there. A request raised by a callback stays pending and is taken next. */
int psx_libetc_interrupt(psx_cpu *c, uint32_t pc, uint32_t pending) {
    if (!etc.started || etc.stopped) return 0;
    psx_libetc_in_callback = 1;
    psx_i_stat &= ~pending;
    for (unsigned n = 0; n < INTERRUPTS; n++) {
        if (!(pending & (1u << n))) continue;
        if (n == IRQ_VBLANK)
            for (unsigned slot = 0; slot < VSYNC_SLOTS; slot++) run(c, pc, etc.vsync[slot]);
        if (n == IRQ_DMA) run_dma(c, pc);
        run_deliveries(c, pc, n);
        run(c, pc, etc.interrupt[n]);
    }
    return 1;
}

/* ---- VSync(mode) ------------------------------------------------------------------------------- */
static uint32_t vblanks(void) { return (uint32_t)(psx_frames - etc.first_frame); }
static uint32_t scanline(const psx_cpu *c) { return (uint32_t)(c->cycles / PSX_CYCLES_PER_LINE); }

/* Below 0 it answers the vertical blanks since ResetCallback. Otherwise it answers the scanlines since
 * it last returned from a wait, and 1 does nothing more. 0 waits for the next vertical blank; n above 1
 * waits until n have passed since the last wait, and always for a fresh one. Interrupts and callbacks
 * happen while it waits. (An interlaced display changes field at every vertical blank, so there is no
 * field to wait for beyond that.) */
void psx_libetc_vsync(psx_cpu *c, uint32_t pc) {
    int32_t mode = (int32_t)c->r[4];
    if (mode < 0) { c->r[2] = vblanks(); return; }
    uint32_t elapsed = (scanline(c) - etc.waited_line) & 0xFFFFu;
    if (mode != 1) {
        uint32_t until = vblanks() + 1u;
        if (mode > 1 && (int32_t)(etc.waited_count + (uint32_t)mode - until) > 0)
            until = etc.waited_count + (uint32_t)mode;
        while ((int32_t)(vblanks() - until) < 0) psx_wait_event(c, pc);
        etc.waited_count = vblanks();
        etc.waited_line = scanline(c);
    }
    c->r[2] = elapsed;
}
