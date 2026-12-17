/* psyq-recomp runtime: native libetc replacements (Phase 4).
 *
 * Written from the behaviour of the library as the first game's copy is observed to work
 * (its identification notes say which registers and strings mark it) and from the register
 * descriptions in psx-spx; nothing here is library code. The library's own data words stay
 * where the game linked them: a layout of guest addresses says where they are, so the
 * recompiled library functions that share them (the vblank handler above all) keep working
 * alongside the replacement.
 *
 * One guest behaviour is not reproduced: if the counter never advances (the vblank interrupt
 * masked off for a long stretch), the library's wait gives up after a count of loop passes,
 * prints "VSync: timeout" and returns anyway. Here the wait runs on events, so a counter
 * that can never advance ends in the runtime's spin stop instead. A game that relies on the
 * timeout would need it modelled; none is known to yet.
 */
#include "psx.h"

/* Read a hardware counter through the data word that holds its address, twice, until two
 * reads agree: the library does this because a running counter can change between the
 * read and its use. Here reads cannot tear (time moves only at event checks), but the
 * shape costs nothing and stays honest if that ever changes. */
static uint32_t stable_read(psx_cpu *c, uint32_t pc, uint32_t pointer_word) {
    uint32_t address = psx_lw(c, pointer_word, pc);
    uint32_t first, second;
    do {
        first = psx_lw(c, address, pc);
        second = psx_lw(c, address, pc);
    } while (first != second);
    return first;
}

static void wait_counter(psx_cpu *c, uint32_t pc, uint32_t counter, uint32_t target) {
    while ((int32_t)psx_lw(c, counter, pc) < (int32_t)target)
        psx_wait_event(c, pc);
}

void psx_libetc_vsync(psx_cpu *c, uint32_t pc, const psx_libetc_vsync_layout *l) {
    int32_t mode = (int32_t)c->r[4];
    uint32_t timer = stable_read(c, pc, l->timer_ptr);
    uint32_t elapsed = (timer - psx_lw(c, l->last_timer, pc)) & 0xFFFFu;
    if (mode < 0) {
        c->r[2] = psx_lw(c, l->counter, pc);
        return;
    }
    if (mode == 1) {
        c->r[2] = elapsed;
        return;
    }
    uint32_t last = psx_lw(c, l->last_counter, pc);
    wait_counter(c, pc, l->counter, mode == 0 ? last : last + (uint32_t)mode - 1u);
    uint32_t gpustat = psx_lw(c, l->gpustat_ptr, pc);
    uint32_t sample = psx_lw(c, gpustat, pc);
    wait_counter(c, pc, l->counter, psx_lw(c, l->counter, pc) + 1u);
    if (sample & 0x400000u) {
        /* Interlaced display: also wait for GPUSTAT's top bit to change from the sample. */
        while (!((psx_lw(c, gpustat, pc) ^ sample) & 0x80000000u))
            psx_wait_event(c, pc);
    }
    psx_sw(c, l->last_counter, psx_lw(c, l->counter, pc), pc);
    psx_sw(c, l->last_timer, stable_read(c, pc, l->timer_ptr), pc);
    c->r[2] = elapsed;
}

void psx_libetc_swap_halfword(psx_cpu *c, uint32_t pc, const psx_libetc_swap_layout *l) {
    c->cycles += 15;
    uint32_t at = psx_lw(c, l->ptr_word, pc);
    c->r[2] = psx_lhu(c, at, pc);
    psx_sh(c, at, c->r[4], pc);
}

void psx_libetc_get_halfword(psx_cpu *c, uint32_t pc, const psx_libetc_halfword_layout *l) {
    c->cycles += 8;
    c->r[2] = psx_lhu(c, l->addr, pc);
}
