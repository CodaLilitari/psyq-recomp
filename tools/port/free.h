/* For the builds in which code takes no time (PSX_FREE), so that a run goes the same way whatever the code is made of: the time
 * itself, and what the original finds there instead of leftovers. Included by follow.c, and by capture.c for such a run.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#ifndef PORT_FREE_H
#define PORT_FREE_H

enum { CALL_COST = 200 };                               /* cycles of a native function's call, besides what it takes itself */

uint32_t psx_idle_loops;

/* When the next event comes: capture.c keeps that from the code for a while. */
static uint64_t event_after(void);

/* For a loop that waits for an interrupt, in the recompiled code or in C (port_wait) */
void psx_idle(psx_cpu *c, uint32_t pc) {
    psx_idle_loops = 0;
    if (c->cycles < event_after()) c->cycles = event_after();
    psx_events(c, pc);
}

static void time_passes(psx_cpu *c) {
    psx_idle_loops = 0;
    c->cycles += CALL_COST;
}

/* As the original's function begins. If it reads a variable that it has never set, it finds what others have left there, and C
 * cannot know what that is: it has 0. So the original finds 0 there, too. */
static void forget(const psx_cpu *c, const spy_shape *s) {
    const uint32_t from = c->r[29] - s->own_stack;
    if ((from & 0x1FFFFC00u) != 0x1F800000u) {
        const uint32_t offset = from & psx_ram_mask & ~3u;
        if (s->own_stack <= psx_ram_size() - offset) memset(psx_ram + offset, 0, s->own_stack);
    } else if (s->own_stack <= PSX_SCRATCH_SIZE - (from & 0x3FFu)) {
        memset(psx_scratchpad + (from & 0x3FCu), 0, s->own_stack);
    }
}

/* The same goes for memory that the game gives out (port_fresh). `asked`: what the function was called with. */
static void make_fresh(const psx_cpu *c, const spy_shape *s, const uint32_t asked[4]) {
    if (!s->gives_memory || !c->r[2]) return;
    const uint32_t bytes = (asked[s->gives_memory - 1] + 3) & ~3u, memory = c->r[2] & psx_ram_mask;
    if (bytes <= psx_ram_size() - memory) memset(psx_ram + memory, 0, bytes);
}

#endif
