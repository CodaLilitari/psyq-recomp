/* psyq-recomp runtime: native libcd replacements (Phase 4).
 *
 * Written from the behaviour of the library as the first game's copy is observed to work
 * and from psx-spx's CD-ROM chapters; nothing here is library code. First slices: the two
 * pure position conversions and CdMix, then the three completion waits, which work on
 * state the (still recompiled) interrupt handler maintains.
 *
 * The pure replacements charge the cycles their guest bodies charged (the emitter's
 * costs summed over the body; both conversions are branch-free, so the charge is exact
 * in the model's own terms). Without it, everything the game paces by fine elapsed
 * time — a title fade read off hblank counts — shifts phase against the baseline for no
 * behavioural reason. The waits pass time through device events instead, as VSync does.
 */
#include "devices.h"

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

void psx_libcd_volume_write(psx_cpu *c, uint32_t pc, const psx_libcd_mix_layout *l) {
    c->cycles += 85;
    uint32_t at = c->r[4];
    psx_sb(c, psx_lw(c, l->port0_word, pc), 2, pc);
    psx_sb(c, psx_lw(c, l->port2_word, pc), psx_lbu(c, at, pc), pc);
    psx_sb(c, psx_lw(c, l->port3_word, pc), psx_lbu(c, at + 1u, pc), pc);
    psx_sb(c, psx_lw(c, l->port0_word, pc), 3, pc);
    psx_sb(c, psx_lw(c, l->port1_word, pc), psx_lbu(c, at + 2u, pc), pc);
    psx_sb(c, psx_lw(c, l->port2_word, pc), psx_lbu(c, at + 3u, pc), pc);
    psx_sb(c, psx_lw(c, l->port3_word, pc), 0x20, pc);
    c->r[2] = 0;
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

/* ---- the completion waits ------------------------------------------------------------------ */

/* The waits charge what the guest bodies charged on the path taken — the first game's
 * emitted block sums for entry, each pass, dispatch, the result copy and the epilogue —
 * and check for due events where the guest's backward branches do, so a waiting pass
 * here is the guest's pass, cycle for cycle. The guest helpers and callbacks they call
 * charge themselves. The one piece left out is the timeout message (its two print
 * calls), like VSync's. */

/* What recompiled code does at a backward branch: run whatever has come due. */
static void loop_check(psx_cpu *c, uint32_t pc) {
    if (c->cycles >= psx_next_event) psx_events(c, pc);
}

/* One call into guest code with two arguments. Guest functions keep their own stack
 * discipline, so the caller's stack (r29) serves; everything the waits keep lives in
 * C locals and guest memory, re-read after each call. */
static uint32_t guest_call(psx_cpu *c, uint32_t pc, uint32_t target, uint32_t a0, uint32_t a1) {
    c->r[4] = a0;
    c->r[5] = a1;
    psx_call(c, target, pc);
    return c->r[2];
}

static uint32_t guest_call4(psx_cpu *c, uint32_t pc, uint32_t target, uint32_t a0, uint32_t a1,
                            uint32_t a2, uint32_t a3) {
    c->r[4] = a0;
    c->r[5] = a1;
    c->r[6] = a2;
    c->r[7] = a3;
    psx_call(c, target, pc);
    return c->r[2];
}

static int32_t vblank_now(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    return (int32_t)guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
}

/* The 960-vblank deadline block: set at entry, counted each pass. Returns nonzero
 * once the wait has timed out. */
static void deadline_start(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l, uint32_t reason,
                           uint32_t entry_pre, uint32_t entry_post) {
    c->cycles += entry_pre;
    int32_t now = vblank_now(c, pc, l);
    c->cycles += entry_post;
    psx_sw(c, l->deadline, (uint32_t)(now + 960), pc);
    psx_sw(c, l->deadline + 4, 0, pc);
    psx_sw(c, l->deadline + 8, reason, pc);
}

static int deadline_passed(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l, uint32_t pass_post) {
    c->cycles += 2;
    int32_t now = vblank_now(c, pc, l);
    c->cycles += pass_post;
    if ((int32_t)psx_lw(c, l->deadline, pc) < now) return 1;
    uint32_t counter = psx_lw(c, l->deadline + 4, pc);
    psx_sw(c, l->deadline + 4, counter + 1, pc);
    return counter > 0x3C0000u;
}

/* While interrupts are not delivering, the waits poll the controller and call the
 * registered callbacks themselves, until a poll finds nothing left to report. The
 * index port is put back afterwards. */
static void manual_dispatch(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    c->cycles += 14;
    uint32_t port0 = psx_lw(c, l->port0_word, pc);
    uint32_t saved = psx_lbu(c, port0, pc) & 3u;
    for (;;) {
        c->cycles += 2;
        uint32_t bits = guest_call(c, pc, l->poll, 0, 0);
        c->cycles += 3;
        if (!bits) break;
        c->cycles += 2;
        if (bits & 4u) {
            c->cycles += 9;
            uint32_t callback = psx_lw(c, l->data_callback, pc);
            if (callback) {
                c->cycles += 8;
                guest_call(c, pc, callback, psx_lbu(c, l->sync_bytes + 1, pc), l->results + 8);
            }
            c->cycles += 1;
        }
        if (bits & 2u) {
            c->cycles += 11;
            uint32_t callback = psx_lw(c, l->sync_callback, pc);
            if (callback) {
                c->cycles += 8;
                guest_call(c, pc, callback, psx_lbu(c, l->sync_bytes, pc), l->results);
                c->cycles += 2;
            }
        }
        loop_check(c, pc);
    }
    c->cycles += 9;
    psx_sb(c, port0, saved, pc);
}

static void copy_result(psx_cpu *c, uint32_t pc, uint32_t from, uint32_t to) {
    if (!to) return;
    for (int i = 0; i < 8; i++) {
        c->cycles += 11;
        psx_sb(c, to + (uint32_t)i, psx_lbu(c, from + (uint32_t)i, pc), pc);
        loop_check(c, pc);
    }
}

/* check returns 1 with *value set once the wait's completion holds. */
typedef int (*wait_check)(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l,
                          uint32_t result, uint32_t *value);

/* The timeout tail minus its message: the reset helper still runs. */
static void wait_timeout(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    c->cycles += 53;
    guest_call(c, pc, l->timeout_reset, 0, 0);
    c->cycles += 4;
}

static void wait_run(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l, uint32_t reason,
                     wait_check check) {
    uint32_t mode = c->r[4], result = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    deadline_start(c, pc, l, reason, 25, 20);
    uint32_t value = 0;
    for (;;) {
        if (deadline_passed(c, pc, l, 26)) {
            wait_timeout(c, pc, l);
            value = 0xFFFFFFFFu;
            break;
        }
        c->cycles += 7;
        if (guest_call(c, pc, l->irq_live, 0, 0) != 0) manual_dispatch(c, pc, l);
        if (check(c, pc, l, result, &value)) break;
        c->cycles += 2;
        if (mode != 0) { value = 0; break; }
        loop_check(c, pc);
    }
    c->cycles += 52;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

static int check_sync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l,
                      uint32_t result, uint32_t *value) {
    c->cycles += 11;
    uint32_t code = psx_lbu(c, l->sync_bytes, pc);
    if (code != 2u && code != 5u) return 0;
    c->cycles += 8;
    psx_sb(c, l->sync_bytes, 2, pc);
    copy_result(c, pc, l->results, result);
    c->cycles += 2;
    *value = code;
    return 1;
}

static int check_ready(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l,
                       uint32_t result, uint32_t *value) {
    c->cycles += 15;
    uint32_t end = psx_lbu(c, l->sync_bytes + 2, pc);
    if (end != 0) {
        c->cycles += 2;
        psx_sb(c, l->sync_bytes + 2, 0, pc);
        copy_result(c, pc, l->results + 16, result);
        c->cycles += 2;
        *value = end;
        return 1;
    }
    c->cycles += 16;
    uint32_t ready = psx_lbu(c, l->sync_bytes + 1, pc);
    if (ready == 0) return 0;
    c->cycles += 1;
    psx_sb(c, l->sync_bytes + 1, 0, pc);
    copy_result(c, pc, l->results + 8, result);
    c->cycles += 2;
    *value = ready;
    return 1;
}

static int check_datasync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l,
                          uint32_t result, uint32_t *value) {
    (void)result;
    c->cycles += 21;
    uint32_t busy = psx_lw(c, psx_lw(c, l->dma_busy_word, pc), pc) & 0x01000000u;
    if (busy) return 0;
    *value = 0;
    return 1;
}

void psx_libcd_sync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    wait_run(c, pc, l, l->sync_reason, check_sync);
}

void psx_libcd_ready(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    wait_run(c, pc, l, l->ready_reason, check_ready);
}

void psx_libcd_datasync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *l) {
    /* datasync has no pending code: busy with a nonzero mode answers 1, not 0. */
    uint32_t mode = c->r[4], saved_sp = c->r[29], saved_ra = c->r[31];
    deadline_start(c, pc, l, l->datasync_reason, 16, 19);
    uint32_t value = 0;
    for (;;) {
        if (deadline_passed(c, pc, l, 24)) {
            wait_timeout(c, pc, l);
            value = 0xFFFFFFFFu;
            break;
        }
        if (check_datasync(c, pc, l, 0, &value)) break;
        if (mode != 0) { value = 1; break; }
        loop_check(c, pc);
    }
    c->cycles += 32;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- CD_cw: the command send the waits complete -------------------------------------------- */

void psx_libcd_cw(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                  const psx_libcd_cw_layout *l) {
    uint32_t command = c->r[4], params = c->r[5], result = c->r[6], nowait = c->r[7];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t byte = command & 0xFFu;
    uint32_t value = 0;
    c->cycles += 29;
    if ((int32_t)psx_lw(c, l->debug_word, pc) >= 2) c->cycles += 12;   /* the command-name print */
    c->cycles += 14;
    int32_t count = (int32_t)psx_lw(c, l->param_counts + 4u * byte, pc);
    if (count != 0 && params == 0) {
        c->cycles += 19;
        if ((int32_t)psx_lw(c, l->debug_word, pc) > 0) c->cycles += 2;   /* the complaint print */
        value = 0xFFFFFFFEu;
        goto done;
    }
    c->cycles += 2;
    guest_call(c, pc, l->cd_sync, 0, 0);   /* drain the pending command; the answer is dropped */
    c->cycles += 6;
    if (byte == 2u) {   /* Setloc: remember where the head was sent */
        for (uint32_t i = 0; i < 4; i++) {
            c->cycles += 13;
            psx_sb(c, l->saved_setloc + i, psx_lbu(c, params + i, pc), pc);
            loop_check(c, pc);
        }
        c->cycles += 2;
    }
    if (byte == 14u) {   /* Setmode: remember the mode byte */
        c->cycles += 8;
        psx_sb(c, l->saved_mode, psx_lbu(c, params, pc), pc);
    } else {
        c->cycles += 2;
    }
    c->cycles += 15;
    psx_sb(c, w->sync_bytes, 0, pc);
    if (psx_lw(c, l->second_flags + 4u * byte, pc) != 0) {
        c->cycles += 2;
        psx_sb(c, w->sync_bytes + 1, 0, pc);
    }
    c->cycles += 21;
    psx_sb(c, psx_lw(c, w->port0_word, pc), 0, pc);
    if (count > 0) {
        uint32_t port2 = psx_lw(c, l->port2_word, pc);
        for (int32_t i = 0; i < count; i++) {
            c->cycles += 23;
            psx_sb(c, port2, psx_lbu(c, params + (uint32_t)i, pc), pc);
            loop_check(c, pc);
        }
    }
    c->cycles += 13;
    psx_sb(c, l->last_command, command, pc);
    psx_sb(c, psx_lw(c, l->port1_word, pc), command, pc);
    if (nowait != 0) goto done;
    c->cycles += 2;
    {
        int32_t now = vblank_now(c, pc, w);
        c->cycles += 27;
        psx_sw(c, w->deadline, (uint32_t)(now + 960), pc);
        psx_sw(c, w->deadline + 4, 0, pc);
        psx_sw(c, w->deadline + 8, l->cw_reason, pc);
    }
    if (psx_lbu(c, w->sync_bytes, pc) == 0) {
        for (;;) {
            if (deadline_passed(c, pc, w, 26)) {
                wait_timeout(c, pc, w);
                value = 0xFFFFFFFFu;
                goto done;
            }
            c->cycles += 7;
            if (guest_call(c, pc, w->irq_live, 0, 0) != 0) manual_dispatch(c, pc, w);
            c->cycles += 8;
            if (psx_lbu(c, w->sync_bytes, pc) != 0) break;
            loop_check(c, pc);
        }
    }
    c->cycles += 5;
    copy_result(c, pc, w->results, result);
    c->cycles += 11;
    if (psx_lbu(c, w->sync_bytes, pc) == 5u) {
        c->cycles += 2;
        value = 0xFFFFFFFFu;
    }
done:
    c->cycles += 42;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the CdControl sends over CD_cw -------------------------------------------------------- */

enum control_form { CONTROL_PLAIN, CONTROL_NO_RESULT, CONTROL_BLOCKING };

static void control_run(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                        const psx_libcd_control_layout *l, enum control_form form) {
    uint32_t command = c->r[4], params = c->r[5], result = c->r[6];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t byte = command & 0xFFu;
    uint32_t send_result = form == CONTROL_NO_RESULT ? 0 : result;
    uint32_t value = 0;
    int sent = 0;
    c->cycles += 38;
    uint32_t saved_callback = psx_lw(c, w->sync_callback, pc);
    for (int32_t tries = 3;;) {
        c->cycles += form == CONTROL_PLAIN ? 6 : 4;
        psx_sw(c, w->sync_callback, 0, pc);
        if (byte != 1u) {
            c->cycles += 10;
            if (psx_lbu(c, l->status_byte, pc) & 0x10u) {
                c->cycles += 4;
                guest_call4(c, pc, l->cd_cw, 1, 0, 0, 0);   /* Getstat; the answer is dropped */
            }
        }
        c->cycles += 2;
        int failed = 0;
        if (params != 0) {
            c->cycles += 8;
            if (psx_lw(c, l->setloc_flags + 4u * byte, pc) != 0) {
                c->cycles += 4;
                failed = guest_call4(c, pc, l->cd_cw, 2, params, send_result, 0) != 0;
                c->cycles += 2;
            }
        }
        if (!failed) {
            c->cycles += 8;
            psx_sw(c, w->sync_callback, saved_callback, pc);
            failed = guest_call4(c, pc, l->cd_cw, byte, params, send_result,
                                 form == CONTROL_NO_RESULT ? 1u : 0u) != 0;
            c->cycles += 2;
            if (!failed) { sent = 1; break; }
        }
        c->cycles += 3;
        if (--tries == -1) {
            c->cycles += form == CONTROL_BLOCKING ? 3 : 5;
            psx_sw(c, w->sync_callback, saved_callback, pc);
            break;
        }
        loop_check(c, pc);
    }
    if (form == CONTROL_BLOCKING) {
        c->cycles += 2;
        if (sent) {
            c->cycles += 2;
            value = guest_call(c, pc, l->cd_sync, 0, result) == 2u ? 1u : 0u;
            c->cycles += 3;
        } else {
            c->cycles += 1;
        }
    } else {
        value = sent ? 1u : 0u;
    }
    c->cycles += 52;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_control(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                       const psx_libcd_control_layout *l) {
    control_run(c, pc, w, l, CONTROL_PLAIN);
}

void psx_libcd_control_no_result(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                                  const psx_libcd_control_layout *l) {
    control_run(c, pc, w, l, CONTROL_NO_RESULT);
}

void psx_libcd_control_blocking(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                                const psx_libcd_control_layout *l) {
    control_run(c, pc, w, l, CONTROL_BLOCKING);
}

/* ---- CD_init: resetting the controller ----------------------------------------------------- */

void psx_libcd_cd_init(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                       const psx_libcd_cw_layout *cw, const psx_libcd_init_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t value = 0xFFFFFFFFu;
    c->cycles += 12;   /* entry and the banner print */
    c->cycles += 19;
    psx_sb(c, cw->last_command, 0, pc);
    psx_sb(c, cw->saved_mode, 0, pc);
    psx_sw(c, w->data_callback, 0, pc);
    psx_sw(c, w->sync_callback, 0, pc);
    psx_sw(c, l->clear_word, 0, pc);
    psx_sw(c, l->status_byte, 0, pc);
    psx_call(c, l->enter_helper, pc);   /* arguments pass through, as the guest leaves them */
    c->cycles += 4;
    guest_call(c, pc, l->install_helper, 2, l->handler);
    c->cycles += 26;
    psx_sb(c, psx_lw(c, w->port0_word, pc), 1, pc);
    while (psx_lbu(c, psx_lw(c, l->port3_word, pc), pc) & 7u) {   /* acknowledge all pending */
        c->cycles += 43;
        psx_sb(c, psx_lw(c, w->port0_word, pc), 1, pc);
        psx_sb(c, psx_lw(c, l->port3_word, pc), 7, pc);
        psx_sb(c, psx_lw(c, cw->port2_word, pc), 7, pc);
        loop_check(c, pc);
    }
    c->cycles += 44;
    psx_sb(c, w->sync_bytes + 2, 0, pc);
    psx_sb(c, w->sync_bytes + 1, psx_lbu(c, w->sync_bytes + 2, pc), pc);
    psx_sb(c, w->sync_bytes, 2, pc);
    psx_sb(c, psx_lw(c, w->port0_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->port3_word, pc), 0, pc);
    psx_sw(c, psx_lw(c, l->com_delay_word, pc), 4901, pc);
    guest_call4(c, pc, l->cd_cw, 1, 0, 0, 0);   /* Getstat; the answer is dropped */
    c->cycles += 10;
    if (psx_lw(c, l->status_byte, pc) & 0x10u) {
        c->cycles += 4;
        guest_call4(c, pc, l->cd_cw, 1, 0, 0, 0);
    }
    c->cycles += 5;
    if (guest_call4(c, pc, l->cd_cw, 10, 0, 0, 0) != 0) goto done;   /* Init */
    c->cycles += 7;
    if (guest_call4(c, pc, l->cd_cw, 12, 0, 0, 0) != 0) { c->cycles += 1; goto done; }   /* Demute */
    c->cycles += 4;
    value = guest_call(c, pc, cw->cd_sync, 0, 0) == 2u ? 0u : 0xFFFFFFFFu;
    c->cycles += 6;
done:
    c->cycles += 8;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_cdinit(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w,
                      const psx_libcd_cdinit_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t value = 0;
    c->cycles += 6;
    for (int32_t tries = 4;;) {
        c->cycles += 2;
        uint32_t ok = guest_call(c, pc, l->init_once, c->r[4], c->r[5]);
        c->cycles += 3;
        if (ok == 1u) {
            c->cycles += 19;
            psx_sw(c, w->sync_callback, l->sync_fn, pc);
            psx_sw(c, w->data_callback, l->data_fn, pc);
            psx_sw(c, l->third_callback, l->third_fn, pc);
            psx_sw(c, l->third_clear, 0, pc);
            value = 1;
            break;
        }
        c->cycles += 4;
        if (--tries == -1) { c->cycles += 4; break; }   /* the failure print */
        loop_check(c, pc);
    }
    c->cycles += 12;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the small getters, callback registration and the mode-selected init ------------------- */

void psx_libcd_get_status(psx_cpu *c, uint32_t pc, const psx_libcd_control_layout *l) {
    c->cycles += 8;
    c->r[2] = psx_lbu(c, l->status_byte, pc);
}

void psx_libcd_get_mode(psx_cpu *c, uint32_t pc, const psx_libcd_cw_layout *l) {
    c->cycles += 8;
    c->r[2] = psx_lbu(c, l->saved_mode, pc);
}

void psx_libcd_get_setloc(psx_cpu *c, uint32_t pc, const psx_libcd_cw_layout *l) {
    (void)pc;
    c->cycles += 3;
    c->r[2] = l->saved_setloc;
}

void psx_libcd_sync_callback(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w) {
    c->cycles += 10;
    uint32_t old = psx_lw(c, w->sync_callback, pc);
    psx_sw(c, w->sync_callback, c->r[4], pc);
    c->r[2] = old;
}

void psx_libcd_data_callback(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *w) {
    c->cycles += 10;
    uint32_t old = psx_lw(c, w->data_callback, pc);
    psx_sw(c, w->data_callback, c->r[4], pc);
    c->r[2] = old;
}

void psx_libcd_init_mode(psx_cpu *c, uint32_t pc, const psx_libcd_init_mode_layout *l) {
    uint32_t mode = c->r[4];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t value = 1;
    c->cycles += 8;
    if (mode == 2u) {
        c->cycles += 2;
        guest_call(c, pc, l->light_init, c->r[4], c->r[5]);
        c->cycles += 2;
    } else {
        c->cycles += 2;
        if (guest_call(c, pc, l->cd_init, c->r[4], c->r[5]) != 0) {
            c->cycles += 2;
            value = 0;
        } else {
            c->cycles += 5;
            if (mode == 1u) {
                c->cycles += 2;
                value = guest_call(c, pc, l->volume_tail, c->r[4], c->r[5]) == 0 ? 1u : 0u;
                c->cycles += 4;
            }
        }
    }
    c->cycles += 12;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- CdSearchFile over the guest directory loaders ----------------------------------------- */

void psx_libcd_search_file(psx_cpu *c, uint32_t pc, const psx_libcd_search_layout *l) {
    uint32_t info = c->r[4], name = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t value = 0;
    c->cycles += 32;
    c->r[29] = saved_sp - 80u;   /* the guest frame protects the component buffer below */
    uint32_t buffer = c->r[29] + 16u;
    uint32_t dst = buffer;
    if (psx_lw(c, l->cache_key, pc) != psx_lw(c, l->disc_id, pc)) {
        c->cycles += 2;
        if (guest_call(c, pc, l->load_root, info, name) == 0) {
            c->cycles += 2;
            goto done;
        }
        c->cycles += 11;
        psx_sw(c, l->cache_key, psx_lw(c, l->disc_id, pc), pc);
    }
    c->cycles += 8;
    if (psx_lbu(c, name, pc) != '\\') {
        c->cycles += 2;
        goto done;
    }
    c->cycles += 7;
    psx_sb(c, buffer, 0, pc);
    uint32_t context = 1, cursor = name;
    int32_t depth = 0;
    for (;;) {
        c->cycles += 13;
        dst = buffer;
        uint32_t ch = psx_lbu(c, cursor, pc);
        if (ch != '\\') {
            for (;;) {
                c->cycles += 2;
                if (ch == 0) goto final_check;
                c->cycles += 15;
                cursor++;
                psx_sb(c, dst, ch, pc);
                uint32_t next = psx_lbu(c, cursor, pc);
                c->cycles += 6;
                dst++;
                if (next == '\\') break;
                ch = next;
                loop_check(c, pc);
            }
        }
        c->cycles += 7;
        cursor++;   /* the delimiter */
        psx_sb(c, dst, 0, pc);
        context = guest_call(c, pc, l->descend, context, buffer);
        c->cycles += 3;
        if (context == 0xFFFFFFFFu) {
            c->cycles += 4;
            psx_sb(c, buffer, 0, pc);
            goto final_check;
        }
        depth++;
        c->cycles += 4;
        if (depth >= 8) {
            c->cycles += 1;
            goto final_check;
        }
        loop_check(c, pc);
    }
final_check:
    c->cycles += 2;
    if (depth >= 8) {
        c->cycles += 9;
        c->cycles += (int32_t)psx_lw(c, l->debug_word, pc) > 0 ? 6 : 1;   /* the error print */
        goto done;
    }
    c->cycles += 8;
    if (psx_lbu(c, buffer, pc) == 0) {
        c->cycles += 9;
        c->cycles += (int32_t)psx_lw(c, l->debug_word, pc) > 0 ? 5 : 1;   /* the error print */
        goto done;
    }
    c->cycles += 3;
    psx_sb(c, dst, 0, pc);
    if (guest_call(c, pc, l->load_entries, context, buffer) == 0) {
        c->cycles += 11;
        if ((int32_t)psx_lw(c, l->debug_word, pc) > 0) c->cycles += 5;   /* the error print */
        goto done;
    }
    c->cycles += 2;
    c->cycles += 10;
    if ((int32_t)psx_lw(c, l->debug_word, pc) >= 2) c->cycles += 4;   /* the debug print */
    c->cycles += 6;
    for (uint32_t index = 0;; index++) {
        uint32_t record_name = l->records + index * 24u;
        c->cycles += 10;
        if (psx_lbu(c, record_name, pc) == 0) {
            c->cycles += 9;
            c->cycles += (int32_t)psx_lw(c, l->debug_word, pc) > 0 ? 4 : 1;   /* the error print */
            goto done;
        }
        c->cycles += 2;
        uint32_t matched = guest_call(c, pc, l->name_equal, record_name, buffer);
        c->cycles += 2;
        if (matched) {
            uint32_t record = record_name - 8u;
            c->cycles += 10;
            if ((int32_t)psx_lw(c, l->debug_word, pc) >= 2) c->cycles += 4;   /* the debug print */
            c->cycles += 44;
            for (uint32_t i = 0; i < 6; i++)
                psx_sw(c, info + 4u * i, psx_lw(c, record + 4u * i, pc), pc);
            value = record;
            goto done;
        }
        c->cycles += 6;
        if (index + 1u >= 64u) {
            c->cycles += 9;
            c->cycles += (int32_t)psx_lw(c, l->debug_word, pc) > 0 ? 4 : 1;   /* the error print */
            goto done;
        }
        loop_check(c, pc);
    }
done:
    c->cycles += 42;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- CdReadFile over the guest search, send and sector reader ------------------------------ */

void psx_libcd_read_file(psx_cpu *c, uint32_t pc, const psx_libcd_read_layout *l) {
    uint32_t name = c->r[4], dest = c->r[5], size = c->r[6];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t value = 0;
    c->cycles += 15;
    c->r[29] = saved_sp - 120u;   /* the guest frame protects the name buffer below */
    uint32_t buffer = c->r[29] + 16u;
    if (name != 0) {
        uint32_t length = 0;
        c->cycles += 3;
        guest_call(c, pc, l->string_copy, buffer, name);
        c->cycles += 9;
        if (psx_lbu(c, buffer, pc) != 0) {
            c->cycles += 1;
            for (;;) {
                c->cycles += 13;
                uint32_t ch = psx_lbu(c, buffer + length, pc);
                if (ch - 'a' < 26u) psx_sb(c, buffer + length, ch - 32u, pc);
                c->cycles += 10;
                length++;
                if (psx_lbu(c, buffer + length, pc) == 0) break;
                loop_check(c, pc);
            }
        }
        c->cycles += 9;
        if (psx_lbu(c, buffer + length - 2u, pc) != ';') {
            c->cycles += 4;
            guest_call(c, pc, l->string_cat, buffer, l->version);
        }
        c->cycles += 4;
        if (guest_call(c, pc, l->search_file, l->file_info, buffer) == 0) {
            c->cycles += 2;
            goto done;
        }
        c->cycles += 2;
    }
    c->cycles += 2;
    uint32_t remaining = psx_lw(c, l->file_info + 4u, pc);
    if (size == 0) {
        c->cycles += 7;
        size = remaining;
    } else {
        c->cycles += 10;
        if (remaining < size) {
            c->cycles += 7;
            size = remaining;
        }
    }
    c->cycles += 5;
    if (guest_call4(c, pc, l->control, 2, l->file_info, 0, 0) == 0) {
        c->cycles += 3;
        goto done;
    }
    c->cycles += 6;
    int32_t widened = (int32_t)(size + 2047u);
    int32_t sectors = widened >= 0 ? widened >> 11 : (int32_t)(size + 4094u) >> 11;
    c->cycles += 4;
    if (guest_call4(c, pc, l->read_sectors, (uint32_t)sectors, dest, 128, 0) == 0) {
        c->cycles += 4;
        goto done;
    }
    c->cycles += 2;
    uint32_t position = guest_call(c, pc, l->pos_to_int, l->file_info, dest);
    c->cycles += 3;
    guest_call(c, pc, l->int_to_pos, position + (uint32_t)sectors, l->file_info);
    c->cycles += 10;
    psx_sw(c, l->file_info + 4u, psx_lw(c, l->file_info + 4u, pc) - (uint32_t)sectors, pc);
    value = size;
done:
    c->cycles += 27;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the sector-read start over the guest read set-up --------------------------------------- */

void psx_libcd_read_start(psx_cpu *c, uint32_t pc, const psx_libcd_read_start_layout *l) {
    uint32_t sectors = c->r[4], dest = c->r[5], mode = c->r[6];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->read_state;
    c->cycles += 19;
    psx_sw(c, state + 12u, mode, pc);
    uint32_t bits = psx_lw(c, state + 12u, pc) & 0x30u;
    uint32_t words;
    if (bits == 0) {
        c->cycles += 4;
        words = 512;
    } else {
        c->cycles += 2;
        if (bits == 0x20u) {
            c->cycles += 4;
            words = 585;
        } else {
            c->cycles += 2;
            c->cycles += 4;
            words = 582;
        }
    }
    psx_sw(c, state + 16u, words, pc);
    c->cycles += 16;
    psx_sw(c, state + 12u, psx_lw(c, state + 12u, pc) | 0x20u, pc);
    psx_sw(c, state + 4u, dest, pc);
    psx_sw(c, state, sectors, pc);
    uint32_t previous_sync = guest_call(c, pc, l->sync_callback, 0, 0);
    c->cycles += 4;
    psx_sw(c, state + 36u, previous_sync, pc);
    uint32_t previous_data = guest_call(c, pc, l->data_callback, 0, 0);
    c->cycles += 11;
    psx_sw(c, state + 40u, previous_data, pc);
    if (psx_lw(c, l->extra_word, pc) & 1u) {
        c->cycles += 2;
        uint32_t previous_extra = guest_call(c, pc, l->extra_callback, 0, 0);
        c->cycles += 2;
        psx_sw(c, state + 44u, previous_extra, pc);
    }
    c->cycles += 2;
    uint32_t now = guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
    c->cycles += 4;
    psx_sw(c, state + 28u, now, pc);
    uint32_t status = guest_call(c, pc, l->get_status, 0, 0);
    c->cycles += 3;
    if (status & 0xE0u) {
        c->cycles += 3;
        guest_call4(c, pc, l->control_blocking, 9, 0, 0, 0);   /* Pause; the answer is dropped */
    }
    c->cycles += 2;
    uint32_t setup = guest_call(c, pc, l->read_setup, 0, 0);
    c->cycles += 13;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = (int32_t)setup > 0 ? 1u : 0u;
}

/* ---- the read-completion wait over the guest read set-up ------------------------------------ */

void psx_libcd_read_wait(psx_cpu *c, uint32_t pc, const psx_libcd_read_wait_layout *l) {
    uint32_t mode = c->r[4], result = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->read_state;
    uint32_t value = 0;
    c->cycles += 15;
    for (;;) {
        c->cycles += 2;
        int32_t now = (int32_t)guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
        c->cycles += 10;
        if ((int32_t)(psx_lw(c, state + 28u, pc) + 1200u) < now) {
            value = 0xFFFFFFFFu;
        } else {
            c->cycles += 8;
            int restart = (int32_t)psx_lw(c, state + 20u, pc) < 0;
            if (!restart) {
                c->cycles += 2;
                now = (int32_t)guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
                c->cycles += 10;
                if ((int32_t)(psx_lw(c, state + 24u, pc) + 60u) < now) {
                    restart = 1;
                } else {
                    c->cycles += 5;
                    value = psx_lw(c, state + 20u, pc);
                }
            }
            if (restart) {
                c->cycles += 2;
                guest_call(c, pc, l->read_setup, 1, 0);
                c->cycles += 7;
                value = psx_lw(c, state, pc);
            }
        }
        c->cycles += 2;
        if (mode == 0) {
            c->cycles += 2;
            if ((int32_t)value > 0) {
                loop_check(c, pc);
                continue;
            }
        }
        break;
    }
    c->cycles += 2;
    guest_call(c, pc, l->cd_ready, 1, result);
    c->cycles += 28;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the read set-up over the guest sends and read callbacks -------------------------------- */

void psx_libcd_read_setup(psx_cpu *c, uint32_t pc, const psx_libcd_read_setup_layout *l) {
    uint32_t restart = c->r[4];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->read_state;
    uint32_t value = 0xFFFFFFFFu;
    c->cycles += 12;
    c->r[29] = saved_sp - 40u;   /* the guest frame holds the Setmode byte below */
    uint32_t mode_byte = c->r[29] + 16u;
    guest_call(c, pc, l->sync_callback, 0, 0);
    c->cycles += 2;
    guest_call(c, pc, l->data_callback, 0, 0);
    c->cycles += 10;
    if (psx_lw(c, l->extra_word, pc) & 1u) {
        c->cycles += 2;
        guest_call(c, pc, l->extra_callback, 0, 0);
    }
    c->cycles += 2;
    uint32_t status = guest_call(c, pc, l->get_status, 0, 0);
    c->cycles += 3;
    if (status & 0x10u) {
        c->cycles += 2;
        uint32_t now = guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
        c->cycles += 3;
        if ((now & 0x3Fu) == 0) c->cycles += 4;   /* the warning print */
        c->cycles += 2;
        guest_call4(c, pc, l->control_no_result, 1, 0, 0, 0);   /* Getstat */
        c->cycles += 2;
        now = guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
        c->cycles += 14;
        psx_sw(c, state + 28u, now, pc);
        psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
        goto done;
    }
    c->cycles += 2;
    if (restart != 0) {
        c->cycles += 3;   /* the warning print */
        c->cycles += 4;
        guest_call4(c, pc, l->control, 9, 0, 0, 0);   /* Pause; the answer is dropped */
        c->cycles += 2;
        uint32_t setloc = guest_call(c, pc, l->get_setloc, 0, 0);
        c->cycles += 4;
        uint32_t sent = guest_call4(c, pc, l->control, 2, setloc, 0, 0);
        c->cycles += 2;
        if (sent == 0) {
            c->cycles += 12;
            psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
            goto done;
        }
    }
    c->cycles += 2;
    guest_call(c, pc, l->interrupt_clear, 0, 0);
    c->cycles += 12;
    uint32_t desired_mode = psx_lw(c, state + 12u, pc);
    psx_sb(c, mode_byte, desired_mode, pc);
    uint32_t saved_mode = guest_call(c, pc, l->get_mode, 0, 0);
    desired_mode &= 0xFFu;
    c->cycles += 2;
    int send_mode = desired_mode != saved_mode;
    if (!send_mode) {
        c->cycles += 2;
        if (restart != 0) send_mode = 1;
    }
    if (send_mode) {
        c->cycles += 3;
        uint32_t sent = guest_call4(c, pc, l->control, 14, mode_byte, 0, 0);
        c->cycles += 2;
        if (sent == 0) {
            c->cycles += 12;
            psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
            goto done;
        }
    }
    c->cycles += 2;
    uint32_t setloc = guest_call(c, pc, l->get_setloc, 0, 0);
    c->cycles += 2;
    uint32_t start_sector = guest_call(c, pc, l->pos_to_int, setloc, 0);
    c->cycles += 7;
    psx_sw(c, state + 32u, start_sector, pc);
    guest_call(c, pc, l->data_callback, l->data_read_callback, 0);
    c->cycles += 10;
    if (psx_lw(c, l->extra_word, pc) & 1u) {
        c->cycles += 3;
        guest_call(c, pc, l->extra_callback, l->extra_read_callback, 0);
        c->cycles += 1;
    }
    c->cycles += 9;
    psx_sw(c, state + 8u, psx_lw(c, state + 4u, pc), pc);
    guest_call4(c, pc, l->control_no_result, 6, 0, 0, 0);   /* ReadN */
    c->cycles += 9;
    psx_sw(c, state + 20u, psx_lw(c, state, pc), pc);
    uint32_t now = guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
    c->cycles += 7;
    psx_sw(c, state + 24u, now, pc);
    value = psx_lw(c, state + 20u, pc);
done:
    c->cycles += 22;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the sector-count callback over the guest registrations ------------------------------- */

void psx_libcd_sector_count(psx_cpu *c, uint32_t pc, const psx_libcd_sector_count_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->read_state;
    c->cycles += 47;
    psx_sw(c, state + 8u, psx_lw(c, state + 8u, pc) + (psx_lw(c, state + 16u, pc) << 2), pc);
    psx_sw(c, state + 20u, psx_lw(c, state + 20u, pc) - 1u, pc);
    psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
    uint32_t value = psx_lw(c, state + 20u, pc);
    if (value == 0) {
        c->cycles += 7;
        guest_call(c, pc, l->data_callback, psx_lw(c, state + 40u, pc), 0);
        c->cycles += 10;
        if (psx_lw(c, l->extra_word, pc) & 1u) {
            c->cycles += 7;
            guest_call(c, pc, l->extra_callback, psx_lw(c, state + 44u, pc), 0);
            c->cycles += 1;
        }
        c->cycles += 3;
        guest_call4(c, pc, l->control_blocking, 9, 0, 0, 0);   /* Pause; the answer is dropped */
        c->cycles += 7;
        guest_call(c, pc, l->sync_callback, psx_lw(c, state + 36u, pc), 0);
        c->cycles += 9;
        uint32_t completion = psx_lw(c, l->completion_word, pc);
        value = completion;
        if (completion != 0) {
            c->cycles += 7;
            value = guest_call(c, pc, completion, 2, psx_lw(c, state + 48u, pc));
        }
    }
    c->cycles += 12;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the read data callback over the guest DMA entries ------------------------------------ */

void psx_libcd_read_data(psx_cpu *c, uint32_t pc, const psx_libcd_read_data_layout *l) {
    uint32_t code = c->r[4] & 0xFFu, result = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->read_state;
    uint32_t value = 0;
    c->cycles += 16;
    c->r[29] = saved_sp - 48u;   /* the guest frame holds the three header words below */
    uint32_t header = c->r[29] + 16u;
    psx_sw(c, state + 48u, result, pc);
    if (code != 1u) {
        c->cycles += 2;
        psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
        goto tail;
    }
    c->cycles += 8;
    if ((int32_t)psx_lw(c, state + 20u, pc) <= 0) goto tail;
    c->cycles += 8;
    if (psx_lw(c, state + 16u, pc) == 512u) {
        c->cycles += 10;
        if (psx_lw(c, l->extra_word, pc) & 1u) {
            c->cycles += 2;
            guest_call(c, pc, l->extra_callback, 0, 0);
            c->cycles += 3;
            guest_call(c, pc, l->dma_async, header, 3);
            c->cycles += 2;
            guest_call(c, pc, l->data_sync, 0, 3);
            c->cycles += 3;
            guest_call(c, pc, l->extra_callback, l->sector_count, 0);
            c->cycles += 2;
        } else {
            c->cycles += 2;
            guest_call(c, pc, l->dma_sync, header, 3);
        }
        c->cycles += 2;
        uint32_t header_sector = guest_call(c, pc, l->pos_to_int, header, 3);
        c->cycles += 10;
        if (header_sector != psx_lw(c, state + 32u, pc)) {
            c->cycles += 3;   /* the warning print */
            c->cycles += 4;
            psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
        }
    }
    c->cycles += 10;
    if (psx_lw(c, l->extra_word, pc) & 1u) {
        c->cycles += 14;
        guest_call(c, pc, l->dma_async, psx_lw(c, state + 8u, pc), psx_lw(c, state + 16u, pc));
        c->cycles += 2;
    } else {
        c->cycles += 14;
        guest_call(c, pc, l->dma_sync, psx_lw(c, state + 8u, pc), psx_lw(c, state + 16u, pc));
        c->cycles += 34;
        psx_sw(c, state + 8u, psx_lw(c, state + 8u, pc) + (psx_lw(c, state + 16u, pc) << 2), pc);
        psx_sw(c, state + 20u, psx_lw(c, state + 20u, pc) - 1u, pc);
        psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
    }
tail:
    c->cycles += 2;
    value = guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
    c->cycles += 12;
    psx_sw(c, state + 24u, value, pc);
    if ((int32_t)psx_lw(c, state + 20u, pc) < 0) {
        c->cycles += 2;
        guest_call(c, pc, l->read_setup, 1, 0);
    }
    c->cycles += 2;
    int32_t now = (int32_t)guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
    value = (uint32_t)now;
    c->cycles += 10;
    if ((int32_t)(psx_lw(c, state + 28u, pc) + 1200u) < now) {
        c->cycles += 2;
        psx_sw(c, state + 20u, 0xFFFFFFFFu, pc);
    }
    c->cycles += 8;
    if (psx_lw(c, state + 20u, pc) != 0) {
        c->cycles += 2;
        now = (int32_t)guest_call(c, pc, l->vsync, 0xFFFFFFFFu, 0);
        value = (uint32_t)now;
        c->cycles += 10;
        if (!((int32_t)(psx_lw(c, state + 28u, pc) + 1200u) < now)) goto done;
    }
    c->cycles += 7;
    guest_call(c, pc, l->data_callback, psx_lw(c, state + 40u, pc), 0);
    c->cycles += 10;
    if (psx_lw(c, l->extra_word, pc) & 1u) {
        c->cycles += 7;
        guest_call(c, pc, l->extra_callback, psx_lw(c, state + 44u, pc), 0);
        c->cycles += 1;
    }
    c->cycles += 3;
    guest_call4(c, pc, l->control_blocking, 9, 0, 0, 0);   /* Pause; the answer is dropped */
    c->cycles += 7;
    value = guest_call(c, pc, l->sync_callback, psx_lw(c, state + 36u, pc), 0);
    c->cycles += 9;
    uint32_t completion = psx_lw(c, l->completion_word, pc);
    if (completion != 0) {
        c->cycles += 8;
        uint32_t completion_code = 5;
        if (psx_lw(c, state + 20u, pc) == 0) {
            c->cycles += 1;
            completion_code = 2;
        }
        c->cycles += 2;
        value = guest_call(c, pc, completion, completion_code, result);
    }
done:
    c->cycles += 17;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the sector DMA entries over their register-address words ------------------------------- */

static void dma_transfer(psx_cpu *c, uint32_t pc, const psx_libcd_dma_layout *l, int async) {
    uint32_t dest = c->r[4], words = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    c->cycles += 5;   /* the wrapper around the helper */
    c->cycles += 78;
    psx_sb(c, psx_lw(c, l->cd_index_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->cd_port3_word, pc), 128, pc);
    psx_sw(c, psx_lw(c, l->cd_delay_word, pc), async ? 0x21020843u : 0x00020943u, pc);
    psx_sw(c, psx_lw(c, l->com_delay_word, pc), async ? 4901u : 4899u, pc);
    uint32_t dpcr = psx_lw(c, l->dpcr_word, pc);
    psx_sw(c, dpcr, psx_lw(c, dpcr, pc) | 0x8000u, pc);
    psx_sw(c, psx_lw(c, l->dma_madr_word, pc), dest, pc);
    psx_sw(c, psx_lw(c, l->dma_bcr_word, pc), words | 0x10000u, pc);
    uint32_t cd_index = psx_lw(c, l->cd_index_word, pc);
    uint32_t dma_chcr = psx_lw(c, l->dma_chcr_word, pc);
    if (async) {
        c->cycles += 9;
        if ((psx_lbu(c, cd_index, pc) & 0x40u) == 0) {
            for (;;) {
                c->cycles += 9;
                if (psx_lbu(c, cd_index, pc) & 0x40u) break;
                loop_check(c, pc);
            }
        }
        c->cycles += 28;
        psx_sw(c, dma_chcr, 0x11400100u, pc);
        psx_sw(c, saved_sp - 32u, psx_lw(c, dma_chcr, pc), pc);   /* the helper's stack word */
    } else {
        for (;;) {
            c->cycles += 9;
            if (psx_lbu(c, cd_index, pc) & 0x40u) break;
            loop_check(c, pc);
        }
        c->cycles += 25;
        psx_sw(c, dma_chcr, 0x11000000u, pc);
        if (psx_lw(c, dma_chcr, pc) & 0x01000000u) {
            c->cycles += 1;
            for (;;) {
                c->cycles += 9;
                if ((psx_lw(c, dma_chcr, pc) & 0x01000000u) == 0) break;
                loop_check(c, pc);
            }
        }
        c->cycles += 11;
        psx_sw(c, psx_lw(c, l->com_delay_word, pc), 4901, pc);
    }
    c->cycles += 8;   /* the wrapper's answer: the helper answered 0 */
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = 1;
}

void psx_libcd_dma_sync(psx_cpu *c, uint32_t pc, const psx_libcd_dma_layout *layout) {
    dma_transfer(c, pc, layout, 0);
}

void psx_libcd_dma_async(psx_cpu *c, uint32_t pc, const psx_libcd_dma_layout *layout) {
    dma_transfer(c, pc, layout, 1);
}

/* ---- the streaming start over the guest CdControl send -------------------------------------- */

void psx_libcd_stream_start(psx_cpu *c, uint32_t pc, const psx_libcd_stream_start_layout *l) {
    uint32_t mode = c->r[4];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    c->cycles += 12;
    c->r[29] = saved_sp - 32u;   /* the guest frame holds the Setmode byte below */
    uint32_t mode_byte = c->r[29] + 16u;
    psx_sb(c, mode_byte, mode, pc);
    guest_call4(c, pc, l->control, 14, mode_byte, 0, 0);
    c->cycles += 3;
    if (mode & 0x100u) {
        c->cycles += 2;
        if (mode & 0x20u) {
            c->cycles += 4;
            psx_sw(c, l->mode_flag_word, 0, pc);
        } else {
            c->cycles += 3;
            psx_sw(c, l->mode_flag_word, 1, pc);
        }
        c->cycles += 3;
        guest_call(c, pc, l->extra_callback, l->stream_extra, 0);
        c->cycles += 3;
        guest_call(c, pc, l->data_callback, l->stream_data, 0);
    }
    c->cycles += 4;
    uint32_t value = guest_call4(c, pc, l->control, 27, 0, 0, 0);
    c->cycles += 12;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the streaming set-up over its guest store helper --------------------------------------- */

void psx_libcd_stream_setup(psx_cpu *c, uint32_t pc, const psx_libcd_stream_setup_layout *l) {
    uint32_t mode = c->r[4] & 1u, callback = c->r[7];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t fifth = psx_lw(c, saved_sp + 16u, pc);
    c->cycles += 18;
    uint32_t value = guest_call(c, pc, l->store_args, 1, c->r[5]);
    c->cycles += 47;
    psx_sw(c, l->state + 48u, 0, pc);
    psx_sw(c, l->user_state + 16u, callback, pc);
    psx_sw(c, l->state + 8u, mode, pc);
    psx_sw(c, l->state + 24u, 0, pc);
    psx_sw(c, l->state + 16u, 0, pc);
    psx_sh(c, l->state + 4u, 0, pc);
    psx_sw(c, l->state, 0, pc);
    psx_sw(c, l->user_state + 20u, fifth, pc);
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the streaming ring release and read over the streaming state --------------------------- */

void psx_libcd_stream_release(psx_cpu *c, uint32_t pc, const psx_libcd_stream_ring_layout *l) {
    uint32_t pointer = c->r[4];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->state;
    uint32_t value = 1;
    c->cycles += 47;
    uint32_t ring = psx_lw(c, state + 64u, pc);
    uint32_t base_entry = ring + (psx_lw(c, state + 68u, pc) << 5);
    int32_t index = (int32_t)(pointer - base_entry) / 2016;
    uint32_t entry = ring + ((uint32_t)index << 5);
    if ((int32_t)psx_lh(c, entry, pc) == 4) {
        c->cycles += 4;
        int32_t count = (int32_t)psx_lh(c, entry + 6u, pc);
        int32_t i = 0;
        if (count > 0) {
            c->cycles += 1;
            for (;;) {
                c->cycles += 14;
                uint32_t clear_entry = ring + ((uint32_t)(i + index) << 5);
                i++;
                psx_sh(c, clear_entry, 0, pc);
                if (i >= count) break;
                loop_check(c, pc);
            }
        }
        c->cycles += 5;
        psx_sw(c, state + 44u, (uint32_t)(i + index), pc);
        value = 0;
    }
    c->cycles += 2;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_stream_read(psx_cpu *c, uint32_t pc, const psx_libcd_stream_ring_layout *l) {
    uint32_t data_out = c->r[4], header_out = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->state;
    uint32_t value = 1;
    c->cycles += 23;
    uint32_t ring = psx_lw(c, state + 64u, pc);
    uint32_t entry = ring + (psx_lw(c, state + 44u, pc) << 5);
    if (psx_lhu(c, entry, pc) == 1u) {
        c->cycles += 10;
        uint32_t flag = psx_lw(c, state + 52u, pc);
        psx_sw(c, state + 44u, 0, pc);
        if (flag != 0) {
            c->cycles += 2;
            psx_sh(c, entry, 0, pc);
        }
        c->cycles += 14;
        ring = psx_lw(c, state + 64u, pc);
        entry = ring + (psx_lw(c, state + 44u, pc) << 5);
    }
    c->cycles += 8;
    if (psx_lhu(c, entry, pc) == 2u) {
        c->cycles += 32;
        psx_sh(c, entry, 4, pc);
        uint32_t data = psx_lw(c, state + 64u, pc) + (psx_lw(c, state + 68u, pc) << 5) +
                        psx_lw(c, state + 44u, pc) * 2016u;
        psx_sw(c, data_out, data, pc);
        psx_sw(c, header_out, entry, pc);
        value = 0;
    }
    c->cycles += 2;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

/* ---- the streaming stop and sector-count callback ------------------------------------------- */

void psx_libcd_stream_stop(psx_cpu *c, uint32_t pc, const psx_libcd_stream_stop_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    c->cycles += 5;
    guest_call(c, pc, l->enter_critical, 0, 0);
    c->cycles += 9;
    if (psx_lw(c, l->mode_word, pc) == 1u) {
        c->cycles += 2;
        guest_call(c, pc, l->mode_extra, 0, 0);
        c->cycles += 2;
        guest_call(c, pc, l->mode_data, 0, 0);
        c->cycles += 2;
    } else {
        c->cycles += 2;
        guest_call(c, pc, l->extra_callback, 0, 0);
        c->cycles += 2;
        guest_call(c, pc, l->data_callback, 0, 0);
    }
    c->cycles += 19;
    psx_sb(c, psx_lw(c, l->cd_index_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->cd_port3_word, pc), 0, pc);
    uint32_t value = guest_call(c, pc, l->exit_critical, 0, 0);
    c->cycles += 8;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_stream_sector_count(psx_cpu *c, uint32_t pc,
                                   const psx_libcd_stream_sector_count_layout *l) {
    uint32_t result = c->r[5];
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->state, user = l->user_state;
    c->cycles += 61;
    uint32_t entry = psx_lw(c, state + 64u, pc) + (psx_lw(c, state + 40u, pc) << 5);
    psx_sh(c, entry, 2, pc);
    uint32_t trailing = psx_lwl(c, entry + 31u, 2, pc);
    trailing = psx_lwr(c, entry + 28u, trailing, pc);
    psx_swl(c, user + 3u, trailing, pc);
    psx_swr(c, user, trailing, pc);
    uint32_t value = psx_lw(c, entry + 8u, pc);
    uint32_t next_index = psx_lw(c, state + 36u, pc);
    uint32_t callback = psx_lw(c, user + 16u, pc);
    psx_sw(c, user + 4u, value, pc);
    psx_sw(c, state + 40u, next_index, pc);
    if (callback != 0) {
        c->cycles += 2;
        value = guest_call(c, pc, callback, callback, result);
    }
    c->cycles += 11;
    psx_sw(c, state + 28u, 0, pc);
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_stream_reset(psx_cpu *c, uint32_t pc, const psx_libcd_stream_reset_layout *l) {
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t state = l->state;
    uint32_t count = psx_lw(c, state + 68u, pc);
    c->cycles += 23;
    psx_sw(c, state + 44u, 0, pc);
    psx_sw(c, state + 40u, 0, pc);
    psx_sw(c, state + 36u, 0, pc);
    psx_sw(c, state + 28u, 0, pc);
    uint32_t value = guest_call(c, pc, l->clear_entries, 0, count);
    c->cycles += 17;
    psx_sw(c, state + 12u, 0, pc);
    psx_sh(c, state + 4u, 0, pc);
    psx_sw(c, state, 0, pc);
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
    c->r[2] = value;
}

void psx_libcd_store_args3(psx_cpu *c, uint32_t pc, const psx_libcd_store3_layout *l) {
    c->cycles += 10;
    psx_sw(c, l->word0, c->r[4], pc);
    psx_sw(c, l->word1, c->r[5], pc);
    psx_sw(c, l->word2, c->r[6], pc);
}

void psx_libcd_copy_words(psx_cpu *c, uint32_t pc) {
    uint32_t dest = c->r[4], source = c->r[5], words = c->r[6];
    c->cycles += 2;
    for (uint32_t i = 0; i < words; i++) {
        c->cycles += 12;
        psx_sw(c, dest + i * 4u, psx_lw(c, source + i * 4u, pc), pc);
        if (i + 1u < words) loop_check(c, pc);
    }
    c->cycles += 2;
}

void psx_libcd_clear_entries(psx_cpu *c, uint32_t pc, const psx_libcd_entries_layout *l) {
    uint32_t first = c->r[4], count = c->r[5];
    c->cycles += 2;
    for (uint32_t i = 0; i < count; i++) {
        c->cycles += 14;
        psx_sw(c, psx_lw(c, l->base_word, pc) + ((i + first) << 5), 0, pc);
        if (i + 1u < count) loop_check(c, pc);
    }
    c->cycles += 2;
}

static uint32_t chain_frame_open(psx_cpu *c, uint32_t pc) {
    c->r[29] -= 24u;
    psx_sw(c, c->r[29] + 16u, c->r[31], pc);
    return c->r[29];
}

static void chain_frame_close(psx_cpu *c, uint32_t pc, uint32_t sp) {
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libcd_init_chain(psx_cpu *c, uint32_t pc, const psx_libcd_chain_layout *l) {
    c->cycles += 5;
    uint32_t sp = chain_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->first, pc);
    c->cycles += 2;
    uint32_t answer;
    if (c->r[2] != 0) {
        c->cycles += 1;
        answer = 0;
    } else {
        c->cycles += 2;
        c->r[31] = l->ret2;
        psx_call(c, l->second, pc);
        c->cycles += 2;
        answer = c->r[2] < 1u;
    }
    c->cycles += 8;
    chain_frame_close(c, pc, sp);
    c->r[2] = answer;
}

void psx_libcd_install_handler(psx_cpu *c, uint32_t pc, const psx_libcd_install_layout *l) {
    c->cycles += 7;
    uint32_t sp = chain_frame_open(c, pc);
    c->r[4] = l->clear_addr;
    c->r[31] = l->ret1;
    c->r[5] = l->clear_count;
    psx_call(c, l->clear_fn, pc);
    c->cycles += 12;
    c->r[4] = l->index;
    uint32_t at = psx_lw(c, l->ptr_word, pc);
    c->r[5] = l->handler;
    c->r[31] = l->ret2;
    if (!((psx_device_disabled_mask() & PSX_DEV_DMA) && (at & 0x1FFFFFFFu) == 0x1F8010F4u))
        psx_sw(c, at, 0, pc);
    psx_call(c, l->reg_fn, pc);
    c->cycles += 10;
    chain_frame_close(c, pc, sp);
    c->r[2] = l->answer;
}

void psx_libcd_install_set(psx_cpu *c, uint32_t pc, const psx_libcd_install_set_layout *l) {
    c->cycles += 19;
    uint32_t sp = chain_frame_open(c, pc);
    c->r[4] = l->clear_addr;
    psx_sw(c, psx_lw(c, l->set_ptr_word, pc), l->set_value, pc);
    psx_sw(c, l->zero_word, 0, pc);
    c->r[31] = l->ret1;
    c->r[5] = l->clear_count;
    psx_call(c, l->clear_fn, pc);
    c->cycles += 4;
    c->r[5] = l->handler;
    c->r[31] = l->ret2;
    c->r[4] = l->index;
    psx_call(c, l->reg_fn, pc);
    c->cycles += 10;
    chain_frame_close(c, pc, sp);
    c->r[2] = l->answer;
}

void psx_libcd_read_at(psx_cpu *c, uint32_t pc, const psx_libcd_readat_layout *l) {
    uint32_t sectors = c->r[4], position = c->r[5], dest = c->r[6];
    c->cycles += 12;
    c->r[29] -= 40u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 28u, c->r[17], pc);
    psx_sw(c, sp + 24u, c->r[16], pc);
    psx_sw(c, sp + 32u, c->r[31], pc);
    c->r[4] = position;
    c->r[5] = sp + 16u;
    c->r[31] = l->ret1;
    psx_call(c, l->to_pos, pc);
    c->cycles += 4;
    c->r[4] = 2;
    c->r[5] = sp + 16u;
    c->r[31] = l->ret2;
    c->r[6] = 0;
    psx_call(c, l->control, pc);
    c->cycles += 4;
    c->r[4] = sectors;
    c->r[5] = dest;
    c->r[31] = l->ret3;
    c->r[6] = 0x80u;
    psx_call(c, l->start, pc);
    c->cycles += 3;
    c->r[4] = 0;
    c->r[31] = l->ret4;
    c->r[5] = 0;
    psx_call(c, l->wait, pc);
    c->cycles += 18;
    uint32_t answer = c->r[2] < 1u;
    c->r[31] = psx_lw(c, sp + 32u, pc);
    c->r[17] = psx_lw(c, sp + 28u, pc);
    c->r[16] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 40u;
    c->r[2] = answer;
}

void psx_libcd_dispatch8(psx_cpu *c, uint32_t pc, const psx_libcd_dispatch_layout *l) {
    c->cycles += 20;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    psx_sw(c, l->counter_word, psx_lw(c, l->counter_word, pc) + 1u, pc);
    for (uint32_t i = 0; i < 8u; i++) {
        c->cycles += 8;
        uint32_t fn = psx_lw(c, l->slots + i * 4u, pc);
        if (fn != 0) {
            c->cycles += 2;
            c->r[31] = l->ret;
            psx_call(c, fn, pc);
        }
        c->cycles += 4;
        if (i + 1u < 8u) PSX_LOOP(c, pc + 0x50u);
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
}

void psx_libcd_wait_count(psx_cpu *c, uint32_t pc, const psx_libcd_waitcount_layout *l) {
    c->cycles += 15;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    c->r[5] <<= 15;
    psx_sw(c, sp + 16u, c->r[5], pc);
    uint32_t target = c->r[4];
    int below = (int32_t)psx_lw(c, l->counter_word, pc) < (int32_t)target;
    psx_sw(c, sp + 24u, c->r[31], pc);
    c->r[2] = 0;
    if (below) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 17;
            psx_sw(c, sp + 16u, psx_lw(c, sp + 16u, pc) - 1u, pc);
            if (psx_lw(c, sp + 16u, pc) == 0xFFFFFFFFu) {
                c->cycles += 3;
                c->r[31] = l->report_ret;
                c->r[4] = l->text;
                psx_call(c, l->report, pc);
                c->cycles += 2;
                c->r[31] = l->ret_a;
                c->r[4] = 0;
                psx_call(c, l->stub_a, pc);
                c->cycles += 3;
                c->r[4] = 3;
                c->r[31] = l->ret_b;
                c->r[5] = 0;
                psx_call(c, l->stub_b, pc);
                c->cycles += 2;
                break;
            }
            c->cycles += 10;
            if (!((int32_t)psx_lw(c, l->counter_word, pc) < (int32_t)target)) break;
            PSX_LOOP(c, pc + 0x80u);
        }
    }
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[29] += 32u;
}

void psx_libcd_indexed_swap(psx_cpu *c, uint32_t pc, const psx_libcd_swap_layout *l) {
    c->cycles += 13;
    uint32_t index = c->r[4];
    uint32_t slot = l->table + index * 4u;
    uint32_t old = psx_lw(c, slot, pc);
    uint32_t value = c->r[5];
    c->r[2] = old;
    if (value != old) {
        c->cycles += 2;
        c->cycles += 25;
        uint32_t at = psx_lw(c, l->control_word, pc);
        psx_sw(c, slot, value, pc);
        uint32_t w = psx_lw(c, at, pc) & 0x00FFFFFFu;
        uint32_t bit = 1u << ((index + 16u) & 31u);
        w = value != 0 ? (w | bit | 0x00800000u) : ((w | 0x00800000u) & ~bit);
        psx_sw(c, at, w, pc);
    }
    c->cycles += 2;
}

void psx_libcd_entry_search(psx_cpu *c, uint32_t pc, const psx_libcd_entrysearch_layout *l) {
    c->cycles += 19;
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x20u, c->r[20], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x24u, c->r[31], pc);
    uint32_t target = c->r[4], wanted = c->r[5];
    c->r[19] = target;
    c->r[20] = wanted;
    uint32_t answer = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 128u; i++) {
        c->cycles += 10;
        uint32_t key = psx_lw(c, l->table + i * 0x2Cu, pc);
        if (key == 0) {
            c->cycles += 1;
            break;
        }
        c->cycles += 2;
        if (key == target) {
            c->cycles += 2;
            c->r[4] = wanted;
            c->r[5] = l->table + 8u + i * 0x2Cu;
            c->r[31] = l->match_ret;
            psx_call(c, l->match_fn, pc);
            c->cycles += 2;
            if (c->r[2] == 0) {
                c->cycles += 2;
                answer = i + 1u;
                break;
            }
        } else {
            c->cycles += 1;
        }
        c->cycles += 4;
        if (i + 1u == 128u) c->cycles += 1;
        else PSX_LOOP(c, pc + 0x78u);
    }
    c->r[2] = answer;
    c->cycles += 32;
    c->r[31] = psx_lw(c, sp + 0x24u, pc);
    c->r[20] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libcd_port_cycle(psx_cpu *c, uint32_t pc, const psx_libcd_portcycle_layout *l) {
    c->cycles += 25;
    psx_sb(c, psx_lw(c, l->port0_word, pc), 1, pc);
    uint32_t busy = psx_lbu(c, psx_lw(c, l->port1_word, pc), pc) & 7u;
    if (busy != 0) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 43;
            psx_sb(c, psx_lw(c, l->port0_word, pc), 1, pc);
            psx_sb(c, psx_lw(c, l->port1_word, pc), 7, pc);
            psx_sb(c, psx_lw(c, l->port2_word, pc), 7, pc);
            busy = psx_lbu(c, psx_lw(c, l->port1_word, pc), pc) & 7u;
            if (busy == 0) break;
            PSX_LOOP(c, pc + 0x7Cu);
        }
    }
    c->cycles += 42;
    psx_sb(c, l->state + 2u, 0, pc);
    psx_sb(c, l->state + 1u, psx_lbu(c, l->state + 2u, pc), pc);
    psx_sb(c, l->state, 2, pc);
    psx_sb(c, psx_lw(c, l->port0_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->port1_word, pc), 0, pc);
    psx_sw(c, psx_lw(c, l->port3_word, pc), 0x1325u, pc);
    c->r[2] = 0x1325u;
}

void psx_libcd_channel_kick(psx_cpu *c, uint32_t pc, const psx_libcd_kick_layout *l) {
    c->cycles += 87;
    psx_sb(c, psx_lw(c, l->words[0], pc), 0, pc);
    psx_sb(c, psx_lw(c, l->words[1], pc), 0x80u, pc);
    psx_sw(c, psx_lw(c, l->words[2], pc), 0x21020843u, pc);
    psx_sw(c, psx_lw(c, l->words[3], pc), 0x1325u, pc);
    uint32_t at = psx_lw(c, l->words[4], pc);
    psx_sw(c, at, psx_lw(c, at, pc) | 0x8000u, pc);
    psx_sw(c, psx_lw(c, l->words[5], pc), c->r[4], pc);
    psx_sw(c, psx_lw(c, l->words[6], pc), c->r[5] | 0x10000u, pc);
    uint32_t port = psx_lw(c, l->words[0], pc);
    uint32_t bits = psx_lbu(c, port, pc) & 0x40u;
    c->r[29] -= 8u;
    while (bits == 0) {
        c->cycles += 9;
        bits = psx_lbu(c, port, pc) & 0x40u;
        if (bits == 0) PSX_LOOP(c, pc + 0xACu);
    }
    c->cycles += 28;
    at = psx_lw(c, l->words[7], pc);
    psx_sw(c, at, 0x11400100u, pc);
    at = psx_lw(c, l->words[7], pc);
    psx_sw(c, c->r[29], psx_lw(c, at, pc), pc);
    c->r[2] = 0;
    c->r[29] += 8u;
}

void psx_libcd_handler_body(psx_cpu *c, uint32_t pc, const psx_libcd_handler_layout *l) {
    c->cycles += 20;
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x20u, c->r[31], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    uint32_t saved = psx_lbu(c, c->r[2], pc) & 3u;
    c->r[17] = l->state + 1u;
    c->r[19] = l->state;
    c->r[18] = saved;
    for (;;) {
        c->cycles += 2;
        c->r[31] = l->status_ret;
        psx_call(c, l->status_fn, pc);
        c->cycles += 3;
        uint32_t status = c->r[2];
        c->r[16] = status;
        if (status == 0) break;
        if (status & 4u) {
            c->cycles += 2;
            c->cycles += 9;
            uint32_t cb = psx_lw(c, l->cb_a_word, pc);
            if (cb != 0) {
                c->cycles += 8;
                c->r[4] = psx_lbu(c, l->state + 1u, pc);
                c->r[31] = l->cb_a_ret;
                c->r[5] = l->cb_a_arg2;
                psx_call(c, cb, pc);
            }
            c->cycles += 1;
        } else {
            c->cycles += 2;
        }
        c->cycles += 2;
        if ((status & 2u) == 0) {
            PSX_LOOP(c, pc + 0x70u);
            continue;
        }
        c->cycles += 9;
        uint32_t cb = psx_lw(c, l->cb_b_word, pc);
        if (cb == 0) {
            PSX_LOOP(c, pc + 0x84u);
            continue;
        }
        c->cycles += 8;
        c->r[4] = psx_lbu(c, l->state, pc);
        c->r[31] = l->cb_b_ret;
        c->r[5] = l->cb_b_arg2;
        psx_call(c, cb, pc);
        c->cycles += 2;
        PSX_LOOP(c, pc + 0x9Cu);
    }
    c->cycles += 36;
    psx_sb(c, psx_lw(c, l->port0_word, pc), saved, pc);
    c->r[31] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libcd_channel_kick_wait(psx_cpu *c, uint32_t pc, const psx_libcd_kick_layout *l) {
    c->cycles += 78;
    psx_sb(c, psx_lw(c, l->words[0], pc), 0, pc);
    psx_sb(c, psx_lw(c, l->words[1], pc), 0x80u, pc);
    psx_sw(c, psx_lw(c, l->words[2], pc), 0x2000943u, pc);
    psx_sw(c, psx_lw(c, l->words[3], pc), 0x1323u, pc);
    uint32_t at = psx_lw(c, l->words[4], pc);
    psx_sw(c, at, psx_lw(c, at, pc) | 0x8000u, pc);
    psx_sw(c, psx_lw(c, l->words[5], pc), c->r[4], pc);
    psx_sw(c, psx_lw(c, l->words[6], pc), c->r[5] | 0x10000u, pc);
    uint32_t port = psx_lw(c, l->words[0], pc);
    for (;;) {
        c->cycles += 9;
        uint32_t bits = psx_lbu(c, port, pc) & 0x40u;
        if (bits != 0) break;
        PSX_LOOP(c, pc + 0x98u);
    }
    c->cycles += 25;
    at = psx_lw(c, l->words[7], pc);
    psx_sw(c, at, 0x11000000u, pc);
    at = psx_lw(c, l->words[7], pc);
    if (psx_lw(c, at, pc) & 0x01000000u) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 9;
            if ((psx_lw(c, at, pc) & 0x01000000u) == 0) break;
            PSX_LOOP(c, pc + 0xE0u);
        }
    }
    c->cycles += 11;
    psx_sw(c, psx_lw(c, l->words[3], pc), 0x1325u, pc);
    c->r[2] = 0;
}

void psx_libcd_volume_tail(psx_cpu *c, uint32_t pc, const psx_libcd_voltail_layout *l) {
    c->cycles += 15;
    uint32_t base = psx_lw(c, l->base_word, pc);
    uint32_t first = psx_lhu(c, base + 0x1B8u, pc);
    uint32_t sp = c->r[29] - 8u;
    c->r[29] = sp;
    if (first == 0) {
        c->cycles += 8;
        if (psx_lhu(c, base + 0x1BAu, pc) == 0) {
            c->cycles += 10;
            psx_sh(c, base + 0x180u, 0x3FFFu, pc);
            psx_sh(c, base + 0x182u, 0x3FFFu, pc);
            base = psx_lw(c, l->base_word, pc);
        }
    } else {
        c->cycles += 1;
    }
    c->cycles += 102;
    psx_sh(c, base + 0x1B0u, 0x3FFFu, pc);
    psx_sh(c, base + 0x1B2u, 0x3FFFu, pc);
    psx_sh(c, base + 0x1AAu, 0xC001u, pc);
    psx_sb(c, sp + 2u, 0x80u, pc);
    psx_sb(c, sp, 0x80u, pc);
    psx_sb(c, sp + 3u, 0, pc);
    psx_sb(c, sp + 1u, 0, pc);
    psx_sb(c, psx_lw(c, l->port0_word, pc), 2, pc);
    psx_sb(c, psx_lw(c, l->port2_word, pc), psx_lbu(c, sp, pc), pc);
    psx_sb(c, psx_lw(c, l->port3_word, pc), psx_lbu(c, sp + 1u, pc), pc);
    psx_sb(c, psx_lw(c, l->port0_word, pc), 3, pc);
    psx_sb(c, psx_lw(c, l->port1_word, pc), psx_lbu(c, sp + 2u, pc), pc);
    psx_sb(c, psx_lw(c, l->port2_word, pc), psx_lbu(c, sp + 3u, pc), pc);
    psx_sb(c, psx_lw(c, l->port3_word, pc), 0x20u, pc);
    c->r[2] = 0;
    c->r[29] = sp + 8u;
}

void psx_libcd_double_read(psx_cpu *c, uint32_t pc, const psx_libcd_dread_layout *l) {
    c->cycles += 9;
    uint32_t sp = c->r[29] - 0x818u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x810u, c->r[16], pc);
    uint32_t buffer = sp + 0x10u;
    c->r[16] = buffer;
    psx_sw(c, sp + 0x814u, c->r[31], pc);
    int done = 0, fail_charge = 2;
    c->r[5] = buffer;
    c->r[6] = 0x800u;
    c->r[31] = l->read_ret1;
    psx_call(c, l->read_fn, pc);
    c->cycles += 2;
    if (c->r[2] != 0) {
        c->cycles += 2;
        c->r[4] = 0;
        c->r[5] = 0;
        c->r[31] = l->wait_ret1;
        psx_call(c, l->wait_fn, pc);
        c->cycles += 2;
        if (c->r[2] != 0) fail_charge = 0;
        if (c->r[2] == 0) {
            c->cycles += 8;
            c->r[4] = 0;
            c->r[5] = psx_lw(c, buffer + 0x18u, pc);
            c->r[6] = 0;
            c->r[31] = l->read_ret2;
            psx_call(c, l->read_fn, pc);
            c->cycles += 2;
            if (c->r[2] != 0) {
                c->cycles += 2;
                c->r[4] = 0;
                c->r[5] = 0;
                c->r[31] = l->wait_ret2;
                psx_call(c, l->wait_fn, pc);
                c->cycles += 2;
                done = c->r[2] == 0;
            }
        }
    }
    if (!done) {
        c->cycles += fail_charge;
        c->r[2] = 0;
    } else {
        c->cycles += 3;
        uint32_t src = sp + 0x20u, dst = l->dest;
        for (uint32_t i = 0; i < 3u; i++) {
            c->cycles += 31;
            for (uint32_t w = 0; w < 4u; w++)
                psx_sw(c, dst + w * 4u, psx_lw(c, src + w * 4u, pc), pc);
            src += 0x10u;
            dst += 0x10u;
            if (i + 1u < 3u) PSX_LOOP(c, pc + 0x94u);
        }
        c->cycles += 28;
        for (uint32_t w = 0; w < 3u; w++)
            psx_sw(c, dst + w * 4u, psx_lw(c, src + w * 4u, pc), pc);
        psx_sw(c, l->dest + 0x20u, 0, pc);
        psx_sw(c, l->dest + 0x24u, 0, pc);
        c->r[2] = l->dest;
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 0x814u, pc);
    c->r[16] = psx_lw(c, sp + 0x810u, pc);
    c->r[29] = sp + 0x818u;
}

void psx_libcd_init_light(psx_cpu *c, uint32_t pc, const psx_libcd_light_layout *l) {
    c->cycles += 16;
    uint32_t sp = chain_frame_open(c, pc);
    psx_sw(c, l->words[0], 0, pc);
    psx_sw(c, l->words[1], 0, pc);
    psx_sw(c, l->words[2], 0, pc);
    c->r[31] = l->ret1;
    psx_sw(c, l->words[3], 0, pc);
    psx_call(c, l->first_fn, pc);
    c->cycles += 4;
    c->r[5] = l->handler;
    c->r[31] = l->ret2;
    c->r[4] = l->index;
    psx_call(c, l->reg_fn, pc);
    c->cycles += 8;
    chain_frame_close(c, pc, sp);
}

/* ---- the streaming data handler ---------------------------------------------------------------- */

/* The handler's word copy (dest, source, words), used instead of a DMA when
 * the state's sector pointer word (state+48) is set: the sector words are
 * taken from that pointer plus state+32 sectors of 2048 bytes. */
static void stream_copy_words(psx_cpu *c, uint32_t pc, uint32_t dest, uint32_t source, uint32_t words) {
    c->cycles += 2;
    for (uint32_t i = 0; i < words; i++) {
        c->cycles += 12;
        psx_sw(c, dest + i * 4u, psx_lw(c, source + i * 4u, pc), pc);
        if (i + 1u < words) loop_check(c, pc);
    }
    c->cycles += 2;
}

/* The ring clear the reset also calls as a guest helper: clears the first
 * word of count ring entries starting at first. */
static void stream_clear_entries(psx_cpu *c, uint32_t pc, uint32_t state, uint32_t first, uint32_t count) {
    c->cycles += 2;
    for (uint32_t i = 0; i < count; i++) {
        c->cycles += 14;
        psx_sw(c, psx_lw(c, state + 64u, pc) + ((first + i) << 5), 0, pc);
        if (i + 1u < count) loop_check(c, pc);
    }
    c->cycles += 2;
}

/* One of the handler's repeated endings: when the state's sector pointer
 * word is set, its sector counter (state+32) advances; then the status
 * code is stored. The cycle charges are the guest blocks for the load and
 * compare (compare_cycles, usually 9; 0 where the preceding block already
 * charged it), the increment (12) and the store (4). */
static void stream_status(psx_cpu *c, uint32_t pc, const psx_libcd_stream_handler_layout *l,
                          uint32_t code, uint32_t compare_cycles) {
    uint32_t state = l->state;
    c->cycles += compare_cycles;
    if (psx_lw(c, state + 48u, pc) != 0) {
        c->cycles += 12;
        psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
    }
    c->cycles += 4;
    psx_sw(c, l->status_word, code, pc);
}

void psx_libcd_stream_handler(psx_cpu *c, uint32_t pc, const psx_libcd_stream_handler_layout *l) {
    uint32_t state = l->state;
    uint32_t saved_sp = c->r[29], saved_ra = c->r[31];
    uint32_t frame = saved_sp - 64u;
    uint32_t entry, value;
    c->r[29] = frame;
    c->cycles += 11;
    psx_sw(c, frame + 56u, saved_ra, pc);
    if (psx_lw(c, state + 28u, pc) == 1u) goto done;   /* a sector is already pending */
    c->cycles += 9;
    if (psx_lw(c, state + 8u, pc) != 0) {
        c->cycles += 16;
        if ((psx_lw(c, psx_lw(c, l->dma_busy_word, pc), pc) & 0x01000000u) != 0) {
            c->cycles += 10;
            psx_sw(c, state + 12u, 1, pc);
            if (psx_lw(c, state + 48u, pc) != 0) {
                c->cycles += 11;
                psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
            }
            c->cycles += 4;
            psx_sw(c, l->status_word, 1, pc);
            goto done;
        }
    }
    c->cycles += 2;
    value = guest_call(c, pc, l->data_wait, 1, frame + 48u);
    c->cycles += 3;
    if (value == 5u) goto done;
    c->cycles += 23;
    if ((psx_lbu(c, frame + 48u, pc) & 4u) != 0) {
        c->cycles += 4;
        psx_sw(c, l->status_word, 3, pc);
        goto done;
    }
    c->cycles += 25;
    entry = psx_lw(c, state + 64u, pc) + (psx_lw(c, state + 36u, pc) << 5);
    psx_sw(c, l->entry_word, entry, pc);
    if (psx_lhu(c, entry, pc) != 0) {   /* the ring entry is still occupied */
        stream_status(c, pc, l, 4, 9);
        goto done;
    }
    c->cycles += 63;
    psx_sb(c, psx_lw(c, l->cd_index_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->cd_port3_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->cd_index_word, pc), 0, pc);
    psx_sb(c, psx_lw(c, l->cd_port3_word, pc), 0x80, pc);
    psx_sw(c, psx_lw(c, l->delay_word, pc), 0x00020943u, pc);
    psx_sw(c, psx_lw(c, l->delay2_word, pc), 4899, pc);
    if (psx_lw(c, l->start_flag_word, pc) == 0) {
        c->cycles += 1;
        for (uint32_t i = 0; i < 4u; i++) {   /* the four sector-header bytes */
            c->cycles += 18;
            psx_sb(c, frame + 40u + i, psx_lbu(c, psx_lw(c, l->cd_data_word, pc), pc), pc);
            if (i < 3u) loop_check(c, pc);
        }
        c->cycles += 8;
        uint32_t data_port = psx_lw(c, l->cd_data_word, pc);
        for (uint32_t i = 0; i < 8u; i++) {   /* eight more bytes are read and dropped */
            c->cycles += 9;
            (void)psx_lbu(c, data_port, pc);
            if (i < 7u) loop_check(c, pc);
        }
    }
    c->cycles += 9;
    if (psx_lw(c, state + 48u, pc) != 0) {
        c->cycles += 17;
        uint32_t source = psx_lw(c, state + 48u, pc) + (psx_lw(c, state + 32u, pc) << 11);
        stream_copy_words(c, pc, psx_lw(c, l->entry_word, pc), source, 8);
        c->cycles += 2;
    } else {
        c->cycles += 16;
        psx_sw(c, frame + 16u, 0x11000000u, pc);
        psx_sw(c, frame + 20u, 0, pc);
        psx_sw(c, frame + 24u, 0, pc);
        guest_call4(c, pc, l->dma_start, 3, psx_lw(c, l->entry_word, pc), 0, 8);
    }
    c->cycles += 16;
    {
        uint32_t done_port = psx_lw(c, l->dma_done_word, pc);
        if ((psx_lw(c, done_port, pc) & 0x01000000u) != 0) {
            c->cycles += 1;
            for (;;) {
                c->cycles += 9;
                if ((psx_lw(c, done_port, pc) & 0x01000000u) == 0) break;
                loop_check(c, pc);
            }
        }
    }
    c->cycles += 49;
    entry = psx_lw(c, l->entry_word, pc);
    {
        uint32_t header = psx_lwl(c, frame + 43u, 0, pc);
        header = psx_lwr(c, frame + 40u, header, pc);
        psx_swl(c, entry + 31u, header, pc);
        psx_swr(c, entry + 28u, header, pc);
    }
    psx_sw(c, psx_lw(c, l->delay_word, pc), 0x00020843u, pc);
    psx_sw(c, psx_lw(c, l->delay2_word, pc), 4901, pc);
    if (psx_lw(c, state + 56u, pc) == 1u) {
        c->cycles += 9;
        uint32_t wanted = psx_lw(c, state + 20u, pc);
        if (wanted != 0) {
            c->cycles += 15;
            if (wanted == psx_lhu(c, psx_lw(c, l->entry_word, pc) + 8u, pc)) {
                c->cycles += 3;
                psx_sw(c, state + 56u, 0, pc);
            } else {
                c->cycles += 11;
                psx_sh(c, psx_lw(c, l->entry_word, pc), 0, pc);
                if (psx_lw(c, state + 48u, pc) != 0) {
                    c->cycles += 12;
                    psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
                }
                goto done;
            }
        }
    }
    c->cycles += 15;
    entry = psx_lw(c, l->entry_word, pc);
    if (psx_lhu(c, entry, pc) != 352u ||
        ((psx_lhu(c, entry + 2u, pc) >> 10) & 31u) != psx_lw(c, state + 24u, pc)) {
        if (psx_lhu(c, entry, pc) == 352u) c->cycles += 15;   /* the second compare's block */
        c->cycles += 9;
        if (psx_lw(c, state + 48u, pc) != 0) {
            c->cycles += 4;
            psx_sw(c, state + 32u, 0, pc);
        } else {
            c->cycles += 5;
        }
        c->cycles += 13;
        psx_sw(c, l->status_word, 5, pc);
        psx_sh(c, psx_lw(c, l->entry_word, pc), 0, pc);
        goto done;
    }
    c->cycles += 15;
    c->cycles += 14;
    if ((int32_t)psx_lh(c, state + 4u, pc) != (int32_t)psx_lhu(c, entry + 4u, pc)) {
        goto drop6;
    }
    c->cycles += 9;
    if (psx_lw(c, state, pc) != 0) {
        c->cycles += 8;
        if (psx_lw(c, state, pc) != psx_lhu(c, entry + 8u, pc)) {
            goto drop6;
        }
    }
    goto header_ok;
drop6:
    c->cycles += 20;
    {
        uint32_t first = psx_lw(c, state + 40u, pc);
        uint32_t count = psx_lw(c, state + 36u, pc) - first;
        psx_sw(c, state, 0, pc);
        psx_sh(c, state + 4u, 0, pc);
        stream_clear_entries(c, pc, state, first, count);
    }
    c->cycles += 26;
    psx_sw(c, state + 36u, psx_lw(c, state + 40u, pc), pc);
    psx_sh(c, psx_lw(c, l->entry_word, pc), 0, pc);
    stream_status(c, pc, l, 6, 0);
    goto done;
header_ok:;
    c->cycles += 15;
    entry = psx_lw(c, l->entry_word, pc);
    if (psx_lhu(c, entry + 4u, pc) != 0) {
        value = 10;
        goto data_phase;
    }
    c->cycles += 20;
    {
        uint32_t count = psx_lhu(c, entry + 8u, pc);
        uint32_t limit = psx_lw(c, state + 52u, pc);
        psx_sh(c, state + 4u, 0, pc);
        psx_sw(c, state, count, pc);
        if (limit != 0) c->cycles += 2;
        if (limit != 0 && count >= limit) {
            c->cycles += 20;
            uint32_t first = psx_lw(c, state + 40u, pc);
            uint32_t span = psx_lw(c, state + 36u, pc) - first;
            psx_sw(c, state, 0, pc);
            psx_sh(c, state + 4u, 0, pc);
            stream_clear_entries(c, pc, state, first, span);
            c->cycles += 28;
            psx_sw(c, state + 36u, psx_lw(c, state + 40u, pc), pc);
            psx_sh(c, psx_lw(c, l->entry_word, pc), 0, pc);
            psx_sw(c, state + 56u, 1, pc);
            uint32_t callback = psx_lw(c, l->user_callback_word, pc);
            if (callback != 0) {
                c->cycles += 2;
                guest_call(c, pc, callback, first, span);
            }
            stream_status(c, pc, l, 7, 9);
            goto done;
        }
    }
    c->cycles += 28;
    {
        entry = psx_lw(c, l->entry_word, pc);
        uint32_t room = psx_lw(c, state + 68u, pc) - psx_lw(c, state + 36u, pc) - 1u;
        if (room >= psx_lhu(c, entry + 6u, pc)) {
            goto ring_full;
        }
    }
    c->cycles += 9;
    if (psx_lw(c, state + 52u, pc) != 0) {
        c->cycles += 15;
        if (psx_lh(c, psx_lw(c, state + 64u, pc), pc) != 0) {
            c->cycles += 11;
            psx_sh(c, entry, 0, pc);
            stream_status(c, pc, l, 9, 0);
            goto done;
        }
        c->cycles += 18;
        psx_sh(c, entry, 1, pc);
        {
            uint32_t ring = psx_lw(c, state + 64u, pc);
            uint32_t from = psx_lw(c, l->entry_word, pc);
            psx_sw(c, state + 36u, 0, pc);
            for (uint32_t i = 0; i < 8u; i++) {
                c->cycles += 12;
                psx_sw(c, ring + i * 4u, psx_lw(c, from + i * 4u, pc), pc);
                if (i < 7u) loop_check(c, pc);
            }
        }
        c->cycles += 9;
        psx_sw(c, l->entry_word, psx_lw(c, state + 64u, pc), pc);
        goto ring_full;
    }
    c->cycles += 13;
    psx_sh(c, entry, 1, pc);
    psx_sw(c, state + 56u, 1, pc);
    {
        uint32_t callback = psx_lw(c, l->user_callback_word, pc);
        if (callback != 0) {
            c->cycles += 2;
            guest_call(c, pc, callback, entry, c->r[5]);
        }
    }
    stream_status(c, pc, l, 8, 9);
    goto done;
ring_full:
    c->cycles += 10;
    psx_sw(c, state + 40u, psx_lw(c, state + 36u, pc), pc);
    value = 10;
data_phase:;
    uint32_t ctrl;
    c->cycles += 48;
    psx_sw(c, l->status_word, value, pc);
    psx_sh(c, state + 4u, psx_lhu(c, state + 4u, pc) + 1u, pc);
    {
        uint32_t dest = psx_lw(c, state + 64u, pc) + (psx_lw(c, state + 68u, pc) << 5) +
                        psx_lw(c, state + 36u, pc) * 2016u;
        psx_sw(c, state + 60u, dest, pc);
    }
    if (psx_lw(c, state + 8u, pc) == 0) {
        c->cycles += 12;
        psx_sw(c, psx_lw(c, l->delay_word, pc), 0x21020843u, pc);
        ctrl = 0x11400100u;
    } else {
        c->cycles += 20;
        psx_sw(c, psx_lw(c, l->delay_word, pc), 0x00020943u, pc);
        psx_sw(c, psx_lw(c, l->delay2_word, pc), 4899, pc);
        ctrl = 0x11000000u;
    }
    c->cycles += 20;
    entry = psx_lw(c, l->entry_word, pc);
    if (psx_lhu(c, entry + 6u, pc) - 1u == psx_lhu(c, entry + 4u, pc)) {
        c->cycles += 11;
        psx_sw(c, state + 28u, 1, pc);
        if (psx_lw(c, state + 48u, pc) != 0) {
            c->cycles += 17;
            uint32_t source = psx_lw(c, state + 48u, pc) + (psx_lw(c, state + 32u, pc) << 11) + 32u;
            stream_copy_words(c, pc, psx_lw(c, state + 60u, pc), source, 504);
            c->cycles += 12;
            psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
        } else {
            c->cycles += 16;
            psx_sw(c, frame + 16u, ctrl, pc);
            psx_sw(c, frame + 20u, 1, pc);
            psx_sw(c, frame + 24u, 0, pc);
            guest_call4(c, pc, l->dma_start, 3, psx_lw(c, state + 60u, pc), 0, 504);
        }
        c->cycles += 16;
        psx_sw(c, state + 24u, psx_lw(c, state + 16u, pc), pc);
        psx_sh(c, state + 4u, 0, pc);
        psx_sw(c, state, 0, pc);
    } else {
        c->cycles += 9;
        if (psx_lw(c, state + 48u, pc) != 0) {
            c->cycles += 17;
            uint32_t source = psx_lw(c, state + 48u, pc) + (psx_lw(c, state + 32u, pc) << 11) + 32u;
            stream_copy_words(c, pc, psx_lw(c, state + 60u, pc), source, 504);
            c->cycles += 12;
            psx_sw(c, state + 32u, psx_lw(c, state + 32u, pc) + 1u, pc);
        } else {
            c->cycles += 16;
            psx_sw(c, frame + 16u, ctrl, pc);
            psx_sw(c, frame + 20u, 0, pc);
            psx_sw(c, frame + 24u, 0, pc);
            guest_call4(c, pc, l->dma_start, 3, psx_lw(c, state + 60u, pc), 0, 504);
        }
    }
    c->cycles += 35;
    psx_sw(c, psx_lw(c, l->delay2_word, pc), 4901, pc);
    psx_sh(c, psx_lw(c, l->entry_word, pc), 3, pc);
    psx_sw(c, state + 36u, psx_lw(c, state + 36u, pc) + 1u, pc);
    if (psx_lw(c, state + 48u, pc) != 0) {
        c->cycles += 9;
        if (psx_lw(c, state + 28u, pc) != 0) {
            c->cycles += 2;
            guest_call(c, pc, l->sector_count, c->r[4], c->r[5]);
        }
    }
done:
    c->cycles += 8;
    c->r[29] = saved_sp;
    c->r[31] = saved_ra;
}
