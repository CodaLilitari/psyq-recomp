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
#include "devices.h"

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
    /* If CPU interrupts are disabled (SR.IEc == 0, e.g. inside EnterCriticalSection),
     * VBlank cannot advance the counter; return immediately as PSY-Q's timeout does. */
    if ((c->cop0[12] & 1u) == 0u) return;
    while ((int32_t)psx_lw(c, counter, pc) < (int32_t)target)
        psx_wait_event(c, pc);
}

static uint32_t read_gpustat(psx_cpu *c, uint32_t pc, uint32_t gpustat_addr) {
    if ((psx_device_disabled_mask() & PSX_DEV_GPU) && (gpustat_addr & 0x1FFFFFFFu) == 0x1F801814u)
        return psx_gpu_stat(c->cycles);
    return psx_lw(c, gpustat_addr, pc);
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
    uint32_t sample = read_gpustat(c, pc, gpustat);
    wait_counter(c, pc, l->counter, psx_lw(c, l->counter, pc) + 1u);
    if (sample & 0x400000u) {
        /* Interlaced display: also wait for GPUSTAT's top bit to change from the sample. */
        while (!((read_gpustat(c, pc, gpustat) ^ sample) & 0x80000000u))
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

void psx_libetc_store_timer_mark(psx_cpu *c, uint32_t pc, const psx_libetc_timer_mark_layout *l) {
    c->cycles += 14;
    uint32_t value = psx_lhu(c, l->timer, pc);
    psx_sw(c, l->words + 4u, c->r[4], pc);
    psx_sw(c, l->words, value, pc);
}

void psx_libetc_check_state(psx_cpu *c, uint32_t pc) {
    c->cycles += 8;
    uint32_t answer = 1;
    if (psx_lhu(c, c->r[4] + 230u, pc) != 0) {
        c->cycles += 8;
        if (psx_lbu(c, c->r[4] + 70u, pc) == 0xFFu) answer = 0;
    }
    if (answer) c->cycles += 1;
    c->cycles += 2;
    c->r[2] = answer;
}

static void control_bits(psx_cpu *c, uint32_t pc, const psx_libetc_control_layout *l, uint32_t bits) {
    c->cycles += 19;
    uint32_t at = psx_lw(c, l->ptr_word, pc);
    psx_sw(c, at, (psx_lw(c, at, pc) & 0xF0FFFFFFu) | bits, pc);
}

void psx_libetc_control_bits20(psx_cpu *c, uint32_t pc, const psx_libetc_control_layout *l) {
    control_bits(c, pc, l, 0x20000000u);
}

void psx_libetc_control_bits22(psx_cpu *c, uint32_t pc, const psx_libetc_control_layout *l) {
    control_bits(c, pc, l, 0x22000000u);
}

void psx_libetc_timer_elapsed(psx_cpu *c, uint32_t pc, const psx_libetc_timer_mark_layout *l) {
    c->cycles += 17;
    uint32_t now = psx_lhu(c, l->timer, pc);
    if (now < psx_lw(c, l->words, pc)) {
        c->cycles += 9;
        if (psx_lhu(c, l->timer + 8u, pc) == 0) {
            c->cycles += 1;
            now += 0x10000u;
        } else {
            c->cycles += 7;
            now += psx_lhu(c, l->timer + 8u, pc);
        }
    }
    c->cycles += 11;
    uint32_t diff;
    if (psx_lhu(c, l->timer + 4u, pc) & 0x0200u) {
        c->cycles += 13;
        diff = now - psx_lw(c, l->words, pc);
    } else {
        c->cycles += 15;
        diff = (now - psx_lw(c, l->words, pc)) >> 3;
    }
    uint32_t interval = psx_lw(c, l->words + 4u, pc);
    c->cycles += 3;
    c->r[2] = (diff < interval) ^ 1u;
}

void psx_libetc_table_store_half(psx_cpu *c, uint32_t pc, const psx_libetc_table_half_layout *l) {
    c->cycles += 2;
    uint32_t at = psx_lw(c, l->table_word, pc) + (c->r[4] << 1);
    if (c->r[6] == 0) {
        c->cycles += 11;
        psx_sh(c, at, c->r[5], pc);
    } else {
        c->cycles += 16;
        psx_sh(c, at, c->r[5] >> (psx_lw(c, l->shift_word, pc) & 31u), pc);
    }
    c->cycles += 2;
}

void psx_libetc_store_changed(psx_cpu *c, uint32_t pc, const psx_libetc_changed_layout *l) {
    c->cycles += 12;
    uint32_t at = l->table + (c->r[4] << 2);
    if (psx_lw(c, at, pc) != c->r[5]) {
        c->cycles += 2;
        psx_sw(c, at, c->r[5], pc);
    }
    c->cycles += 2;
}

void psx_libetc_state_tick(psx_cpu *c, uint32_t pc, const psx_libetc_tick_layout *l) {
    uint32_t s = c->r[4];
    c->cycles += 20;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    psx_sw(c, s + 76u, psx_lw(c, s + 76u, pc) + 1u, pc);
    uint32_t state = psx_lbu(c, s + 70u, pc);
    if (state != 0) {
        c->cycles += 3;
        if (state == 1) {
            c->cycles += 9;
            uint32_t sub = psx_lbu(c, s + 74u, pc);
            if (sub < 2u) {
                c->cycles += 3;
                psx_sb(c, s + 74u, sub + 1u, pc);
                goto tail;
            }
            c->cycles += 7;
            psx_sb(c, s + 73u, 2, pc);
            psx_sb(c, s + 70u, 0xFFu, pc);
            goto tail;
        }
        c->cycles += 9;
        uint32_t sub = psx_lbu(c, s + 74u, pc);
        if (sub < 4u) {
            c->cycles += 3;
            psx_sb(c, s + 74u, sub + 1u, pc);
            goto tail;
        }
        c->cycles += 8;
        if (psx_lbu(c, s + 73u, pc) != 0) {
            c->cycles += 9;
            c->r[4] = s;
            psx_call(c, psx_lw(c, l->callback_word, pc), pc);
        }
    }
    c->cycles += 14;
    if (psx_lbu(c, psx_lw(c, s + 60u, pc), pc) != 243u) {
        c->cycles += 18;
        psx_sb(c, psx_lw(c, s + 48u, pc), 0xFFu, pc);
        psx_sb(c, psx_lw(c, s + 48u, pc) + 1u, 0, pc);
        psx_sb(c, s + 232u, 0, pc);
    }
tail:
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libetc_adjust_value(psx_cpu *c, uint32_t pc, const psx_libetc_adjust_layout *l) {
    uint32_t index = c->r[4], value = c->r[5];
    c->cycles += 9;
    if (psx_lw(c, l->base_word + 36u, pc) != 0) {
        c->cycles += 45;
        uint32_t modulus = psx_lw(c, l->base_word + 44u, pc);
        psx_divu(c, value, modulus);
        if (modulus == 0) {
            c->cycles += 1;
            psx_break(c, pc + 0x2Cu, 0x1C00u);
            return;
        }
        c->cycles += 3;
        if (c->hi != 0) {
            c->cycles += 9;
            value = (value + modulus) & ~psx_lw(c, l->base_word + 48u, pc);
        }
    }
    c->cycles += 11;
    uint32_t shifted = value >> (psx_lw(c, l->base_word + 40u, pc) & 31u);
    if (index == 0xFFFFFFFEu) {
        c->cycles += 2;
        c->r[2] = value;
    } else if (index == 0xFFFFFFFFu) {
        c->cycles += 3;
        c->cycles += 2;
        c->r[2] = shifted & 0xFFFFu;
    } else {
        c->cycles += 3;
        c->cycles += 10;
        psx_sh(c, psx_lw(c, l->base_word, pc) + (index << 1), shifted, pc);
        c->r[2] = value;
    }
    c->cycles += 2;
}

void psx_libetc_busy_delay(psx_cpu *c, uint32_t pc) {
    c->cycles += 7;
    c->r[29] -= 8u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 4u, 13, pc);
    psx_sw(c, sp, 0, pc);
    for (;;) {
        c->cycles += 9;
        if (!((int32_t)psx_lw(c, sp, pc) < 60)) break;
        PSX_LOOP(c, pc + 0x4Cu);
        c->cycles += 21;
        psx_sw(c, sp + 4u, psx_lw(c, sp + 4u, pc) * 13u, pc);
        psx_sw(c, sp, psx_lw(c, sp, pc) + 1u, pc);
    }
    c->cycles += 2;
    c->r[2] = 0;
    c->r[29] += 8u;
}

void psx_libetc_clear_words(psx_cpu *c, uint32_t pc) {
    c->cycles += 2;
    uint32_t left = c->r[5];
    if (left != 0) {
        c->cycles += 1;
        uint32_t at = c->r[4];
        for (;;) {
            c->cycles += 5;
            psx_sw(c, at, 0, pc);
            at += 4u;
            left -= 1u;
            if (left == 0) break;
            PSX_LOOP(c, pc + 0x14u);
        }
    }
    c->cycles += 2;
}

static uint32_t call_frame_open(psx_cpu *c, uint32_t pc) {
    c->r[29] -= 24u;
    psx_sw(c, c->r[29] + 16u, c->r[31], pc);
    return c->r[29];
}

static void call_frame_close(psx_cpu *c, uint32_t pc, uint32_t sp) {
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libetc_call_plain(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret;
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_call_shifted(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 6;
    uint32_t sp = call_frame_open(c, pc);
    c->r[5] = c->r[4];
    c->r[31] = l->ret;
    c->r[4] = l->a0_value;
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_call_fixed(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 7;
    uint32_t sp = call_frame_open(c, pc);
    c->r[4] = l->a0_value;
    c->r[31] = l->ret;
    c->r[5] = l->a1_value;
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_call_store_pair(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 10;
    uint32_t sp = call_frame_open(c, pc);
    psx_sw(c, l->word, c->r[4], pc);
    c->r[31] = l->ret;
    psx_sw(c, l->word + 4u, c->r[5], pc);
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_call_invert_word(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret;
    psx_call(c, l->callee, pc);
    c->cycles += 14;
    uint32_t value = psx_lw(c, l->word, pc);
    call_frame_close(c, pc, sp);
    c->r[2] = ~value;
}

void psx_libetc_call_arg2_bool(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret;
    c->r[6] = l->a2_value;
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    uint32_t answer = c->r[2];
    call_frame_close(c, pc, sp);
    c->r[2] = answer < 1u;
}

void psx_libetc_call_table(psx_cpu *c, uint32_t pc, const psx_libetc_table_call_layout *l) {
    c->cycles += 17;
    uint32_t sp = call_frame_open(c, pc);
    uint32_t entry = psx_lw(c, psx_lw(c, l->table_word, pc) + l->entry_off, pc);
    c->r[31] = l->ret;
    psx_call(c, entry, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_call_table_shifted(psx_cpu *c, uint32_t pc, const psx_libetc_table_call_layout *l) {
    c->cycles += 18;
    uint32_t sp = call_frame_open(c, pc);
    uint32_t entry = psx_lw(c, psx_lw(c, l->table_word, pc) + l->entry_off, pc);
    c->r[5] = c->r[4];
    c->r[31] = l->ret;
    c->r[4] = l->a0_value;
    psx_call(c, entry, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_swap_word(psx_cpu *c, uint32_t pc, const psx_libetc_word_layout *l) {
    c->cycles += 10;
    c->r[2] = psx_lw(c, l->addr, pc);
    psx_sw(c, l->addr, c->r[4], pc);
}

void psx_libetc_get_word(psx_cpu *c, uint32_t pc, const psx_libetc_word_layout *l) {
    c->cycles += 8;
    c->r[2] = psx_lw(c, l->addr, pc);
}

void psx_libetc_call_zero_pair(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 10;
    uint32_t sp = call_frame_open(c, pc);
    psx_sw(c, l->word, 0, pc);
    c->r[31] = l->ret;
    psx_sw(c, l->word2, 0, pc);
    psx_call(c, l->callee, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_mask_set(psx_cpu *c, uint32_t pc, const psx_libetc_mask_layout *l) {
    c->cycles += 25;
    uint32_t index = c->r[4] & 0xFFFFu;
    uint32_t block = psx_lw(c, l->ptr_word, pc);
    uint32_t mask = psx_lw(c, l->table + (index << 2), pc);
    uint32_t answer = (int32_t)index < 3;
    psx_sw(c, block + 4u, psx_lw(c, block + 4u, pc) | mask, pc);
    c->r[2] = answer;
}

void psx_libetc_mask_clear(psx_cpu *c, uint32_t pc, const psx_libetc_mask_layout *l) {
    c->cycles += 26;
    uint32_t index = c->r[4] & 0xFFFFu;
    uint32_t block = psx_lw(c, l->ptr_word, pc);
    uint32_t mask = psx_lw(c, l->table + (index << 2), pc);
    psx_sw(c, block + 4u, psx_lw(c, block + 4u, pc) & ~mask, pc);
    c->r[2] = 1;
}

void psx_libetc_call3_zero(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->first, pc);
    c->cycles += 2;
    c->r[31] = l->ret2;
    c->r[4] = 0;
    psx_call(c, l->second, pc);
    c->cycles += 2;
    c->r[31] = l->ret3;
    psx_call(c, l->third, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
    c->r[2] = 1;
}

void psx_libetc_call3_args(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->first, pc);
    c->cycles += 4;
    c->r[5] = l->word;
    c->r[31] = l->ret2;
    c->r[4] = l->a0_value;
    psx_call(c, l->second, pc);
    c->cycles += 2;
    c->r[31] = l->ret3;
    psx_call(c, l->third, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
    c->r[2] = 1;
}

void psx_libetc_call3_clear(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->first, pc);
    c->cycles += 2;
    c->r[31] = l->ret2;
    psx_call(c, l->second, pc);
    c->cycles += 2;
    c->r[31] = l->ret3;
    psx_call(c, l->third, pc);
    c->cycles += 11;
    psx_sw(c, l->word, 0, pc);
    call_frame_close(c, pc, sp);
}

void psx_libetc_tail_call_loaded(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *l) {
    c->cycles += 6;
    c->r[2] = psx_lw(c, l->word, pc);
    psx_call(c, l->callee, pc);
}

void psx_libetc_adjust_range(psx_cpu *c, uint32_t pc, const psx_libetc_range_layout *l) {
    uint32_t value = c->r[4];
    c->cycles += 9;
    uint32_t sp = call_frame_open(c, pc);
    c->r[5] = value;
    uint32_t answer;
    if (l->span < value - l->base) {
        c->cycles += 1;
        answer = 0;
    } else {
        c->cycles += 2;
        c->r[31] = l->ret;
        c->r[4] = 0xFFFFFFFFu;
        psx_call(c, l->callee, pc);
        c->cycles += 17;
        psx_sh(c, l->half_addr, c->r[2], pc);
        answer = psx_lhu(c, l->half_addr, pc) << (psx_lw(c, l->shift_word, pc) & 31u);
    }
    c->cycles += 8;
    call_frame_close(c, pc, sp);
    c->r[2] = answer;
}

void psx_libetc_flag_pair(psx_cpu *c, uint32_t pc, const psx_libetc_flag_layout *l) {
    c->cycles += 16;
    uint32_t block = psx_lw(c, l->ptr_word, pc);
    uint32_t answer = 0;
    if (psx_lw(c, block + 4u, pc) & 1u) {
        c->cycles += 9;
        if (psx_lw(c, block, pc) & 1u) {
            answer = 1;
        } else {
            c->cycles += 1;
        }
    }
    c->cycles += 2;
    c->r[2] = answer;
}

void psx_libetc_wait_call2(psx_cpu *c, uint32_t pc, const psx_libetc_wait_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    for (;;) {
        c->cycles += 8;
        if (psx_lw(c, l->wait_word, pc) == 0) break;
        PSX_LOOP(c, pc + 0x18u);
    }
    c->cycles += 2;
    c->r[4] = l->a0_value;
    c->r[31] = l->ret1;
    c->r[5] = 0;
    psx_call(c, l->first, pc);
    c->cycles += 2;
    c->r[31] = l->ret2;
    psx_call(c, l->second, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_flush_word(psx_cpu *c, uint32_t pc, const psx_libetc_flush_layout *l) {
    c->cycles += 15;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    uint32_t value = psx_lw(c, l->word, pc);
    if ((int32_t)value >= 0) {
        c->cycles += 2;
        c->r[4] = value;
        c->r[31] = l->ret;
        psx_call(c, l->callee, pc);
        c->cycles += 3;
        psx_sw(c, l->word, 0xFFFFFFFFu, pc);
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libetc_clamp_call(psx_cpu *c, uint32_t pc, const psx_libetc_clamp_layout *l) {
    c->cycles += 10;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 20u, c->r[31], pc);
    uint32_t value = c->r[5];
    if (l->limit < value) {
        c->cycles += 2;
        value = l->limit;
    }
    c->cycles += 2;
    c->r[31] = l->ret;
    c->r[5] = value;
    psx_call(c, l->callee, pc);
    c->cycles += 9;
    if (psx_lw(c, l->flag_word, pc) == 0) {
        c->cycles += 3;
        psx_sw(c, l->clear_word, 0, pc);
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
    c->r[2] = value;
}

void psx_libetc_clear_half_delay(psx_cpu *c, uint32_t pc, const psx_libetc_flag_layout *l) {
    c->cycles += 29;
    uint32_t block = psx_lw(c, l->ptr_word, pc);
    c->r[29] -= 16u;
    uint32_t sp = c->r[29];
    psx_sh(c, block + 10u, 0, pc);
    psx_sw(c, sp, 10, pc);
    psx_sw(c, sp, psx_lw(c, sp, pc) - 1u, pc);
    if (psx_lw(c, sp, pc) != 0xFFFFFFFFu) {
        c->cycles += 1;
        for (;;) {
            c->cycles += 17;
            psx_sw(c, sp, psx_lw(c, sp, pc) - 1u, pc);
            if (psx_lw(c, sp, pc) == 0xFFFFFFFFu) break;
            PSX_LOOP(c, pc + 0x54u);
        }
    }
    c->cycles += 3;
    c->r[2] = 0;
    c->r[29] += 16u;
}

void psx_libetc_reset_chain(psx_cpu *c, uint32_t pc, const psx_libetc_chain3_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->first, pc);
    c->cycles += 12;
    psx_sw(c, l->block, 0, pc);
    psx_sw(c, l->block + 4u, 0, pc);
    psx_sw(c, l->block + 8u, 0, pc);
    c->r[31] = l->ret2;
    psx_sw(c, l->block + 16u, 0xFFFFFFFFu, pc);
    psx_call(c, l->second, pc);
    c->cycles += 4;
    c->r[5] = l->a1_value;
    c->r[31] = l->ret3;
    c->r[4] = l->a0_value;
    psx_call(c, l->third, pc);
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_format_code(psx_cpu *c, uint32_t pc, const psx_libetc_format_layout *l) {
    uint32_t value = c->r[4], dest = c->r[5], src = l->src;
    c->cycles += 34;
    uint32_t word = psx_lwl(c, src + 3u, c->r[2], pc);
    word = psx_lwr(c, src, word, pc);
    uint32_t b4 = psx_lb(c, src + 4u, pc);
    uint32_t b5 = psx_lb(c, src + 5u, pc);
    psx_swl(c, dest + 3u, word, pc);
    psx_swr(c, dest, word, pc);
    psx_sb(c, dest + 4u, b4, pc);
    psx_sb(c, dest + 5u, b5, pc);
    int32_t work = (int32_t)value;
    if (work < 0) {
        c->cycles += 1;
        work += 15;
    }
    c->cycles += 10;
    int32_t high = work >> 4;
    psx_sb(c, dest + 2u, (uint32_t)high + 0x30u, pc);
    psx_sb(c, dest + 3u, value - ((uint32_t)high << 4) + 0x30u, pc);
    c->r[2] = value - ((uint32_t)high << 4) + 0x30u;
}

void psx_libetc_map_code(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t value = c->r[4];
    uint32_t answer;
    c->cycles += 3;
    if (value == 1u) {
        c->cycles += 1;
        answer = 2;
    } else {
        c->cycles += 3;
        if ((int32_t)value < 2) {
            c->cycles += 2;
            if (value == 0u) {
                answer = 0;
            } else {
                c->cycles += 2;
                answer = value | 0x8000u;
            }
        } else {
            c->cycles += 3;
            if (value == 2u) {
                answer = 1;
            } else {
                c->cycles += 3;
                if (value != 4u) {
                    answer = value | 0x8000u;
                } else {
                    c->cycles += 2;
                    answer = 3;
                }
            }
        }
    }
    c->cycles += 2;
    c->r[2] = answer;
}

void psx_libetc_triple_call(psx_cpu *c, uint32_t pc, const psx_libetc_triple_layout *l) {
    uint32_t first_arg = c->r[4], second_arg = c->r[5];
    c->cycles += 24;
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    c->r[4] = 2;
    c->r[31] = l->ret1;
    c->r[5] = psx_lhu(c, l->half_addr, pc) << (psx_lw(c, l->shift_word, pc) & 31u);
    psx_call(c, l->callee, pc);
    c->cycles += 2;
    c->r[31] = l->ret2;
    c->r[4] = 0;
    psx_call(c, l->callee, pc);
    c->cycles += 4;
    c->r[4] = 3;
    c->r[5] = first_arg;
    c->r[31] = l->ret3;
    c->r[6] = second_arg;
    psx_call(c, l->callee, pc);
    c->cycles += 18;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
    c->r[2] = second_arg;
}

void psx_libetc_claim_state(psx_cpu *c, uint32_t pc, const psx_libetc_claim_layout *l) {
    uint32_t arg = c->r[4];
    c->cycles += 13;
    uint32_t sp = call_frame_open(c, pc);
    c->r[5] = arg;
    uint32_t answer;
    if ((int32_t)psx_lw(c, l->block, pc) > 0) {
        c->cycles += 3;
        c->r[31] = l->busy_ret;
        c->r[4] = l->busy_arg;
        psx_call(c, l->busy_fn, pc);
        c->cycles += 1;
        answer = 0;
    } else {
        c->cycles += 12;
        c->r[4] = l->claim_arg;
        psx_sw(c, l->block, l->mark, pc);
        psx_sw(c, l->block + 4u, 0, pc);
        psx_sw(c, l->block + 8u, 0, pc);
        c->r[31] = l->claim_ret;
        psx_sw(c, l->block + 12u, arg, pc);
        psx_call(c, l->claim_fn, pc);
        c->cycles += 2;
        answer = 1;
    }
    c->cycles += 8;
    call_frame_close(c, pc, sp);
    c->r[2] = answer;
}

void psx_libetc_copy_fields(psx_cpu *c, uint32_t pc, const psx_libetc_fields_layout *l) {
    uint32_t at = c->r[4];
    c->cycles += 9;
    uint32_t flags = psx_lw(c, at, pc);
    int zero = flags < 1u;
    int first = zero;
    if (!zero) {
        c->cycles += 2;
        first = (flags & 2u) != 0;
    }
    if (first) {
        c->cycles += 22;
        psx_sh(c, psx_lw(c, l->table_word, pc) + 0x184u, psx_lhu(c, at + 8u, pc), pc);
        psx_sh(c, l->cells, psx_lhu(c, at + 8u, pc), pc);
    }
    c->cycles += 2;
    int second = zero;
    if (!zero) {
        c->cycles += 3;
        second = (flags & 4u) != 0;
    }
    if (second) {
        c->cycles += 22;
        psx_sh(c, psx_lw(c, l->table_word, pc) + 0x186u, psx_lhu(c, at + 10u, pc), pc);
        psx_sh(c, l->cells + 2u, psx_lhu(c, at + 10u, pc), pc);
    }
    c->cycles += 2;
    c->r[2] = 0;
}

void psx_libetc_move_bytes(psx_cpu *c, uint32_t pc) {
    uint32_t dest = c->r[4], src = c->r[5];
    int32_t count = (int32_t)c->r[6];
    uint32_t answer = dest;
    c->cycles += 4;
    if (dest < src) {
        c->cycles += 2;
        if (count > 0) {
            for (int32_t left = count - 1;; left--) {
                c->cycles += 12;
                psx_sb(c, dest, psx_lbu(c, src, pc), pc);
                src += 1u;
                dest += 1u;
                if (left <= 0) break;
                PSX_LOOP(c, pc + 0x58u);
            }
            answer = dest;   /* the forward walk's end pointer, as in the guest */
        }
        c->cycles += 1;
    } else {
        c->cycles += 2;
        if (count > 0) {
            for (int32_t i = count - 1;; i--) {
                c->cycles += 12;
                psx_sb(c, dest + (uint32_t)i, psx_lbu(c, src + (uint32_t)i, pc), pc);
                if (i <= 0) break;
                PSX_LOOP(c, pc + 0x2Cu);
            }
            c->cycles += 2;
        } else {
            c->cycles += 1;
        }
    }
    c->cycles += 2;
    c->r[2] = answer;
}

static uint32_t s0_frame_open(psx_cpu *c, uint32_t pc) {
    c->r[29] -= 24u;
    psx_sw(c, c->r[29] + 16u, c->r[16], pc);
    psx_sw(c, c->r[29] + 20u, c->r[31], pc);
    return c->r[29];
}

static void s0_frame_close(psx_cpu *c, uint32_t pc, uint32_t sp) {
    c->r[31] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libetc_block_init(psx_cpu *c, uint32_t pc, const psx_libetc_blockinit_layout *l) {
    c->cycles += 15;
    uint32_t sp = s0_frame_open(c, pc);
    if (psx_lhu(c, l->block, pc) != 0) {
        c->cycles += 12;
        s0_frame_close(c, pc, sp);
        c->r[2] = 0;
        return;
    }
    c->cycles += 34;
    uint32_t pa = psx_lw(c, l->ptr_a, pc);
    uint32_t pb = psx_lw(c, l->ptr_b, pc);
    psx_sh(c, pb, 0, pc);
    psx_sh(c, pa, psx_lhu(c, pb, pc), pc);
    uint32_t pc_reg = psx_lw(c, l->ptr_c, pc);
    if (!((psx_device_disabled_mask() & PSX_DEV_DMA) && (pc_reg & 0x1FFFFFFFu) == 0x1F8010F0u))
        psx_sw(c, pc_reg, 0x33333333u, pc);
    c->r[4] = l->block;
    c->r[31] = l->ret1;
    c->r[5] = l->clear_count;
    psx_call(c, l->clear_fn, pc);
    c->cycles += 2;
    c->r[31] = l->ret2;
    c->r[4] = l->block + 56u;
    psx_call(c, l->ser_fn, pc);
    c->r[16] = l->block;   /* the frame and s0 stay for the second half */
    psx_call(c, l->next, pc);
}

void psx_libetc_block_open(psx_cpu *c, uint32_t pc, const psx_libetc_blockopen_layout *l) {
    c->cycles += 15;
    uint32_t sp = s0_frame_open(c, pc);
    uint32_t answer;
    if (psx_lhu(c, l->block, pc) != 0) {
        c->cycles += 1;
        answer = 0;
    } else {
        c->cycles += 2;
        c->r[31] = l->ret1;
        c->r[4] = l->block + 56u;
        psx_call(c, l->ser_fn, pc);
        c->cycles += 31;
        psx_sh(c, l->block, 1, pc);
        psx_sh(c, psx_lw(c, l->ptr_b, pc), psx_lhu(c, l->block + 0x32u, pc), pc);
        uint32_t pc_reg = psx_lw(c, l->ptr_c, pc);
        if (!((psx_device_disabled_mask() & PSX_DEV_DMA) && (pc_reg & 0x1FFFFFFFu) == 0x1F8010F0u))
            psx_sw(c, pc_reg, psx_lw(c, l->block + 0x34u, pc), pc);
        c->r[31] = l->ret2;
        psx_call(c, l->sync_fn, pc);
        c->cycles += 2;
        answer = l->block;
    }
    c->cycles += 12;
    s0_frame_close(c, pc, sp);
    c->r[2] = answer;
}

void psx_libetc_block_start(psx_cpu *c, uint32_t pc, const psx_libetc_blockstart_layout *l) {
    c->cycles += 2;
    if (c->r[2] != 0) {
        c->cycles += 2;
        c->r[31] = l->ret0;
        psx_call(c, l->first_fn, pc);
    }
    c->cycles += 7;
    uint32_t b = l->block2;
    c->r[4] = b - 4u;
    c->r[31] = l->ser_ret;
    psx_sw(c, b, b + 0xFDCu, pc);
    psx_call(c, l->ser_fn, pc);
    c->cycles += 4;
    c->r[31] = l->a_ret;
    psx_sh(c, b - 0x3Cu, 1, pc);
    psx_call(c, l->install_a, pc);
    c->cycles += 9;
    c->r[31] = l->b_ret;
    psx_sw(c, psx_lw(c, l->table_word, pc) + 0x14u, c->r[2], pc);
    psx_call(c, l->install_b, pc);
    c->cycles += 9;
    c->r[31] = l->stub_ret;
    psx_sw(c, psx_lw(c, l->table_word, pc) + 4u, c->r[2], pc);
    psx_call(c, l->stub_fn, pc);
    c->cycles += 2;
    c->r[31] = l->sync_ret;
    psx_call(c, l->sync_fn, pc);
    c->cycles += 13;
    s0_frame_close(c, pc, c->r[29]);
    c->r[2] = b - 0x3Cu;
}

void psx_libetc_once_init(psx_cpu *c, uint32_t pc, const psx_libetc_once_layout *l) {
    c->cycles += 10;
    uint32_t guard = psx_lw(c, l->guard_word, pc);
    c->r[2] = guard;
    c->r[29] -= 24u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 16u, c->r[31], pc);
    if (guard == 0) {
        c->cycles += 5;
        c->r[31] = l->enter_ret;
        psx_sw(c, l->guard_word, 1, pc);
        psx_call(c, l->enter_fn, pc);
        c->cycles += 3;
        c->r[31] = l->reg_ret;
        c->r[4] = l->reg_arg;
        psx_call(c, l->reg_fn, pc);
        c->cycles += 6;
        c->r[4] = l->open_a0;
        c->r[5] = l->open_a1;
        c->r[6] = l->open_a2;
        c->r[31] = l->open_ret;
        c->r[7] = 0;
        psx_call(c, l->open_fn, pc);
        c->cycles += 5;
        c->r[4] = c->r[2];
        c->r[31] = l->use_ret;
        psx_sw(c, l->keep_word, c->r[2], pc);
        psx_call(c, l->use_fn, pc);
        c->cycles += 2;
        c->r[31] = l->exit_ret;
        psx_call(c, l->exit_fn, pc);
    }
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 24u;
}

void psx_libetc_block_setup(psx_cpu *c, uint32_t pc, const psx_libetc_bsetup_layout *l) {
    c->cycles += 6;
    uint32_t sp = s0_frame_open(c, pc);
    c->r[31] = l->enter_ret;
    psx_call(c, l->enter_fn, pc);
    c->cycles += 20;
    psx_sw(c, l->block + 4u, l->fn_a, pc);
    psx_sw(c, l->block + 8u, l->fn_b, pc);
    psx_sw(c, l->block, 0, pc);
    psx_sw(c, l->block + 12u, 0, pc);
    c->r[4] = 1;
    c->r[31] = l->reg_ret;
    c->r[5] = l->block;
    psx_call(c, l->reg_fn, pc);
    c->cycles += 3;
    c->r[4] = 1;
    c->r[31] = l->reg2_ret;
    c->r[5] = l->block;
    psx_call(c, l->reg2_fn, pc);
    c->cycles += 2;
    c->r[31] = l->exit_ret;
    psx_call(c, l->exit_fn, pc);
    c->cycles += 13;
    s0_frame_close(c, pc, sp);
    c->r[2] = 1;
}

void psx_libetc_mode_call(psx_cpu *c, uint32_t pc, const psx_libetc_mode_layout *l) {
    uint32_t first_arg = c->r[4], second_arg = c->r[5];
    c->cycles += 16;
    uint32_t mode = psx_lw(c, l->mode_word, pc);
    c->r[29] -= 32u;
    uint32_t sp = c->r[29];
    psx_sw(c, sp + 20u, c->r[17], pc);
    psx_sw(c, sp + 16u, c->r[16], pc);
    psx_sw(c, sp + 24u, c->r[31], pc);
    if (mode == 0) {
        c->cycles += 15;
        c->r[4] = 2;
        c->r[31] = l->ret1;
        c->r[5] = psx_lhu(c, l->half_addr, pc) << (psx_lw(c, l->shift_word, pc) & 31u);
        psx_call(c, l->main_fn, pc);
        c->cycles += 2;
        c->r[31] = l->ret2;
        c->r[4] = 1;
        psx_call(c, l->main_fn, pc);
        c->cycles += 4;
        c->r[4] = 3;
        c->r[5] = first_arg;
        c->r[31] = l->ret3;
        c->r[6] = second_arg;
        psx_call(c, l->main_fn, pc);
        c->cycles += 2;
    } else {
        c->cycles += 3;
        c->r[4] = first_arg;
        c->r[31] = l->alt_ret;
        c->r[5] = second_arg;
        psx_call(c, l->alt_fn, pc);
        c->cycles += 1;
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 24u, pc);
    c->r[17] = psx_lw(c, sp + 20u, pc);
    c->r[16] = psx_lw(c, sp + 16u, pc);
    c->r[29] += 32u;
    c->r[2] = second_arg;
}

void psx_libetc_poll_state(psx_cpu *c, uint32_t pc, const psx_libetc_poll_layout *l) {
    c->cycles += 5;
    uint32_t sp = call_frame_open(c, pc);
    c->r[31] = l->ret1;
    psx_call(c, l->poll_fn, pc);
    c->cycles += 2;
    if (c->r[2] == 0) {
        c->cycles += 2;
        c->r[31] = l->mid_ret;
        psx_call(c, l->mid_fn, pc);
        c->cycles += 2;
        c->r[31] = l->ret2;
        psx_call(c, l->poll_fn, pc);
        c->cycles += 2;
        if (c->r[2] == 0) {
            c->r[2] = 1;
        } else {
            c->cycles += 30;
            psx_sw(c, l->state + 8u, 1, pc);
            psx_sw(c, l->out_pair, psx_lw(c, l->state, pc), pc);
            uint32_t second = psx_lw(c, l->state + 4u, pc);
            uint32_t callback = psx_lw(c, l->state + 0x40u, pc);
            psx_sw(c, l->out_pair + 4u, second, pc);
            psx_sw(c, l->state, 0, pc);
            psx_sw(c, l->state + 4u, 0, pc);
            c->r[2] = second;
            if (callback != 0) {
                c->cycles += 12;
                c->r[4] = psx_lw(c, l->out_pair, pc);
                c->r[5] = psx_lw(c, l->out_pair + 4u, pc);
                c->r[31] = l->cb_ret;
                psx_call(c, callback, pc);
            }
        }
    }
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}

void psx_libetc_range_search(psx_cpu *c, uint32_t pc, const psx_libetc_ranges_layout *l) {
    c->cycles += 15;
    uint32_t value = c->r[4] << (psx_lw(c, l->shift_word, pc) & 31u);
    uint32_t at = psx_lw(c, l->list_word, pc);
    uint32_t answer = 0;
    if (at != 0) {
        c->cycles += 5;
        for (;;) {
            c->cycles += 9;
            uint32_t entry = psx_lw(c, at, pc);
            if (entry & 0x80000000u) {
                c->cycles += 2;
                at += 8u;
                PSX_LOOP(c, pc + 0x78u);
                continue;
            }
            c->cycles += 2;
            if (entry & 0x40000000u) {
                c->cycles += 1;
                break;
            }
            c->cycles += 3;
            uint32_t base = entry & 0x0FFFFFFFu;
            if (!(base < value)) {
                answer = 1;
                break;
            }
            c->cycles += 10;
            if (value < base + psx_lw(c, at + 4u, pc)) {
                answer = 1;
                break;
            }
            c->cycles += 2;
            at += 8u;
            PSX_LOOP(c, pc + 0x78u);
        }
    } else {
        c->cycles += 2;
    }
    c->cycles += 2;
    c->r[2] = answer;
}

void psx_libetc_block_close(psx_cpu *c, uint32_t pc, const psx_libetc_blockclose_layout *l) {
    c->cycles += 15;
    uint32_t sp = c->r[29] - 0x18u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    psx_sw(c, sp + 0x14u, c->r[31], pc);
    uint32_t block = l->block;
    c->r[16] = block;
    uint32_t guard = psx_lhu(c, block, pc);
    c->r[2] = 0;
    if (guard != 0) {
        c->cycles += 2;
        c->r[31] = l->ret_a;
        psx_call(c, l->stub_a, pc);
        c->cycles += 60;
        uint32_t at_mid = psx_lw(c, l->word_mid, pc);
        uint32_t at_high = psx_lw(c, l->word_high, pc);
        int skip_dma = (psx_device_disabled_mask() & PSX_DEV_DMA) && (at_high & 0x1FFFFFFFu) == 0x1F8010F0u;
        psx_sh(c, block + 0x32u, psx_lhu(c, at_mid, pc), pc);
        uint32_t at_low = psx_lw(c, l->word_low, pc);
        if (!skip_dma) psx_sw(c, block + 0x34u, psx_lw(c, at_high, pc), pc);
        psx_sh(c, at_mid, 0, pc);
        psx_sh(c, at_low, psx_lhu(c, at_mid, pc), pc);
        c->r[31] = l->ret_b;
        if (!skip_dma) {
            at_high = psx_lw(c, l->word_high, pc);
            psx_sw(c, at_high, psx_lw(c, at_high, pc) & 0x77777777u, pc);
        }
        psx_call(c, l->stub_b, pc);
        c->cycles += 3;
        c->r[2] = block;
        psx_sh(c, block, 0, pc);
    }
    c->cycles += 12;
    c->r[31] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x18u;
}

void psx_libetc_check_patch(psx_cpu *c, uint32_t pc, const psx_libetc_patchcheck_layout *l) {
    c->cycles += 5;
    psx_sw(c, l->saved_word, c->r[31], pc);
    c->r[31] = l->ret_a;
    psx_call(c, l->stub_a, pc);
    c->cycles += 4;
    c->r[9] = l->bios_no;
    c->r[10] = l->bios_vec;
    c->r[31] = l->ret_b;
    psx_call(c, l->bios_vec, pc);
    c->cycles += 12;
    uint32_t at = psx_lw(c, c->r[2] + 0x18u, pc) + 0x28u;
    uint32_t walk = at;
    int match = 1;
    for (uint32_t i = 0; i < 6u; i++) {
        c->cycles += 13;
        uint32_t want = psx_lw(c, l->check_words + i * 4u, pc);
        uint32_t got = psx_lw(c, walk, pc);
        walk += 4u;
        if (want != got) {
            match = 0;
            break;
        }
        c->cycles += 2;
        if (i + 1u < 6u) PSX_LOOP(c, pc + 0x54u);
    }
    if (match) {
        c->cycles += 5;
        walk = at;
        for (uint32_t i = 0; i < 6u; i++) {
            c->cycles += 11;
            psx_sw(c, walk, psx_lw(c, l->patch_words + i * 4u, pc), pc);
            walk += 4u;
            if (i + 1u < 6u) PSX_LOOP(c, pc + 0x80u);
        }
    }
    c->r[2] = walk;
    c->cycles += 2;
    c->r[31] = l->tail_ret_a;
    psx_call(c, l->tail_a, pc);
    c->cycles += 2;
    c->r[31] = l->tail_ret_b;
    psx_call(c, l->tail_b, pc);
    c->cycles += 9;
    c->r[31] = psx_lw(c, l->saved_word, pc);
}

void psx_libetc_state_confirm(psx_cpu *c, uint32_t pc, const psx_libetc_confirm_layout *l) {
    c->cycles += 16;
    uint32_t first = psx_lw(c, l->word_a, pc);
    uint32_t sp = c->r[29] - 0x20u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    uint32_t want = c->r[4];
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    psx_sw(c, sp + 0x18u, c->r[31], pc);
    c->r[16] = 1;
    c->r[17] = want;
    if (first == 1u) {
        c->cycles += 2;
        c->r[2] = 1;
    } else {
        c->cycles += 9;
        if (psx_lw(c, l->word_b, pc) == 1u) {
            c->cycles += 2;
            c->r[2] = 1;
        } else {
            c->cycles += 8;
            c->r[4] = psx_lw(c, l->word_c, pc);
            c->r[31] = l->ret;
            psx_call(c, l->callee, pc);
            c->cycles += 2;
            if (want != 1u) {
                c->cycles += 2;
                if (c->r[2] == 1u) {
                    c->cycles += 3;
                    psx_sw(c, l->word_b, c->r[2], pc);
                }
            } else {
                c->cycles += 2;
                if (c->r[2] == 0) {
                    c->r[2] = 1;
                    for (;;) {
                        c->cycles += 8;
                        c->r[4] = psx_lw(c, l->word_c, pc);
                        c->r[31] = l->retry_ret;
                        psx_call(c, l->callee, pc);
                        c->cycles += 2;
                        int again = c->r[2] == 0;
                        c->r[2] = 1;
                        if (!again) break;
                        PSX_LOOP(c, pc + 0x70u);
                    }
                    c->cycles += 2;
                } else {
                    c->r[2] = 1;
                }
                c->cycles += 3;
                psx_sw(c, l->word_b, c->r[2], pc);
            }
        }
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x20u;
}

void psx_libetc_drain_finish(psx_cpu *c, uint32_t pc, const psx_libetc_drain_layout *l) {
    c->cycles += 10;
    uint32_t gate = psx_lw(c, l->gate_word, pc);
    uint32_t sp = c->r[29] - 0x18u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[31], pc);
    if (gate == 0) {
        c->cycles += 2;
        c->r[31] = l->delay_ret;
        psx_call(c, l->delay_fn, pc);
    }
    c->cycles += 25;
    uint32_t base = psx_lw(c, l->base_word, pc);
    psx_sh(c, base + 0x1AAu, psx_lhu(c, base + 0x1AAu, pc) & 0xFFCFu, pc);
    uint32_t bits = psx_lhu(c, base + 0x1AAu, pc) & 0x30u;
    if (bits != 0) {
        c->cycles += 1;
        uint32_t count = 1;
        for (;;) {
            c->cycles += 3;
            if (!(count < 0xF01u)) break;
            c->cycles += 9;
            bits = psx_lhu(c, base + 0x1AAu, pc) & 0x30u;
            count++;
            if (bits == 0) break;
            PSX_LOOP(c, pc + 0x68u);
        }
    }
    c->cycles += 9;
    uint32_t callback = psx_lw(c, l->cb_word, pc);
    c->r[2] = callback;
    c->r[4] = 0xF0000000u;
    if (callback != 0) {
        c->cycles += 9;
        callback = psx_lw(c, l->cb_word, pc);
        c->r[31] = l->cb_ret;
        psx_call(c, callback, pc);
        c->cycles += 2;
    } else {
        c->cycles += 3;
        c->r[4] |= 9u;
        c->r[31] = l->fallback_ret;
        c->r[5] = 0x20u;
        psx_call(c, l->fallback_fn, pc);
    }
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x18u;
}

static uint32_t add_trap(psx_cpu *c, uint32_t pc, uint32_t a, uint32_t b) {
    uint32_t s = a + b;
    if (((a ^ s) & (b ^ s)) >> 31) psx_overflow(c, pc);
    return s;
}

void psx_libetc_plant_and_clear(psx_cpu *c, uint32_t pc, const psx_libetc_plantclear_layout *l) {
    c->cycles += 5;
    psx_sw(c, l->saved_word, c->r[31], pc);
    c->r[31] = l->ret_a;
    psx_call(c, l->stub_a, pc);
    c->cycles += 4;
    c->r[9] = l->bios_no;
    c->r[10] = l->bios_vec;
    c->r[31] = l->ret_b;
    psx_call(c, l->bios_vec, pc);
    c->cycles += 14;
    uint32_t base = psx_lw(c, c->r[2] + 0x16Cu, pc);
    psx_sw(c, l->cell_a, add_trap(c, pc, base, 0x884u), pc);
    psx_sw(c, l->cell_b, add_trap(c, pc, base, 0x894u), pc);
    for (uint32_t i = 0; i < 11u; i++) {
        c->cycles += 6;
        psx_sw(c, base + 0x594u + i * 4u, 0, pc);
        if (i + 1u < 11u) PSX_LOOP(c, pc + 0x4Cu);
    }
    c->cycles += 2;
    c->r[31] = l->tail_ret;
    psx_call(c, l->tail_fn, pc);
    c->cycles += 9;
    c->r[31] = psx_lw(c, l->saved_word, pc);
}

void psx_libetc_table_clear(psx_cpu *c, uint32_t pc, const psx_libetc_tableclear_layout *l) {
    c->cycles += 5;
    psx_sw(c, l->saved_word, c->r[31], pc);
    c->r[31] = l->ret_a;
    psx_call(c, l->stub_a, pc);
    c->cycles += 4;
    c->r[9] = l->bios_no;
    c->r[10] = l->bios_vec;
    c->r[31] = l->ret_b;
    psx_call(c, l->bios_vec, pc);
    c->cycles += 8;
    uint32_t at = add_trap(c, pc, psx_lw(c, c->r[2] + 0x16Cu, pc), 0x62Cu);
    for (uint32_t i = 0; i < 9u; i++) {
        c->cycles += 6;
        psx_sw(c, at + i * 4u, 0, pc);
        if (i + 1u < 9u) PSX_LOOP(c, pc + 0x3Cu);
    }
    c->cycles += 2;
    c->r[31] = l->tail_ret_a;
    psx_call(c, l->tail_a, pc);
    c->cycles += 2;
    c->r[31] = l->tail_ret_b;
    psx_call(c, l->tail_b, pc);
    c->cycles += 9;
    c->r[31] = psx_lw(c, l->saved_word, pc);
}

void psx_libetc_init_sequence(psx_cpu *c, uint32_t pc, const psx_libetc_initseq_layout *l) {
    c->cycles += 16;
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x20u, c->r[31], pc);
    c->r[16] = c->r[4];
    c->r[17] = c->r[5];
    c->r[18] = c->r[6];
    c->r[19] = c->r[7];
    c->r[31] = l->clear_ret;
    psx_call(c, l->clear_fn, pc);
    c->cycles += 2;
    c->r[31] = l->ret_a;
    psx_call(c, l->stub_a, pc);
    c->cycles += 2;
    c->r[31] = l->plant_ret;
    psx_call(c, l->plant_fn, pc);
    c->cycles += 2;
    c->r[31] = l->ret_b;
    psx_call(c, l->stub_b, pc);
    c->cycles += 2;
    c->r[31] = l->ret_c;
    c->r[4] = 0;
    psx_call(c, l->stub_c, pc);
    c->cycles += 2;
    c->r[31] = l->setup_ret;
    psx_call(c, l->setup_fn, pc);
    c->cycles += 5;
    c->r[4] = c->r[16];
    c->r[5] = c->r[17];
    c->r[6] = c->r[18];
    c->r[31] = l->final_ret;
    c->r[7] = c->r[19];
    psx_call(c, l->final_fn, pc);
    c->cycles += 31;
    c->r[2] = 1;
    psx_sw(c, l->done_word, 1, pc);
    c->r[31] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libetc_entry_mode(psx_cpu *c, uint32_t pc, const psx_libetc_entrymode_layout *l) {
    c->cycles += 4;
    uint32_t index = c->r[4] & 0xFFFFu;
    uint32_t mode = 0x48u;
    if (!((int32_t)index < 3)) {
        c->cycles += 2;
        c->r[2] = 0;
        c->cycles += 2;
        return;
    }
    c->cycles += 15;
    uint32_t entry = psx_lw(c, l->table_word, pc) + index * 16u;
    uint32_t flags = c->r[6];
    psx_sh(c, entry + 4u, 0, pc);
    psx_sh(c, entry + 8u, c->r[5], pc);
    if (index < 2u) {
        c->cycles += 2;
        if ((flags & 0x10u) != 0) {
            c->cycles += 1;
            mode = 0x49u;
        }
        c->cycles += 2;
        if ((flags & 1u) == 0) {
            c->cycles += 2;
            mode |= 0x100u;
        }
    } else {
        c->cycles += 3;
        if (index == 2u) {
            c->cycles += 3;
            if ((flags & 1u) == 0) {
                c->cycles += 1;
                mode = 0x248u;
            }
        }
    }
    c->cycles += 2;
    if ((flags & 0x1000u) != 0) {
        c->cycles += 1;
        mode |= 0x10u;
    }
    c->cycles += 10;
    entry = psx_lw(c, l->table_word, pc) + index * 16u;
    psx_sh(c, entry + 4u, mode, pc);
    c->r[2] = 1;
    c->cycles += 2;
}

void psx_libetc_code_claim(psx_cpu *c, uint32_t pc, const psx_libetc_codeclaim_layout *l) {
    c->cycles += 13;
    uint32_t sp = c->r[29] - 0x58u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x50u, c->r[31], pc);
    if (psx_lw(c, l->state, pc) != 0) {
        c->cycles += 3;
        c->r[31] = l->busy_ret;
        c->r[4] = l->busy_arg;
        psx_call(c, l->busy_fn, pc);
        c->cycles += 1;
        c->r[2] = 0xFFFFFFFFu;
    } else {
        c->cycles += 18;
        uint32_t shift = psx_lw(c, l->state + 0xCu, pc);
        psx_sw(c, l->mask_word, psx_lw(c, l->mask_word, pc) | (1u << (shift & 31u)), pc);
        c->r[5] = sp + 0x10u;
        c->r[31] = l->format_ret;
        psx_call(c, l->format_fn, pc);
        c->cycles += 2;
        c->r[31] = l->ret_a;
        psx_call(c, l->mid_a, pc);
        c->cycles += 2;
        c->r[31] = l->ret_b;
        c->r[4] = sp + 0x10u;
        psx_call(c, l->mid_b, pc);
        c->cycles += 2;
        c->r[31] = l->ret_c;
        psx_call(c, l->mid_c, pc);
        c->cycles += 2;
        c->r[31] = l->map_ret;
        c->r[4] = c->r[2];
        psx_call(c, l->map_fn, pc);
        c->cycles += 2;
    }
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 0x50u, pc);
    c->r[29] = sp + 0x58u;
}

void psx_libetc_marked_claim(psx_cpu *c, uint32_t pc, const psx_libetc_markclaim_layout *l) {
    c->cycles += 13;
    uint32_t sp = c->r[29] - 0x18u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[31], pc);
    uint32_t first = c->r[4];
    uint32_t text = 0;
    if ((int32_t)psx_lw(c, l->state + 0x10u, pc) < 0) {
        c->cycles += 3;
        text = l->text_neg;
    } else {
        c->cycles += 8;
        if ((int32_t)psx_lw(c, l->state, pc) > 0) {
            c->cycles += 3;
            text = l->text_busy;
        } else {
            c->cycles += 3;
            if ((c->r[6] & 0x7Fu) != 0) {
                c->cycles += 3;
                text = l->text_a2;
            } else {
                c->cycles += 2;
                if ((c->r[5] & 0x7Fu) != 0) {
                    c->cycles += 2;
                    text = l->text_a1;
                }
            }
        }
    }
    if (text != 0) {
        c->cycles += 2;
        c->r[31] = l->busy_ret;
        c->r[4] = text;
        psx_call(c, l->busy_fn, pc);
        c->cycles += 1;
        c->r[2] = 0;
    } else {
        c->cycles += 15;
        c->r[4] = l->name;
        psx_sw(c, l->state, l->mark, pc);
        psx_sw(c, l->state + 4u, 0, pc);
        psx_sw(c, l->state + 8u, 0, pc);
        psx_sw(c, l->state + 0x14u, c->r[5], pc);
        psx_sw(c, l->state + 0x1Cu, first, pc);
        psx_sw(c, l->state + 0x18u, c->r[6], pc);
        c->r[31] = l->claim_ret;
        psx_call(c, l->claim_fn, pc);
        c->cycles += 2;
        c->r[2] = 1;
    }
    c->cycles += 8;
    c->r[31] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x18u;
}

void psx_libetc_mode_bit(psx_cpu *c, uint32_t pc, const psx_libetc_modebit_layout *l) {
    c->cycles += 7;
    uint32_t sp = c->r[29] - 0x18u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    uint32_t want = c->r[4];
    psx_sw(c, sp + 0x14u, c->r[31], pc);
    c->r[16] = want;
    if (want == 0) {
        c->cycles += 17;
        uint32_t base = psx_lw(c, l->base_word, pc);
        uint32_t half = psx_lhu(c, base + 0x1AAu, pc) & 0xFF7Fu;
        psx_sw(c, l->mode_word, 0, pc);
        c->cycles += 2;
        psx_sh(c, base + 0x1AAu, half, pc);
    } else {
        c->cycles += 3;
        if (want == 1u) {
            c->cycles += 9;
            int set = psx_lw(c, l->flag_word, pc) == 1u;
            if (!set) {
                c->cycles += 8;
                c->r[4] = psx_lw(c, l->value_word, pc);
                c->r[31] = l->check_ret;
                psx_call(c, l->check_fn, pc);
                c->cycles += 2;
                set = c->r[2] == 0;
            }
            uint32_t base = psx_lw(c, l->base_word, pc);
            uint32_t half;
            if (set) {
                c->cycles += 16;
                half = psx_lhu(c, base + 0x1AAu, pc) | 0x80u;
                psx_sw(c, l->mode_word, 1, pc);
            } else {
                c->cycles += 17;
                half = psx_lhu(c, base + 0x1AAu, pc) & 0xFF7Fu;
                psx_sw(c, l->mode_word, 0, pc);
            }
            c->cycles += 2;
            psx_sh(c, base + 0x1AAu, half, pc);
        } else {
            c->cycles += 2;
        }
    }
    c->cycles += 18;
    c->r[2] = psx_lw(c, l->mode_word, pc);
    c->r[31] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x18u;
}

void psx_libetc_buffer_retry(psx_cpu *c, uint32_t pc, const psx_libetc_retry_layout *l) {
    c->cycles += 17;
    uint32_t sp = c->r[29] - 0xA0u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x98u, c->r[31], pc);
    psx_sw(c, sp + 0x94u, c->r[17], pc);
    psx_sw(c, sp + 0x90u, c->r[16], pc);
    c->r[17] = c->r[4];
    if (psx_lw(c, l->state, pc) != 0) {
        c->cycles += 3;
        c->r[31] = l->busy_ret;
        c->r[4] = l->busy_arg;
        psx_call(c, l->busy_fn, pc);
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
    } else {
        c->cycles += 3;
        for (uint32_t i = 0; i < 128u; i++) {
            c->cycles += 5;
            psx_sb(c, sp + 0x8Fu - i, 0xFFu, pc);
            if (i + 1u < 128u) PSX_LOOP(c, pc + 0x58u);
        }
        c->cycles += 1;
        uint32_t attempt = 0;
        for (;;) {
            c->cycles += 2;
            c->r[31] = l->ret_a;
            psx_call(c, l->fn_a, pc);
            c->cycles += 2;
            c->r[31] = l->ret_b;
            psx_call(c, l->fn_b, pc);
            c->cycles += 4;
            c->r[4] = c->r[17];
            c->r[5] = attempt;
            c->r[31] = l->ret_c;
            c->r[6] = sp + 0x10u;
            psx_call(c, l->fn_c, pc);
            c->cycles += 2;
            c->r[31] = l->ret_d;
            psx_call(c, l->fn_d, pc);
            c->cycles += 2;
            attempt++;
            if (c->r[2] != 0) {
                PSX_LOOP(c, pc + 0x8Cu);
                c->cycles += 2;
                c->r[2] = 0;
                break;
            }
            c->cycles += 3;
            if (!((int32_t)attempt < 15)) {
                c->r[2] = 1;
                break;
            }
            c->r[2] = 1;
            PSX_LOOP(c, pc + 0x98u);
        }
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 0x98u, pc);
    c->r[17] = psx_lw(c, sp + 0x94u, pc);
    c->r[16] = psx_lw(c, sp + 0x90u, pc);
    c->r[29] = sp + 0xA0u;
}

void psx_libetc_state_reset(psx_cpu *c, uint32_t pc, const psx_libetc_reset_layout *l) {
    c->cycles += 7;
    uint32_t sp = c->r[29] - 0x18u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    psx_sw(c, sp + 0x14u, c->r[31], pc);
    uint32_t arg = c->r[4];
    c->r[16] = arg;
    c->r[31] = l->first_ret;
    psx_call(c, l->first_fn, pc);
    c->cycles += 2;
    c->r[31] = l->second_ret;
    c->r[4] = arg;
    psx_call(c, l->second_fn, pc);
    c->cycles += 2;
    uint32_t base = l->base;
    if (arg == 0) {
        c->cycles += 3;
        for (uint32_t i = 0; i < 24u; i++) {
            c->cycles += 5;
            psx_sh(c, base + 0xE2u - i * 2u, 0xC000u, pc);
            if (i + 1u < 24u) PSX_LOOP(c, pc + 0x38u);
        }
    }
    c->cycles += 2;
    c->r[31] = l->once_ret;
    psx_call(c, l->once_fn, pc);
    c->cycles += 30;
    uint32_t keep = psx_lw(c, l->keep_word, pc);
    psx_sw(c, base + 0x8Cu, 0, pc);
    psx_sw(c, base + 0x90u, 0, pc);
    psx_sw(c, base + 0x9Cu, 0, pc);
    psx_sh(c, base + 0xA0u, 0, pc);
    psx_sh(c, base + 0xA2u, 0, pc);
    psx_sw(c, base + 0xA4u, 0, pc);
    psx_sw(c, base + 0xA8u, 0, pc);
    psx_sw(c, base + 0x94u, keep, pc);
    c->r[4] = 0xD1u;
    c->r[5] = keep;
    c->r[6] = 0;
    c->r[31] = l->call_ret;
    psx_call(c, l->call_fn, pc);
    c->cycles += 39;
    psx_sw(c, base + 0xF8u, 0, pc);
    psx_sw(c, base + 0xFCu, 0, pc);
    psx_sw(c, base + 0x100u, 0, pc);
    psx_sw(c, base + 0x88u, 0, pc);
    psx_sw(c, base + 0x34u, 0, pc);
    psx_sw(c, base + 0x84u, 0, pc);
    psx_sw(c, base + 0xB0u, 0, pc);
    psx_sw(c, base + 0xACu, 0, pc);
    psx_sw(c, base + 0xE4u, 0, pc);
    c->r[31] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x18u;
}

void psx_libetc_slot_state(psx_cpu *c, uint32_t pc, const psx_libetc_slotstate_layout *l) {
    c->cycles += 16;
    uint32_t sp = c->r[29] - 0x20u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x18u, c->r[31], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    uint32_t cell = c->r[4];
    c->r[17] = cell;
    uint32_t value = psx_lw(c, cell, pc);
    c->r[16] = 10;
    c->r[2] = 0;
    if (value == 10u) {
        c->cycles += 10;
        c->r[16] = l->state;
        if (psx_lw(c, l->state, pc) != 0) {
            c->r[2] = 1;
        } else {
            c->cycles += 3;
            c->r[4] = l->state + 0x1Cu;
            c->r[5] = 0x8001u;
            c->r[31] = l->open_ret;
            psx_call(c, l->open_fn, pc);
            c->cycles += 3;
            uint32_t got = c->r[2];
            psx_sw(c, l->state + 0xCu, got, pc);
            if ((int32_t)got >= 0) goto open_claim;
            c->cycles += 6;
            psx_sw(c, l->state, 5, pc);
            c->r[2] = 1;
        }
    } else if ((int32_t)value < 11) {
        c->cycles += 2;
        c->cycles += 2;
        if (value == 0) {
            c->cycles += 6;
            c->r[4] = l->name_init;
            c->r[31] = l->claim_ret_init;
            psx_sw(c, l->clear_word, 0, pc);
            psx_call(c, l->claim_fn, pc);
            c->cycles += 3;
            psx_sw(c, cell, 10, pc);
            c->cycles += 1;
            c->r[2] = 0;
        } else {
            c->cycles += 2;
        }
    } else {
        c->cycles += 2;
        c->cycles += 2;
        if (value == 11u) goto open_claim;
        c->cycles += 2;
        if (value == 20u) {
            c->cycles += 9;
            c->r[16] = l->slot_word;
            c->r[4] = psx_lw(c, l->slot_word, pc);
            c->r[31] = l->close_ret;
            psx_call(c, l->close_fn, pc);
            c->cycles += 5;
            psx_sw(c, l->slot_word, 0xFFFFFFFFu, pc);
            c->r[2] = 1;
        } else {
            c->cycles += 2;
        }
    }
    goto done;
open_claim:
    c->cycles += 6;
    c->r[4] = l->name_open;
    c->r[31] = l->claim_ret_open;
    psx_sw(c, cell, 20, pc);
    psx_call(c, l->claim_fn, pc);
    c->cycles += 2;
    c->r[2] = 0;
done:
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x20u;
}

void psx_libetc_args_claim(psx_cpu *c, uint32_t pc, const psx_libetc_argsclaim_layout *l) {
    c->cycles += 35;
    uint32_t sp = c->r[29] - 0x30u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x20u, c->r[20], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x24u, c->r[21], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x2Cu, c->r[31], pc);
    psx_sw(c, sp + 0x28u, c->r[22], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[20] = c->r[4];
    c->r[19] = c->r[5];
    c->r[21] = c->r[6];
    c->r[18] = c->r[7];
    c->r[17] = l->state;
    uint32_t stack_arg = psx_lw(c, sp + 0x40u, pc);
    c->r[22] = stack_arg;
    uint32_t text = 0;
    if ((int32_t)psx_lw(c, l->state, pc) > 0) {
        c->cycles += 3;
        text = l->text_busy;
    } else {
        c->cycles += 8;
        if ((int32_t)psx_lw(c, l->state + 0x10u, pc) >= 0) {
            c->cycles += 3;
            text = l->text_state;
        } else {
            c->cycles += 2;
            if ((stack_arg & 0x7Fu) != 0) {
                c->cycles += 3;
                text = l->text_a4;
            } else {
                c->cycles += 2;
                if ((c->r[18] & 0x7Fu) != 0) {
                    c->cycles += 2;
                    text = l->text_a3;
                }
            }
        }
    }
    if (text != 0) {
        c->cycles += 2;
        c->r[31] = l->busy_ret;
        c->r[4] = text;
        psx_call(c, l->busy_fn, pc);
        c->cycles += 1;
        c->r[2] = 0;
    } else {
        c->cycles += 3;
        c->r[16] = l->state + 0x20u;
        c->r[4] = c->r[20];
        c->r[5] = c->r[16];
        c->r[31] = l->format_ret;
        psx_call(c, l->format_fn, pc);
        c->cycles += 3;
        c->r[4] = c->r[16];
        c->r[5] = c->r[19];
        c->r[31] = l->copy_ret;
        psx_call(c, l->copy_fn, pc);
        c->cycles += 18;
        psx_sw(c, l->state, l->mark, pc);
        psx_sw(c, l->state + 4u, 0, pc);
        psx_sw(c, l->state + 8u, 0, pc);
        psx_sw(c, l->state + 0x14u, c->r[18], pc);
        psx_sw(c, l->state + 0x1Cu, c->r[21], pc);
        psx_sw(c, l->state + 0x18u, stack_arg, pc);
        psx_sw(c, l->state + 0xCu, c->r[20], pc);
        c->r[4] = l->name;
        c->r[31] = l->claim_ret;
        psx_call(c, l->claim_fn, pc);
        c->cycles += 2;
        c->r[2] = 1;
    }
    c->cycles += 42;
    c->r[31] = psx_lw(c, sp + 0x2Cu, pc);
    c->r[22] = psx_lw(c, sp + 0x28u, pc);
    c->r[21] = psx_lw(c, sp + 0x24u, pc);
    c->r[20] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x30u;
}

void psx_libetc_state_sync(psx_cpu *c, uint32_t pc, const psx_libetc_statesync_layout *l) {
    c->cycles += 10;
    c->r[3] = l->state;
    c->r[2] = psx_lw(c, c->r[3], pc);
    if (c->r[2] == 0) {
        c->cycles += 8;
        c->r[2] = psx_lw(c, c->r[3] + 8u, pc);
        int empty = (c->r[2] == 0);
        c->r[2] = 0xFFFFFFFFu;
        if (empty) {
            c->cycles += 2;
            return;
        }
    }
    c->cycles += 12;
    c->r[8] = psx_lw(c, c->r[3], pc);
    c->r[7] = psx_lw(c, c->r[3] + 4u, pc);
    if (c->r[4] != 0) {
        c->cycles += 8;
        c->r[2] = psx_lw(c, c->r[3] + 8u, pc);
        if (c->r[2] != 0) {
            c->cycles += 2;
            if (c->r[6] != 0) {
                c->cycles += 10;
                c->r[2] = psx_lw(c, l->state + 0x4Cu, pc);
                psx_sw(c, c->r[6], c->r[2], pc);
            }
            c->cycles += 2;
            if (c->r[5] != 0) {
                c->cycles += 10;
                c->r[2] = psx_lw(c, l->state + 0x48u, pc);
                psx_sw(c, c->r[5], c->r[2], pc);
            }
            c->cycles += 3;
            psx_sw(c, c->r[3] + 8u, 0, pc);
            c->r[2] = 1;
            c->cycles += 2;
            return;
        }
        c->cycles += 2;
        if (c->r[6] != 0) {
            c->cycles += 2;
            psx_sw(c, c->r[6], c->r[7], pc);
        }
        c->cycles += 2;
        int no_first = (c->r[5] == 0);
        c->r[2] = 0;
        if (!no_first) {
            c->cycles += 3;
            psx_sw(c, c->r[5], c->r[8], pc);
        }
        c->cycles += 2;
        return;
    }
    c->cycles += 8;
    c->r[2] = psx_lw(c, c->r[3] + 8u, pc);
    if (c->r[2] == 0) {
        c->cycles += 1;
        c->r[3] += 8u;
        for (;;) {
            c->cycles += 8;
            c->r[2] = psx_lw(c, c->r[3], pc);
            if (c->r[2] != 0) break;
            PSX_LOOP(c, pc + 0x54u);
        }
    }
    c->cycles += 2;
    if (c->r[6] != 0) {
        c->cycles += 10;
        c->r[2] = psx_lw(c, l->state + 0x4Cu, pc);
        psx_sw(c, c->r[6], c->r[2], pc);
    }
    c->cycles += 2;
    if (c->r[5] != 0) {
        c->cycles += 10;
        c->r[2] = psx_lw(c, l->state + 0x48u, pc);
        psx_sw(c, c->r[5], c->r[2], pc);
    }
    c->cycles += 6;
    c->r[2] = l->state;
    psx_sw(c, c->r[2] + 8u, 0, pc);
    c->r[2] = 1;
    c->cycles += 2;
}

void psx_libetc_code_state(psx_cpu *c, uint32_t pc, const psx_libetc_codestate_layout *l) {
    c->cycles += 16;
    uint32_t sp = c->r[29] - 0x20u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    c->r[17] = c->r[4];
    psx_sw(c, sp + 0x18u, c->r[31], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[3] = psx_lw(c, c->r[17], pc);
    c->r[16] = 10u;
    int is10 = (c->r[3] == c->r[16]);
    c->r[2] = ((int32_t)c->r[3] < 11) ? 1u : 0u;
    int drive = is10;
    if (!is10) {
        c->cycles += 2;
        int ge11 = (c->r[2] == 0);
        c->r[2] = 30u;
        if (ge11) {
            c->cycles += 2;
            int is30 = (c->r[3] == c->r[2]);
            c->r[2] = 0;
            if (!is30) {
                c->cycles += 2;
            } else {
                c->cycles += 2;
                c->r[31] = l->probe_ret;
                psx_call(c, l->probe_fn, pc);
                c->cycles += 2;
                int probe_zero = (c->r[2] == 0);
                c->r[2] = 0;
                if (!probe_zero) {
                    c->cycles += 2;
                    c->r[31] = l->next_ret;
                    psx_call(c, l->next_fn, pc);
                    c->cycles += 3;
                    c->r[4] = c->r[2];
                    int finish = 0;
                    if (c->r[4] == 0) {
                        c->cycles += 1;
                        c->r[4] = 0;
                        finish = 1;
                    } else {
                        c->cycles += 14;
                        c->r[2] = psx_lw(c, l->counter, pc);
                        c->r[2] += 1u;
                        psx_sw(c, l->counter, c->r[2], pc);
                        c->r[2] = ((int32_t)c->r[2] < 4) ? 1u : 0u;
                        if (c->r[2] == 0) {
                            finish = 1;
                        } else {
                            c->cycles += 3;
                            psx_sw(c, c->r[17], c->r[16], pc);
                            c->cycles += 1;
                            c->r[2] = 0;
                        }
                    }
                    if (finish) {
                        c->cycles += 2;
                        c->r[31] = l->finish_ret;
                        psx_call(c, l->finish_fn, pc);
                        c->cycles += 6;
                        c->r[3] = l->result - 4u;
                        psx_sw(c, c->r[3] + 4u, c->r[2], pc);
                        c->r[2] = 1;
                    }
                }
            }
        } else {
            c->cycles += 2;
            int is0 = (c->r[3] == 0);
            c->r[2] = 0;
            if (!is0) {
                c->cycles += 2;
            } else {
                c->cycles += l->chain ? 5 : 6;
                psx_sw(c, l->counter, 0, pc);
                psx_sw(c, c->r[17], c->r[16], pc);
                if (l->chain) {
                    drive = 1;
                } else {
                    c->cycles += 1;
                    c->r[2] = 0;
                }
            }
        }
    }
    if (drive) {
        c->cycles += 2;
        c->r[16] = l->slot;
        for (;;) {
            c->cycles += 12;
            c->r[4] = psx_lw(c, c->r[16], pc);
            c->r[5] = psx_lw(c, c->r[16] + 4u, pc);
            c->r[31] = l->loop_ret;
            c->r[6] = 0;
            psx_call(c, l->loop_fn, pc);
            c->cycles += 8;
            c->r[3] = psx_lw(c, c->r[16] + 4u, pc);
            if (c->r[2] == c->r[3]) break;
            PSX_LOOP(c, l->loop_ret + 8u);
        }
        c->cycles += 2;
        c->r[31] = l->mid_ret;
        psx_call(c, l->mid_fn, pc);
        c->cycles += 2;
        c->r[16] = l->slot;
        for (;;) {
            c->cycles += 17;
            c->r[4] = psx_lw(c, c->r[16], pc);
            c->r[5] = psx_lw(c, c->r[16] + 0xCu, pc);
            c->r[6] = psx_lw(c, c->r[16] + 8u, pc);
            c->r[31] = l->wait_ret;
            psx_call(c, l->wait_fn, pc);
            c->cycles += 2;
            int again = (c->r[2] != 0);
            c->r[2] = 30u;
            if (!again) break;
            PSX_LOOP(c, l->wait_ret);
        }
        c->cycles += l->chain ? 3 : 2;
        psx_sw(c, c->r[17], c->r[2], pc);
        c->cycles += 1;
        c->r[2] = 0;
    }
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x20u;
}

void psx_libetc_index_toggle(psx_cpu *c, uint32_t pc, const psx_libetc_idxtoggle_layout *l) {
    c->cycles += 27;
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    c->r[17] = c->r[4];
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    c->r[18] = c->r[5];
    c->r[5] = l->block + 4u;
    c->r[2] = c->r[17] << 2;
    c->r[4] = c->r[2] + c->r[5];
    psx_sw(c, sp + 0x24u, c->r[31], pc);
    psx_sw(c, sp + 0x20u, c->r[20], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[20] = psx_lw(c, c->r[4], pc);
    int same = (c->r[18] == c->r[20]);
    c->r[2] = c->r[20];
    if (!same) {
        c->cycles += 8;
        c->r[2] = psx_lhu(c, c->r[5] - 4u, pc);
        int locked = (c->r[2] == 0);
        c->r[6] = c->r[5] - 4u;
        if (!locked) {
            c->cycles += 16;
            c->r[2] = psx_lw(c, l->mask_ptr, pc);
            c->r[3] = psx_lhu(c, c->r[2], pc);
            psx_sh(c, c->r[2], 0, pc);
            int clear = (c->r[18] == 0);
            c->r[19] = c->r[3] & 0xFFFFu;
            if (!clear) {
                c->cycles += 14;
                c->r[3] = 1u << (c->r[17] & 31u);
                psx_sw(c, c->r[4], c->r[18], pc);
                c->r[2] = psx_lhu(c, c->r[6] + 0x30u, pc);
                c->r[19] |= c->r[3];
                c->r[2] |= c->r[3];
                psx_sh(c, c->r[6] + 0x30u, c->r[2], pc);
            } else {
                c->cycles += 14;
                c->r[2] = 1u << (c->r[17] & 31u);
                c->r[2] = ~c->r[2];
                psx_sw(c, c->r[4], 0, pc);
                c->r[3] = psx_lhu(c, c->r[5] + 0x2Cu, pc);
                c->r[19] &= c->r[2];
                c->r[3] &= c->r[2];
                psx_sh(c, c->r[5] + 0x2Cu, c->r[3], pc);
            }
            c->cycles += 2;
            int not0 = (c->r[17] != 0);
            c->r[2] = 4u;
            if (!not0) {
                c->cycles += 3;
                c->r[16] = (c->r[18] < 1u) ? 1u : 0u;
                c->r[31] = l->first_ret;
                c->r[4] = c->r[16];
                psx_call(c, l->first_fn, pc);
                c->cycles += 3;
                c->r[4] = 3u;
                c->r[31] = l->set3_ret;
                c->r[5] = c->r[16];
                psx_call(c, l->set_fn, pc);
                c->cycles += 1;
                c->r[2] = 4u;
            }
            c->cycles += 2;
            int not4 = (c->r[17] != c->r[2]);
            c->r[2] = 5u;
            if (!not4) {
                c->cycles += 3;
                c->r[4] = 0;
                c->r[31] = l->set0_ret;
                c->r[5] = (c->r[18] < 1u) ? 1u : 0u;
                psx_call(c, l->set_fn, pc);
                c->cycles += 1;
                c->r[2] = 5u;
            }
            c->cycles += 2;
            int not5 = (c->r[17] != c->r[2]);
            c->r[2] = 6u;
            if (!not5) {
                c->cycles += 3;
                c->r[4] = 1u;
                c->r[31] = l->set1_ret;
                c->r[5] = (c->r[18] < 1u) ? 1u : 0u;
                psx_call(c, l->set_fn, pc);
                c->cycles += 1;
                c->r[2] = 6u;
            }
            c->cycles += 2;
            int not6 = (c->r[17] != c->r[2]);
            c->r[4] = 2u;
            if (!not6) {
                c->cycles += 2;
                c->r[31] = l->set2_ret;
                c->r[5] = (c->r[18] < 1u) ? 1u : 0u;
                psx_call(c, l->set_fn, pc);
            }
            c->cycles += 9;
            c->r[2] = psx_lw(c, l->mask_ptr, pc);
            psx_sh(c, c->r[2], c->r[19], pc);
        }
        c->cycles += 1;
        c->r[2] = c->r[20];
    }
    c->cycles += 32;
    c->r[31] = psx_lw(c, sp + 0x24u, pc);
    c->r[20] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libetc_pending_dispatch(psx_cpu *c, uint32_t pc, const psx_libetc_dispatch_layout *l) {
    c->cycles += 31;
    c->r[2] = psx_lw(c, l->ctl_ptr, pc);
    uint32_t sp = c->r[29] - 0x30u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x28u, c->r[31], pc);
    psx_sw(c, sp + 0x24u, c->r[21], pc);
    psx_sw(c, sp + 0x20u, c->r[20], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[2] = psx_lw(c, c->r[2], pc);
    c->r[2] >>= 24;
    c->r[17] = c->r[2] & 0x7Fu;
    if (c->r[17] != 0) {
        c->cycles += 5;
        c->r[20] = 1u;
        c->r[19] = 0x00FF0000u;
        c->r[19] |= 0xFFFFu;
        c->r[21] = l->table;
        for (;;) {
            c->cycles += 2;
            int more = (c->r[17] != 0);
            c->r[16] = 0;
            if (more) {
                c->cycles += 1;
                c->r[18] = c->r[21];
                for (;;) {
                    c->cycles += 3;
                    c->r[2] = ((int32_t)c->r[16] < 7) ? 1u : 0u;
                    int over = (c->r[2] == 0);
                    c->r[2] = c->r[17] & 1u;
                    if (over) break;
                    c->cycles += 2;
                    int clear_bit = (c->r[2] == 0);
                    c->r[2] = c->r[16] + 0x18u;
                    if (!clear_bit) {
                        c->cycles += 24;
                        c->r[4] = psx_lw(c, l->ctl_ptr, pc);
                        c->r[2] = c->r[20] << (c->r[2] & 31u);
                        c->r[3] = psx_lw(c, c->r[4], pc);
                        c->r[2] |= c->r[19];
                        c->r[3] &= c->r[2];
                        psx_sw(c, c->r[4], c->r[3], pc);
                        c->r[2] = psx_lw(c, c->r[18], pc);
                        if (c->r[2] != 0) {
                            c->cycles += 2;
                            uint32_t fn = c->r[2];
                            c->r[31] = l->handler_ret;
                            psx_call(c, fn, pc + 0xA0u);
                        }
                    }
                    c->cycles += 4;
                    c->r[18] += 4u;
                    c->r[17] >>= 1;
                    int again = (c->r[17] != 0);
                    c->r[16] += 1u;
                    if (!again) break;
                    PSX_LOOP(c, pc + 0xB0u);
                }
            }
            c->cycles += 17;
            c->r[2] = psx_lw(c, l->ctl_ptr, pc);
            c->r[2] = psx_lw(c, c->r[2], pc);
            c->r[2] >>= 24;
            c->r[17] = c->r[2] & 0x7Fu;
            if (c->r[17] == 0) break;
            PSX_LOOP(c, pc + 0xD4u);
        }
    }
    c->cycles += 17;
    c->r[5] = psx_lw(c, l->ctl_ptr, pc);
    c->r[2] = psx_lw(c, c->r[5], pc);
    c->r[3] = 0xFF000000u;
    c->r[2] &= c->r[3];
    c->r[3] = 0x80000000u;
    int report = (c->r[2] == c->r[3]);
    if (!report) {
        c->cycles += 9;
        c->r[2] = psx_lw(c, c->r[5], pc);
        c->r[2] &= 0x8000u;
        report = (c->r[2] != 0);
    }
    if (report) {
        c->cycles += 9;
        c->r[4] = l->text_head;
        c->r[5] = psx_lw(c, c->r[5], pc);
        c->r[31] = l->report_ret_head;
        c->r[16] = 0;
        psx_call(c, l->report_fn, pc);
        for (;;) {
            c->cycles += 18;
            c->r[4] = l->text_line;
            c->r[5] = c->r[16];
            c->r[2] = psx_lw(c, l->list_ptr, pc);
            c->r[3] = c->r[16] << 4;
            c->r[3] += c->r[2];
            c->r[6] = psx_lw(c, c->r[3], pc);
            c->r[31] = l->report_ret_line;
            c->r[16] += 1u;
            psx_call(c, l->report_fn, pc);
            c->cycles += 3;
            c->r[2] = ((int32_t)c->r[16] < 7) ? 1u : 0u;
            if (c->r[2] == 0) break;
            PSX_LOOP(c, pc + 0x154u);
        }
    }
    c->cycles += 37;
    c->r[31] = psx_lw(c, sp + 0x28u, pc);
    c->r[21] = psx_lw(c, sp + 0x24u, pc);
    c->r[20] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x30u;
}

void psx_libetc_dma_start(psx_cpu *c, uint32_t pc, const psx_libetc_dmastart_layout *l) {
    c->cycles += 35;
    uint32_t sp = c->r[29] - 0x30u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x18u, c->r[16], pc);
    c->r[16] = c->r[4];
    psx_sw(c, sp + 0x20u, c->r[18], pc);
    c->r[18] = c->r[5];
    psx_sw(c, sp + 0x24u, c->r[19], pc);
    c->r[19] = c->r[6];
    psx_sw(c, sp + 0x28u, c->r[20], pc);
    c->r[20] = c->r[7];
    c->r[4] = 0;
    c->r[5] = c->r[16] << 4;
    c->r[3] = 0x01000000u;
    psx_sw(c, sp + 0x2Cu, c->r[31], pc);
    psx_sw(c, sp + 0x1Cu, c->r[17], pc);
    c->r[2] = psx_lw(c, 0x1F801088u + c->r[5], pc);
    c->r[17] = psx_lbu(c, sp + 0x44u, pc);
    c->r[2] &= c->r[3];
    int free_now = (c->r[2] == 0);
    c->r[6] = 0x10000u;
    if (free_now) {
        c->cycles += 1;
        c->r[2] = 1u;
    } else {
        int timed_out = 0;
        for (;;) {
            c->cycles += 2;
            if (c->r[4] == c->r[6]) {
                timed_out = 1;
                break;
            }
            c->cycles += 11;
            c->r[2] = psx_lw(c, 0x1F801088u + c->r[5], pc);
            c->r[2] &= c->r[3];
            int busy = (c->r[2] != 0);
            c->r[4] += 1u;
            if (!busy) break;
            PSX_LOOP(c, pc + 0x70u);
        }
        if (timed_out) {
            c->cycles += 10;
            c->r[1] = 0x1F800000u + c->r[5];
            c->r[5] = psx_lw(c, c->r[1] + 0x1088u, pc);
            c->r[31] = l->report_ret;
            c->r[4] = l->text_timeout;
            psx_call(c, l->report_fn, pc);
            c->cycles += 2;
            c->r[2] = 1u;
            PSX_LOOP(c, pc + 0xB8u);
        } else {
            c->cycles += 1;
            c->r[2] = 1u;
        }
    }
    c->cycles += 2;
    if (c->r[17] == c->r[2]) {
        c->cycles += 15;
        c->r[3] = psx_lw(c, l->flags_ptr, pc);
        c->r[4] = psx_lbu(c, c->r[3] + 2u, pc);
        c->r[2] <<= (c->r[16] & 31u);
        c->r[2] = c->r[4] | c->r[2];
    } else {
        c->cycles += 14;
        c->r[3] = psx_lw(c, l->flags_ptr, pc);
        c->r[2] <<= (c->r[16] & 31u);
        c->r[4] = psx_lbu(c, c->r[3] + 2u, pc);
        c->r[2] = ~c->r[2];
        c->r[2] = c->r[4] & c->r[2];
    }
    c->cycles += 62;
    psx_sb(c, c->r[3] + 2u, c->r[2], pc);
    c->r[2] = psx_lw(c, l->flags_ptr, pc);
    c->r[2] = psx_lw(c, c->r[2], pc);
    psx_sw(c, sp + 0x10u, c->r[2], pc);
    c->r[6] = c->r[16] << 2;
    c->r[6] += 3u;
    c->r[3] = 1u << (c->r[6] & 31u);
    c->r[5] = 0x1F801080u + (c->r[16] << 4);
    c->r[4] = psx_lw(c, l->enable_ptr, pc);
    c->r[2] = c->r[19] << 16;
    c->r[6] = psx_lw(c, c->r[4], pc);
    c->r[2] |= c->r[20];
    c->r[6] |= c->r[3];
    psx_sw(c, c->r[4], c->r[6], pc);
    psx_sw(c, c->r[5], c->r[18], pc);
    c->r[5] += 4u;
    psx_sw(c, c->r[5], c->r[2], pc);
    c->r[3] = psx_lw(c, l->status_ptr, pc);
    c->r[2] = psx_lbu(c, c->r[3], pc);
    c->r[2] &= 0x40u;
    int ready = (c->r[2] != 0);
    c->r[5] += 4u;
    if (!ready) {
        for (;;) {
            c->cycles += 9;
            c->r[2] = psx_lbu(c, c->r[3], pc);
            c->r[2] &= 0x40u;
            if (c->r[2] != 0) break;
            PSX_LOOP(c, pc + 0x168u);
        }
    }
    c->cycles += 48;
    c->r[2] = psx_lw(c, sp + 0x40u, pc);
    psx_sw(c, c->r[5], c->r[2], pc);
    c->r[2] = psx_lw(c, c->r[5], pc);
    psx_sw(c, sp + 0x10u, c->r[2], pc);
    c->r[31] = psx_lw(c, sp + 0x2Cu, pc);
    c->r[20] = psx_lw(c, sp + 0x28u, pc);
    c->r[19] = psx_lw(c, sp + 0x24u, pc);
    c->r[18] = psx_lw(c, sp + 0x20u, pc);
    c->r[17] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[16] = psx_lw(c, sp + 0x18u, pc);
    c->r[29] = sp + 0x30u;
}

void psx_libetc_slot_claim(psx_cpu *c, uint32_t pc, const psx_libetc_slotclaim_layout *l) {
    c->cycles += 32;
    uint32_t sp = c->r[29] - 0x40u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x24u, c->r[19], pc);
    c->r[19] = c->r[4];
    psx_sw(c, sp + 0x28u, c->r[20], pc);
    c->r[20] = c->r[5];
    psx_sw(c, sp + 0x2Cu, c->r[21], pc);
    c->r[21] = c->r[6];
    psx_sw(c, sp + 0x1Cu, c->r[17], pc);
    c->r[17] = l->slot;
    psx_sw(c, sp + 0x38u, c->r[31], pc);
    psx_sw(c, sp + 0x34u, c->r[23], pc);
    psx_sw(c, sp + 0x30u, c->r[22], pc);
    psx_sw(c, sp + 0x20u, c->r[18], pc);
    psx_sw(c, sp + 0x18u, c->r[16], pc);
    c->r[2] = psx_lw(c, c->r[17], pc);
    int taken = ((int32_t)c->r[2] < 0);
    c->r[18] = 0;
    if (!taken) {
        c->cycles += 3;
        c->r[31] = l->report_ret_busy;
        c->r[4] = l->text_busy;
        psx_call(c, l->report_fn, pc);
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
    } else {
        c->cycles += 4;
        c->r[4] = c->r[19];
        c->r[16] = c->r[17] + 0x10u;
        c->r[31] = l->format_ret;
        c->r[5] = c->r[16];
        psx_call(c, l->format_fn, pc);
        c->cycles += 3;
        c->r[4] = c->r[16];
        c->r[31] = l->copy_ret;
        c->r[5] = c->r[20];
        psx_call(c, l->copy_fn, pc);
        c->cycles += 6;
        psx_sw(c, c->r[17] - 4u, c->r[19], pc);
        c->r[20] = c->r[17] - 0x10u;
        c->r[17] = 2u;
        c->r[22] = 3u;
        c->r[23] = 5u;
        int done = 0;
        while (!done) {
            c->cycles += 2;
            c->r[31] = l->mid_ret;
            psx_call(c, l->mid_fn, pc);
            c->cycles += 3;
            c->r[4] = c->r[16];
            c->r[31] = l->open_ret;
            c->r[5] = c->r[21] | 0x8000u;
            psx_call(c, l->open_fn, pc);
            c->cycles += 3;
            int opened = ((int32_t)c->r[2] >= 0);
            psx_sw(c, c->r[16] - 0x10u, c->r[2], pc);
            if (opened) {
                c->cycles += 1;
                c->r[2] = 0;
                break;
            }
            c->cycles += 2;
            c->r[31] = l->step_ret_first;
            c->r[4] = 0;
            psx_call(c, l->step_fn, pc);
            c->cycles += 9;
            c->r[3] = psx_lw(c, c->r[16] - 0x20u, pc);
            int blocked = ((int32_t)c->r[3] <= 0);
            psx_sw(c, l->slot + 0x44u, c->r[2], pc);
            if (!blocked) {
                c->cycles += 3;
                c->r[31] = l->report_ret_block;
                c->r[4] = l->text_block;
                psx_call(c, l->report_fn, pc);
                c->cycles += 2;
                c->r[4] = 0;
            } else {
                c->cycles += 12;
                c->r[4] = l->name;
                psx_sw(c, c->r[16] - 0x20u, c->r[17], pc);
                psx_sw(c, c->r[20] + 4u, 0, pc);
                psx_sw(c, c->r[20] + 8u, 0, pc);
                c->r[31] = l->claim_ret;
                psx_sw(c, l->slot - 4u, c->r[19], pc);
                psx_call(c, l->claim_fn, pc);
                c->cycles += 1;
                c->r[4] = 0;
            }
            c->cycles += 3;
            c->r[5] = 0;
            c->r[31] = l->sync_ret;
            c->r[6] = sp + 0x10u;
            psx_call(c, l->sync_fn, pc);
            c->cycles += 8;
            c->r[4] = psx_lw(c, l->slot + 0x44u, pc);
            c->r[31] = l->step_ret_again;
            psx_call(c, l->step_fn, pc);
            c->cycles += 8;
            c->r[3] = psx_lw(c, sp + 0x10u, pc);
            if (c->r[3] == c->r[22]) {
                PSX_LOOP(c, pc + 0x120u);
                continue;
            }
            c->cycles += 2;
            if (c->r[3] == c->r[17]) {
                c->cycles += 4;
                c->r[18] += 1u;
                c->r[2] = ((int32_t)c->r[18] < 5) ? 1u : 0u;
                if (c->r[2] != 0) {
                    PSX_LOOP(c, pc + 0x138u);
                    continue;
                }
            }
            c->cycles += 2;
            if (c->r[3] == 0) {
                c->cycles += 2;
                psx_sw(c, sp + 0x10u, c->r[23], pc);
            }
            c->cycles += 7;
            c->r[2] = psx_lw(c, sp + 0x10u, pc);
            done = 1;
        }
    }
    c->cycles += 47;
    c->r[31] = psx_lw(c, sp + 0x38u, pc);
    c->r[23] = psx_lw(c, sp + 0x34u, pc);
    c->r[22] = psx_lw(c, sp + 0x30u, pc);
    c->r[21] = psx_lw(c, sp + 0x2Cu, pc);
    c->r[20] = psx_lw(c, sp + 0x28u, pc);
    c->r[19] = psx_lw(c, sp + 0x24u, pc);
    c->r[18] = psx_lw(c, sp + 0x20u, pc);
    c->r[17] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[16] = psx_lw(c, sp + 0x18u, pc);
    c->r[29] = sp + 0x40u;
}

void psx_libetc_range_walk(psx_cpu *c, uint32_t pc, const psx_libetc_rangewalk_layout *l) {
    c->cycles += 21;
    uint32_t sp = c->r[29] - 0x38u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x18u, c->r[16], pc);
    c->r[16] = c->r[4];
    psx_sw(c, sp + 0x2Cu, c->r[21], pc);
    c->r[2] = (c->r[16] < 10u) ? 1u : 0u;
    psx_sw(c, sp + 0x30u, c->r[31], pc);
    psx_sw(c, sp + 0x28u, c->r[20], pc);
    psx_sw(c, sp + 0x24u, c->r[19], pc);
    psx_sw(c, sp + 0x20u, c->r[18], pc);
    psx_sw(c, sp + 0x1Cu, c->r[17], pc);
    psx_sw(c, sp + 0x10u, 0, pc);
    int refused = (c->r[2] == 0);
    c->r[21] = 0;
    if (!refused) {
        c->cycles += 11;
        c->r[17] = l->table + (c->r[16] << 2);
        c->r[4] = psx_lw(c, c->r[17], pc);
        c->r[31] = l->check_ret;
        psx_call(c, l->check_fn, pc);
        c->cycles += 2;
        if (c->r[2] != 0) refused = 1;
    }
    if (refused) {
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
    } else {
        c->cycles += 2;
        int nonzero = (c->r[16] != 0);
        c->r[2] = 0x10000u;
        if (!nonzero) {
            c->cycles += 11;
            c->r[2] = psx_lw(c, l->shift_word, pc);
            c->r[17] = 0x10u << (c->r[2] & 31u);
            c->r[18] = 0xFFF0u << (c->r[2] & 31u);
        } else {
            c->cycles += 14;
            c->r[4] = psx_lw(c, c->r[17], pc);
            c->r[3] = psx_lw(c, l->shift_word, pc);
            c->r[2] -= c->r[4];
            c->r[17] = c->r[2] << (c->r[3] & 31u);
            c->r[18] = c->r[4] << (c->r[3] & 31u);
        }
        c->cycles += 9;
        c->r[20] = psx_lw(c, l->flag_word, pc);
        if (c->r[20] == 1u) {
            c->cycles += 4;
            psx_sw(c, l->flag_word, 0, pc);
            c->r[21] = 1u;
        }
        c->cycles += 9;
        c->r[2] = psx_lw(c, l->saved_word, pc);
        int had_saved = (c->r[2] != 0);
        c->r[19] = 1u;
        if (had_saved) {
            c->cycles += 12;
            c->r[2] = psx_lw(c, l->saved_word, pc);
            psx_sw(c, sp + 0x10u, c->r[2], pc);
            psx_sw(c, l->saved_word, 0, pc);
        }
        c->cycles += 1;
        c->r[2] = (c->r[17] < 0x401u) ? 1u : 0u;
        for (;;) {
            c->cycles += 2;
            int big = (c->r[2] == 0);
            c->r[16] = 0x400u;
            if (!big) {
                c->cycles += 2;
                c->r[16] = c->r[17];
                c->r[19] = 0;
            }
            c->cycles += 3;
            c->r[4] = 2u;
            c->r[31] = l->mode_ret2;
            c->r[5] = c->r[18];
            psx_call(c, l->mode_fn, pc);
            c->cycles += 2;
            c->r[31] = l->mode_ret1;
            c->r[4] = 1u;
            psx_call(c, l->mode_fn, pc);
            c->cycles += 5;
            c->r[4] = 3u;
            c->r[5] = l->range_base;
            c->r[31] = l->mode_ret3;
            c->r[6] = c->r[16];
            psx_call(c, l->mode_fn, pc);
            c->cycles += 9;
            c->r[4] = psx_lw(c, l->arg_word, pc);
            c->r[17] -= 0x400u;
            c->r[31] = l->wait_ret;
            c->r[18] += 0x400u;
            psx_call(c, l->wait_fn, pc);
            c->cycles += 2;
            int again = (c->r[19] != 0);
            c->r[2] = (c->r[17] < 0x401u) ? 1u : 0u;
            if (!again) break;
            PSX_LOOP(c, pc + 0x138u);
        }
        c->cycles += 2;
        if (c->r[21] != 0) {
            c->cycles += 3;
            psx_sw(c, l->flag_word, c->r[20], pc);
        }
        c->cycles += 8;
        c->r[2] = psx_lw(c, sp + 0x10u, pc);
        int had_out = (c->r[2] != 0);
        c->r[2] = 0;
        if (had_out) {
            c->cycles += 9;
            c->r[2] = psx_lw(c, sp + 0x10u, pc);
            psx_sw(c, l->saved_word, c->r[2], pc);
            c->r[2] = 0;
        }
    }
    c->cycles += 37;
    c->r[31] = psx_lw(c, sp + 0x30u, pc);
    c->r[21] = psx_lw(c, sp + 0x2Cu, pc);
    c->r[20] = psx_lw(c, sp + 0x28u, pc);
    c->r[19] = psx_lw(c, sp + 0x24u, pc);
    c->r[18] = psx_lw(c, sp + 0x20u, pc);
    c->r[17] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[16] = psx_lw(c, sp + 0x18u, pc);
    c->r[29] = sp + 0x38u;
}

void psx_libetc_data_write(psx_cpu *c, uint32_t pc, const psx_libetc_datawrite_layout *l) {
    c->cycles += 34;
    c->r[2] = psx_lw(c, l->regs_ptr, pc);
    c->r[3] = psx_lhu(c, l->seed_word, pc);
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    c->r[17] = c->r[5];
    psx_sw(c, sp + 0x20u, c->r[31], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[5] = psx_lhu(c, c->r[2] + 0x1AEu, pc);
    c->r[18] = c->r[4];
    psx_sh(c, c->r[2] + 0x1A6u, c->r[3], pc);
    c->r[31] = l->wait_ret_entry;
    c->r[19] = c->r[5] & 0x7FFu;
    psx_call(c, l->wait_fn, pc);
    c->cycles += 2;
    int pending = (c->r[17] != 0);
    c->r[2] = (c->r[17] < 0x41u) ? 1u : 0u;
    while (pending) {
        c->cycles += 2;
        int big = (c->r[2] == 0);
        c->r[16] = 0x40u;
        if (!big) {
            c->cycles += 1;
            c->r[16] = c->r[17];
        }
        c->cycles += 2;
        int some = ((int32_t)c->r[16] > 0);
        c->r[3] = 0;
        if (some) {
            c->cycles += 6;
            c->r[4] = psx_lw(c, l->regs_ptr, pc);
            for (;;) {
                c->cycles += 12;
                c->r[2] = psx_lhu(c, c->r[18], pc);
                c->r[18] += 2u;
                c->r[3] += 2u;
                psx_sh(c, c->r[4] + 0x1A8u, c->r[2], pc);
                c->r[2] = ((int32_t)c->r[3] < (int32_t)c->r[16]) ? 1u : 0u;
                if (c->r[2] == 0) break;
                PSX_LOOP(c, pc + 0x78u);
            }
        }
        c->cycles += 18;
        c->r[3] = psx_lw(c, l->regs_ptr, pc);
        c->r[4] = psx_lhu(c, c->r[3] + 0x1AAu, pc);
        c->r[2] = c->r[4] & 0xFFCFu;
        c->r[2] |= 0x10u;
        c->r[31] = l->wait_ret_chunk;
        psx_sh(c, c->r[3] + 0x1AAu, c->r[2], pc);
        psx_call(c, l->wait_fn, pc);
        c->cycles += 16;
        c->r[2] = psx_lw(c, l->regs_ptr, pc);
        c->r[2] = psx_lhu(c, c->r[2] + 0x1AEu, pc);
        c->r[2] &= 0x400u;
        int busy = (c->r[2] != 0);
        c->r[3] = 0;
        if (busy) {
            c->cycles += 1;
            c->r[3] += 1u;
            for (;;) {
                c->cycles += 3;
                c->r[2] = (c->r[3] < 0xF01u) ? 1u : 0u;
                if (c->r[2] == 0) {
                    c->cycles += 5;
                    c->r[4] = l->text_head;
                    c->r[31] = l->report_ret_chunk;
                    c->r[5] = l->text_chunk;
                    psx_call(c, l->report_fn, pc);
                    c->cycles += 2;
                    break;
                }
                c->cycles += 16;
                c->r[2] = psx_lw(c, l->regs_ptr, pc);
                c->r[2] = psx_lhu(c, c->r[2] + 0x1AEu, pc);
                c->r[2] &= 0x400u;
                int still = (c->r[2] != 0);
                c->r[3] += 1u;
                if (!still) break;
                PSX_LOOP(c, pc + 0x108u);
            }
        }
        c->cycles += 2;
        c->r[31] = l->wait_ret_end1;
        c->r[17] -= c->r[16];
        psx_call(c, l->wait_fn, pc);
        c->cycles += 2;
        c->r[31] = l->wait_ret_end2;
        psx_call(c, l->wait_fn, pc);
        c->cycles += 2;
        pending = (c->r[17] != 0);
        c->r[2] = (c->r[17] < 0x41u) ? 1u : 0u;
        if (pending) PSX_LOOP(c, pc + 0x120u);
    }
    c->cycles += 25;
    c->r[2] = psx_lw(c, l->regs_ptr, pc);
    c->r[4] = psx_lhu(c, c->r[2] + 0x1AAu, pc);
    c->r[5] = c->r[19] & 0xFFFFu;
    c->r[3] = c->r[4] & 0xFFCFu;
    psx_sh(c, c->r[2] + 0x1AAu, c->r[3], pc);
    c->r[2] = psx_lhu(c, c->r[2] + 0x1AEu, pc);
    c->r[2] &= 0x7FFu;
    int settled = (c->r[2] == c->r[5]);
    c->r[3] = 0;
    if (!settled) {
        c->cycles += 1;
        c->r[3] += 1u;
        for (;;) {
            c->cycles += 3;
            c->r[2] = (c->r[3] < 0xF01u) ? 1u : 0u;
            if (c->r[2] == 0) {
                c->cycles += 5;
                c->r[4] = l->text_head;
                c->r[31] = l->report_ret_tail;
                c->r[5] = l->text_tail;
                psx_call(c, l->report_fn, pc);
                c->cycles += 2;
                break;
            }
            c->cycles += 16;
            c->r[2] = psx_lw(c, l->regs_ptr, pc);
            c->r[2] = psx_lhu(c, c->r[2] + 0x1AEu, pc);
            c->r[2] &= 0x7FFu;
            int differs = (c->r[2] != c->r[5]);
            c->r[3] += 1u;
            if (!differs) break;
            PSX_LOOP(c, pc + 0x19Cu);
        }
    }
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libetc_half_dispatch(psx_cpu *c, uint32_t pc, const psx_libetc_halfdispatch_layout *l) {
    c->cycles += 23;
    uint32_t sp = c->r[29] - 0x28u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    c->r[17] = l->block;
    psx_sw(c, sp + 0x24u, c->r[31], pc);
    psx_sw(c, sp + 0x20u, c->r[20], pc);
    psx_sw(c, sp + 0x1Cu, c->r[19], pc);
    psx_sw(c, sp + 0x18u, c->r[18], pc);
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[2] = psx_lhu(c, c->r[17], pc);
    if (c->r[2] == 0) {
        c->cycles += 15;
        c->r[2] = psx_lw(c, l->ptr_a, pc);
        c->r[5] = psx_lhu(c, c->r[2], pc);
        c->r[31] = l->report_ret_entry;
        c->r[4] = l->text_entry;
        psx_call(c, l->report_fn, pc);
        c->cycles += 2;
        c->r[31] = l->kick_ret_entry;
        psx_call(c, l->kick_fn, pc);
    }
    c->cycles += 34;
    c->r[4] = psx_lw(c, l->ptr_a, pc);
    c->r[3] = psx_lhu(c, c->r[17] + 0x30u, pc);
    c->r[2] = 1u;
    psx_sh(c, c->r[17] + 2u, c->r[2], pc);
    c->r[2] = psx_lw(c, l->ptr_b, pc);
    c->r[4] = psx_lhu(c, c->r[4], pc);
    c->r[2] = psx_lhu(c, c->r[2], pc);
    c->r[3] &= c->r[4];
    c->r[2] &= c->r[3];
    int pending = (c->r[2] != 0);
    c->r[16] = c->r[2];
    if (pending) {
        c->cycles += 2;
        c->r[19] = 1u;
        c->r[20] = c->r[17] + 4u;
        for (;;) {
            c->cycles += 2;
            int more = (c->r[16] != 0);
            c->r[17] = 0;
            if (more) {
                c->cycles += 1;
                c->r[18] = c->r[20];
                for (;;) {
                    c->cycles += 3;
                    c->r[2] = ((int32_t)c->r[17] < 11) ? 1u : 0u;
                    int over = (c->r[2] == 0);
                    c->r[2] = c->r[16] & 1u;
                    if (over) break;
                    c->cycles += 2;
                    int clear_bit = (c->r[2] == 0);
                    c->r[2] = c->r[19] << (c->r[17] & 31u);
                    if (!clear_bit) {
                        c->cycles += 17;
                        c->r[3] = psx_lw(c, l->ptr_a, pc);
                        c->r[2] = ~c->r[2];
                        psx_sh(c, c->r[3], c->r[2], pc);
                        c->r[2] = psx_lw(c, c->r[18], pc);
                        if (c->r[2] != 0) {
                            c->cycles += 2;
                            uint32_t fn = c->r[2];
                            c->r[31] = l->handler_ret;
                            psx_call(c, fn, pc + 0xD4u);
                        }
                    }
                    c->cycles += 5;
                    c->r[18] += 4u;
                    c->r[16] >>= 1;
                    c->r[2] = c->r[16] & 0xFFFFu;
                    int again = (c->r[2] != 0);
                    c->r[17] += 1u;
                    if (!again) break;
                    PSX_LOOP(c, pc + 0xE8u);
                }
            }
            c->cycles += 32;
            c->r[4] = psx_lw(c, l->ptr_a, pc);
            c->r[3] = psx_lhu(c, l->block + 0x30u, pc);
            c->r[2] = psx_lw(c, l->ptr_b, pc);
            c->r[4] = psx_lhu(c, c->r[4], pc);
            c->r[2] = psx_lhu(c, c->r[2], pc);
            c->r[3] &= c->r[4];
            c->r[2] &= c->r[3];
            pending = (c->r[2] != 0);
            c->r[16] = c->r[2];
            if (!pending) break;
            PSX_LOOP(c, pc + 0x118u);
        }
    }
    c->cycles += 26;
    c->r[5] = psx_lw(c, l->ptr_a, pc);
    c->r[6] = psx_lw(c, l->ptr_b, pc);
    c->r[2] = psx_lhu(c, c->r[5], pc);
    c->r[3] = psx_lhu(c, c->r[6], pc);
    c->r[2] &= c->r[3];
    if (c->r[2] == 0) {
        c->cycles += 3;
        psx_sw(c, l->counter, 0, pc);
    } else {
        c->cycles += 14;
        c->r[3] = psx_lw(c, l->counter, pc);
        c->r[4] = c->r[3];
        c->r[3] += 1u;
        c->r[4] = ((int32_t)c->r[4] < 2049) ? 1u : 0u;
        int counting = (c->r[4] != 0);
        psx_sw(c, l->counter, c->r[3], pc);
        if (!counting) {
            c->cycles += 14;
            c->r[4] = l->text_stuck;
            c->r[5] = psx_lhu(c, c->r[5], pc);
            c->r[6] = psx_lhu(c, c->r[6], pc);
            c->r[31] = l->report_ret_stuck;
            psx_call(c, l->report_fn, pc);
            c->cycles += 12;
            c->r[2] = psx_lw(c, l->ptr_a, pc);
            psx_sw(c, l->counter, 0, pc);
            psx_sh(c, c->r[2], 0, pc);
        }
    }
    c->cycles += 4;
    c->r[31] = l->kick_ret_tail;
    psx_sh(c, l->block + 2u, 0, pc);
    psx_call(c, l->kick_fn, pc);
    c->cycles += 32;
    c->r[31] = psx_lw(c, sp + 0x24u, pc);
    c->r[20] = psx_lw(c, sp + 0x20u, pc);
    c->r[19] = psx_lw(c, sp + 0x1Cu, pc);
    c->r[18] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x28u;
}

void psx_libetc_state_claim(psx_cpu *c, uint32_t pc, const psx_libetc_stateclaim_layout *l) {
    c->cycles += 23;
    uint32_t sp = c->r[29] - 0x50u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x40u, c->r[18], pc);
    c->r[18] = c->r[4];
    psx_sw(c, sp + 0x38u, c->r[16], pc);
    c->r[16] = c->r[5];
    psx_sw(c, sp + 0x44u, c->r[19], pc);
    c->r[19] = l->state;
    psx_sw(c, sp + 0x48u, c->r[31], pc);
    psx_sw(c, sp + 0x3Cu, c->r[17], pc);
    c->r[2] = psx_lw(c, c->r[19], pc);
    int taken = (c->r[2] == 0);
    c->r[17] = 0;
    if (!taken) {
        c->cycles += 3;
        c->r[31] = l->report_ret_busy;
        c->r[4] = l->text_busy;
        psx_call(c, l->report_fn, pc);
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
    } else {
        c->cycles += 3;
        c->r[4] = c->r[18];
        c->r[31] = l->format_ret;
        c->r[5] = sp + 0x10u;
        psx_call(c, l->format_fn, pc);
        c->cycles += 3;
        c->r[4] = sp + 0x10u;
        c->r[31] = l->copy_ret;
        c->r[5] = c->r[16];
        psx_call(c, l->copy_fn, pc);
        c->cycles += 19;
        c->r[16] = c->r[19];
        c->r[19] = 2u;
        c->r[2] = 1u;
        c->r[4] = psx_lw(c, c->r[16] + 0xCu, pc);
        c->r[3] = psx_lw(c, l->state - 4u, pc);
        c->r[2] <<= (c->r[4] & 31u);
        c->r[3] |= c->r[2];
        psx_sw(c, l->state - 4u, c->r[3], pc);
        int done = 0;
        while (!done) {
            c->cycles += 2;
            c->r[31] = l->open_ret;
            c->r[4] = sp + 0x10u;
            psx_call(c, l->open_fn, pc);
            c->cycles += 3;
            int opened = (c->r[2] != 0);
            psx_sw(c, sp + 0x30u, c->r[2], pc);
            if (opened) {
                c->cycles += 1;
                c->r[2] = 0;
                break;
            }
            c->cycles += 2;
            c->r[31] = l->step_ret_first;
            c->r[4] = 0;
            psx_call(c, l->step_fn, pc);
            c->cycles += 9;
            c->r[3] = psx_lw(c, c->r[16], pc);
            int blocked = ((int32_t)c->r[3] <= 0);
            psx_sw(c, l->state + 0x54u, c->r[2], pc);
            if (!blocked) {
                c->cycles += 3;
                c->r[31] = l->report_ret_block;
                c->r[4] = l->text_block;
                psx_call(c, l->report_fn, pc);
                c->cycles += 2;
            } else {
                c->cycles += 12;
                c->r[4] = l->name;
                psx_sw(c, c->r[16], c->r[19], pc);
                psx_sw(c, c->r[16] + 4u, 0, pc);
                psx_sw(c, c->r[16] + 8u, 0, pc);
                c->r[31] = l->claim_ret;
                psx_sw(c, l->state + 0xCu, c->r[18], pc);
                psx_call(c, l->claim_fn, pc);
            }
            c->cycles += 8;
            c->r[2] = psx_lw(c, c->r[16], pc);
            int skip = 0;
            if (c->r[2] == 0) {
                c->cycles += 8;
                c->r[2] = psx_lw(c, c->r[16] + 8u, pc);
                if (c->r[2] == 0) skip = 1;
            }
            if (!skip) {
                c->cycles += 18;
                c->r[2] = psx_lw(c, c->r[16], pc);
                c->r[2] = psx_lw(c, c->r[16] + 4u, pc);
                c->r[2] = psx_lw(c, c->r[16] + 8u, pc);
                if (c->r[2] == 0) {
                    c->cycles += 2;
                    c->r[3] = c->r[16] + 8u;
                    for (;;) {
                        c->cycles += 8;
                        c->r[2] = psx_lw(c, c->r[3], pc);
                        if (c->r[2] != 0) break;
                        PSX_LOOP(c, pc + 0x130u);
                    }
                }
                c->cycles += 11;
                c->r[2] = psx_lw(c, l->state + 0x4Cu, pc);
                psx_sw(c, c->r[16] + 8u, 0, pc);
                psx_sw(c, sp + 0x30u, c->r[2], pc);
            }
            c->cycles += 8;
            c->r[4] = psx_lw(c, l->state + 0x54u, pc);
            c->r[31] = l->step_ret_again;
            psx_call(c, l->step_fn, pc);
            c->cycles += 8;
            c->r[3] = psx_lw(c, sp + 0x30u, pc);
            c->r[2] = 3u;
            if (c->r[3] == c->r[2]) {
                PSX_LOOP(c, pc + 0x164u);
                continue;
            }
            c->cycles += 2;
            if (c->r[3] == c->r[19]) {
                c->cycles += 4;
                c->r[17] += 1u;
                c->r[2] = ((int32_t)c->r[17] < 4) ? 1u : 0u;
                if (c->r[2] != 0) {
                    PSX_LOOP(c, pc + 0x17Cu);
                    continue;
                }
            }
            c->cycles += 2;
            int nonzero = (c->r[3] != 0);
            c->r[2] = 5u;
            if (!nonzero) {
                c->cycles += 2;
                psx_sw(c, sp + 0x30u, c->r[2], pc);
            }
            c->cycles += 7;
            c->r[2] = psx_lw(c, sp + 0x30u, pc);
            done = 1;
        }
    }
    c->cycles += 27;
    c->r[31] = psx_lw(c, sp + 0x48u, pc);
    c->r[19] = psx_lw(c, sp + 0x44u, pc);
    c->r[18] = psx_lw(c, sp + 0x40u, pc);
    c->r[17] = psx_lw(c, sp + 0x3Cu, pc);
    c->r[16] = psx_lw(c, sp + 0x38u, pc);
    c->r[29] = sp + 0x50u;
}

void psx_libetc_code_step(psx_cpu *c, uint32_t pc, const psx_libetc_codestep_layout *l) {
    c->cycles += 16;
    uint32_t sp = c->r[29] - 0x20u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x10u, c->r[16], pc);
    c->r[16] = c->r[4];
    psx_sw(c, sp + 0x18u, c->r[31], pc);
    psx_sw(c, sp + 0x14u, c->r[17], pc);
    c->r[3] = psx_lw(c, c->r[16], pc);
    int is0 = (c->r[3] == 0);
    c->r[2] = 10u;
    if (is0) {
        c->cycles += 8;
        psx_sw(c, l->kept, 0, pc);
        psx_sw(c, l->counter, 0, pc);
        psx_sw(c, c->r[16], c->r[2], pc);
    } else {
        c->cycles += 2;
        int negative = ((int32_t)c->r[3] < 0);
        c->r[17] = 10u;
        if (negative) {
            c->cycles += 1;
            c->r[2] = 0;
            goto out;
        }
        c->cycles += 2;
        int is10 = (c->r[3] == c->r[17]);
        c->r[2] = 11u;
        if (!is10) {
            c->cycles += 2;
            int is11 = (c->r[3] == c->r[2]);
            c->r[2] = 0;
            if (!is11) {
                c->cycles += 2;
                goto out;
            }
            c->cycles += 2;
            c->r[31] = l->probe_ret;
            psx_call(c, l->probe_fn, pc);
            c->cycles += 2;
            int probe_zero = (c->r[2] == 0);
            c->r[2] = 0;
            if (probe_zero) goto out;
            c->cycles += 2;
            c->r[31] = l->next_ret;
            psx_call(c, l->next_fn, pc);
            c->cycles += 7;
            c->r[3] = c->r[2];
            psx_sw(c, l->kept, c->r[2], pc);
            c->r[2] = ((int32_t)c->r[3] < 3) ? 1u : 0u;
            if (c->r[2] == 0) {
                c->cycles += 3;
                c->r[2] = 4u;
                if (c->r[3] == c->r[2]) {
                    c->cycles += 2;
                    c->r[31] = l->finish_ret4;
                    c->r[4] = 4u;
                    psx_call(c, l->finish_fn, pc);
                    c->cycles += 6;
                    psx_sw(c, l->result, c->r[2], pc);
                    c->r[2] = 1u;
                    goto out;
                }
                goto clear_finish;
            }
            c->cycles += 2;
            if ((int32_t)c->r[3] > 0) goto counted;
            c->cycles += 2;
            int ans_zero = (c->r[3] == 0);
            c->r[2] = 1u;
            if (ans_zero) goto zero_case;
            c->cycles += 2;
            goto clear_finish;
        counted:
            c->cycles += 14;
            c->r[2] = psx_lw(c, l->counter, pc);
            c->r[2] += 1u;
            psx_sw(c, l->counter, c->r[2], pc);
            c->r[2] = ((int32_t)c->r[2] < 5) ? 1u : 0u;
            if (c->r[2] == 0) goto clear_finish;
            c->cycles += 3;
            psx_sw(c, c->r[16], c->r[17], pc);
            c->cycles += 1;
            c->r[2] = 0;
            goto out;
        zero_case:
            c->cycles += 17;
            c->r[4] = psx_lw(c, l->field, pc);
            c->r[3] = psx_lw(c, l->mask, pc);
            c->r[2] <<= (c->r[4] & 31u);
            c->r[3] &= c->r[2];
            int bit_set = (c->r[3] != 0);
            c->r[2] = 4u;
            if (!bit_set) {
                c->cycles += 3;
                psx_sw(c, l->kept, c->r[2], pc);
            }
            c->cycles += 8;
            c->r[4] = psx_lw(c, l->kept, pc);
            c->r[31] = l->finish_ret_kept;
            psx_call(c, l->finish_fn, pc);
            c->cycles += 6;
            c->r[4] = c->r[2];
            c->r[2] = 1u;
            psx_sw(c, l->result, c->r[4], pc);
            goto out;
        clear_finish:
            c->cycles += 28;
            c->r[2] = 1u;
            c->r[3] = psx_lw(c, l->field, pc);
            c->r[4] = psx_lw(c, l->kept, pc);
            c->r[2] <<= (c->r[3] & 31u);
            c->r[3] = psx_lw(c, l->mask, pc);
            c->r[2] = ~c->r[2];
            c->r[3] &= c->r[2];
            psx_sw(c, l->mask, c->r[3], pc);
            c->r[31] = l->finish_ret_clear;
            psx_call(c, l->finish_fn, pc);
            c->cycles += 5;
            c->r[3] = c->r[2];
            c->r[2] = 1u;
            psx_sw(c, l->result, c->r[3], pc);
            goto out;
        }
    }
    c->cycles += 2;
    c->r[31] = l->mid_ret;
    psx_call(c, l->mid_fn, pc);
    c->cycles += 8;
    c->r[4] = psx_lw(c, l->field, pc);
    c->r[31] = l->step_ret;
    psx_call(c, l->step_fn, pc);
    c->cycles += 10;
    c->r[2] = psx_lw(c, c->r[16], pc);
    c->r[2] += 1u;
    psx_sw(c, c->r[16], c->r[2], pc);
    c->cycles += 1;
    c->r[2] = 0;
out:
    c->cycles += 17;
    c->r[31] = psx_lw(c, sp + 0x18u, pc);
    c->r[17] = psx_lw(c, sp + 0x14u, pc);
    c->r[16] = psx_lw(c, sp + 0x10u, pc);
    c->r[29] = sp + 0x20u;
}

void psx_libetc_state_drive(psx_cpu *c, uint32_t pc, const psx_libetc_statedrive_layout *l) {
    c->cycles += 26;
    uint32_t sp = c->r[29] - 0x50u;
    c->r[29] = sp;
    psx_sw(c, sp + 0x44u, c->r[19], pc);
    c->r[19] = c->r[4];
    psx_sw(c, sp + 0x38u, c->r[16], pc);
    c->r[16] = c->r[5];
    psx_sw(c, sp + 0x48u, c->r[20], pc);
    c->r[20] = c->r[6];
    psx_sw(c, sp + 0x40u, c->r[18], pc);
    c->r[18] = l->state;
    psx_sw(c, sp + 0x4Cu, c->r[31], pc);
    psx_sw(c, sp + 0x3Cu, c->r[17], pc);
    c->r[2] = psx_lw(c, c->r[18], pc);
    int taken = (c->r[2] == 0);
    c->r[17] = 0;
    if (!taken) {
        c->cycles += 3;
        c->r[31] = l->report_ret_busy;
        c->r[4] = l->text_busy;
        psx_call(c, l->report_fn, pc);
        c->cycles += 2;
        c->r[2] = 0xFFFFFFFFu;
        goto out;
    }
    c->cycles += 3;
    c->r[4] = c->r[19];
    c->r[31] = l->format_ret;
    c->r[5] = sp + 0x10u;
    psx_call(c, l->format_fn, pc);
    c->cycles += 3;
    c->r[4] = sp + 0x10u;
    c->r[31] = l->copy_ret;
    c->r[5] = c->r[16];
    psx_call(c, l->copy_fn, pc);
    c->cycles += 20;
    c->r[4] = sp + 0x10u;
    c->r[5] = 1u;
    c->r[2] = 1u;
    c->r[6] = psx_lw(c, c->r[18] + 0xCu, pc);
    c->r[3] = psx_lw(c, l->state - 4u, pc);
    c->r[2] <<= (c->r[6] & 31u);
    c->r[3] |= c->r[2];
    c->r[31] = l->open_ret_first;
    psx_sw(c, l->state - 4u, c->r[3], pc);
    psx_call(c, l->open_fn, pc);
    c->cycles += 2;
    int first_signed = ((int32_t)c->r[2] < 0);
    c->r[20] <<= 16;
    if (!first_signed) {
        c->cycles += 2;
        c->r[31] = l->close_ret_first;
        c->r[4] = c->r[2];
        psx_call(c, l->close_fn, pc);
        c->cycles += 2;
        c->r[2] = 6u;
        goto out;
    }
    c->cycles += 2;
    c->r[16] = c->r[18];
    c->r[18] = 2u;
fa14:
    c->cycles += 1;
    c->r[4] = sp + 0x10u;
fa18:
    c->cycles += 2;
    c->r[31] = l->open_ret_loop;
    c->r[5] = c->r[20] | 0x200u;
    psx_call(c, l->open_fn, pc);
    c->cycles += 2;
    if ((int32_t)c->r[2] >= 0) {
        c->cycles += 2;
        c->r[31] = l->close_ret_loop;
        c->r[4] = c->r[2];
        psx_call(c, l->close_fn, pc);
        c->cycles += 1;
        c->r[2] = 0;
        goto out;
    }
    c->cycles += 2;
    c->r[31] = l->step_ret_first;
    c->r[4] = 0;
    psx_call(c, l->step_fn, pc);
    c->cycles += 9;
    c->r[3] = psx_lw(c, c->r[16], pc);
    int blocked2 = ((int32_t)c->r[3] <= 0);
    psx_sw(c, l->state + 0x54u, c->r[2], pc);
    if (!blocked2) {
        c->cycles += 3;
        c->r[31] = l->report_ret_block;
        c->r[4] = l->text_block;
        psx_call(c, l->report_fn, pc);
        c->cycles += 2;
    } else {
        c->cycles += 12;
        c->r[4] = l->name;
        psx_sw(c, c->r[16], c->r[18], pc);
        psx_sw(c, c->r[16] + 4u, 0, pc);
        psx_sw(c, c->r[16] + 8u, 0, pc);
        c->r[31] = l->claim_ret;
        psx_sw(c, l->state + 0xCu, c->r[19], pc);
        psx_call(c, l->claim_fn, pc);
    }
    c->cycles += 8;
    c->r[2] = psx_lw(c, c->r[16], pc);
    int skip2 = 0;
    if (c->r[2] == 0) {
        c->cycles += 8;
        c->r[2] = psx_lw(c, c->r[16] + 8u, pc);
        if (c->r[2] == 0) skip2 = 1;
    }
    if (!skip2) {
        c->cycles += 18;
        c->r[2] = psx_lw(c, c->r[16], pc);
        c->r[2] = psx_lw(c, c->r[16] + 4u, pc);
        c->r[2] = psx_lw(c, c->r[16] + 8u, pc);
        if (c->r[2] == 0) {
            c->cycles += 2;
            c->r[3] = c->r[16] + 8u;
            for (;;) {
                c->cycles += 8;
                c->r[2] = psx_lw(c, c->r[3], pc);
                if (c->r[2] != 0) break;
                PSX_LOOP(c, pc + 0x168u);
            }
        }
        c->cycles += 11;
        c->r[2] = psx_lw(c, l->state + 0x4Cu, pc);
        psx_sw(c, c->r[16] + 8u, 0, pc);
        psx_sw(c, sp + 0x30u, c->r[2], pc);
    }
    c->cycles += 8;
    c->r[4] = psx_lw(c, l->state + 0x54u, pc);
    c->r[31] = l->step_ret_again;
    psx_call(c, l->step_fn, pc);
    c->cycles += 8;
    c->r[3] = psx_lw(c, sp + 0x30u, pc);
    int word_zero = (c->r[3] == 0);
    c->r[2] = 3u;
    if (word_zero) {
        PSX_LOOP(c, pc + 0x19Cu);
        c->cycles += 2;
        c->r[2] = 7u;
        goto out;
    }
    c->cycles += 2;
    int word3 = (c->r[3] == c->r[2]);
    c->r[4] = sp + 0x10u;
    if (word3) {
        PSX_LOOP(c, pc + 0x1A4u);
        goto fa18;
    }
    c->cycles += 2;
    if (c->r[3] == c->r[18]) {
        c->cycles += 4;
        c->r[17] += 1u;
        c->r[2] = ((int32_t)c->r[17] < 4) ? 1u : 0u;
        if (c->r[2] != 0) {
            PSX_LOOP(c, pc + 0x1BCu);
            goto fa14;
        }
    }
    c->cycles += 2;
    int word_nonzero = (c->r[3] != 0);
    c->r[2] = 5u;
    if (!word_nonzero) {
        c->cycles += 2;
        psx_sw(c, sp + 0x30u, c->r[2], pc);
    }
    c->cycles += 7;
    c->r[2] = psx_lw(c, sp + 0x30u, pc);
out:
    c->cycles += 32;
    c->r[31] = psx_lw(c, sp + 0x4Cu, pc);
    c->r[20] = psx_lw(c, sp + 0x48u, pc);
    c->r[19] = psx_lw(c, sp + 0x44u, pc);
    c->r[18] = psx_lw(c, sp + 0x40u, pc);
    c->r[17] = psx_lw(c, sp + 0x3Cu, pc);
    c->r[16] = psx_lw(c, sp + 0x38u, pc);
    c->r[29] = sp + 0x50u;
}

void psx_libetc_call_abs12(psx_cpu *c, uint32_t pc, const psx_libetc_abs_layout *l) {
    c->cycles += 4;
    uint32_t sp = call_frame_open(c, pc);
    int negative = (int32_t)c->r[4] < 0;
    if (!negative) {
        c->cycles += 2;
        c->r[31] = l->ret_pos;
        c->r[4] &= 0x0FFFu;
        psx_call(c, l->callee, pc);
        c->cycles += 2;
    } else {
        c->cycles += 3;
        c->r[4] = (0u - c->r[4]) & 0x0FFFu;
        c->r[31] = l->ret_neg;
        psx_call(c, l->callee, pc);
        c->cycles += 1;
        c->r[2] = 0u - c->r[2];
    }
    c->cycles += 8;
    call_frame_close(c, pc, sp);
}
