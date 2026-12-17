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

/* The rect debug guard (name, rect): the debug byte at the layout's base
 * decides. Level 1 checks the rect against the limits at base+2 and
 * base+4 (width and right edge, height and bottom edge, then signs) and
 * prints the warning string and the rect through the print pointer the
 * layout's word holds when a check fails; level 2 prints the info string
 * and the rect unconditionally; anything else returns at once. */
void psx_libgpu_rect_guard(psx_cpu *c, uint32_t pc, const psx_libgpu_guard_layout *l) {
    uint32_t name = c->r[4], rect = c->r[5];
    c->cycles += 16;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[16], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    uint32_t level = psx_lbu(c, l->debug_base, pc);
    uint32_t message;
    if (level == 1) {
        int32_t w = (int32_t)psx_lh(c, rect + 4u, pc);
        int32_t limit_x = (int32_t)psx_lh(c, l->debug_base + 2u, pc);
        c->cycles += 14;
        if (limit_x < w) goto warn;
        int32_t x = (int32_t)psx_lh(c, rect, pc);
        c->cycles += 10;
        if (limit_x < (int32_t)((uint32_t)w + (uint32_t)x)) goto warn;
        int32_t y = (int32_t)psx_lh(c, rect + 2u, pc);
        int32_t limit_y = (int32_t)psx_lh(c, l->debug_base + 4u, pc);
        c->cycles += 14;
        if (limit_y < y) goto warn;
        int32_t h = (int32_t)psx_lh(c, rect + 6u, pc);
        c->cycles += 10;
        if (limit_y < (int32_t)((uint32_t)y + (uint32_t)h)) goto warn;
        c->cycles += 2;
        if (w <= 0) goto warn;
        c->cycles += 2;
        if (x < 0) goto warn;
        c->cycles += 2;
        if (y < 0) goto warn;
        c->cycles += 2;
        if (h > 0) goto done;
      warn:
        c->cycles += 3;
        message = l->str_warn;
    } else {
        c->cycles += 3;
        if (level != 2) {
            c->cycles += 2;
            goto done;
        }
        c->cycles += 2;
        message = l->str_info;
    }
    c->cycles += 9;
    c->r[4] = message;
    c->r[5] = name;
    psx_call(c, psx_lw(c, l->print_word, pc), pc);
    c->cycles += 31;
    c->r[5] = psx_lh(c, rect, pc);
    c->r[6] = psx_lh(c, rect + 2u, pc);
    c->r[7] = psx_lh(c, rect + 4u, pc);
    psx_sw(c, sp + 16u, psx_lh(c, rect + 6u, pc), pc);
    c->r[4] = l->str_rect;
    psx_call(c, psx_lw(c, l->print_word, pc), pc);
  done:
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[16] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 32u;
}

/* One CLUT row load: build the (a1, a2, width, 1) rect on the stack, load
 * the data at a0 into it through the layout's load entry, and answer the
 * layout's CLUT identifier for the position, as a halfword. */
static void load_clut_row(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *l, uint32_t width) {
    uint32_t data = c->r[4], x = c->r[5], y = c->r[6];
    c->cycles += 23;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[16], pc);
    psx_sw(c, sp + 28u, c->r[17], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    psx_sh(c, sp + 16u, x, pc);
    psx_sh(c, sp + 18u, y, pc);
    psx_sh(c, sp + 20u, width, pc);
    psx_sh(c, sp + 22u, 1, pc);
    c->r[4] = sp + 16u;
    c->r[5] = data;
    psx_call(c, l->load_image, pc);
    c->cycles += 3;
    c->r[4] = x;
    c->r[5] = y;
    psx_call(c, l->attribute, pc);
    c->cycles += 18;
    c->r[2] &= 0xFFFFu;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[17] = psx_lw(c, sp + 28u, pc);
    c->r[16] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 40u;
}

void psx_libgpu_load_clut_256(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *l) {
    load_clut_row(c, pc, l, 256);
}

void psx_libgpu_load_clut_16(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *l) {
    load_clut_row(c, pc, l, 16);
}

/* The texture load: the rect (a3, stack5, scaled stack6, stack7) is built
 * on the stack, the data at a0 loaded into it, and the layout's
 * texture-page identifier for (mode, a2, a3, stack5) answered as a
 * halfword. The width scale follows the colour mode a1: mode 0 quarters
 * it (rounding toward zero), mode 1 halves it the same way, mode 2 keeps
 * it; other modes leave the width slot unwritten, as the guest does. */
void psx_libgpu_load_texture(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *l) {
    uint32_t data = c->r[4];
    int32_t mode = (int32_t)c->r[5];
    uint32_t m2 = c->r[6], m3 = c->r[7];
    uint32_t entry_sp = c->r[29];
    c->cycles += 38;
    c->r[29] -= 48u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 36u, c->r[19], pc);
    uint32_t s5 = psx_lw(c, entry_sp + 16u, pc);
    uint32_t w_in = psx_lw(c, entry_sp + 20u, pc);
    uint32_t h = psx_lw(c, entry_sp + 24u, pc);
    psx_sw(c, sp + 24u, c->r[16], pc);
    psx_sw(c, sp + 32u, c->r[18], pc);
    psx_sw(c, sp + 28u, c->r[17], pc);
    psx_sw(c, sp + 40u, c->r[31], pc);
    psx_sh(c, sp + 16u, m3, pc);
    psx_sh(c, sp + 22u, h, pc);
    psx_sh(c, sp + 18u, s5, pc);
    if (mode == 1) {
        c->cycles += 6;
        psx_sh(c, sp + 20u, (uint32_t)((int32_t)(w_in + (w_in >> 31)) >> 1), pc);
        c->cycles += 1;
    } else {
        c->cycles += 3;
        if (mode >= 2) {
            c->cycles += 3;
            if (mode == 2) {
                c->cycles += 2;
                psx_sh(c, sp + 20u, w_in, pc);
                c->cycles += 1;
            } else {
                c->cycles += 2;
            }
        } else if (mode == 0) {
            c->cycles += 2 + 2;
            uint32_t w = w_in;
            if ((int32_t)w_in < 0) {
                c->cycles += 1;
                w = w_in + 3u;
            }
            c->cycles += 4;
            psx_sh(c, sp + 20u, (uint32_t)((int32_t)w >> 2), pc);
            c->cycles += 1;
        } else {
            c->cycles += 2 + 2;
        }
    }
    c->cycles += 2;
    c->r[4] = sp + 16u;
    c->r[5] = data;
    psx_call(c, l->load_image, pc);
    c->cycles += 5;
    c->r[4] = (uint32_t)mode;
    c->r[5] = m2;
    c->r[6] = m3;
    c->r[7] = s5;
    psx_call(c, l->attribute, pc);
    c->cycles += 28;
    c->r[2] &= 0xFFFFu;
    c->r[31] = psx_lw(c, sp + 40u, pc);
    c->r[19] = psx_lw(c, sp + 36u, pc);
    c->r[18] = psx_lw(c, sp + 32u, pc);
    c->r[17] = psx_lw(c, sp + 28u, pc);
    c->r[16] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 48u;
}

/* The 20-byte structure setter: a1, a2, a3 and the stack word become the
 * halfwords at +0, +2, +4 and +6 of the structure at a0, the halfwords
 * at +8..+14 and the bytes at +16..+19 are zeroed, and a0 is answered. */
void psx_libgpu_set_prim20(psx_cpu *c, uint32_t pc) {
    uint32_t dst = c->r[4];
    c->cycles += 31;
    psx_sh(c, dst, c->r[5], pc);
    psx_sh(c, dst + 2u, c->r[6], pc);
    psx_sh(c, dst + 4u, c->r[7], pc);
    psx_sh(c, dst + 6u, psx_lw(c, c->r[29] + 16u, pc), pc);
    psx_sh(c, dst + 8u, 0, pc);
    psx_sh(c, dst + 10u, 0, pc);
    psx_sh(c, dst + 12u, 0, pc);
    psx_sh(c, dst + 14u, 0, pc);
    psx_sb(c, dst + 16u, 0, pc);
    psx_sb(c, dst + 17u, 0, pc);
    psx_sb(c, dst + 18u, 0, pc);
    psx_sb(c, dst + 19u, 0, pc);
    c->r[2] = dst;
}

/* The flag-word getter: answers the word at the layout's address. */
void psx_libgpu_get_flag_word(psx_cpu *c, uint32_t pc, const psx_libgpu_flag_layout *l) {
    c->cycles += 8;
    c->r[2] = psx_lw(c, l->flag_word, pc);
}

/* The 28-byte structure setter: a1, a2, a3 and the stack word become the
 * halfwords at +0, +2, +4 and +6 of the structure at a0 (a1 and a2 again
 * at +8 and +10), the halfword at +20 takes 10, the byte at +22 takes 1,
 * the byte at +23 records whether the stack word is under the limit the
 * layout's flag word selects (257 when it reads zero, else 289), the
 * remaining halfwords and bytes are zeroed, and a0 is answered. */
void psx_libgpu_set_prim28(psx_cpu *c, uint32_t pc, const psx_libgpu_prim28_layout *l) {
    uint32_t dst = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    uint32_t entry_sp = c->r[29];
    c->cycles += 23;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[18], pc);
    uint32_t s5 = psx_lw(c, entry_sp + 16u, pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 32u, c->r[20], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 36u, c->r[31], pc);
    psx_call(c, l->flag_getter, pc);
    c->cycles += 26;
    psx_sh(c, dst, a1, pc);
    psx_sh(c, dst + 2u, a2, pc);
    psx_sh(c, dst + 4u, a3, pc);
    psx_sh(c, dst + 12u, 0, pc);
    psx_sh(c, dst + 14u, 0, pc);
    psx_sh(c, dst + 16u, 0, pc);
    psx_sh(c, dst + 18u, 0, pc);
    psx_sb(c, dst + 25u, 0, pc);
    psx_sb(c, dst + 26u, 0, pc);
    psx_sb(c, dst + 27u, 0, pc);
    psx_sb(c, dst + 22u, 1, pc);
    psx_sh(c, dst + 6u, s5, pc);
    uint32_t under;
    if (c->r[2] == 0) {
        c->cycles += 1;
        under = (int32_t)s5 < 257;
    } else {
        c->cycles += 2;
        under = (int32_t)s5 < 289;
    }
    c->cycles += 44;
    psx_sb(c, dst + 23u, under, pc);
    psx_sh(c, dst + 8u, a1, pc);
    psx_sh(c, dst + 10u, a2, pc);
    psx_sh(c, dst + 20u, 10, pc);
    psx_sb(c, dst + 24u, 0, pc);
    c->r[2] = dst;
    c->r[31] = psx_lw(c, sp + 36u, pc);
    c->r[20] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The one-rect dispatch: at debug level 2 and up it prints the layout's
 * name with the argument at a0 through the layout's print pointer, then
 * calls the worker at +60 of the queue table the layout's word points
 * to, with the arguments as given. The worker's answer is the answer. */
void psx_libgpu_dispatch60(psx_cpu *c, uint32_t pc, const psx_libgpu_dispatch_layout *l) {
    uint32_t arg = c->r[4];
    c->cycles += 14;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 11;
        c->r[5] = arg;
        c->r[4] = l->str_name;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 15;
    uint32_t table = psx_lw(c, l->table_word, pc);
    uint32_t worker = psx_lw(c, table + 60u, pc);
    c->r[4] = arg;
    psx_call(c, worker, pc);
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The fill dispatch: guard the rect at a0 under the layout's name, pack
 * the colour bytes a3, a2, a1 high to low, and call the queue table's +8
 * worker with its +12 word, the rect, command 8 and the packed colour.
 * The worker's answer is the answer. */
void psx_libgpu_fill_rect(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *l) {
    uint32_t rect = c->r[4];
    uint32_t colour = ((c->r[7] & 0xFFu) << 16) | ((c->r[6] & 0xFFu) << 8) | (c->r[5] & 0xFFu);
    c->cycles += 19;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    c->r[4] = l->load_name;
    c->r[5] = rect;
    psx_call(c, l->guard, pc);
    c->cycles += 27;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 12u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = rect;
    c->r[6] = 8;
    c->r[7] = colour;
    psx_call(c, worker, pc);
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The +8 dispatch: guard the rect at a0 under the layout's name, then
 * call the queue table's +8 worker with the table's +28 word, the rect,
 * 8, and a1 as given. Answers as the worker does. */
void psx_libgpu_dispatch8(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *l) {
    uint32_t rect = c->r[4], extra = c->r[5];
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
    c->r[4] = psx_lw(c, table + 28u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = rect;
    c->r[6] = 8;
    c->r[7] = extra;
    psx_call(c, worker, pc);
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The mode-byte setter: the layout's base byte is the mode, the next
 * byte the debug level. At level 2 and up it prints the layout's name
 * with a0. When a0 differs from the stored byte it runs the queue
 * table's +52 worker with 1, stores a0's low byte, and runs the
 * layout's sync entry with (2, 0). Answers the byte that was there
 * when it was entered, either way. */
void psx_libgpu_set_mode_byte(psx_cpu *c, uint32_t pc, const psx_libgpu_mode_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 24;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    uint32_t level = psx_lbu(c, l->mode_byte + 1u, pc);
    uint32_t before = psx_lbu(c, l->mode_byte, pc);
    if (level >= 2) {
        c->cycles += 11;
        c->r[4] = l->str_name;
        c->r[5] = value;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 8;
    if (value != psx_lbu(c, l->mode_byte, pc)) {
        c->cycles += 15;
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = 1;
        psx_call(c, psx_lw(c, table + 52u, pc), pc);
        c->cycles += 5;
        c->r[4] = 2;
        c->r[5] = 0;
        psx_sb(c, l->mode_byte, value, pc);
        psx_call(c, l->sync, pc);
        c->cycles += 1;
    }
    c->cycles += 22;
    c->r[2] = before;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The flagged fill: the fill dispatch again, but the packed colour
 * carries the top bit (0x80000000) as well. Answers as the worker does. */
void psx_libgpu_fill_rect_flagged(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *l) {
    uint32_t rect = c->r[4];
    uint32_t colour = 0x80000000u | ((c->r[7] & 0xFFu) << 16) | ((c->r[6] & 0xFFu) << 8) | (c->r[5] & 0xFFu);
    c->cycles += 19;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    c->r[4] = l->load_name;
    c->r[5] = rect;
    psx_call(c, l->guard, pc);
    c->cycles += 29;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 12u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = rect;
    c->r[6] = 8;
    c->r[7] = colour;
    psx_call(c, worker, pc);
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The pair dispatch: take the byte at a0+3, run the queue table's +60
 * worker with 0, then its +20 worker with (a0+4, the byte). Answers as
 * the second worker does. */
void psx_libgpu_dispatch_pair(psx_cpu *c, uint32_t pc, const psx_libgpu_table_layout *l) {
    uint32_t at = c->r[4];
    c->cycles += 26;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    uint32_t table = psx_lw(c, l->table_word, pc);
    uint32_t first = psx_lw(c, table + 60u, pc);
    uint32_t byte = psx_lbu(c, at + 3u, pc);
    c->r[4] = 0;
    psx_call(c, first, pc);
    c->cycles += 15;
    table = psx_lw(c, l->table_word, pc);
    c->r[4] = at + 4u;
    c->r[5] = byte;
    psx_call(c, psx_lw(c, table + 20u, pc), pc);
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The state copy: run the layout's copy entry with (a0, the layout's
 * source, 92) and answer a0. */
void psx_libgpu_copy_state(psx_cpu *c, uint32_t pc, const psx_libgpu_copy_layout *l) {
    uint32_t at = c->r[4];
    c->cycles += 10;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    c->r[5] = l->source;
    c->r[6] = l->size;
    psx_call(c, l->copy, pc);
    c->cycles += 13;
    c->r[2] = at;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The print-then-+8 dispatch: at debug level 2 and up print the
 * layout's name with a0, then call the queue table's +8 worker with
 * (its +24 word, a0, 0, 0). Answers as the worker does. */
void psx_libgpu_print_dispatch8(psx_cpu *c, uint32_t pc, const psx_libgpu_dispatch_layout *l) {
    uint32_t at = c->r[4];
    c->cycles += 14;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 11;
        c->r[4] = l->str_name;
        c->r[5] = at;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 21;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 24u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = at;
    c->r[6] = 0;
    c->r[7] = 0;
    psx_call(c, worker, pc);
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The link dispatch: at debug level 2 and up print the layout's name
 * with (a0, a1); run the queue table's +44 worker with (a0, a1); then
 * link: the word at the layout's link word gets the next address (low
 * 24 bits) under a count of 4 in the top byte, and the word at a0
 * gets the link word's own low 24 bits. Answers a0. */
void psx_libgpu_link_dispatch(psx_cpu *c, uint32_t pc, const psx_libgpu_link_layout *l) {
    uint32_t at = c->r[4], extra = c->r[5];
    c->cycles += 17;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 12;
        c->r[4] = l->str_name;
        c->r[5] = at;
        c->r[6] = extra;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 15;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = at;
    c->r[5] = extra;
    psx_call(c, psx_lw(c, table + 44u, pc), pc);
    c->cycles += 32;
    psx_sw(c, l->link_word, (l->link_next & 0x00FFFFFFu) | 0x04000000u, pc);
    psx_sw(c, at, l->link_word & 0x00FFFFFFu, pc);
    c->r[2] = at;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The state store: at debug level 2 and up print the layout's name
 * with a0; run the layout's set-up entry with (a0+28, a0); set the low
 * 24 bits of the word at a0+28; run the queue table's +8 worker with
 * (its +24 word, a0+28, 64, 0); then copy the 92 bytes at a0 to the
 * layout's state (14 bytes past its debug base) through its copy
 * entry. Answers a0. */
void psx_libgpu_store_state(psx_cpu *c, uint32_t pc, const psx_libgpu_store_layout *l) {
    uint32_t at = c->r[4];
    c->cycles += 20;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 11;
        c->r[4] = l->str_name;
        c->r[5] = at;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 4;
    c->r[4] = at + 28u;
    c->r[5] = at;
    psx_call(c, l->setup, pc);
    c->cycles += 31;
    psx_sw(c, at + 28u, psx_lw(c, at + 28u, pc) | 0x00FFFFFFu, pc);
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 24u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = at + 28u;
    c->r[6] = 64;
    c->r[7] = 0;
    psx_call(c, worker, pc);
    c->cycles += 4;
    c->r[4] = l->debug_base + 14u;
    c->r[5] = at;
    c->r[6] = 92;
    psx_call(c, l->copy, pc);
    c->cycles += 23;
    c->r[2] = at;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The linked store: the state store's two-argument sibling. At debug
 * level 2 and up print the layout's name with (a0, a1); run the set-up
 * entry with (a1+28, a1); merge a0's low 24 bits into the word at
 * a1+28 (keeping its top byte); run the +8 worker with (its +24 word,
 * a1+28, 64, 0); then copy a1's 92 bytes to the layout's state.
 * Answers as the copy does. */
void psx_libgpu_store_linked(psx_cpu *c, uint32_t pc, const psx_libgpu_store_layout *l) {
    uint32_t link = c->r[4], at = c->r[5];
    c->cycles += 23;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 12;
        c->r[4] = l->str_name;
        c->r[5] = link;
        c->r[6] = at;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 4;
    c->r[4] = at + 28u;
    c->r[5] = at;
    psx_call(c, l->setup, pc);
    c->cycles += 34;
    psx_sw(c, at + 28u, (psx_lw(c, at + 28u, pc) & 0xFF000000u) | (link & 0x00FFFFFFu), pc);
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = psx_lw(c, table + 24u, pc);
    uint32_t worker = psx_lw(c, table + 8u, pc);
    c->r[5] = at + 28u;
    c->r[6] = 64;
    c->r[7] = 0;
    psx_call(c, worker, pc);
    c->cycles += 4;
    c->r[4] = l->debug_base + 14u;
    c->r[5] = at;
    c->r[6] = 92;
    psx_call(c, l->copy, pc);
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The graphics reset, keyed on a0's low three bits. Modes 0 and 3
 * first run the layout's register entry with (its string, its
 * argument, the state base); modes 0, 3 and 5 then initialise: zero
 * 128 state bytes through the fill, run the second reset entry, run
 * the install entry with the queue table's low 24 bits, ask the mode
 * entry (with the original a0) for the mode byte, store it with a 1
 * after it, look the two dimension halfwords up in the layout's
 * tables by the mode, and fill the rest of the state with 0xFF (92
 * bytes at +16, 20 at +108); they answer the mode byte. The other
 * modes print at debug level 2 and up and run the table's +52 worker
 * with 1, answering as it does. */
void psx_libgpu_reset_graph(psx_cpu *c, uint32_t pc, const psx_libgpu_reset_layout *l) {
    uint32_t arg = c->r[4];
    uint32_t mode = arg & 7u;
    c->cycles += 11;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (mode == 3 || mode == 0 || mode == 5) {
        if (mode != 3) c->cycles += 5;
        if (mode == 3 || mode == 0) {
            c->cycles += 7;
            c->r[4] = l->str_reg;
            c->r[5] = l->reg_arg;
            c->r[6] = l->state_base;
            psx_call(c, l->reg, pc);
        }
        c->cycles += 6;
        c->r[4] = l->state_base;
        c->r[5] = 0;
        c->r[6] = 128;
        psx_call(c, l->fill, pc);
        c->cycles += 2;
        psx_call(c, l->reset2, pc);
        c->cycles += 10;
        c->r[4] = psx_lw(c, l->table_word, pc) & 0x00FFFFFFu;
        psx_call(c, l->install, pc);
        c->cycles += 2;
        c->r[4] = arg;
        psx_call(c, l->getmode, pc);
        c->cycles += 39;
        psx_sb(c, l->state_base, c->r[2], pc);
        uint32_t video = psx_lbu(c, l->state_base, pc);
        psx_sb(c, l->state_base + 1u, 1, pc);
        uint32_t half1 = psx_lhu(c, l->wtab + video * 4u, pc);
        video = psx_lbu(c, l->state_base, pc);
        psx_sh(c, l->state_base + 4u, half1, pc);
        uint32_t half2 = psx_lhu(c, l->htab + video * 4u, pc);
        psx_sh(c, l->state_base + 6u, half2, pc);
        c->r[4] = l->state_base + 16u;
        c->r[5] = 0xFFFFFFFFu;
        c->r[6] = 92;
        psx_call(c, l->fill, pc);
        c->cycles += 4;
        c->r[4] = l->state_base + 108u;
        c->r[5] = 0xFFFFFFFFu;
        c->r[6] = 20;
        psx_call(c, l->fill, pc);
        c->cycles += 7;
        c->r[2] = psx_lbu(c, l->state_base, pc);
    } else {
        c->cycles += 17;
        if (psx_lbu(c, l->state_base + 2u, pc) >= 2) {
            c->cycles += 11;
            c->r[4] = l->str_name;
            c->r[5] = arg;
            psx_call(c, psx_lw(c, l->print_word, pc), pc);
        }
        c->cycles += 15;
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = 1;
        psx_call(c, psx_lw(c, table + 52u, pc), pc);
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The move dispatch: guard the rect at a0 under the layout's name; an
 * empty width or height (the halfwords at +4/+6) answers -1 at once.
 * Otherwise build the packet at the layout's address — its first word
 * and its +8 word from the rect's two words, its +4 word from a2 high
 * and a1 low — and run the queue table's +8 worker with (its +24
 * word, the packet address less 8, 20, 0). */
void psx_libgpu_move_dispatch(psx_cpu *c, uint32_t pc, const psx_libgpu_move_layout *l) {
    uint32_t rect = c->r[4], low = c->r[5], high = c->r[6];
    c->cycles += 16;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    c->r[4] = l->load_name;
    c->r[5] = rect;
    psx_call(c, l->guard, pc);
    c->cycles += 8;
    int done = 0;
    if (psx_lh(c, rect + 4u, pc) == 0) {
        c->r[2] = 0xFFFFFFFFu;
        done = 1;
    } else {
        c->cycles += 8;
        if (psx_lh(c, rect + 6u, pc) == 0) {
            c->cycles += 2;
            c->r[2] = 0xFFFFFFFFu;
            done = 1;
        }
    }
    if (!done) {
        c->cycles += 41;
        psx_sw(c, l->packet + 4u, (high << 16) | (low & 0xFFFFu), pc);
        psx_sw(c, l->packet, psx_lw(c, rect, pc), pc);
        psx_sw(c, l->packet + 8u, psx_lw(c, rect + 4u, pc), pc);
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = psx_lw(c, table + 24u, pc);
        uint32_t worker = psx_lw(c, table + 8u, pc);
        c->r[5] = l->packet - 8u;
        c->r[6] = 20;
        c->r[7] = 0;
        psx_call(c, worker, pc);
    }
    c->cycles += 22;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The font flush: render one of the layout's 48-byte text streams
 * into 16-byte character packets. The stream is chosen by a0 when it
 * is in range of the layout's count word, else by its current-index
 * word (a stream with no text there answers 0). The stream's fields:
 * +7 a flag byte, +8/+10 the origin, +12/+14 the extent, +28 the
 * remaining count, +32 the packet pointer, +36 the text, +44 a wrap
 * flag. Characters advance 8 pixels (tab 32, wrapping at the extent
 * unless the flag forbids it); newline and wrapping move down 8,
 * stopping at the lower extent; "~c" followed by three digit
 * characters sets the colour (each digit less '0', shifted left 4;
 * the default is 128,128,128). Other characters map to 8x8 font
 * cells (letters fold together) and emit a packet through the
 * layout's prim entry. At the end the prim entry may run once more
 * on the stream itself, the extent may be rewritten from what was
 * actually used, the flush entry runs on stream+16, the word at
 * stream+40 and the text's first byte are cleared, and stream+16 is
 * answered. */
void psx_libgpu_font_flush(psx_cpu *c, uint32_t pc, const psx_libgpu_font_layout *l) {
    uint32_t arg = c->r[4];
    c->cycles += 31;
    c->r[29] -= 80u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, 128, pc);
    psx_sw(c, sp + 32u, 128, pc);
    psx_sw(c, sp + 76u, c->r[31], pc);
    psx_sw(c, sp + 72u, c->r[30], pc);
    psx_sw(c, sp + 68u, c->r[23], pc);
    psx_sw(c, sp + 64u, c->r[22], pc);
    psx_sw(c, sp + 60u, c->r[21], pc);
    psx_sw(c, sp + 56u, c->r[20], pc);
    psx_sw(c, sp + 52u, c->r[19], pc);
    psx_sw(c, sp + 48u, c->r[18], pc);
    psx_sw(c, sp + 44u, c->r[17], pc);
    psx_sw(c, sp + 40u, c->r[16], pc);
    psx_sw(c, sp + 20u, 0, pc);
    psx_sw(c, sp + 36u, 128, pc);
    uint32_t index = arg;
    int chosen = 0;
    if ((int32_t)arg >= 0) {
        c->cycles += 10;
        if ((int32_t)arg < (int32_t)psx_lw(c, l->count_word, pc)) chosen = 1;
    }
    if (!chosen) {
        c->cycles += 20;
        index = psx_lw(c, l->cur_word, pc);
        if (psx_lw(c, l->structs + index * 48u + 36u, pc) == 0) {
            c->cycles += 2;
            c->r[2] = 0;
            goto epilogue;
        }
    }
    {
    uint32_t s = l->structs + index * 48u;
    c->cycles += 59;
    psx_sw(c, sp + 16u, s + 16u, pc);
    uint32_t text = psx_lw(c, s + 36u, pc);
    uint32_t left = psx_lw(c, s + 28u, pc);
    int32_t x = psx_lh(c, s + 8u, pc);
    int32_t y = psx_lh(c, s + 10u, pc);
    int32_t w = psx_lh(c, s + 12u, pc);
    int32_t h = psx_lh(c, s + 14u, pc);
    psx_sw(c, sp + 24u, (uint32_t)(y + h), pc);
    uint32_t prim = psx_lw(c, s + 32u, pc);
    uint32_t nowrap = psx_lw(c, s + 44u, pc);
    c->r[4] = s + 16u;
    psx_call(c, l->prim_setup, pc);
    int32_t xlimit = x + w;
    c->cycles += 2;
    for (;;) {
        c->cycles += 12;
        uint32_t byte = psx_lbu(c, text, pc);
        if ((int8_t)byte == 0) break;
        PSX_LOOP(c, pc + 0x284u);
        c->cycles += 2;
        if (left == 0) break;
        c->cycles += 4;
        int32_t ch = (int8_t)byte;
        int32_t newline = 0;
        if (ch == 32) {
            c->cycles += 1;
            x += 8;
            c->cycles += 3;
            if (x < xlimit) goto advance;
            c->cycles += 2;
            if (nowrap != 0) goto advance;
            c->cycles += 1;
            newline = 1;
            goto line_end;
        }
        c->cycles += 3;
        if (ch >= 33) {
            c->cycles += 3;
            if (ch == 126) {
                c->cycles += 9;
                text += 1u;
                if ((int8_t)psx_lb(c, text, pc) != 99) goto line_end;
                c->cycles += 31;
                text += 1u;
                int32_t d1 = (int8_t)psx_lb(c, text, pc);
                text += 1u;
                int32_t d2 = (int8_t)psx_lb(c, text, pc);
                text += 1u;
                psx_sw(c, sp + 28u, (uint32_t)((d1 - 48) << 4), pc);
                int32_t d3 = (int8_t)psx_lb(c, text, pc);
                psx_sw(c, sp + 32u, (uint32_t)((d2 - 48) << 4), pc);
                psx_sw(c, sp + 36u, (uint32_t)((d3 - 48) << 4), pc);
                goto line_end;
            }
            goto glyph;
        }
        c->cycles += 2;
        if (ch == 9) {
            c->cycles += 2;
            x += 32;
            c->cycles += 3;
            if (x < xlimit) goto advance;
            c->cycles += 2;
            if (nowrap != 0) goto advance;
            c->cycles += 1;
            newline = 1;
            goto line_end;
        }
        c->cycles += 2;
        if (ch == 10) {
            c->cycles += 1;
            newline = 1;
            goto line_end;
        }
        c->cycles += 2;
    glyph:
        {
        c->cycles += 10;
        uint32_t ub = psx_lbu(c, text, pc);
        int32_t cell;
        if (ub - 97u < 26u) {
            c->cycles += 3;
            cell = (int8_t)ub - 64;
        } else {
            c->cycles += 2;
            cell = (int8_t)ub - 32;
        }
        c->cycles += 2;
        int32_t t = cell;
        if (cell < 0) {
            c->cycles += 1;
            t = cell + 15;
        }
        c->cycles += 44;
        int32_t row = t >> 4;
        int32_t col = cell - (row << 4);
        psx_sb(c, prim + 12u, (uint32_t)(col << 3), pc);
        psx_sb(c, prim + 13u, (uint32_t)(row << 3), pc);
        psx_sh(c, prim + 8u, (uint32_t)x, pc);
        psx_sh(c, prim + 10u, (uint32_t)y, pc);
        psx_sb(c, prim + 4u, psx_lbu(c, sp + 28u, pc), pc);
        psx_sb(c, prim + 5u, psx_lbu(c, sp + 32u, pc), pc);
        psx_sb(c, prim + 6u, psx_lbu(c, sp + 36u, pc), pc);
        c->r[4] = psx_lw(c, sp + 16u, pc);
        c->r[5] = prim;
        prim += 16u;
        psx_call(c, l->prim_set, pc);
        }
        c->cycles += 1;
        x += 8;
        c->cycles += 3;
        if (x < xlimit) goto advance;
        c->cycles += 2;
        if (nowrap != 0) goto advance;
        c->cycles += 1;
        newline = 1;
    line_end:
        c->cycles += 2;
        if (!newline) goto advance;
        c->cycles += 9;
        if ((int32_t)psx_lw(c, sp + 20u, pc) < x) {
            c->cycles += 2;
            psx_sw(c, sp + 20u, (uint32_t)x, pc);
        }
        c->cycles += 14;
        y += 8;
        x = psx_lh(c, s + 8u, pc);
        if (!(y < (int32_t)psx_lw(c, sp + 24u, pc))) break;
    advance:
        c->cycles += 2;
        text += 1u;
        left -= 1u;
    }
    c->cycles += 8;
    if (psx_lbu(c, s + 7u, pc) != 0) {
        c->cycles += 7;
        c->r[4] = psx_lw(c, sp + 16u, pc);
        c->r[5] = s;
        psx_call(c, l->prim_set, pc);
        c->cycles += 2;
        if (nowrap != 0) {
            c->cycles += 22;
            psx_sh(c, s + 12u, psx_lw(c, sp + 20u, pc) - psx_lhu(c, s + 8u, pc), pc);
            psx_sh(c, s + 14u, (uint32_t)(y - ((int32_t)psx_lhu(c, s + 10u, pc) - 8)), pc);
        }
    }
    c->cycles += 7;
    c->r[4] = psx_lw(c, sp + 16u, pc);
    psx_call(c, l->flush, pc);
    c->cycles += 14;
    c->r[2] = psx_lw(c, sp + 16u, pc);
    psx_sw(c, s + 40u, 0, pc);
    psx_sb(c, psx_lw(c, s + 36u, pc), 0, pc);
    }
epilogue:
    c->cycles += 52;
    c->r[31] = psx_lw(c, sp + 76u, pc);
    c->r[30] = psx_lw(c, sp + 72u, pc);
    c->r[23] = psx_lw(c, sp + 68u, pc);
    c->r[22] = psx_lw(c, sp + 64u, pc);
    c->r[21] = psx_lw(c, sp + 60u, pc);
    c->r[20] = psx_lw(c, sp + 56u, pc);
    c->r[19] = psx_lw(c, sp + 52u, pc);
    c->r[18] = psx_lw(c, sp + 48u, pc);
    c->r[17] = psx_lw(c, sp + 44u, pc);
    c->r[16] = psx_lw(c, sp + 40u, pc);
    c->r[29] += 80u;
}

/* The formatted print: append formatted text to one of the layout's
 * 48-byte streams (the same array the font flush renders). With a0 a
 * stream index in range of the count word, the format is a1 and the
 * arguments follow it; otherwise the current-index word names the
 * stream and a0 itself is the format. Text lands at the stream's +36
 * pointer plus its +40 used count, bounded by its +28 capacity (the
 * answer is -1 when full, else the used count at the end, with a
 * terminating zero stored). Conversions come from the layout's jump
 * table indexed by the specifier less 'X' (33 entries): signed
 * decimal with the 0xCCCCCCCD divide-by-ten, hex through the digit
 * string its word points to, a single character, and a string
 * measured by the length entry; a width and a leading zero pad as in
 * printf, and %% emits one '%'. Digits are built downward from the
 * argument-pointer slot on the stack. */
void psx_libgpu_font_print(psx_cpu *c, uint32_t pc, const psx_libgpu_print_layout *l) {
    uint32_t arg = c->r[4];
    uint32_t len = c->r[5];
    c->cycles += 29;
    uint32_t old_sp = c->r[29];
    psx_sw(c, old_sp, c->r[4], pc);
    psx_sw(c, old_sp + 4u, c->r[5], pc);
    psx_sw(c, old_sp + 8u, c->r[6], pc);
    psx_sw(c, old_sp + 12u, c->r[7], pc);
    c->r[29] -= 568u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 560u, c->r[31], pc);
    psx_sw(c, sp + 556u, c->r[21], pc);
    psx_sw(c, sp + 552u, c->r[20], pc);
    psx_sw(c, sp + 548u, c->r[19], pc);
    psx_sw(c, sp + 544u, c->r[18], pc);
    psx_sw(c, sp + 540u, c->r[17], pc);
    psx_sw(c, sp + 536u, c->r[16], pc);
    psx_sw(c, sp + 568u, arg, pc);
    psx_sw(c, sp + 528u, sp + 572u, pc);
    uint32_t fmt;
    int chosen = 0;
    if ((int32_t)arg >= 0) {
        c->cycles += 10;
        if ((int32_t)arg < (int32_t)psx_lw(c, l->count_word, pc)) chosen = 1;
    }
    if (chosen) {
        c->cycles += 7;
        fmt = psx_lw(c, sp + 572u, pc);
        psx_sw(c, sp + 528u, sp + 576u, pc);
    } else {
        c->cycles += 21;
        uint32_t cur = psx_lw(c, l->cur_word, pc);
        fmt = arg;
        psx_sw(c, sp + 568u, cur, pc);
        if (psx_lw(c, l->structs + cur * 48u + 36u, pc) == 0) {
            c->cycles += 2;
            c->r[2] = 0xFFFFFFFFu;
            goto epilogue;
        }
    }
    {
    uint32_t s = l->structs + psx_lw(c, sp + 568u, pc) * 48u;
    c->cycles += 26;
    if ((int32_t)psx_lw(c, s + 28u, pc) < (int32_t)psx_lw(c, s + 40u, pc)) {
        PSX_LOOP(c, pc + 0xC8u);
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
        goto epilogue;
    }
    c->cycles += 8;
    int32_t ch = (int8_t)psx_lb(c, fmt, pc);
    if (ch == 0) goto finish;
    c->cycles += 3;
    for (;;) {
        uint32_t width = 0, zpad = 0;
        c->cycles += 2;
        if (ch == 37) {
            c->cycles += 9;
            fmt += 1u;
            ch = (int8_t)psx_lb(c, fmt, pc);
            if (ch != 37) {
                c->cycles += 4;
                zpad = (ch == 48);
                for (;;) {
                    c->cycles += 4;
                    if ((uint32_t)(ch - 48) >= 10u) break;
                    PSX_LOOP(c, pc + 0x16Cu);
                    c->cycles += 11;
                    width = width * 10u + (uint32_t)(ch - 48);
                    fmt += 1u;
                    ch = (int8_t)psx_lb(c, fmt, pc);
                }
                c->cycles += 2;
                if ((int32_t)width <= 0) {
                    c->cycles += 1;
                    width = 1;
                }
                c->cycles += 3;
                uint32_t digits = sp + 528u;
                uint32_t spec = (uint32_t)(ch - 88);
                if (spec < 33u) {
                    c->cycles += 11;
                    uint32_t target = psx_lw(c, l->jump_table + spec * 4u, pc);
                    if (target == pc + 0x1A8u) {          /* d */
                        c->cycles += 15;
                        uint32_t ap = psx_lw(c, sp + 528u, pc);
                        uint32_t val = psx_lw(c, ap, pc);
                        psx_sw(c, sp + 528u, ap + 4u, pc);
                        uint32_t sign = 0;
                        if ((int32_t)val < 0) {
                            c->cycles += 3;
                            val = 0u - val;
                            sign = 45;
                        } else {
                            c->cycles += 1;
                        }
                        c->cycles += 1;
                        len = 0;
                        for (;;) {
                            c->cycles += 22;
                            uint32_t q = (uint32_t)(((uint64_t)val * 0xCCCCCCCDull) >> 32) >> 3;
                            digits -= 1u;
                            len += 1u;
                            psx_sb(c, digits, val - q * 10u + 48u, pc);
                            val = q;
                            c->cycles += 2;
                            if (val == 0) break;
                            PSX_LOOP(c, pc + 0x208u);
                        }
                        c->cycles += 2;
                        if (sign == 0) goto pad;
                        c->cycles += 5;
                        digits -= 1u;
                        psx_sb(c, digits, sign, pc);
                        len += 1u;
                        c->cycles += 1;
                        goto pad;
                    } else if (target == pc + 0x228u) {   /* x, X */
                        c->cycles += 14;
                        uint32_t ap = psx_lw(c, sp + 528u, pc);
                        uint32_t val = psx_lw(c, ap, pc);
                        psx_sw(c, sp + 528u, ap + 4u, pc);
                        len = 0;
                        c->cycles += 1;
                        digits -= 1u;
                        for (;;) {
                            c->cycles += 18;
                            uint32_t dt = psx_lw(c, l->hex_word, pc);
                            uint32_t db = psx_lbu(c, dt + (val & 15u), pc);
                            val >>= 4;
                            len += 1u;
                            psx_sb(c, digits, db, pc);
                            c->cycles += 2;
                            digits -= 1u;
                            if (val == 0) break;
                            PSX_LOOP(c, pc + 0x264u);
                        }
                        c->cycles += 4;
                        digits += 1u;
                        if (zpad != 0) {
                            c->cycles += 2;
                            if ((int32_t)len < (int32_t)width) {
                                for (;;) {
                                    c->cycles += 6;
                                    digits -= 1u;
                                    len += 1u;
                                    psx_sb(c, digits, 48, pc);
                                    if (!((int32_t)len < (int32_t)width)) break;
                                    PSX_LOOP(c, pc + 0x290u);
                                }
                                c->cycles += 4;
                                goto copy;
                            }
                            goto copy;
                        }
                    } else if (target == pc + 0x2A0u) {   /* c */
                        c->cycles += 18;
                        digits -= 1u;
                        uint32_t ap = psx_lw(c, sp + 528u, pc);
                        psx_sb(c, digits, psx_lbu(c, ap, pc), pc);
                        psx_sw(c, sp + 528u, ap + 4u, pc);
                        len = 1;
                    } else if (target == pc + 0x2C0u) {   /* s */
                        c->cycles += 16;
                        uint32_t ap = psx_lw(c, sp + 528u, pc);
                        digits = psx_lw(c, ap, pc);
                        psx_sw(c, sp + 528u, ap + 4u, pc);
                        c->r[4] = digits;
                        psx_call(c, l->strlen, pc);
                        c->cycles += 1;
                        len = c->r[2];
                    }
                    /* A1A0 and unlisted targets fall through. */
                }
                c->cycles += 1;
            pad:
                c->cycles += 2;
                if ((int32_t)len < (int32_t)width) {
                    for (;;) {
                        c->cycles += 24;
                        uint32_t used = psx_lw(c, s + 40u, pc);
                        psx_sb(c, psx_lw(c, s + 36u, pc) + used, 32, pc);
                        used += 1u;
                        psx_sw(c, s + 40u, used, pc);
                        if ((int32_t)psx_lw(c, s + 28u, pc) < (int32_t)used) {
                            PSX_LOOP(c, pc + 0x30Cu);
                            c->cycles += 2;
                            c->r[2] = 0xFFFFFFFFu;
                            goto epilogue;
                        }
                        c->cycles += 4;
                        width -= 1u;
                        if (!((int32_t)len < (int32_t)width)) break;
                        PSX_LOOP(c, pc + 0x31Cu);
                    }
                }
            copy:
                c->cycles += 4;
                len -= 1u;
                if (len != 0xFFFFFFFFu) {
                    c->cycles += 1;
                    for (;;) {
                        c->cycles += 29;
                        uint32_t out = psx_lbu(c, digits, pc);
                        digits += 1u;
                        uint32_t used = psx_lw(c, s + 40u, pc);
                        psx_sb(c, psx_lw(c, s + 36u, pc) + used, out, pc);
                        used += 1u;
                        psx_sw(c, s + 40u, used, pc);
                        if ((int32_t)psx_lw(c, s + 28u, pc) < (int32_t)used) {
                            PSX_LOOP(c, pc + 0x35Cu);
                            c->cycles += 2;
                            c->r[2] = 0xFFFFFFFFu;
                            goto epilogue;
                        }
                        c->cycles += 3;
                        len -= 1u;
                        if (len == 0xFFFFFFFFu) break;
                        PSX_LOOP(c, pc + 0x368u);
                    }
                }
                goto next;
            }
        }
        /* Plain character (and %%): emit it. */
        {
        c->cycles += 24;
        uint32_t used = psx_lw(c, s + 40u, pc);
        psx_sb(c, psx_lw(c, s + 36u, pc) + used, (uint32_t)ch, pc);
        used += 1u;
        psx_sw(c, s + 40u, used, pc);
        if ((int32_t)psx_lw(c, s + 28u, pc) < (int32_t)used) {
            c->cycles += 2;
            c->r[2] = 0xFFFFFFFFu;
            goto epilogue;
        }
        }
    next:
        c->cycles += 9;
        fmt += 1u;
        ch = (int8_t)psx_lb(c, fmt, pc);
        if (ch == 0) break;
        PSX_LOOP(c, pc + 0x37Cu);
    }
finish:
    c->cycles += 19;
    psx_sb(c, psx_lw(c, s + 36u, pc) + psx_lw(c, s + 40u, pc), 0, pc);
    c->r[2] = psx_lw(c, s + 40u, pc);
    }
epilogue:
    c->cycles += 37;
    c->r[31] = psx_lw(c, sp + 560u, pc);
    c->r[21] = psx_lw(c, sp + 556u, pc);
    c->r[20] = psx_lw(c, sp + 552u, pc);
    c->r[19] = psx_lw(c, sp + 548u, pc);
    c->r[18] = psx_lw(c, sp + 544u, pc);
    c->r[17] = psx_lw(c, sp + 540u, pc);
    c->r[16] = psx_lw(c, sp + 536u, pc);
    c->r[29] += 568u;
}

/* The draw-environment setter: a0 points at a 20-byte environment
 * (clip x/y/w/h, display x/y/w/h, three flag bytes and a mode byte).
 * At debug level 2 and up it prints the layout's name with a0. It
 * always sends the 0x05 command (the clip origin) through the queue
 * table's +16 worker. When the clip and the mode word differ from
 * the cached copy at the state (106 bytes past the layout's debug
 * base) it rebuilds the display-mode word (0x08000000 plus bits from
 * the layout's flag getter — whose answer it stores at env+18 — the
 * env flags, the byte after the debug base, the width class and the
 * height), sends it through the same worker, and marks env+18 with
 * 8. When the display rect then differs, or env+18 is not 8, it
 * computes the display window from the centring bytes and range
 * halfwords in the state (by width class and stored mode), clamps
 * it to the mode's limits, and sends the 0x06 and 0x07 commands.
 * Finally it copies the 20 environment bytes over the cached copy
 * through the layout's copy entry and answers a0. */
void psx_libgpu_set_draw_env(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_layout *l) {
    uint32_t env = c->r[4];
    uint32_t base = l->debug_base;
    uint32_t state = base + 106u;
    uint32_t mode = 0x08000000u;
    c->cycles += 21;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (psx_lbu(c, base, pc) >= 2) {
        c->cycles += 11;
        c->r[4] = l->str_name;
        c->r[5] = env;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 29;
    {
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = 0x05000000u | (psx_lhu(c, env, pc) & 0x3FFu)
                | ((psx_lhu(c, env + 2u, pc) & 0x3FFu) << 10);
        psx_call(c, psx_lw(c, table + 16u, pc), pc);
    }
    c->cycles += 13;
    if (psx_lw(c, base + 122u, pc) == psx_lw(c, env + 16u, pc)) {
        int same = 1;
        for (int k = 0; k < 4; k++) {
            c->cycles += 14;
            if ((int16_t)psx_lhu(c, state + (uint32_t)(2 * k), pc) != psx_lh(c, env + (uint32_t)(2 * k), pc)) { same = 0; break; }
        }
        if (same) goto disp_check;
    }
    c->cycles += 2;
    psx_call(c, l->getter, pc);
    c->cycles += 6;
    psx_sb(c, env + 18u, c->r[2], pc);
    if ((c->r[2] & 0xFFu) == 1) {
        c->cycles += 1;
        mode |= 0x0008u;
    }
    c->cycles += 8;
    if (psx_lbu(c, env + 17u, pc) != 0) {
        c->cycles += 1;
        mode |= 0x0010u;
    }
    c->cycles += 8;
    if (psx_lbu(c, env + 16u, pc) != 0) {
        c->cycles += 1;
        mode |= 0x0020u;
    }
    c->cycles += 9;
    if (psx_lbu(c, base + 1u, pc) != 0) {
        c->cycles += 1;
        mode |= 0x0080u;
    }
    c->cycles += 9;
    {
        int32_t w = psx_lh(c, env + 4u, pc);
        if (!(w < 281)) {
            c->cycles += 2;
            if (w < 353) {
                c->cycles += 2;
                mode |= 0x0001u;
            } else {
                c->cycles += 2;
                if (w < 401) {
                    c->cycles += 2;
                    mode |= 0x0040u;
                } else {
                    c->cycles += 2;
                    if (w < 561) {
                        c->cycles += 2;
                        mode |= 0x0002u;
                    } else {
                        c->cycles += 1;
                        mode |= 0x0003u;
                    }
                }
            }
        }
    }
    c->cycles += 12;
    {
        int32_t h = psx_lh(c, env + 6u, pc);
        int big;
        if (psx_lbu(c, env + 18u, pc) != 0) {
            big = !(h < 289);
        } else {
            c->cycles += 1;
            big = !(h < 257);
        }
        c->cycles += 2;
        if (big) {
            c->cycles += 1;
            mode |= 0x0024u;
        }
    }
    c->cycles += 15;
    {
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = mode;
        psx_call(c, psx_lw(c, table + 16u, pc), pc);
    }
    c->cycles += 3;
    psx_sb(c, env + 18u, 8, pc);
disp_check:
    {
    int same = 1;
    c->cycles += 16;
    if ((int16_t)psx_lhu(c, base + 114u, pc) != psx_lh(c, env + 8u, pc)) same = 0;
    for (int k = 1; same && k < 4; k++) {
        c->cycles += 14;
        if ((int16_t)psx_lhu(c, base + 114u + (uint32_t)(2 * k), pc) != psx_lh(c, env + 8u + (uint32_t)(2 * k), pc)) same = 0;
    }
    if (same) {
        c->cycles += 8;
        if (psx_lbu(c, env + 18u, pc) != 8) goto store;
    }
    }
    c->cycles += 2;
    psx_call(c, l->getter, pc);
    c->cycles += 10;
    psx_sb(c, env + 18u, c->r[2], pc);
    {
    int32_t top = psx_lh(c, env + 10u, pc);
    top += ((c->r[2] & 0xFFu) != 0) ? 19 : 0;
    if ((c->r[2] & 0xFFu) == 0) {
        c->cycles += 1;
        top = psx_lh(c, env + 10u, pc) + 16;
    }
    c->cycles += 8;
    int32_t dh = psx_lh(c, env + 14u, pc);
    int32_t bottom = top + dh;
    if (dh == 0) {
        c->cycles += 1;
        bottom = top + 240;
    }
    c->cycles += 9;
    int32_t w = psx_lh(c, env + 4u, pc);
    uint32_t cls;
    if (w < 281) {
        cls = 0;
    } else if (w < 353) {
        c->cycles += 3;
        cls = 1;
    } else if (w < 401) {
        c->cycles += 6;
        cls = 2;
    } else if (w < 561) {
        c->cycles += 9;
        cls = 3;
    } else {
        c->cycles += 9;
        cls = 4;
    }
    if (cls == 3) c->cycles += 1;
    c->cycles += 55;
    int32_t dx = psx_lh(c, env + 8u, pc);
    uint32_t cent = psx_lbu(c, base + 250u + cls, pc);
    uint32_t idx = (psx_lbu(c, env + 18u, pc) * 5u + cls) * 4u;
    uint32_t lo16 = psx_lhu(c, base + 210u + idx, pc);
    uint32_t hi16 = psx_lhu(c, base + 212u + idx, pc);
    int32_t dw = psx_lh(c, env + 12u, pc);
    int32_t left = (int32_t)(lo16 + (uint32_t)(dx * (int32_t)cent));
    int32_t spread = (int32_t)(hi16 - lo16);
    if (dw != 0) {
        c->cycles += 11;
        spread = (int32_t)((hi16 - lo16) * (uint32_t)dw) >> 8;
    }
    c->cycles += 9;
    int32_t right = left + spread;
    if (psx_lbu(c, env + 18u, pc) == 0) {
        /* NTSC clamps. */
        c->cycles += 3;
        int32_t a1;
        if (left < 500) {
            a1 = 500;
        } else {
            c->cycles += 3;
            if (left < 3251) {
                c->cycles += 1;
                a1 = left;
            } else {
                a1 = 3250;
            }
        }
        c->cycles += 13;
        left = a1;
        a1 = left + (int32_t)(cent * 4u);
        if (!(right < a1)) {
            c->cycles += 3;
            if (right < 3291) {
                c->cycles += 1;
                a1 = right;
            } else {
                a1 = 3290;
            }
            c->cycles += 1;
        }
        right = a1;
        c->cycles += 2;
        if (top < 16) {
            c->cycles += 1;
            a1 = 16;
        } else {
            c->cycles += 3;
            if (top < 258) {
                c->cycles += 2;
                a1 = top;
            } else {
                a1 = 257;
            }
        }
        top = a1;
        c->cycles += 5;
        if (bottom < top + 2) {
            bottom = top + 2;
        } else {
            c->cycles += 1;
            a1 = 258;
            c->cycles += 2;
            if (bottom < 259) {
                c->cycles += 1;
                a1 = bottom;
            }
            bottom = a1;
        }
    } else {
        /* PAL clamps. */
        c->cycles += 2;
        int32_t a1;
        if (left >= 540) {
            a1 = 540;
            c->cycles += 3;
            if (left < 3221) {
                c->cycles += 1;
                a1 = left;
            } else {
                a1 = 3220;
            }
        } else {
            a1 = 540;
        }
        c->cycles += 13;
        left = a1;
        a1 = left + (int32_t)(cent * 4u);
        if (!(right < a1)) {
            c->cycles += 3;
            if (right < 3261) {
                c->cycles += 1;
                a1 = right;
            } else {
                a1 = 3260;
            }
            c->cycles += 1;
        }
        right = a1;
        c->cycles += 2;
        if (top < 19) {
            c->cycles += 1;
            a1 = 19;
        } else {
            c->cycles += 3;
            if (top < 304) {
                c->cycles += 2;
                a1 = top;
            } else {
                a1 = 303;
            }
        }
        top = a1;
        c->cycles += 5;
        if (bottom < top + 2) {
            bottom = top + 2;
        } else {
            c->cycles += 2;
            a1 = 305;
            c->cycles += 2;
            if (bottom < 306) {
                c->cycles += 1;
                a1 = bottom;
            }
            bottom = a1;
        }
    }
    c->cycles += 20;
    {
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = 0x06000000u | ((uint32_t)left & 0xFFFu) | (((uint32_t)right & 0xFFFu) << 12);
        psx_call(c, psx_lw(c, table + 16u, pc), pc);
    }
    c->cycles += 19;
    {
        uint32_t table = psx_lw(c, l->table_word, pc);
        c->r[4] = 0x07000000u | ((uint32_t)top & 0x3FFu) | (((uint32_t)bottom & 0x3FFu) << 10);
        psx_call(c, psx_lw(c, table + 16u, pc), pc);
    }
    }
store:
    c->cycles += 5;
    c->r[4] = state;
    c->r[5] = env;
    c->r[6] = 20;
    psx_call(c, l->copy, pc);
    c->cycles += 23;
    c->r[2] = env;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The font load: load the CLUT (the layout's first load entry on
 * (its font-info block, a0, a1+128)) and put its answer as a halfword
 * at the layout's identifier word +2; load the texture (the second
 * entry on (the block +512, 0, 0, a0) with stack arguments a1, 128,
 * 32) and put its answer as a halfword at the identifier word; zero
 * the stream count word; clear 384 bytes of streams through the
 * layout's clear entry. Answers as the clear does. */
void psx_libgpu_font_load(psx_cpu *c, uint32_t pc, const psx_libgpu_font_load_layout *l) {
    uint32_t tim = c->r[4], extra = c->r[5];
    c->cycles += 17;
    c->r[29] -= 48u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 40u, c->r[18], pc);
    psx_sw(c, sp + 36u, c->r[17], pc);
    psx_sw(c, sp + 32u, c->r[16], pc);
    psx_sw(c, sp + 44u, c->r[31], pc);
    c->r[4] = l->font_info;
    c->r[5] = tim;
    c->r[6] = extra + 128u;
    psx_call(c, l->load_clut, pc);
    c->cycles += 16;
    psx_sh(c, l->id_word + 2u, c->r[2], pc);
    psx_sw(c, sp + 20u, 128, pc);
    psx_sw(c, sp + 16u, extra, pc);
    psx_sw(c, sp + 24u, 32, pc);
    c->r[4] = l->font_info + 512u;
    c->r[5] = 0;
    c->r[6] = 0;
    c->r[7] = tim;
    psx_call(c, l->load_texture, pc);
    c->cycles += 11;
    psx_sh(c, l->id_word, c->r[2], pc);
    psx_sw(c, l->count_word, 0, pc);
    c->r[4] = l->streams;
    c->r[5] = 0;
    c->r[6] = 384;
    psx_call(c, l->clear, pc);
    c->cycles += 22;
    c->r[31] = psx_lw(c, sp + 44u, pc);
    c->r[18] = psx_lw(c, sp + 40u, pc);
    c->r[17] = psx_lw(c, sp + 36u, pc);
    c->r[16] = psx_lw(c, sp + 32u, pc);
    c->r[29] += 48u;
}

/* The tag swap: link the packet at a1 behind the one at a0 — a1's
 * word keeps its top byte over a0's low 24 bits, a0's word keeps its
 * top byte over a1's address in the low 24. */
void psx_libgpu_tag_swap(psx_cpu *c, uint32_t pc) {
    uint32_t a0 = c->r[4], a1 = c->r[5];
    c->cycles += 29;
    uint32_t w1 = psx_lw(c, a1, pc);
    uint32_t w0 = psx_lw(c, a0, pc);
    psx_sw(c, a1, (w1 & 0xFF000000u) | (w0 & 0x00FFFFFFu), pc);
    w0 = psx_lw(c, a0, pc);
    psx_sw(c, a0, (w0 & 0xFF000000u) | (a1 & 0x00FFFFFFu), pc);
}

/* The tag terminator: set the low 24 bits of the word at a0. */
void psx_libgpu_tag_terminate(psx_cpu *c, uint32_t pc) {
    c->cycles += 11;
    psx_sw(c, c->r[4], psx_lw(c, c->r[4], pc) | 0x00FFFFFFu, pc);
}

/* The semi-transparency setter: set bit 1 of the byte at a0+7 when
 * a1 is nonzero, clear it when zero. */
void psx_libgpu_prim_semi_trans(psx_cpu *c, uint32_t pc) {
    uint32_t at = c->r[4] + 7u;
    c->cycles += 2;
    c->cycles += 7;
    uint32_t b = psx_lbu(c, at, pc);
    b = (c->r[5] != 0) ? (b | 2u) : (b & 0xFDu);
    c->cycles += 3;
    psx_sb(c, at, b, pc);
}

/* A packet header: the count byte at a0+3, the code byte at a0+7. */
void psx_libgpu_set_prim_header(psx_cpu *c, uint32_t pc, uint32_t count, uint32_t code) {
    c->cycles += 7;
    psx_sb(c, c->r[4] + 3u, count, pc);
    psx_sb(c, c->r[4] + 7u, code, pc);
}

void psx_libgpu_set_prim_header_word(psx_cpu *c, uint32_t pc, uint32_t count, uint32_t code, uint32_t word) {
    c->cycles += 11;
    psx_sb(c, c->r[4] + 3u, count, pc);
    psx_sb(c, c->r[4] + 7u, code, pc);
    psx_sw(c, c->r[4] + 20u, word, pc);
}

void psx_libgpu_draw_mode_prim(psx_cpu *c, uint32_t pc) {
    uint32_t at = c->r[4];
    c->cycles += 5;
    psx_sb(c, at + 3u, 1, pc);
    uint32_t word = 0xE1000000u;
    if (c->r[6] != 0) {
        c->cycles += 1;
        word |= 0x0200u;
    }
    c->cycles += 2;
    uint32_t low = c->r[7] & 0x09FFu;
    if (c->r[5] != 0) {
        c->cycles += 1;
        low |= 0x0400u;
    }
    c->cycles += 4;
    psx_sw(c, at + 4u, word | low, pc);
}

/* The draw-mode word: 0xE1000000 with bit 9 when a1 is nonzero, bit
 * 10 when a0 is, and a2's bits under the 0x9FF mask. */
void psx_libgpu_draw_mode_word(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 2;
    uint32_t v1 = 0xE1000000u;
    if (c->r[5] != 0) {
        c->cycles += 1;
        v1 |= 0x0200u;
    }
    c->cycles += 2;
    uint32_t v0 = c->r[6] & 0x09FFu;
    if (c->r[4] != 0) {
        c->cycles += 1;
        v0 |= 0x0400u;
    }
    c->cycles += 2;
    c->r[2] = v1 | v0;
}

/* The offset word: 0xE5000000 with a0's low 11 bits and a1's above. */
void psx_libgpu_offset_word(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->cycles += 7;
    c->r[2] = 0xE5000000u | (c->r[4] & 0x07FFu) | ((c->r[5] & 0x07FFu) << 11);
}

/* The status read: the word at the pointer the layout's +4 word
 * holds. */
void psx_libgpu_gpu_status(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    c->cycles += 14;
    c->r[2] = psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc);
}

/* The word send: a0 to the +4 pointer's address, and a0's low byte
 * to the layout's byte base plus a0's top byte. */
void psx_libgpu_send_word(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    uint32_t v = c->r[4];
    c->cycles += 15;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), v, pc);
    psx_sb(c, l->byte_base + (v >> 24), v, pc);
}

/* The byte read: the byte at the layout's byte base plus a0. */
void psx_libgpu_read_byte(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    c->cycles += 9;
    c->r[2] = psx_lbu(c, l->byte_base + c->r[4], pc);
}

/* The list send: 0x04000000 to the +4 pointer (always), then a1
 * words from a0 to the +0 pointer. Answers 0. */
void psx_libgpu_send_list(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    uint32_t src = c->r[4];
    uint32_t left = c->r[5] - 1u;
    c->cycles += 11;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000000u, pc);
    if (c->r[5] != 0) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 16;
            uint32_t w = psx_lw(c, src, pc);
            src += 4u;
            psx_sw(c, psx_lw(c, l->ports_base, pc), w, pc);
            left -= 1u;
            if (left == 0xFFFFFFFFu) break;
            PSX_LOOP(c, pc + 0x90u);
        }
    }
    c->cycles += 2;
    c->r[2] = 0;
}

/* The transfer set-up: 0x04000002, a0, 0, 0x01000401 to the
 * pointers in the layout's +4, +8, +12, +16 words. */
void psx_libgpu_setup_transfer(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    c->cycles += 38;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000002u, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 8u, pc), c->r[4], pc);
    psx_sw(c, psx_lw(c, l->ports_base + 12u, pc), 0, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 0x01000401u, pc);
}

/* The read start: a0 with the 0x10000000 bit to the +4 pointer;
 * answers the word at the +0 pointer's address, low 24 bits. */
void psx_libgpu_read_start(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    c->cycles += 25;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), c->r[4] | 0x10000000u, pc);
    c->r[2] = psx_lw(c, psx_lw(c, l->ports_base, pc), pc) & 0x00FFFFFFu;
}

/* The three-argument forwarder: a3 takes a2, a2 becomes 0, and the
 * layout's entry runs. Answers as it does. */
void psx_libgpu_forward3(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *l) {
    c->cycles += 6;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[31], pc);
    c->r[7] = c->r[6];
    c->r[6] = 0;
    psx_call(c, l->entry, pc);
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The deadline arm: run the layout's sync entry with -1, put its
 * answer plus 240 at the deadline word, and zero the next word. */
void psx_libgpu_arm_deadline(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_layout *l) {
    c->cycles += 5;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[31], pc);
    c->r[4] = 0xFFFFFFFFu;
    psx_call(c, l->sync, pc);
    c->cycles += 15;
    psx_sw(c, l->deadline_word, c->r[2] + 240u, pc);
    psx_sw(c, l->deadline_word + 4u, 0, pc);
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* A clip word: clamp each signed 16-bit component against the
 * limit halfword the layout names (x against the first, y against
 * the second — below 0 becomes 0, above limit-1 becomes limit-1),
 * then compose under the given command top byte. */
static void clip_word(psx_cpu *c, uint32_t pc, const psx_libgpu_limits_layout *l, uint32_t top) {
    int32_t x = (int16_t)c->r[4];
    int32_t y = (int16_t)c->r[5];
    c->cycles += 4;
    if (x < 0) {
        x = 0;
    } else {
        c->cycles += 17;
        int32_t lim = psx_lh(c, l->limits, pc);
        if (lim - 1 < x) x = (int32_t)psx_lhu(c, l->limits, pc) - 1;
        else c->cycles += 1;
    }
    c->cycles += 5;
    if (y < 0) {
        c->cycles += 1;
        y = 0;
        c->cycles += 1;
    } else {
        c->cycles += 17;
        int32_t lim = psx_lh(c, l->limits + 2u, pc);
        if (!(lim - 1 < y)) {
            /* in range */
        } else {
            c->cycles += 2;
            y = (int32_t)psx_lhu(c, l->limits + 2u, pc) - 1;
            c->cycles += 1;
        }
    }
    c->cycles += 6;
    c->r[2] = top | ((uint32_t)y & 0x03FFu) << 10 | ((uint32_t)x & 0x03FFu);
}

/* The 0xE3 clip word. */
void psx_libgpu_clip_word_e3(psx_cpu *c, uint32_t pc, const psx_libgpu_limits_layout *l) {
    clip_word(c, pc, l, 0xE3000000u);
}

/* The 0xE4 clip word. */
void psx_libgpu_clip_word_e4(psx_cpu *c, uint32_t pc, const psx_libgpu_limits_layout *l) {
    clip_word(c, pc, l, 0xE4000000u);
}

/* The texture-window word: 0 when a0 is 0, else from the 8-byte
 * struct at a0 — bytes 0 and 2 and the negated mask halfwords at +4
 * and +6, each scaled down 8 (the four values also land on the
 * caller's stack at +0/+4/+8/+12). */
void psx_libgpu_window_word(psx_cpu *c, uint32_t pc) {
    uint32_t at = c->r[4];
    c->cycles += 2;
    c->r[29] -= 16u;
    if (at == 0) {
        c->cycles += 2;
        c->r[2] = 0;
    } else {
        c->cycles += 46;
        uint32_t sp = c->r[29];
        uint32_t t0 = psx_lbu(c, at, pc) >> 3;
        psx_sw(c, sp, t0, pc);
        uint32_t t1 = ((0u - (uint32_t)psx_lh(c, at + 4u, pc)) & 0xFFu) >> 3;
        psx_sw(c, sp + 8u, t1, pc);
        uint32_t t2 = psx_lbu(c, at + 2u, pc) >> 3;
        psx_sw(c, sp + 4u, t2, pc);
        uint32_t t3 = ((0u - (uint32_t)psx_lh(c, at + 6u, pc)) & 0xFFu) >> 3;
        psx_sw(c, sp + 12u, t3, pc);
        c->r[2] = 0xE2000000u | (t0 << 10) | (t2 << 15) | (t3 << 5) | t1;
    }
    c->cycles += 2;
    c->r[29] += 16u;
}

/* The clip packet: count byte 2 at a0+3, the E3 word of the rect at
 * a1 at a0+4, and the E4 word of its far corner (origin + size - 1)
 * at a0+8, through the layout's entries. Answers as the second does. */
void psx_libgpu_set_clip(psx_cpu *c, uint32_t pc, const psx_libgpu_clip_layout *l) {
    uint32_t pkt = c->r[4], rect = c->r[5];
    c->cycles += 24;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sb(c, pkt + 3u, 2, pc);
    c->r[4] = (uint32_t)psx_lh(c, rect, pc);
    c->r[5] = (uint32_t)psx_lh(c, rect + 2u, pc);
    psx_call(c, l->clip_lo, pc);
    c->cycles += 31;
    psx_sw(c, pkt + 4u, c->r[2], pc);
    c->r[4] = (uint32_t)(int16_t)((psx_lhu(c, rect, pc) + psx_lhu(c, rect + 4u, pc) - 1u) & 0xFFFFu);
    c->r[5] = (uint32_t)(int16_t)((psx_lhu(c, rect + 2u, pc) + psx_lhu(c, rect + 6u, pc) - 1u) & 0xFFFFu);
    psx_call(c, l->clip_hi, pc);
    c->cycles += 19;
    psx_sw(c, pkt + 8u, c->r[2], pc);
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The offset packet: count byte 2, the offset word of the point at
 * a1 at a0+4 through the layout's entry, 0 at a0+8. Answers as the
 * entry does. */
void psx_libgpu_set_offset(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *l) {
    uint32_t pkt = c->r[4], pt = c->r[5];
    c->cycles += 21;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    psx_sb(c, pkt + 3u, 2, pc);
    c->r[4] = (uint32_t)psx_lh(c, pt, pc);
    c->r[5] = (uint32_t)psx_lh(c, pt + 2u, pc);
    psx_call(c, l->entry, pc);
    c->cycles += 16;
    psx_sw(c, pkt + 4u, c->r[2], pc);
    psx_sw(c, pkt + 8u, 0, pc);
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The window packet: count byte 2, the window word of a1 at a0+4
 * through the layout's entry, 0 at a0+8. Answers as the entry does. */
void psx_libgpu_set_window(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *l) {
    uint32_t pkt = c->r[4];
    c->cycles += 11;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    psx_sb(c, pkt + 3u, 2, pc);
    c->r[4] = c->r[5];
    psx_call(c, l->entry, pc);
    c->cycles += 16;
    psx_sw(c, pkt + 4u, c->r[2], pc);
    psx_sw(c, pkt + 8u, 0, pc);
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The mode packet: count byte 2, the draw-mode word of (a1, a2,
 * a3 & 0xFFFF) at a0+4 through the layout's first entry, and the
 * window word of the stack argument at a0+8 through the second.
 * Answers as the second does. */
void psx_libgpu_set_mode_packet(psx_cpu *c, uint32_t pc, const psx_libgpu_mode_packet_layout *l) {
    uint32_t pkt = c->r[4];
    c->cycles += 20;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    uint32_t stk = psx_lw(c, sp + 48u, pc);
    psx_sb(c, pkt + 3u, 2, pc);
    c->r[4] = c->r[5];
    c->r[5] = c->r[6];
    c->r[6] = c->r[7] & 0xFFFFu;
    psx_call(c, l->mode, pc);
    c->cycles += 4;
    psx_sw(c, pkt + 4u, c->r[2], pc);
    c->r[4] = stk;
    psx_call(c, l->window, pc);
    c->cycles += 19;
    psx_sw(c, pkt + 8u, c->r[2], pc);
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The callback registration: the layout's sync entry with (2, its
 * callback). Answers as it does. */
void psx_libgpu_register_callback(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_layout *l) {
    c->cycles += 7;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[31], pc);
    c->r[4] = 2;
    c->r[5] = l->deadline_word;
    psx_call(c, l->sync, pc);
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The debug-level setter: store a0's low byte at the layout's debug
 * base; when it is nonzero, report the state (the layout's string with
 * the bytes at base, base-2 and base+1) through the layout's print
 * pointer. Answers the previous level byte either way. */
void psx_libgpu_set_debug_level(psx_cpu *c, uint32_t pc, const psx_libgpu_debug_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 17;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[31], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    uint32_t old = psx_lbu(c, l->debug_base, pc);
    psx_sb(c, l->debug_base, value, pc);
    if ((value & 0xFFu) != 0) {
        c->cycles += 24;
        c->r[5] = psx_lbu(c, l->debug_base, pc);
        c->r[6] = psx_lbu(c, l->debug_base - 2u, pc);
        c->r[7] = psx_lbu(c, l->debug_base + 1u, pc);
        c->r[4] = l->str_name;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
        c->cycles += 1;
    }
    c->cycles += 12;
    c->r[2] = old;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The state-word setter: at debug level 2 and up it prints the layout's
 * name with a0, then it puts a0 in the word ten bytes past the layout's
 * debug base and answers the word that was there. */
void psx_libgpu_set_state_word(psx_cpu *c, uint32_t pc, const psx_libgpu_debug_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 18;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 10;
        c->r[4] = l->str_name;
        c->r[5] = value;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 24;
    uint32_t old = psx_lw(c, l->debug_base + 10u, pc);
    psx_sw(c, l->debug_base + 10u, value, pc);
    c->r[2] = old;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The byte fill: store a1's low byte a2 times from a0 on. As in the guest
 * the answer register ends at -1 either way (the count, decremented). */
void psx_libgpu_fill_bytes(psx_cpu *c, uint32_t pc) {
    uint32_t at = c->r[4], count = c->r[6];
    c->cycles += 2;
    c->r[2] = count - 1u;
    if (count != 0) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 5;
            psx_sb(c, at, c->r[5], pc);
            at += 1u;
            c->r[2] -= 1u;
            if (c->r[2] == 0xFFFFFFFFu) break;
            PSX_LOOP(c, pc + 0x14u);
        }
    }
    c->cycles += 2;
}

/* The display setter: at debug level 2 and up it prints the layout's
 * name with the switch a0; switching off first fills twenty bytes past
 * the debug base (+106) with 0xFF through the layout's fill entry; then
 * the queue table's +16 worker runs with the display command word
 * (0x03000000, plus 1 when switching off). */
void psx_libgpu_set_display(psx_cpu *c, uint32_t pc, const psx_libgpu_display_layout *l) {
    uint32_t on = c->r[4];
    c->cycles += 18;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (psx_lbu(c, l->debug_base, pc) >= 2) {
        c->cycles += 11;
        c->r[4] = l->str_name;
        c->r[5] = on;
        psx_call(c, psx_lw(c, l->print_word, pc), pc);
    }
    c->cycles += 2;
    if (on == 0) {
        c->cycles += 3;
        c->r[4] = l->debug_base + 106u;
        c->r[5] = 0xFFFFFFFFu;
        c->r[6] = 20;
        psx_call(c, l->fill, pc);
    }
    c->cycles += 9;
    c->r[4] = 0x03000000u;
    if (on == 0) {
        c->r[4] |= 1u;
    } else {
        c->cycles += 1;
    }
    c->cycles += 8;
    uint32_t table = psx_lw(c, l->table_word, pc);
    psx_call(c, psx_lw(c, table + 16u, pc), pc);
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

/* One clamped dimension, as the guest clamps it: a negative value
 * becomes 0; a value past the signed limit becomes the limit read
 * unsigned. (block) is the non-negative path's charge; (tail) is the
 * second pass's extra step on the negative and clamped paths. */
static uint32_t transfer_clamp(psx_cpu *c, uint32_t pc, int32_t value, uint32_t limit_at,
                               uint32_t block, uint32_t tail) {
    if (value < 0) {
        c->cycles += 1 + tail;
        return 0;
    }
    c->cycles += block;
    if ((int32_t)psx_lh(c, limit_at, pc) < value) {
        c->cycles += 2 + tail;
        return psx_lhu(c, limit_at, pc);
    }
    return (uint32_t)(uint16_t)value;
}

/* The image load worker: see the declaration. The port pointers come
 * from the layout's five words (+0 data, +4 control/status, then the
 * DMA address, block and channel words), re-read for each access as
 * in the guest. */
void psx_libgpu_load_image_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_transfer_layout *l) {
    uint32_t rect = c->r[4], src = c->r[5];
    c->cycles += 18;
    c->r[29] -= 48u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 40u, c->r[31], pc);
    psx_sw(c, sp + 36u, c->r[21], pc);
    psx_sw(c, sp + 32u, c->r[20], pc);
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_call(c, l->arm, pc);
    c->cycles += 12;
    uint32_t width = transfer_clamp(c, pc, (int32_t)psx_lh(c, rect + 4u, pc), l->limits, 16, 0);
    c->cycles += 13;
    psx_sh(c, rect + 4u, width, pc);
    uint32_t height = transfer_clamp(c, pc, (int32_t)psx_lh(c, rect + 6u, pc), l->limits + 2u, 16, 1);
    c->cycles += 24;
    psx_sh(c, rect + 6u, height, pc);
    uint32_t words = (uint32_t)((int32_t)(int16_t)width * (int32_t)(int16_t)height) + 1u;
    words += words >> 31;
    int32_t cells = (int32_t)words >> 1;
    uint32_t blocks = (uint32_t)((int32_t)words >> 5);
    if (cells <= 0) {
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 19;
    uint32_t rem = (uint32_t)cells - (blocks << 4);
    if (!(psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x04000000u)) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 2;
            psx_call(c, l->wait, pc);
            c->cycles += 2;
            if (c->r[2] != 0) {
                c->r[2] = 0xFFFFFFFFu;
                goto out;
            }
            c->cycles += 16;
            if (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x04000000u) break;
            PSX_LOOP(c, pc + 0x134u);
        }
    }
    c->cycles += 26;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), 0x01000000u, pc);
    c->cycles += 33;
    psx_sw(c, psx_lw(c, l->ports_base, pc), 0xA0000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), psx_lw(c, rect, pc), pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), psx_lw(c, rect + 4u, pc), pc);
    rem -= 1u;
    if (rem != 0xFFFFFFFFu) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 16;
            uint32_t word = psx_lw(c, src, pc);
            src += 4u;
            psx_sw(c, psx_lw(c, l->ports_base, pc), word, pc);
            rem -= 1u;
            if (rem == 0xFFFFFFFFu) break;
            PSX_LOOP(c, pc + 0x1C0u);
        }
    }
    c->cycles += 2;
    if (blocks != 0) {
        c->cycles += 37;
        psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000002u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 8u, pc), src, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 12u, pc), (blocks << 16) | 0x10u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 0x01000201u, pc);
    }
    c->cycles += 1;
    c->r[2] = 0;
out:
    c->cycles += 37;
    c->r[31] = psx_lw(c, sp + 40u, pc);
    c->r[21] = psx_lw(c, sp + 36u, pc);
    c->r[20] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 48u;
}

/* The wait for one status bit, shared by the store worker's two
 * waits: while the bit reads clear, run the wait entry (its nonzero
 * answer fails the call) and look again. Returns 0 when the bit is
 * set, -1 on a failed wait. */
static int transfer_wait_bit(psx_cpu *c, uint32_t pc, const psx_libgpu_transfer_layout *l,
                             uint32_t bit, uint32_t loop_pc) {
    if (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & bit) return 0;
    c->cycles += 1;
    for (;;) {
        c->cycles += 2;
        psx_call(c, l->wait, pc);
        c->cycles += 2;
        if (c->r[2] != 0) return -1;
        c->cycles += 16;
        if (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & bit) return 0;
        PSX_LOOP(c, loop_pc);
    }
}

/* The image store worker: the load worker's mirror — the C0 transfer
 * reads the remainder words back from the data port into the buffer
 * at a1 and the DMA tail runs the other way; a second wait, on the
 * status word's 0x08000000 bit, follows the header. */
void psx_libgpu_store_image_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_transfer_layout *l) {
    uint32_t rect = c->r[4], dst = c->r[5];
    c->cycles += 16;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 36u, c->r[31], pc);
    psx_sw(c, sp + 32u, c->r[20], pc);
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_call(c, l->arm, pc);
    c->cycles += 12;
    uint32_t width = transfer_clamp(c, pc, (int32_t)psx_lh(c, rect + 4u, pc), l->limits, 15, 0);
    c->cycles += 13;
    psx_sh(c, rect + 4u, width, pc);
    uint32_t height = transfer_clamp(c, pc, (int32_t)psx_lh(c, rect + 6u, pc), l->limits + 2u, 16, 1);
    c->cycles += 24;
    psx_sh(c, rect + 6u, height, pc);
    uint32_t words = (uint32_t)((int32_t)(int16_t)width * (int32_t)(int16_t)height) + 1u;
    words += words >> 31;
    int32_t cells = (int32_t)words >> 1;
    uint32_t blocks = (uint32_t)((int32_t)words >> 5);
    if (cells <= 0) {
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 19;
    uint32_t rem = (uint32_t)cells - (blocks << 4);
    if (transfer_wait_bit(c, pc, l, 0x04000000u, pc + 0x12Cu) != 0) {
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 71;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), 0x01000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), 0xC0000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), psx_lw(c, rect, pc), pc);
    psx_sw(c, psx_lw(c, l->ports_base, pc), psx_lw(c, rect + 4u, pc), pc);
    if (transfer_wait_bit(c, pc, l, 0x08000000u, pc + 0x1D8u) != 0) {
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 4;
    rem -= 1u;
    if (rem != 0xFFFFFFFFu) {
        for (;;) {
            c->cycles += 17;
            uint32_t word = psx_lw(c, psx_lw(c, l->ports_base, pc), pc);
            rem -= 1u;
            psx_sw(c, dst, word, pc);
            dst += 4u;
            if (rem == 0xFFFFFFFFu) break;
            PSX_LOOP(c, pc + 0x208u);
        }
    }
    c->cycles += 2;
    if (blocks != 0) {
        c->cycles += 37;
        psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x04000003u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 8u, pc), dst, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 12u, pc), (blocks << 16) | 0x10u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 0x01000200u, pc);
    }
    c->cycles += 1;
    c->r[2] = 0;
out:
    c->cycles += 32;
    c->r[31] = psx_lw(c, sp + 36u, pc);
    c->r[20] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The queue submission: see the declaration. The mode entry is run
 * with 0 first and its answer is saved in the ring's third word and
 * restored at the end of either path. */
void psx_libgpu_queue_submit(psx_cpu *c, uint32_t pc, const psx_libgpu_submit_layout *l) {
    uint32_t callback = c->r[4], arg0 = c->r[5], count = c->r[6], arg1 = c->r[7];
    c->cycles += 16;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, c->r[19], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    psx_call(c, l->arm, pc);
    c->cycles += 2;
    for (;;) {
        c->cycles += 16;
        if (((psx_lw(c, l->ring_base, pc) + 1u) & 0x3Fu) != psx_lw(c, l->ring_base + 4u, pc)) break;
        PSX_LOOP(c, pc + 0x64u);
        c->cycles += 2;
        psx_call(c, l->wait, pc);
        c->cycles += 2;
        if (c->r[2] != 0) {
            c->r[2] = 0xFFFFFFFFu;
            goto out;
        }
        c->cycles += 2;
        psx_call(c, l->drain, pc);
    }
    c->cycles += 2;
    c->r[4] = 0;
    psx_call(c, l->set_mode, pc);
    c->cycles += 14;
    psx_sw(c, l->ring_base + 8u, c->r[2], pc);
    psx_sw(c, l->state_base + 8u, 1, pc);
    int queued = 0;
    if (psx_lbu(c, l->state_base + 1u, pc) != 0) {
        c->cycles += 15;
        if (psx_lw(c, l->ring_base, pc) != psx_lw(c, l->ring_base + 4u, pc)) {
            queued = 1;
        } else {
            c->cycles += 16;
            if (psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u) {
                queued = 1;
            } else {
                c->cycles += 8;
                if (psx_lw(c, l->state_base + 12u, pc) != 0) queued = 1;
            }
        }
    }
    if (!queued) {
        c->cycles += 7;
        uint32_t status = psx_lw(c, l->ports_base + 4u, pc);
        for (;;) {
            c->cycles += 9;
            if (psx_lw(c, status, pc) & 0x04000000u) break;
            PSX_LOOP(c, pc + 0xF8u);
        }
        c->cycles += 3;
        c->r[4] = arg0;
        c->r[5] = arg1;
        psx_call(c, callback, pc);
        c->cycles += 8;
        c->r[4] = psx_lw(c, l->ring_base + 8u, pc);
        psx_call(c, l->set_mode, pc);
        c->cycles += 2;
        c->r[2] = 0;
        goto out;
    }
    c->cycles += 4;
    c->r[4] = 2;
    c->r[5] = l->drain;
    psx_call(c, l->sync, pc);
    c->cycles += 2;
    if (count != 0) {
        c->cycles += 4;
        uint32_t from = arg0, i = 0;
        for (;;) {
            c->cycles += 2;
            int32_t words = (int32_t)count;
            if (words < 0) {
                c->cycles += 1;
                words += 3;
            }
            c->cycles += 4;
            if (!((int32_t)i < (words >> 2))) break;
            c->cycles += 22;
            uint32_t word = psx_lw(c, from, pc);
            from += 4u;
            uint32_t idx = psx_lw(c, l->ring_base, pc);
            psx_sw(c, l->queue_base + 12u + idx * 96u + i * 4u, word, pc);
            i += 1u;
            PSX_LOOP(c, pc + 0x194u);
        }
        c->cycles += 26;
        uint32_t idx = psx_lw(c, l->ring_base, pc);
        psx_sw(c, l->queue_base + idx * 96u + 4u, l->queue_base + 12u + idx * 96u, pc);
    } else {
        c->cycles += 14;
        uint32_t idx = psx_lw(c, l->ring_base, pc);
        psx_sw(c, l->queue_base + idx * 96u + 4u, arg0, pc);
    }
    c->cycles += 46;
    uint32_t idx = psx_lw(c, l->ring_base, pc);
    psx_sw(c, l->queue_base + idx * 96u + 8u, arg1, pc);
    idx = psx_lw(c, l->ring_base, pc);
    psx_sw(c, l->queue_base + idx * 96u, callback, pc);
    c->r[4] = psx_lw(c, l->ring_base + 8u, pc);
    psx_sw(c, l->ring_base, (psx_lw(c, l->ring_base, pc) + 1u) & 0x3Fu, pc);
    psx_call(c, l->set_mode, pc);
    c->cycles += 2;
    psx_call(c, l->drain, pc);
    c->cycles += 15;
    c->r[2] = (psx_lw(c, l->ring_base, pc) - psx_lw(c, l->ring_base + 4u, pc)) & 0x3Fu;
out:
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[19] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 40u;
}

/* The queue drain: see the declaration. As in the submission, the
 * mode entry wraps the run (0 in, saved value out). */
void psx_libgpu_queue_drain(psx_cpu *c, uint32_t pc, const psx_libgpu_drain_layout *l) {
    c->cycles += 22;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u) {
        c->r[2] = 1;
        goto out;
    }
    c->cycles += 2;
    c->r[4] = 0;
    psx_call(c, l->set_mode, pc);
    c->cycles += 16;
    psx_sw(c, l->ring_base + 12u, c->r[2], pc);
    if (psx_lw(c, l->ring_base, pc) != psx_lw(c, l->ring_base + 4u, pc)) {
        c->cycles += 16;
        if (!(psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u)) {
            c->cycles += 2;
            for (;;) {
                c->cycles += 16;
                if (((psx_lw(c, l->ring_base + 4u, pc) + 1u) & 0x3Fu) == psx_lw(c, l->ring_base, pc)) {
                    c->cycles += 9;
                    if (psx_lw(c, l->flag_word + 4u, pc) == 0) {
                        c->cycles += 2;
                        c->r[4] = 2;
                        c->r[5] = 0;
                        psx_call(c, l->sync, pc);
                    }
                }
                c->cycles += 16;
                uint32_t status = psx_lw(c, l->ports_base + 4u, pc);
                if (!(psx_lw(c, status, pc) & 0x04000000u)) {
                    for (;;) {
                        c->cycles += 9;
                        if (psx_lw(c, status, pc) & 0x04000000u) break;
                        PSX_LOOP(c, pc + 0xE0u);
                    }
                }
                c->cycles += 52;
                uint32_t slot = l->queue_base + psx_lw(c, l->ring_base + 4u, pc) * 96u;
                c->r[4] = psx_lw(c, slot + 4u, pc);
                c->r[5] = psx_lw(c, slot + 8u, pc);
                psx_call(c, psx_lw(c, slot, pc), pc);
                c->cycles += 27;
                psx_sw(c, l->ring_base + 4u, (psx_lw(c, l->ring_base + 4u, pc) + 1u) & 0x3Fu, pc);
                if (psx_lw(c, l->ring_base, pc) == psx_lw(c, l->ring_base + 4u, pc)) break;
                c->cycles += 16;
                if (psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u) break;
                PSX_LOOP(c, pc + 0x1A8u);
            }
        }
    }
    c->cycles += 8;
    c->r[4] = psx_lw(c, l->ring_base + 12u, pc);
    psx_call(c, l->set_mode, pc);
    c->cycles += 15;
    if (psx_lw(c, l->ring_base, pc) == psx_lw(c, l->ring_base + 4u, pc)) {
        c->cycles += 16;
        if (!(psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u)) {
            c->cycles += 10;
            if (psx_lw(c, l->flag_word, pc) != 0) {
                c->cycles += 8;
                uint32_t done = psx_lw(c, l->flag_word + 4u, pc);
                if (done != 0) {
                    c->cycles += 4;
                    psx_sw(c, l->flag_word, 0, pc);
                    c->r[4] = done;
                    psx_call(c, done, pc);
                }
            }
        }
    }
    c->cycles += 15;
    c->r[2] = (psx_lw(c, l->ring_base, pc) - psx_lw(c, l->ring_base + 4u, pc)) & 0x3Fu;
out:
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The mode worker: see the declaration. The shared start of the two
 * active paths pokes the channel word with 1025 and sets the
 * 0x0800 bit in the word the extra pointer points at. */
void psx_libgpu_mode_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_reset_mode_layout *l) {
    uint32_t arg = c->r[4];
    c->cycles += 8;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    c->r[4] = 0;
    psx_call(c, l->set_mode, pc);
    c->cycles += 19;
    psx_sw(c, l->ring_base + 4u, 0, pc);
    uint32_t out = psx_lw(c, l->ring_base + 4u, pc);
    psx_sw(c, l->ring_base + 16u, c->r[2], pc);
    psx_sw(c, l->ring_base, out, pc);
    uint32_t mode = arg & 7u;
    if (mode == 1 || mode == 3) {
        if (mode == 3) c->cycles += 4;
        c->cycles += 43;
        psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 1025, pc);
        uint32_t extra = psx_lw(c, l->extra_word, pc);
        psx_sw(c, extra, psx_lw(c, extra, pc) | 0x0800u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x02000000u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x01000000u, pc);
    } else if (mode == 0 || mode == 5) {
        c->cycles += (mode == 0) ? 4 : 6;
        c->cycles += 36;
        psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 1025, pc);
        uint32_t extra = psx_lw(c, l->extra_word, pc);
        psx_sw(c, extra, psx_lw(c, extra, pc) | 0x0800u, pc);
        psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0, pc);
        c->r[4] = l->mirror_base;
        c->r[5] = 0;
        c->r[6] = 256;
        psx_call(c, l->fill, pc);
        c->cycles += 5;
        c->r[4] = l->queue_base;
        c->r[5] = 0;
        c->r[6] = 6144;
        psx_call(c, l->fill, pc);
        c->cycles += 2;
    } else {
        c->cycles += 6;
    }
    c->cycles += 8;
    c->r[4] = psx_lw(c, l->ring_base + 16u, pc);
    psx_call(c, l->set_mode, pc);
    c->cycles += 3;
    if (mode == 0) {
        c->cycles += 2;
        c->r[4] = arg;
        psx_call(c, l->get_mode, pc);
    } else {
        c->r[2] = 0;
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* The deadline check: see the declaration. The reset on timeout is
 * the mode worker's restart path, wrapped in the mode entry. */
void psx_libgpu_deadline_check(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_check_layout *l) {
    c->cycles += 5;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[31], pc);
    c->r[4] = 0xFFFFFFFFu;
    psx_call(c, l->tick, pc);
    c->cycles += 10;
    int timeout = (int32_t)psx_lw(c, l->ring_base + 20u, pc) < (int32_t)c->r[2];
    if (!timeout) {
        c->cycles += 16;
        uint32_t count = psx_lw(c, l->ring_base + 24u, pc);
        psx_sw(c, l->ring_base + 24u, count + 1u, pc);
        if (!((int32_t)0x000F0000 < (int32_t)count)) {
            c->cycles += 1;
            c->r[2] = 0;
            goto out;
        }
    }
    c->cycles += 57;
    c->r[4] = l->str_timeout;
    c->r[5] = (psx_lw(c, l->ring_base, pc) - psx_lw(c, l->ring_base + 4u, pc)) & 0x3Fu;
    c->r[6] = psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc);
    c->r[7] = psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc);
    psx_sw(c, sp + 16u, psx_lw(c, psx_lw(c, l->ports_base + 8u, pc), pc), pc);
    psx_call(c, l->print, pc);
    c->cycles += 2;
    c->r[4] = 0;
    psx_call(c, l->set_mode, pc);
    c->cycles += 66;
    psx_sw(c, l->ring_base + 4u, 0, pc);
    uint32_t out_value = psx_lw(c, l->ring_base + 4u, pc);
    psx_sw(c, l->ring_base + 16u, c->r[2], pc);
    psx_sw(c, l->ring_base, out_value, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 16u, pc), 1025, pc);
    uint32_t extra = psx_lw(c, l->extra_word, pc);
    psx_sw(c, extra, psx_lw(c, extra, pc) | 0x0800u, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x02000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x01000000u, pc);
    c->r[4] = psx_lw(c, l->ring_base + 16u, pc);
    psx_call(c, l->set_mode, pc);
    c->cycles += 2;
    c->r[2] = 0xFFFFFFFFu;
out:
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 32u;
}

/* The list DMA start: see the declaration. */
void psx_libgpu_list_dma_start(psx_cpu *c, uint32_t pc, const psx_libgpu_list_dma_layout *l) {
    uint32_t list = c->r[4], count = c->r[5];
    c->cycles += 62;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    uint32_t enable = psx_lw(c, l->ports_base + 32u, pc);
    psx_sw(c, enable, psx_lw(c, enable, pc) | 0x08000000u, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 28u, pc), 0, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 20u, pc), list + count * 4u - 4u, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 24u, pc), count, pc);
    psx_sw(c, psx_lw(c, l->ports_base + 28u, pc), 0x11000002u, pc);
    psx_call(c, l->arm, pc);
    c->cycles += 16;
    c->r[2] = count;
    if (psx_lw(c, psx_lw(c, l->ports_base + 28u, pc), pc) & 0x01000000u) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 2;
            psx_call(c, l->wait, pc);
            c->cycles += 2;
            if (c->r[2] != 0) {
                c->r[2] = 0xFFFFFFFFu;
                break;
            }
            c->cycles += 16;
            c->r[2] = count;
            if (!(psx_lw(c, psx_lw(c, l->ports_base + 28u, pc), pc) & 0x01000000u)) break;
            PSX_LOOP(c, pc + 0xC4u);
        }
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The GPU mode probe: see the declaration. */
void psx_libgpu_get_gpu_mode(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *l) {
    c->cycles += 27;
    psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x10000007u, pc);
    uint32_t value = psx_lw(c, psx_lw(c, l->ports_base, pc), pc) & 0x00FFFFFFu;
    if (value == 2) {
        c->cycles += 3;
        if (c->r[4] & 8u) {
            c->cycles += 11;
            psx_sw(c, psx_lw(c, l->ports_base + 4u, pc), 0x09000001u, pc);
            c->r[2] = 2;
        } else {
            c->cycles += 1;
            c->r[2] = 1;
        }
    } else {
        c->cycles += 31;
        uint32_t status = psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc);
        psx_sw(c, psx_lw(c, l->ports_base, pc), (status & 0x3FFFu) | 0xE1001000u, pc);
        (void)psx_lw(c, psx_lw(c, l->ports_base, pc), pc);
        c->r[2] = 0;
    }
    c->cycles += 2;
}

/* The direct fronts' shared wait: the channel word was just read by
 * the caller; while its busy bit holds, or the status word's ready
 * bit is clear, run the wait entry (a nonzero answer fails) and
 * look again. The two loop pcs are the guest branches'. */
static int direct_wait(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *l,
                       uint32_t channel, uint32_t loop1, uint32_t loop2) {
    for (;;) {
        c->cycles += 3;
        if (channel & 0x01000000u) {
            PSX_LOOP(c, pc + loop1);
        } else {
            c->cycles += 16;
            if (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x04000000u) return 0;
            PSX_LOOP(c, pc + loop2);
        }
        c->cycles += 2;
        psx_call(c, l->wait, pc);
        c->cycles += 2;
        if (c->r[2] != 0) return -1;
        c->cycles += 13;
        channel = psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc);
    }
}

/* The direct fronts' shared head: guard the rect, arm the deadline
 * inline (the tick answer plus 240, and a zeroed counter), wait for
 * idle, then register through the sync entry. */
static int direct_head(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *l,
                       uint32_t rect, uint32_t loop1, uint32_t loop2) {
    c->r[4] = l->str_name;
    c->r[5] = rect;
    psx_call(c, l->guard, pc);
    c->cycles += 2;
    c->r[4] = 0xFFFFFFFFu;
    psx_call(c, l->tick, pc);
    c->cycles += 20;
    psx_sw(c, l->ring_base + 20u, c->r[2] + 240u, pc);
    psx_sw(c, l->ring_base + 24u, 0, pc);
    uint32_t channel = psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc);
    if (direct_wait(c, pc, l, channel, loop1, loop2) != 0) return -1;
    c->cycles += 4;
    c->r[4] = 2;
    c->r[5] = l->sync_arg;
    psx_call(c, l->sync, pc);
    return 0;
}

/* The direct image transfer: see the declaration. */
void psx_libgpu_transfer_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *l) {
    uint32_t rect = c->r[4], data = c->r[5];
    c->cycles += 13;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    if (direct_head(c, pc, l, rect, 0x80u, 0xA0u) != 0) {
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 15;
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = rect;
    c->r[5] = data;
    psx_call(c, psx_lw(c, table + l->table_offset, pc), pc);
    c->cycles += 1;
    c->r[2] = 0;
out:
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The direct image move: see the declaration. */
void psx_libgpu_move_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *l) {
    uint32_t rect = c->r[4], x = c->r[5], y = c->r[6];
    c->cycles += 16;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 28u, c->r[31], pc);
    if (direct_head(c, pc, l, rect, 0x88u, 0xA8u) != 0) {
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 8;
    if (psx_lh(c, rect + 4u, pc) == 0) {
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 8;
    if (psx_lh(c, rect + 6u, pc) == 0) {
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 35;
    psx_sw(c, l->packet + 4u, (y << 16) | (x & 0xFFFFu), pc);
    psx_sw(c, l->packet, psx_lw(c, rect, pc), pc);
    psx_sw(c, l->packet + 8u, psx_lw(c, rect + 4u, pc), pc);
    uint32_t table = psx_lw(c, l->table_word, pc);
    c->r[4] = l->packet - 8u;
    c->r[5] = psx_lw(c, rect, pc);
    psx_call(c, psx_lw(c, table + 24u, pc), pc);
    c->cycles += 1;
    c->r[2] = 0;
out:
    c->cycles += 22;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The draw sync: see the declaration. */
void psx_libgpu_draw_sync(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_sync_layout *l) {
    c->cycles += 6;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[31], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    if (c->r[4] == 0) {
        c->cycles += 2;
        psx_call(c, l->arm, pc);
        c->cycles += 2;
        for (;;) {
            c->cycles += 15;
            if (psx_lw(c, l->ring_base, pc) == psx_lw(c, l->ring_base + 4u, pc)) break;
            c->cycles += 2;
            PSX_LOOP(c, pc + 0x54u);
            c->cycles += 2;
            psx_call(c, l->drain, pc);
            c->cycles += 2;
            psx_call(c, l->wait, pc);
            c->cycles += 2;
            if (c->r[2] != 0) {
                c->r[2] = 0xFFFFFFFFu;
                goto out;
            }
        }
        for (;;) {
            c->cycles += 16;
            if (psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u) {
                PSX_LOOP(c, pc + 0x84u);
            } else {
                c->cycles += 16;
                if (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x04000000u) {
                    c->cycles += 2;
                    c->r[2] = 0;
                    goto out;
                }
                PSX_LOOP(c, pc + 0xA4u);
            }
            c->cycles += 2;
            psx_call(c, l->wait, pc);
            c->cycles += 2;
            if (c->r[2] != 0) {
                c->r[2] = 0xFFFFFFFFu;
                goto out;
            }
        }
    }
    c->cycles += 17;
    uint32_t backlog = (psx_lw(c, l->ring_base, pc) - psx_lw(c, l->ring_base + 4u, pc)) & 0x3Fu;
    if (backlog != 0) {
        c->cycles += 2;
        psx_call(c, l->drain, pc);
    }
    c->cycles += 16;
    int busy = (psx_lw(c, psx_lw(c, l->ports_base + 16u, pc), pc) & 0x01000000u) != 0;
    if (!busy) {
        c->cycles += 16;
        busy = !(psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x04000000u);
        c->r[2] = backlog;
        if (!busy) goto out;
    }
    c->cycles += 2;
    if (backlog != 0) {
        c->r[2] = backlog;
    } else {
        c->cycles += 1;
        c->r[2] = 1;
    }
out:
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

/* One dimension clamped to one below the limit, as the draw
 * environment writer clamps it: negative becomes 0; past the
 * signed limit-minus-one becomes the unsigned limit-minus-one. */
static uint32_t env_clamp(psx_cpu *c, uint32_t pc, int32_t value, uint32_t limit_at) {
    if (value < 0) {
        c->cycles += 1;
        return 0;
    }
    c->cycles += 17;
    if ((int32_t)psx_lh(c, limit_at, pc) - 1 < value)
        return psx_lhu(c, limit_at, pc) - 1u;
    c->cycles += 2;
    return (uint32_t)(uint16_t)value;
}

/* The direct draw-environment writer: see the declaration. The E1
 * word derives from the status word and the flags' top bit. */
void psx_libgpu_put_draw_env_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_direct_layout *l) {
    uint32_t env = c->r[4], flags = c->r[5];
    c->cycles += 22;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, c->r[31], pc);
    psx_sw(c, sp + 24u, c->r[18], pc);
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    uint32_t width = env_clamp(c, pc, (int32_t)psx_lh(c, env + 4u, pc), l->limits);
    c->cycles += 13;
    psx_sh(c, env + 4u, width, pc);
    uint32_t height = env_clamp(c, pc, (int32_t)psx_lh(c, env + 6u, pc), l->limits + 2u);
    c->cycles += 10;
    psx_sh(c, env + 6u, height, pc);
    int wide = (psx_lhu(c, env, pc) & 0x3Fu) != 0;
    if (!wide) {
        c->cycles += 9;
        wide = (psx_lhu(c, env + 4u, pc) & 0x3Fu) != 0;
    }
    uint32_t a = l->buffer_a, b = l->buffer_b;
    uint32_t e1 = (psx_lw(c, psx_lw(c, l->ports_base + 4u, pc), pc) & 0x07FFu)
                | 0xE1000000u | ((flags >> 31) << 10);
    if (wide) {
        c->cycles += 68;
        psx_sw(c, a, (b & 0x00FFFFFFu) | 0x08000000u, pc);
        psx_sw(c, a + 16u, 0xE6000000u, pc);
        psx_sw(c, a + 4u, 0xE3000000u, pc);
        psx_sw(c, a + 8u, 0xE4FFFFFFu, pc);
        psx_sw(c, a + 12u, 0xE5000000u, pc);
        psx_sw(c, a + 24u, (flags & 0x00FFFFFFu) | 0x60000000u, pc);
        psx_sw(c, a + 20u, e1, pc);
        psx_sw(c, a + 28u, psx_lw(c, env, pc), pc);
        psx_sw(c, b, 0x03FFFFFFu, pc);
        psx_sw(c, a + 32u, psx_lw(c, env + 4u, pc), pc);
        c->r[4] = 3;
        psx_call(c, l->read_start, pc);
        c->cycles += 5;
        psx_sw(c, b + 4u, c->r[2] | 0xE3000000u, pc);
        c->r[4] = 4;
        psx_call(c, l->read_start, pc);
        c->cycles += 6;
        psx_sw(c, b + 8u, c->r[2] | 0xE4000000u, pc);
        c->r[4] = 5;
        psx_call(c, l->read_start, pc);
        c->cycles += 4;
        psx_sw(c, b + 12u, c->r[2] | 0xE5000000u, pc);
    } else {
        c->cycles += 50;
        psx_sw(c, a, 0x05FFFFFFu, pc);
        psx_sw(c, a + 4u, 0xE6000000u, pc);
        psx_sw(c, a + 12u, (flags & 0x00FFFFFFu) | 0x02000000u, pc);
        psx_sw(c, a + 8u, e1, pc);
        psx_sw(c, a + 16u, psx_lw(c, env, pc), pc);
        psx_sw(c, a + 20u, psx_lw(c, env + 4u, pc), pc);
    }
    c->cycles += 3;
    c->r[4] = a;
    psx_call(c, l->setup, pc);
    c->cycles += 23;
    c->r[2] = 0;
    c->r[31] = psx_lw(c, sp + 28u, pc);
    c->r[18] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

/* The draw-environment packet builder: see the declarations. The
 * coloured rectangle's size clamps on a stack copy of the rect,
 * whose origin is then shifted back by the offset; the split
 * variant instead picks its command (and the shift) by the wide
 * test on the copied rect. */
static void set_draw_env_packet(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_packet_layout *l,
                                int split) {
    uint32_t packet = c->r[4], env = c->r[5];
    c->cycles += 21;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 24u, c->r[16], pc);
    psx_sw(c, sp + 28u, c->r[17], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    c->r[4] = psx_lh(c, env, pc);
    c->r[5] = psx_lh(c, env + 2u, pc);
    psx_call(c, l->clip_e3, pc);
    c->cycles += 31;
    psx_sw(c, packet + 4u, c->r[2], pc);
    c->r[4] = (uint32_t)(int32_t)(int16_t)(uint16_t)(psx_lhu(c, env + 4u, pc)
             + psx_lhu(c, env, pc) - 1u);
    c->r[5] = (uint32_t)(int32_t)(int16_t)(uint16_t)(psx_lhu(c, env + 6u, pc)
             + psx_lhu(c, env + 2u, pc) - 1u);
    psx_call(c, l->clip_e4, pc);
    c->cycles += 14;
    psx_sw(c, packet + 8u, c->r[2], pc);
    c->r[4] = psx_lh(c, env + 8u, pc);
    c->r[5] = psx_lh(c, env + 10u, pc);
    psx_call(c, l->offset_word, pc);
    c->cycles += 19;
    psx_sw(c, packet + 12u, c->r[2], pc);
    c->r[4] = psx_lbu(c, env + 23u, pc);
    c->r[5] = psx_lbu(c, env + 22u, pc);
    c->r[6] = psx_lhu(c, env + 20u, pc);
    psx_call(c, l->mode_word, pc);
    c->cycles += 4;
    psx_sw(c, packet + 16u, c->r[2], pc);
    c->r[4] = env + 12u;
    psx_call(c, l->window_word, pc);
    c->cycles += 13;
    psx_sw(c, packet + 20u, c->r[2], pc);
    psx_sw(c, packet + 24u, 0xE6000000u, pc);
    uint32_t count = 7;
    if (psx_lbu(c, env + 24u, pc) != 0) {
        c->cycles += 36;
        psx_sh(c, sp + 16u, psx_lhu(c, env, pc), pc);
        psx_sh(c, sp + 18u, psx_lhu(c, env + 2u, pc), pc);
        uint32_t raw_w = psx_lhu(c, env + 4u, pc);
        psx_sh(c, sp + 20u, raw_w, pc);
        psx_sh(c, sp + 22u, psx_lhu(c, env + 6u, pc), pc);
        uint32_t cw;
        if ((int32_t)(int16_t)raw_w < 0) {
            cw = 0;
        } else {
            c->cycles += 17;
            if ((int32_t)psx_lh(c, l->limits, pc) - 1 < (int32_t)(int16_t)raw_w) {
                cw = psx_lhu(c, l->limits, pc) - 1u;
            } else {
                c->cycles += 1;
                cw = raw_w;
            }
        }
        c->cycles += 13;
        psx_sh(c, sp + 20u, cw, pc);
        int32_t hv = (int32_t)psx_lh(c, sp + 22u, pc);
        uint32_t ch;
        if (hv < 0) {
            c->cycles += 1;
            ch = 0;
        } else {
            c->cycles += 17;
            if ((int32_t)psx_lh(c, l->limits + 2u, pc) - 1 < hv) {
                ch = psx_lhu(c, l->limits + 2u, pc) - 1u;
            } else {
                c->cycles += 2;
                ch = psx_lhu(c, sp + 22u, pc);
            }
        }
        uint32_t colour = (psx_lbu(c, env + 27u, pc) << 16)
                        | (psx_lbu(c, env + 26u, pc) << 8) | psx_lbu(c, env + 25u, pc);
        if (!split) {
            c->cycles += 74;
            psx_sh(c, sp + 22u, ch, pc);
            psx_sh(c, sp + 16u, psx_lhu(c, sp + 16u, pc) - psx_lhu(c, env + 8u, pc), pc);
            psx_sh(c, sp + 18u, psx_lhu(c, sp + 18u, pc) - psx_lhu(c, env + 10u, pc), pc);
            psx_sw(c, packet + 28u, 0x60000000u | colour, pc);
            psx_sw(c, packet + 32u, psx_lw(c, sp + 16u, pc), pc);
            psx_sw(c, packet + 36u, psx_lw(c, sp + 20u, pc), pc);
        } else {
            c->cycles += 10;
            psx_sh(c, sp + 22u, ch, pc);
            int wide = (psx_lhu(c, sp + 16u, pc) & 0x3Fu) != 0;
            if (!wide) {
                c->cycles += 9;
                wide = (psx_lhu(c, sp + 20u, pc) & 0x3Fu) != 0;
            }
            if (wide) {
                c->cycles += 67;
                psx_sh(c, sp + 16u, psx_lhu(c, sp + 16u, pc) - psx_lhu(c, env + 8u, pc), pc);
                psx_sh(c, sp + 18u, psx_lhu(c, sp + 18u, pc) - psx_lhu(c, env + 10u, pc), pc);
                psx_sw(c, packet + 28u, 0x60000000u | colour, pc);
            } else {
                c->cycles += 45;
                psx_sw(c, packet + 28u, 0x02000000u | colour, pc);
            }
            psx_sw(c, packet + 32u, psx_lw(c, sp + 16u, pc), pc);
            psx_sw(c, packet + 36u, psx_lw(c, sp + 20u, pc), pc);
        }
        count = 10;
    }
    c->cycles += 20;
    c->r[2] = count - 1u;
    psx_sb(c, packet + 3u, c->r[2], pc);
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[17] = psx_lw(c, sp + 28u, pc);
    c->r[16] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 40u;
}

void psx_libgpu_set_draw_env_packet(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_packet_layout *l) {
    set_draw_env_packet(c, pc, l, 0);
}

void psx_libgpu_set_draw_env_packet_fill(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_packet_layout *l) {
    set_draw_env_packet(c, pc, l, 1);
}
