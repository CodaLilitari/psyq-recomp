/* psyq-recomp runtime: the interrupt controller (psx-spx, "Interrupts").
 *
 * I_STAT (1F801070) holds the requests devices raise; writing it acknowledges, keeping only the
 * bits written as 1. I_MASK (1F801074) enables them. The CPU takes an interrupt when
 * I_STAT & I_MASK is not zero and COP0 SR has both IEc (bit 0) and IM2 (bit 10) set; recompiled
 * code takes it at the next safe point: a backward branch or a slow-path memory access.
 */
#include "devices.h"

uint32_t psx_i_stat, psx_i_mask;

static const char *const irq_names[] = {"vblank", "gpu", "cdrom", "dma", "timer0", "timer1", "timer2",
                                        "sio0", "sio1", "spu", "pio"};

const char *psx_irq_name(unsigned bit) { return bit < 11 ? irq_names[bit] : "?"; }

void psx_irq_raise(unsigned bit) {
    psx_i_stat |= 1u << bit;
    if (psx_i_stat & psx_i_mask) psx_next_event = 0;   /* take it at the next safe point */
}

/* I_MASK for native code: the libraries' replacements enable interrupts here, not by register. */
void psx_irq_set_mask(uint32_t mask) {
    psx_i_mask = mask & 0x7FFu;
    if (psx_i_stat & psx_i_mask) psx_next_event = 0;
}

uint32_t psx_irq_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c; (void)size;
    return (physical & ~3u) == 0x1F801070u ? psx_i_stat : psx_i_mask;
}

void psx_irq_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c; (void)size;
    if ((physical & ~3u) == 0x1F801070u) psx_i_stat &= value & 0x7FFu;
    else psx_irq_set_mask(value);
    if (psx_i_stat & psx_i_mask) psx_next_event = 0;
}

void psx_irq_check(psx_cpu *c, uint32_t pc) {
    uint32_t pending = psx_i_stat & psx_i_mask;
    uint32_t sr = c->cop0[COP0_SR];
    if (pending) c->cop0[COP0_CAUSE] |= 0x400u; else c->cop0[COP0_CAUSE] &= ~0x400u;
    if (!pending || !(sr & 1u) || !(sr & 0x400u) || psx_bios_in_exception()) return;
    psx_bios_interrupt(c, pc);
}
