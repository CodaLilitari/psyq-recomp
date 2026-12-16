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

/* The image load: run the layout's guard over the rect at a0 under the
 * layout's name, then dispatch through the queue table the layout's word
 * points to: its +32 word and the rect and data go to its +8 worker with
 * command 8. The worker's answer is the answer. */
void psx_libgpu_load_image(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *l) {
    uint32_t rect = c->r[4], data = c->r[5];
    c->cycles += 13;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    c->r[4] = l->load_name;
    c->r[5] = rect;
    psx_call(c, l->guard, pc);
    c->cycles += 21;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 32u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = rect;
    c->r[6] = 8;
    c->r[7] = data;
    psx_call(c, worker, pc);
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The CLUT identifier for the position (a0, a1): the y in the high bits,
 * the x in 16-word steps in the low six. */
void psx_libgpu_clut_id(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 6;
    c->r[2] = ((c->r[5] << 6) | (((uint32_t)((int32_t)c->r[4] >> 4)) & 0x3Fu)) & 0xFFFFu;
}
