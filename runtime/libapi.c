/* psyq-recomp runtime: native libapi root counters (Phase 4).
 *
 * SetRCnt, GetRCnt, StartRCnt, StopRCnt and ResetRCnt over the runtime's timers, with no timer or
 * interrupt register access (--disable-device timers,irq, with libetc.c). The counter is the low half
 * of the descriptor a game passes: F2000000h to F2000002h are the three timers, F2000003h the vblank.
 * The interrupt itself is an event the game opens on that descriptor, which bios.c delivers.
 *
 * psx-spx describes the BIOS functions with the same jobs ("BIOS Timer Functions", B(02h) to B(06h)).
 * The library's SetRCnt was probed from outside with every flag combination: counters 0 and 1 follow
 * the BIOS's rule for the mode; counter 2 takes its own divided clock instead, and has no gate.
 */
#include "devices.h"

enum {                      /* SetRCnt's flags */
    COUNT_SYSTEM = 0x0001,  /* the system clock; otherwise the counter's own source */
    COUNT_GATED = 0x0010,   /* counters 0 and 1: synchronise with the display */
    COUNT_INTERRUPT = 0x1000,
};
enum {                      /* the mode register (psx-spx, "Timers") */
    MODE_SYNC = 0x001, MODE_RESET_AT_TARGET = 0x008, MODE_INTERRUPT_AT_TARGET = 0x010, MODE_REPEAT = 0x040,
    MODE_DOT_OR_HBLANK = 0x100, MODE_SYSTEM_DIV8 = 0x200,
};

static unsigned counter(const psx_cpu *c) { return c->r[4] & 0xFFFFu; }

/* SetRCnt(counter, target, flags) */
void psx_libapi_set_rcnt(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned n = counter(c);
    uint32_t flags = c->r[6], mode = MODE_RESET_AT_TARGET | MODE_REPEAT;
    if (!(flags & COUNT_SYSTEM)) mode |= n == 2 ? MODE_SYSTEM_DIV8 : MODE_DOT_OR_HBLANK;
    if ((flags & COUNT_GATED) && n != 2) mode |= MODE_SYNC;
    if (flags & COUNT_INTERRUPT) mode |= MODE_INTERRUPT_AT_TARGET;
    c->r[2] = (uint32_t)psx_rcnt_init(c, n, c->r[5] & 0xFFFFu, mode);
}

void psx_libapi_get_rcnt(psx_cpu *c, uint32_t pc) { (void)pc; c->r[2] = psx_rcnt_get(c, counter(c)); }
void psx_libapi_start_rcnt(psx_cpu *c, uint32_t pc) { (void)pc; c->r[2] = (uint32_t)psx_rcnt_enable(counter(c)); }
void psx_libapi_stop_rcnt(psx_cpu *c, uint32_t pc) { (void)pc; c->r[2] = (uint32_t)psx_rcnt_disable(counter(c)); }
void psx_libapi_reset_rcnt(psx_cpu *c, uint32_t pc) { (void)pc; c->r[2] = (uint32_t)psx_rcnt_restart(c, counter(c)); }
