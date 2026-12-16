/* psyq-recomp runtime: native libgpu replacements (Phase 4).
 *
 * Written from the behaviour of the library as the first game's copy is observed to work
 * and from psx-spx's GPU chapters; nothing here is library code. First slices: the two
 * pure attribute assemblers, which only pack their arguments into the texture-page and
 * CLUT identifier bit layouts and touch no hardware.
 *
 * Each replacement charges the cycles its guest body charged (the emitter's block sums
 * on the path taken). */
#include "psx.h"

/* The texture-page identifier: the page's x in 64-word steps from a2's low
 * bits, its y halves from a3's bits 8 and 9, the semi-transparency mode
 * a1 at bits 5..6 and the colour mode a0 at bits 7..8. */
void psx_libgpu_texture_page(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 15;
    c->r[2] = ((c->r[4] & 3u) << 7) | ((c->r[5] & 3u) << 5) | ((c->r[7] & 0x100u) >> 4)
            | ((c->r[6] & 0x3FFu) >> 6) | ((c->r[7] & 0x200u) << 2);
}

/* The CLUT identifier for the position (a0, a1): the y in the high bits,
 * the x in 16-word steps in the low six. */
void psx_libgpu_clut_id(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 6;
    c->r[2] = ((c->r[5] << 6) | (((uint32_t)((int32_t)c->r[4] >> 4)) & 0x3Fu)) & 0xFFFFu;
}
