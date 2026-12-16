/* psyq-recomp runtime: native libcd replacements (Phase 4).
 *
 * Written from the behaviour of the library as the first game's copy is observed to work
 * and from psx-spx's CD-ROM chapters; nothing here is library code. First slice: the two
 * pure position conversions, which touch no device and no library state, so the rest of
 * libcd (still recompiled, on the CD controller model) cannot tell the difference.
 *
 * Each replacement charges the cycles its guest body charged (the emitter's costs summed
 * over the body; both conversions are branch-free, so the charge is exact in the model's
 * own terms). Without it, everything the game paces by fine elapsed time — a title fade
 * read off hblank counts — shifts phase against the baseline for no behavioural reason.
 */
#include "psx.h"

/* BCD as the library decodes it: high nibble times ten plus low nibble, with no
 * validity clamp (a nibble above 9 just counts higher). */
static uint32_t unbcd(uint32_t byte) { return (byte >> 4) * 10u + (byte & 15u); }
static uint32_t bcd(uint32_t value) { return ((value / 10u) << 4) | (value % 10u); }

void psx_libcd_pos_to_int(psx_cpu *c, uint32_t pc) {
    c->cycles += 44;   /* the guest body's 32 instructions: 3 loads at 5, the rest at 1 */
    uint32_t at = c->r[4];
    uint32_t minutes = unbcd(psx_lbu(c, at, pc));
    uint32_t seconds = unbcd(psx_lbu(c, at + 1, pc));
    uint32_t frames = unbcd(psx_lbu(c, at + 2, pc));
    c->r[2] = (minutes * 60u + seconds) * 75u + frames - 150u;
}

void psx_libcd_mix(psx_cpu *c, uint32_t pc, const psx_libcd_mix_layout *l) {
    c->cycles += 98;   /* the wrapper (13) plus the volume write's 34 instructions (85) */
    uint32_t at = c->r[4];
    uint32_t port0 = psx_lw(c, l->port0_word, pc), port1 = psx_lw(c, l->port1_word, pc);
    uint32_t port2 = psx_lw(c, l->port2_word, pc), port3 = psx_lw(c, l->port3_word, pc);
    psx_sb(c, port0, 2, pc);
    psx_sb(c, port2, psx_lbu(c, at, pc), pc);
    psx_sb(c, port2, psx_lbu(c, at + 1, pc), pc);
    psx_sb(c, port0, 3, pc);
    psx_sb(c, port3, psx_lbu(c, at + 2, pc), pc);
    psx_sb(c, port3, psx_lbu(c, at + 3, pc), pc);
    psx_sb(c, port1, 0x20, pc);
    c->r[2] = 1;
}

void psx_libcd_int_to_pos(psx_cpu *c, uint32_t pc) {
    c->cycles += 108;   /* the guest body's 65 instructions: 5 multiplies at 9, 3 stores at 2, the rest at 1 */
    int32_t total = (int32_t)c->r[4] + 150;
    uint32_t out = c->r[5];
    int32_t frames = total % 75;
    total /= 75;
    int32_t seconds = total % 60;
    int32_t minutes = total / 60;
    psx_sb(c, out, bcd((uint32_t)minutes), pc);
    psx_sb(c, out + 1, bcd((uint32_t)seconds), pc);
    psx_sb(c, out + 2, bcd((uint32_t)frames), pc);
    c->r[2] = out;
}
