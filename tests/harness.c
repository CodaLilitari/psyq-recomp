/* Test harness: run recompiled functions from a fixed start state and print what they leave.
 *
 *     harness IMAGE BASE REGS WINDOW_START WINDOW_LENGTH ENTRY...
 *
 * REGS is a file of 32 hexadecimal words. For each ENTRY the RAM is cleared, IMAGE loaded at
 * BASE, the registers set, and the function run; then one line "entry stop pc", one line of
 * r0..r31 hi lo, and one line of the RAM window in hex. tests/test_emit.py compares these with
 * tests/mips_ref.py. HARNESS_PAD sets the buttons held on the pad in slot 1 (tests/test_runtime.py);
 * HARNESS_SOUND names a file that receives the SPU mix as raw 44.1 kHz stereo sample pairs.
 * HARNESS_DISC names a raw 2352-byte-sector disc image for the CD controller.
 * HARNESS_CARD / HARNESS_CARD2 name memory card images for slots 1 and 2 (created formatted if missing).
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "cdda.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];
extern const unsigned recomp_overlay_count;

/* ---- the fiber tests' little kernel (tests/test_runtime.py) --------------------------------------
 * Guest code calls the natives below through emitter overrides, as a game with its own process
 * kernel does through its config. The dispatcher runs each guest process on its own psx_fiber,
 * round-robin; the guest "sleep" yields back to it. The one psx_cpu is swapped whole at each
 * switch, the way a real kernel's register save and restore appears to the runtime; virtual time
 * only ever moves forward. */
enum { FIBER_MAX_PROCS = 4, FIBER_MAIN = -1 };
typedef struct fiber_proc {
    psx_fiber *fiber;
    psx_cpu saved;
    uint32_t entry;
    int done;
} fiber_proc;

static fiber_proc fiber_procs[FIBER_MAX_PROCS];
static psx_cpu fiber_main_saved;
static psx_cpu *fiber_cpu;
static int fiber_current = FIBER_MAIN;   /* a process index, or FIBER_MAIN in the dispatcher */
static uint64_t fiber_cycles;        /* the highest virtual time any process has reached */

static void fiber_save(fiber_proc *proc) {
    proc->saved = *fiber_cpu;
    if (fiber_cpu->cycles > fiber_cycles) fiber_cycles = fiber_cpu->cycles;
}

static void fiber_load(const fiber_proc *proc) {
    *fiber_cpu = proc->saved;
    if (fiber_cpu->cycles < fiber_cycles) fiber_cpu->cycles = fiber_cycles;
}

static void fiber_proc_entry(void *arg) {
    fiber_proc *proc = arg;
    psx_call(fiber_cpu, proc->entry, 0);
    fiber_save(proc);
    proc->done = 1;
    *fiber_cpu = fiber_main_saved;   /* the dispatcher resumes with its own registers */
    if (fiber_cpu->cycles < fiber_cycles) fiber_cpu->cycles = fiber_cycles;
    fiber_current = FIBER_MAIN;
}

void harness_fiber_yield(psx_cpu *c) {
    if (fiber_current == FIBER_MAIN) return;   /* a sleep outside a process does nothing */
    fiber_save(&fiber_procs[fiber_current]);
    *c = fiber_main_saved;
    if (c->cycles < fiber_cycles) c->cycles = fiber_cycles;
    fiber_current = FIBER_MAIN;
    psx_fiber_switch(psx_fiber_main());
    /* resumed by the dispatcher, which has loaded this process's saved cpu back */
}

void harness_fiber_dispatch(psx_cpu *c) {
    fiber_cpu = c;
    fiber_main_saved = *c;
    fiber_cycles = c->cycles;
    unsigned count = 0;
    for (unsigned i = 0; i < FIBER_MAX_PROCS && c->r[4 + i]; i++) {
        fiber_proc *proc = &fiber_procs[count++];
        proc->entry = c->r[4 + i];
        proc->saved = *c;
        proc->saved.r[29] = proc->saved.r[30] = 0x801FE000u - i * 0x1000u;   /* its own guest stack */
        proc->saved.r[31] = 0;
        proc->done = 0;
        proc->fiber = psx_fiber_create(fiber_proc_entry, proc);
    }
    int remaining = (int)count;
    while (remaining > 0) {
        for (unsigned i = 0; i < count; i++) {
            fiber_proc *proc = &fiber_procs[i];
            if (proc->done) continue;
            fiber_main_saved = *c;
            fiber_load(proc);
            fiber_current = (int)i;
            psx_fiber_switch(proc->fiber);
            if (proc->done) remaining--;
        }
    }
    for (unsigned i = 0; i < count; i++) psx_fiber_destroy(fiber_procs[i].fiber);
    fiber_current = FIBER_MAIN;
}

/* ---- the libetc test's VSync (tests/test_runtime.py) ---------------------------------------------
 * A native override in a game's shape: the guest's "vsync" entry is harness_vsync through an
 * emitter override, and the layout points at the test's RAM window: counter, last_counter and
 * last_timer at DATA+0/4/8, the two register-address words at DATA+0x60/0x64. */
void harness_vsync(psx_cpu *c) {
    static const psx_libetc_vsync_layout layout = {
        0x80100000u, 0x80100004u, 0x80100008u, 0x80100060u, 0x80100064u,
    };
    psx_libetc_vsync(c, 0, &layout);
}
void harness_etc_swap_halfword(psx_cpu *c) {
    static const psx_libetc_swap_layout layout = {0x80100068u};
    psx_libetc_swap_halfword(c, 0, &layout);
}
void harness_etc_get_halfword(psx_cpu *c) {
    static const psx_libetc_halfword_layout layout = {0x8010006Cu};
    psx_libetc_get_halfword(c, 0, &layout);
}
void harness_etc_timer_mark(psx_cpu *c) {
    static const psx_libetc_timer_mark_layout layout = {0x80100070u, 0x80100074u};
    psx_libetc_store_timer_mark(c, 0, &layout);
}
void harness_etc_check_state(psx_cpu *c) { psx_libetc_check_state(c, 0); }
void harness_etc_control20(psx_cpu *c) {
    static const psx_libetc_control_layout layout = {0x8010007Cu};
    psx_libetc_control_bits20(c, 0, &layout);
}
void harness_etc_control22(psx_cpu *c) {
    static const psx_libetc_control_layout layout = {0x8010007Cu};
    psx_libetc_control_bits22(c, 0, &layout);
}
void harness_etc_timer_elapsed(psx_cpu *c) {
    static const psx_libetc_timer_mark_layout layout = {0x80100070u, 0x801000A0u};
    psx_libetc_timer_elapsed(c, 0, &layout);
}
void harness_etc_table_half(psx_cpu *c) {
    static const psx_libetc_table_half_layout layout = {0x80100068u, 0x8010006Cu};
    psx_libetc_table_store_half(c, 0, &layout);
}
void harness_etc_store_changed(psx_cpu *c) {
    static const psx_libetc_changed_layout layout = {0x80100100u};
    psx_libetc_store_changed(c, 0, &layout);
}
void harness_etc_clear_words(psx_cpu *c) { psx_libetc_clear_words(c, 0); }
void harness_etc_state_tick(psx_cpu *c) {
    static const psx_libetc_tick_layout layout = {0x80100068u};
    psx_libetc_state_tick(c, 0, &layout);
}
void harness_etc_adjust_value(psx_cpu *c) {
    static const psx_libetc_adjust_layout layout = {0x80100080u};
    psx_libetc_adjust_value(c, 0, &layout);
}
void harness_etc_busy_delay(psx_cpu *c) { psx_libetc_busy_delay(c, 0); }
/* The one-call wrappers run a guest callee, so their layouts take
 * the callee the test leaves in the word at DATA+0x50. */
static psx_libetc_call_layout etc_call_layout(psx_cpu *c) {
    psx_libetc_call_layout layout = {0, 0x0BADF00Du, 0, 0, 0};
    layout.callee = psx_lw(c, 0x80100050u, 0);
    return layout;
}
void harness_etc_call_plain(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    psx_libetc_call_plain(c, 0, &layout);
}
void harness_etc_call_shifted(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.a0_value = 4;
    psx_libetc_call_shifted(c, 0, &layout);
}
void harness_etc_call_fixed(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.a0_value = 0xF0000003u;
    layout.a1_value = 0x20u;
    psx_libetc_call_fixed(c, 0, &layout);
}
void harness_etc_call_store_pair(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.word = 0x80100060u;
    psx_libetc_call_store_pair(c, 0, &layout);
}
void harness_etc_call_invert_word(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.word = 0x80100068u;
    psx_libetc_call_invert_word(c, 0, &layout);
}
void harness_etc_call_arg2_bool(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.a2_value = 12u;
    psx_libetc_call_arg2_bool(c, 0, &layout);
}
void harness_etc_call_table(psx_cpu *c) {
    static const psx_libetc_table_call_layout layout = {0x80100070u, 8u, 0x0BADF00Du, 0};
    psx_libetc_call_table(c, 0, &layout);
}
void harness_etc_call_table_shifted(psx_cpu *c) {
    static const psx_libetc_table_call_layout layout = {0x80100070u, 0x14u, 0x0BADF00Du, 4u};
    psx_libetc_call_table_shifted(c, 0, &layout);
}
void harness_etc_swap_word(psx_cpu *c) {
    static const psx_libetc_word_layout layout = {0x80100078u};
    psx_libetc_swap_word(c, 0, &layout);
}
void harness_etc_get_word(psx_cpu *c) {
    static const psx_libetc_word_layout layout = {0x8010007Cu};
    psx_libetc_get_word(c, 0, &layout);
}
void harness_etc_call_zero_pair(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.word = 0x80100188u;
    layout.word2 = 0x8010018Cu;
    psx_libetc_call_zero_pair(c, 0, &layout);
}
void harness_etc_mask_set(psx_cpu *c) {
    static const psx_libetc_mask_layout layout = {0x80100160u, 0x80100170u};
    psx_libetc_mask_set(c, 0, &layout);
}
void harness_etc_mask_clear(psx_cpu *c) {
    static const psx_libetc_mask_layout layout = {0x80100160u, 0x80100170u};
    psx_libetc_mask_clear(c, 0, &layout);
}
/* The three-call sequences take their callees from DATA+0x50/54/58. */
static psx_libetc_call3_layout etc_call3_layout(psx_cpu *c) {
    psx_libetc_call3_layout layout = {0};
    layout.first = psx_lw(c, 0x80100050u, 0);
    layout.second = psx_lw(c, 0x80100054u, 0);
    layout.third = psx_lw(c, 0x80100058u, 0);
    layout.ret1 = 0xA1u;
    layout.ret2 = 0xA2u;
    layout.ret3 = 0xA3u;
    return layout;
}
void harness_etc_call3_zero(psx_cpu *c) {
    psx_libetc_call3_layout layout = etc_call3_layout(c);
    psx_libetc_call3_zero(c, 0, &layout);
}
void harness_etc_call3_args(psx_cpu *c) {
    psx_libetc_call3_layout layout = etc_call3_layout(c);
    layout.a0_value = 1u;
    layout.word = 0x80100130u;
    psx_libetc_call3_args(c, 0, &layout);
}
void harness_etc_call3_clear(psx_cpu *c) {
    psx_libetc_call3_layout layout = etc_call3_layout(c);
    layout.word = 0x80100068u;
    psx_libetc_call3_clear(c, 0, &layout);
}
void harness_etc_tail_call_loaded(psx_cpu *c) {
    psx_libetc_call_layout layout = etc_call_layout(c);
    layout.word = 0x80100078u;
    psx_libetc_tail_call_loaded(c, 0, &layout);
}
void harness_etc_adjust_range(psx_cpu *c) {
    psx_libetc_range_layout layout;
    layout.callee = psx_lw(c, 0x80100050u, 0);
    layout.ret = 0x0BADF00Du;
    layout.half_addr = 0x80100130u;
    layout.shift_word = 0x80100134u;
    layout.base = 0x1010u;
    layout.span = 0x7EFE8u;
    psx_libetc_adjust_range(c, 0, &layout);
}
void harness_etc_flag_pair(psx_cpu *c) {
    static const psx_libetc_flag_layout layout = {0x80100140u};
    psx_libetc_flag_pair(c, 0, &layout);
}
void harness_etc_wait_call2(psx_cpu *c) {
    psx_libetc_wait_layout layout;
    layout.wait_word = 0x80100160u;
    layout.first = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xE1u;
    layout.second = psx_lw(c, 0x80100054u, 0);
    layout.ret2 = 0xE2u;
    layout.a0_value = 7u;
    psx_libetc_wait_call2(c, 0, &layout);
}
void harness_etc_flush_word(psx_cpu *c) {
    psx_libetc_flush_layout layout;
    layout.word = 0x80100164u;
    layout.callee = psx_lw(c, 0x80100050u, 0);
    layout.ret = 0xE3u;
    psx_libetc_flush_word(c, 0, &layout);
}
void harness_etc_clamp_call(psx_cpu *c) {
    psx_libetc_clamp_layout layout;
    layout.callee = psx_lw(c, 0x80100050u, 0);
    layout.ret = 0xE1u;
    layout.flag_word = 0x80100170u;
    layout.clear_word = 0x80100174u;
    layout.limit = 0x7EFF0u;
    psx_libetc_clamp_call(c, 0, &layout);
}
void harness_etc_clear_half_delay(psx_cpu *c) {
    static const psx_libetc_flag_layout layout = {0x80100178u};
    psx_libetc_clear_half_delay(c, 0, &layout);
}
void harness_etc_reset_chain(psx_cpu *c) {
    psx_libetc_chain3_layout layout;
    layout.first = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xE1u;
    layout.block = 0x80100190u;
    layout.second = psx_lw(c, 0x80100054u, 0);
    layout.ret2 = 0xE2u;
    layout.third = psx_lw(c, 0x80100058u, 0);
    layout.ret3 = 0xE3u;
    layout.a0_value = 7u;
    layout.a1_value = 0x80100130u;
    psx_libetc_reset_chain(c, 0, &layout);
}
void harness_etc_format_code(psx_cpu *c) {
    static const psx_libetc_format_layout layout = {0x801001C0u};
    psx_libetc_format_code(c, 0, &layout);
}
void harness_etc_map_code(psx_cpu *c) { psx_libetc_map_code(c, 0); }
void harness_etc_move_bytes(psx_cpu *c) { psx_libetc_move_bytes(c, 0); }
void harness_etc_triple_call(psx_cpu *c) {
    psx_libetc_triple_layout layout;
    layout.callee = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xE1u;
    layout.ret2 = 0xE2u;
    layout.ret3 = 0xE3u;
    layout.half_addr = 0x80100130u;
    layout.shift_word = 0x80100134u;
    psx_libetc_triple_call(c, 0, &layout);
}
void harness_etc_claim_state(psx_cpu *c) {
    psx_libetc_claim_layout layout;
    layout.block = 0x80100170u;
    layout.busy_fn = psx_lw(c, 0x80100040u, 0);
    layout.busy_arg = 0x80100130u;
    layout.busy_ret = 0xE1u;
    layout.claim_fn = psx_lw(c, 0x80100050u, 0);
    layout.claim_arg = 0x80100134u;
    layout.claim_ret = 0xE2u;
    layout.mark = 2u;
    psx_libetc_claim_state(c, 0, &layout);
}
void harness_etc_copy_fields(psx_cpu *c) {
    static const psx_libetc_fields_layout layout = {0x80100140u, 0x80100160u};
    psx_libetc_copy_fields(c, 0, &layout);
}
void harness_etc_block_init(psx_cpu *c) {
    psx_libetc_blockinit_layout layout;
    layout.block = 0x80100160u;
    layout.ptr_a = 0x80100040u;
    layout.ptr_b = 0x80100044u;
    layout.ptr_c = 0x80100048u;
    layout.clear_fn = psx_lw(c, 0x80100050u, 0);
    layout.clear_count = 0x41Au;
    layout.ret1 = 0xE1u;
    layout.ser_fn = psx_lw(c, 0x80100054u, 0);
    layout.ret2 = 0xE2u;
    layout.next = psx_lw(c, 0x80100058u, 0);
    psx_libetc_block_init(c, 0, &layout);
}
void harness_etc_block_open(psx_cpu *c) {
    psx_libetc_blockopen_layout layout;
    layout.block = 0x80100160u;
    layout.ser_fn = psx_lw(c, 0x80100054u, 0);
    layout.ret1 = 0xE3u;
    layout.ptr_b = 0x80100044u;
    layout.ptr_c = 0x80100048u;
    layout.sync_fn = psx_lw(c, 0x8010006Cu, 0);
    layout.ret2 = 0xE4u;
    psx_libetc_block_open(c, 0, &layout);
}
void harness_etc_block_start(psx_cpu *c) {
    psx_libetc_blockstart_layout layout;
    layout.block2 = 0x8010019Cu;
    layout.first_fn = psx_lw(c, 0x80100070u, 0);
    layout.ret0 = 0xE0u;
    layout.ser_fn = psx_lw(c, 0x80100054u, 0);
    layout.ser_ret = 0xE5u;
    layout.install_a = psx_lw(c, 0x80100050u, 0);
    layout.a_ret = 0xE6u;
    layout.table_word = 0x8010004Cu;
    layout.install_b = psx_lw(c, 0x80100058u, 0);
    layout.b_ret = 0xE7u;
    layout.stub_fn = psx_lw(c, 0x80100054u, 0);
    layout.stub_ret = 0xE8u;
    layout.sync_fn = psx_lw(c, 0x8010006Cu, 0);
    layout.sync_ret = 0xE9u;
    psx_libetc_block_start(c, 0, &layout);
}
void harness_etc_once_init(psx_cpu *c) {
    psx_libetc_once_layout layout;
    layout.guard_word = 0x80100170u;
    layout.enter_fn = psx_lw(c, 0x80100054u, 0);
    layout.enter_ret = 0xE1u;
    layout.reg_fn = psx_lw(c, 0x80100050u, 0);
    layout.reg_arg = 0x80100130u;
    layout.reg_ret = 0xE2u;
    layout.open_fn = psx_lw(c, 0x80100058u, 0);
    layout.open_a0 = 0xF0000009u;
    layout.open_a1 = 0x20u;
    layout.open_a2 = 0x2000u;
    layout.open_ret = 0xE3u;
    layout.keep_word = 0x80100174u;
    layout.use_fn = psx_lw(c, 0x80100060u, 0);
    layout.use_ret = 0xE4u;
    layout.exit_fn = psx_lw(c, 0x80100054u, 0);
    layout.exit_ret = 0xE5u;
    psx_libetc_once_init(c, 0, &layout);
}
void harness_etc_block_setup(psx_cpu *c) {
    psx_libetc_bsetup_layout layout;
    layout.block = 0x80100180u;
    layout.enter_fn = psx_lw(c, 0x80100054u, 0);
    layout.enter_ret = 0xE6u;
    layout.fn_a = 0xAAAAu;
    layout.fn_b = 0xBBBBu;
    layout.reg_fn = psx_lw(c, 0x80100050u, 0);
    layout.reg_ret = 0xE7u;
    layout.reg2_fn = psx_lw(c, 0x80100058u, 0);
    layout.reg2_ret = 0xE8u;
    layout.exit_fn = psx_lw(c, 0x80100054u, 0);
    layout.exit_ret = 0xE9u;
    psx_libetc_block_setup(c, 0, &layout);
}
void harness_etc_mode_call(psx_cpu *c) {
    psx_libetc_mode_layout layout;
    layout.mode_word = 0x80100170u;
    layout.main_fn = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xE1u;
    layout.ret2 = 0xE2u;
    layout.ret3 = 0xE3u;
    layout.alt_fn = psx_lw(c, 0x80100054u, 0);
    layout.alt_ret = 0xE4u;
    layout.half_addr = 0x80100130u;
    layout.shift_word = 0x80100134u;
    psx_libetc_mode_call(c, 0, &layout);
}
void harness_etc_poll_state(psx_cpu *c) {
    psx_libetc_poll_layout layout;
    layout.poll_fn = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xE1u;
    layout.mid_fn = psx_lw(c, 0x80100054u, 0);
    layout.mid_ret = 0xE2u;
    layout.ret2 = 0xE3u;
    layout.state = 0x80100160u;
    layout.out_pair = 0x801001B0u;
    layout.cb_ret = 0xE4u;
    psx_libetc_poll_state(c, 0, &layout);
}
void harness_etc_range_search(psx_cpu *c) {
    static const psx_libetc_ranges_layout layout = {0x80100170u, 0x80100134u};
    psx_libetc_range_search(c, 0, &layout);
}
void harness_gte_sine_quadrant(psx_cpu *c) {
    static const psx_libgte_sine_layout layout = {0x80180000u};
    psx_libgte_sine_quadrant(c, 0, &layout);
}
void harness_etc_block_close(psx_cpu *c) {
    psx_libetc_blockclose_layout layout;
    layout.block = 0x80100180u;
    layout.word_low = 0x80100128u;
    layout.word_mid = 0x8010012Cu;
    layout.word_high = 0x80100130u;
    layout.stub_a = psx_lw(c, 0x80100050u, 0);
    layout.ret_a = 0xE1u;
    layout.stub_b = psx_lw(c, 0x80100054u, 0);
    layout.ret_b = 0xE2u;
    psx_libetc_block_close(c, 0, &layout);
}
void harness_cd_wait_count(psx_cpu *c) {
    psx_libcd_waitcount_layout layout;
    layout.counter_word = 0x80100134u;
    layout.text = 0x8010016Cu;
    layout.report = psx_lw(c, 0x80100058u, 0);
    layout.report_ret = 0xE3u;
    layout.stub_a = psx_lw(c, 0x80100050u, 0);
    layout.ret_a = 0xE4u;
    layout.stub_b = psx_lw(c, 0x80100054u, 0);
    layout.ret_b = 0xE5u;
    psx_libcd_wait_count(c, 0, &layout);
}
void harness_gte_cosine_quadrant(psx_cpu *c) {
    static const psx_libgte_sine_layout layout = {0x80180000u};
    psx_libgte_cosine_quadrant(c, 0, &layout);
}
void harness_cd_indexed_swap(psx_cpu *c) {
    static const psx_libcd_swap_layout layout = {0x80100180u, 0x80100170u};
    psx_libcd_indexed_swap(c, 0, &layout);
}
void harness_gte_normalize_regs(psx_cpu *c) {
    static const psx_libgte_tables_layout layout = {0x80100300u, 0x80100400u};
    psx_libgte_normalize_regs(c, 0, &layout);
}
void harness_etc_check_patch(psx_cpu *c) {
    psx_libetc_patchcheck_layout layout;
    layout.saved_word = 0x801001C0u;
    layout.stub_a = psx_lw(c, 0x80100050u, 0);
    layout.ret_a = 0xE1u;
    layout.bios_vec = psx_lw(c, 0x80100058u, 0);
    layout.bios_no = 0x56u;
    layout.ret_b = 0xE2u;
    layout.check_words = 0x80100100u;
    layout.patch_words = 0x80100120u;
    layout.tail_a = psx_lw(c, 0x80100054u, 0);
    layout.tail_ret_a = 0xE3u;
    layout.tail_b = psx_lw(c, 0x8010005Cu, 0);
    layout.tail_ret_b = 0xE4u;
    psx_libetc_check_patch(c, 0, &layout);
}
void harness_cd_entry_search(psx_cpu *c) {
    psx_libcd_entrysearch_layout layout;
    layout.table = 0x80100100u;
    layout.match_fn = psx_lw(c, 0x80100050u, 0);
    layout.match_ret = 0xE1u;
    psx_libcd_entry_search(c, 0, &layout);
}
void harness_etc_state_confirm(psx_cpu *c) {
    psx_libetc_confirm_layout layout;
    layout.word_a = 0x80100140u;
    layout.word_b = 0x80100144u;
    layout.word_c = 0x80100148u;
    layout.callee = psx_lw(c, 0x80100054u, 0);
    layout.ret = 0xE2u;
    layout.retry_ret = 0xE3u;
    psx_libetc_state_confirm(c, 0, &layout);
}
void harness_cd_port_cycle(psx_cpu *c) {
    static const psx_libcd_portcycle_layout layout = {
        0x80100128u, 0x8010012Cu, 0x80100130u, 0x80100134u, 0x80100150u};
    psx_libcd_port_cycle(c, 0, &layout);
}
void harness_etc_drain_finish(psx_cpu *c) {
    psx_libetc_drain_layout layout;
    layout.gate_word = 0x80100100u;
    layout.delay_fn = psx_lw(c, 0x80100050u, 0);
    layout.delay_ret = 0xE1u;
    layout.base_word = 0x80100104u;
    layout.cb_word = 0x80100108u;
    layout.cb_ret = 0xE2u;
    layout.fallback_fn = psx_lw(c, 0x80100058u, 0);
    layout.fallback_ret = 0xE3u;
    psx_libetc_drain_finish(c, 0, &layout);
}
void harness_etc_plant_and_clear(psx_cpu *c) {
    psx_libetc_plantclear_layout layout;
    layout.saved_word = 0x80100128u;
    layout.stub_a = psx_lw(c, 0x80100050u, 0);
    layout.ret_a = 0xE1u;
    layout.bios_vec = psx_lw(c, 0x80100054u, 0);
    layout.bios_no = 0x57u;
    layout.ret_b = 0xE2u;
    layout.cell_a = 0x80100120u;
    layout.cell_b = 0x80100124u;
    layout.tail_fn = psx_lw(c, 0x80100058u, 0);
    layout.tail_ret = 0xE3u;
    psx_libetc_plant_and_clear(c, 0, &layout);
}
void harness_etc_table_clear(psx_cpu *c) {
    psx_libetc_tableclear_layout layout;
    layout.saved_word = 0x8010012Cu;
    layout.stub_a = psx_lw(c, 0x80100050u, 0);
    layout.ret_a = 0xE4u;
    layout.bios_vec = psx_lw(c, 0x80100054u, 0);
    layout.bios_no = 0x57u;
    layout.ret_b = 0xE5u;
    layout.tail_a = psx_lw(c, 0x80100058u, 0);
    layout.tail_ret_a = 0xE6u;
    layout.tail_b = psx_lw(c, 0x8010005Cu, 0);
    layout.tail_ret_b = 0xE7u;
    psx_libetc_table_clear(c, 0, &layout);
}
static void harness_init_sequence(psx_cpu *c, uint32_t final_cell, uint32_t final_ret) {
    psx_libetc_initseq_layout layout;
    layout.clear_fn = psx_lw(c, 0x80100040u, 0);
    layout.clear_ret = 0xE1u;
    layout.stub_a = psx_lw(c, 0x80100044u, 0);
    layout.ret_a = 0xE2u;
    layout.plant_fn = psx_lw(c, 0x80100048u, 0);
    layout.plant_ret = 0xE3u;
    layout.stub_b = psx_lw(c, 0x8010004Cu, 0);
    layout.ret_b = 0xE4u;
    layout.stub_c = psx_lw(c, 0x80100050u, 0);
    layout.ret_c = 0xE5u;
    layout.setup_fn = psx_lw(c, 0x80100054u, 0);
    layout.setup_ret = 0xE6u;
    layout.final_fn = psx_lw(c, final_cell, 0);
    layout.final_ret = final_ret;
    layout.done_word = 0x80100100u;
    psx_libetc_init_sequence(c, 0, &layout);
}
void harness_etc_init_seq_a(psx_cpu *c) { harness_init_sequence(c, 0x80100058u, 0xE7u); }
void harness_etc_init_seq_b(psx_cpu *c) { harness_init_sequence(c, 0x8010005Cu, 0xE8u); }
void harness_etc_entry_mode(psx_cpu *c) {
    static const psx_libetc_entrymode_layout layout = {0x80100100u};
    psx_libetc_entry_mode(c, 0, &layout);
}
void harness_etc_code_claim(psx_cpu *c) {
    psx_libetc_codeclaim_layout layout;
    layout.state = 0x80100180u;
    layout.mask_word = 0x8010017Cu;
    layout.format_fn = psx_lw(c, 0x80100040u, 0);
    layout.format_ret = 0xE1u;
    layout.mid_a = psx_lw(c, 0x80100044u, 0);
    layout.ret_a = 0xE2u;
    layout.mid_b = psx_lw(c, 0x80100048u, 0);
    layout.ret_b = 0xE3u;
    layout.mid_c = psx_lw(c, 0x8010004Cu, 0);
    layout.ret_c = 0xE4u;
    layout.map_fn = psx_lw(c, 0x80100050u, 0);
    layout.map_ret = 0xE5u;
    layout.busy_fn = psx_lw(c, 0x80100054u, 0);
    layout.busy_arg = 0xBEE5u;
    layout.busy_ret = 0xE6u;
    psx_libetc_code_claim(c, 0, &layout);
}
static void harness_marked_claim(psx_cpu *c, uint32_t mark, uint32_t name) {
    psx_libetc_markclaim_layout layout;
    layout.state = 0x80100100u;
    layout.mark = mark;
    layout.name = name;
    layout.claim_fn = psx_lw(c, 0x80100044u, 0);
    layout.claim_ret = 0xE2u;
    layout.busy_fn = psx_lw(c, 0x80100040u, 0);
    layout.busy_ret = 0xE1u;
    layout.text_neg = 0xA001u;
    layout.text_busy = 0xA002u;
    layout.text_a2 = 0xA003u;
    layout.text_a1 = 0xA004u;
    psx_libetc_marked_claim(c, 0, &layout);
}
void harness_etc_marked_claim_a(psx_cpu *c) { harness_marked_claim(c, 5u, 0xB005u); }
void harness_etc_marked_claim_b(psx_cpu *c) { harness_marked_claim(c, 6u, 0xB006u); }
void harness_etc_mode_bit(psx_cpu *c) {
    psx_libetc_modebit_layout layout;
    layout.base_word = 0x80100100u;
    layout.mode_word = 0x80100104u;
    layout.flag_word = 0x80100108u;
    layout.value_word = 0x8010010Cu;
    layout.check_fn = psx_lw(c, 0x80100040u, 0);
    layout.check_ret = 0xE1u;
    psx_libetc_mode_bit(c, 0, &layout);
}
void harness_etc_buffer_retry(psx_cpu *c) {
    psx_libetc_retry_layout layout;
    layout.state = 0x80100180u;
    layout.busy_fn = psx_lw(c, 0x80100044u, 0);
    layout.busy_arg = 0xBEE5u;
    layout.busy_ret = 0xE2u;
    layout.fn_a = psx_lw(c, 0x80100048u, 0);
    layout.ret_a = 0xE3u;
    layout.fn_b = psx_lw(c, 0x8010004Cu, 0);
    layout.ret_b = 0xE4u;
    layout.fn_c = psx_lw(c, 0x80100050u, 0);
    layout.ret_c = 0xE5u;
    layout.fn_d = psx_lw(c, 0x80100054u, 0);
    layout.ret_d = 0xE6u;
    psx_libetc_buffer_retry(c, 0, &layout);
}
void harness_cd_channel_kick(psx_cpu *c) {
    static const psx_libcd_kick_layout layout = {{
        0x80100100u, 0x80100104u, 0x80100108u, 0x8010010Cu,
        0x80100110u, 0x80100114u, 0x80100118u, 0x8010011Cu}};
    psx_libcd_channel_kick(c, 0, &layout);
}
void harness_cd_handler_body(psx_cpu *c) {
    psx_libcd_handler_layout layout;
    layout.port0_word = 0x80100100u;
    layout.state = 0x80100140u;
    layout.status_fn = psx_lw(c, 0x80100040u, 0);
    layout.status_ret = 0xE1u;
    layout.cb_a_word = 0x80100144u;
    layout.cb_a_arg2 = 0xAAAAu;
    layout.cb_a_ret = 0xE2u;
    layout.cb_b_word = 0x80100148u;
    layout.cb_b_arg2 = 0xBBBBu;
    layout.cb_b_ret = 0xE3u;
    psx_libcd_handler_body(c, 0, &layout);
}
void harness_cd_channel_kick_wait(psx_cpu *c) {
    static const psx_libcd_kick_layout layout = {{
        0x80100100u, 0x80100104u, 0x80100108u, 0x8010010Cu,
        0x80100110u, 0x80100114u, 0x80100118u, 0x8010011Cu}};
    psx_libcd_channel_kick_wait(c, 0, &layout);
}
void harness_cd_volume_tail(psx_cpu *c) {
    static const psx_libcd_voltail_layout layout = {
        0x80100100u, 0x80100104u, 0x80100108u, 0x8010010Cu, 0x80100110u};
    psx_libcd_volume_tail(c, 0, &layout);
}
void harness_etc_state_reset(psx_cpu *c) {
    psx_libetc_reset_layout layout;
    layout.first_fn = psx_lw(c, 0x80100040u, 0);
    layout.first_ret = 0xE1u;
    layout.second_fn = psx_lw(c, 0x80100044u, 0);
    layout.second_ret = 0xE2u;
    layout.once_fn = psx_lw(c, 0x80100048u, 0);
    layout.once_ret = 0xE3u;
    layout.base = 0x80100080u;
    layout.keep_word = 0x801001E0u;
    layout.call_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.call_ret = 0xE4u;
    psx_libetc_state_reset(c, 0, &layout);
}
void harness_cd_double_read(psx_cpu *c) {
    psx_libcd_dread_layout layout;
    layout.read_fn = psx_lw(c, 0x80100040u, 0);
    layout.read_ret1 = 0xE1u;
    layout.read_ret2 = 0xE3u;
    layout.wait_fn = psx_lw(c, 0x80100044u, 0);
    layout.wait_ret1 = 0xE2u;
    layout.wait_ret2 = 0xE4u;
    layout.dest = 0x80100140u;
    psx_libcd_double_read(c, 0, &layout);
}
static void harness_slot_state(psx_cpu *c, uint32_t clear_word, uint32_t name_open) {
    psx_libetc_slotstate_layout layout;
    layout.state = 0x80100100u;
    layout.slot_word = 0x8010010Cu;
    layout.clear_word = clear_word;
    layout.name_init = 0xB000u;
    layout.name_open = name_open;
    layout.claim_fn = psx_lw(c, 0x80100040u, 0);
    layout.claim_ret_init = 0xE1u;
    layout.claim_ret_open = 0xE3u;
    layout.open_fn = psx_lw(c, 0x80100044u, 0);
    layout.open_ret = 0xE2u;
    layout.close_fn = psx_lw(c, 0x80100048u, 0);
    layout.close_ret = 0xE4u;
    psx_libetc_slot_state(c, 0, &layout);
}
void harness_etc_slot_state_a(psx_cpu *c) { harness_slot_state(c, 0x80100180u, 0xB005u); }
void harness_etc_slot_state_b(psx_cpu *c) { harness_slot_state(c, 0x80100184u, 0xB006u); }
static void harness_args_claim(psx_cpu *c, uint32_t mark, uint32_t name) {
    psx_libetc_argsclaim_layout layout;
    layout.state = 0x80100100u;
    layout.mark = mark;
    layout.name = name;
    layout.claim_fn = psx_lw(c, 0x80100040u, 0);
    layout.claim_ret = 0xE4u;
    layout.format_fn = psx_lw(c, 0x80100044u, 0);
    layout.format_ret = 0xE1u;
    layout.copy_fn = psx_lw(c, 0x80100048u, 0);
    layout.copy_ret = 0xE2u;
    layout.busy_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.busy_ret = 0xE3u;
    layout.text_busy = 0xA001u;
    layout.text_state = 0xA002u;
    layout.text_a4 = 0xA003u;
    layout.text_a3 = 0xA004u;
    psx_libetc_args_claim(c, 0, &layout);
}
void harness_etc_args_claim_a(psx_cpu *c) { harness_args_claim(c, 3u, 0xB003u); }
void harness_etc_args_claim_b(psx_cpu *c) { harness_args_claim(c, 4u, 0xB004u); }
void harness_etc_state_sync(psx_cpu *c) {
    psx_libetc_statesync_layout layout;
    layout.state = 0x80100100u;
    psx_libetc_state_sync(c, 0, &layout);
}
static void harness_code_state(psx_cpu *c, uint32_t counter, uint32_t wait_off,
                               uint32_t wait_ret, uint32_t chain) {
    psx_libetc_codestate_layout layout;
    layout.slot = 0x80100100u;
    layout.result = 0x80100140u;
    layout.counter = counter;
    layout.loop_fn = psx_lw(c, 0x80100040u, 0);
    layout.loop_ret = 0xE1u;
    layout.mid_fn = psx_lw(c, 0x80100044u, 0);
    layout.mid_ret = 0xE2u;
    layout.wait_fn = psx_lw(c, wait_off, 0);
    layout.wait_ret = wait_ret;
    layout.probe_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.probe_ret = 0xE4u;
    layout.next_fn = psx_lw(c, 0x80100050u, 0);
    layout.next_ret = 0xE5u;
    layout.finish_fn = psx_lw(c, 0x80100054u, 0);
    layout.finish_ret = 0xE6u;
    layout.chain = chain;
    psx_libetc_code_state(c, 0, &layout);
}
void harness_etc_code_state_a(psx_cpu *c) { harness_code_state(c, 0x80100144u, 0x80100048u, 0xE3u, 1u); }
void harness_etc_code_state_b(psx_cpu *c) { harness_code_state(c, 0x80100148u, 0x80100058u, 0xE7u, 0u); }
void harness_etc_index_toggle(psx_cpu *c) {
    psx_libetc_idxtoggle_layout layout;
    layout.block = 0x80100100u;
    layout.mask_ptr = 0x80100140u;
    layout.first_fn = psx_lw(c, 0x80100040u, 0);
    layout.first_ret = 0xE1u;
    layout.set_fn = psx_lw(c, 0x80100044u, 0);
    layout.set3_ret = 0xE2u;
    layout.set0_ret = 0xE3u;
    layout.set1_ret = 0xE4u;
    layout.set2_ret = 0xE5u;
    psx_libetc_index_toggle(c, 0, &layout);
}
void harness_etc_pending_dispatch(psx_cpu *c) {
    psx_libetc_dispatch_layout layout;
    layout.ctl_ptr = 0x80100100u;
    layout.table = 0x80100110u;
    layout.list_ptr = 0x80100130u;
    layout.handler_ret = 0xE1u;
    layout.report_fn = psx_lw(c, 0x80100040u, 0);
    layout.report_ret_head = 0xE2u;
    layout.report_ret_line = 0xE3u;
    layout.text_head = 0xA001u;
    layout.text_line = 0xA002u;
    psx_libetc_pending_dispatch(c, 0, &layout);
}
void harness_etc_dma_start(psx_cpu *c) {
    psx_libetc_dmastart_layout layout;
    layout.flags_ptr = 0x80100100u;
    layout.enable_ptr = 0x80100104u;
    layout.status_ptr = 0x80100108u;
    layout.report_fn = psx_lw(c, 0x80100040u, 0);
    layout.report_ret = 0xE1u;
    layout.text_timeout = 0xA001u;
    psx_libetc_dma_start(c, 0, &layout);
}
void harness_etc_slot_claim(psx_cpu *c) {
    psx_libetc_slotclaim_layout layout;
    layout.slot = 0x80100100u;
    layout.name = 0xB001u;
    layout.report_fn = psx_lw(c, 0x80100040u, 0);
    layout.report_ret_busy = 0xE1u;
    layout.report_ret_block = 0xE2u;
    layout.format_fn = psx_lw(c, 0x80100044u, 0);
    layout.format_ret = 0xE3u;
    layout.copy_fn = psx_lw(c, 0x80100048u, 0);
    layout.copy_ret = 0xE4u;
    layout.mid_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.mid_ret = 0xE5u;
    layout.open_fn = psx_lw(c, 0x80100050u, 0);
    layout.open_ret = 0xE6u;
    layout.step_fn = psx_lw(c, 0x80100054u, 0);
    layout.step_ret_first = 0xE7u;
    layout.step_ret_again = 0xE8u;
    layout.claim_fn = psx_lw(c, 0x80100058u, 0);
    layout.claim_ret = 0xE9u;
    layout.sync_fn = psx_lw(c, 0x8010005Cu, 0);
    layout.sync_ret = 0xEAu;
    layout.text_busy = 0xA001u;
    layout.text_block = 0xA002u;
    psx_libetc_slot_claim(c, 0, &layout);
}
void harness_etc_range_walk(psx_cpu *c) {
    psx_libetc_rangewalk_layout layout;
    layout.table = 0x80100090u;
    layout.shift_word = 0x801000BCu;
    layout.flag_word = 0x801000C0u;
    layout.saved_word = 0x801000C4u;
    layout.range_base = 0xB002u;
    layout.arg_word = 0x801000C8u;
    layout.check_fn = psx_lw(c, 0x80100040u, 0);
    layout.check_ret = 0xE1u;
    layout.mode_fn = psx_lw(c, 0x80100044u, 0);
    layout.mode_ret2 = 0xE2u;
    layout.mode_ret1 = 0xE3u;
    layout.mode_ret3 = 0xE4u;
    layout.wait_fn = psx_lw(c, 0x80100048u, 0);
    layout.wait_ret = 0xE5u;
    psx_libetc_range_walk(c, 0, &layout);
}
void harness_etc_data_write(psx_cpu *c) {
    psx_libetc_datawrite_layout layout;
    layout.regs_ptr = 0x801001B0u;
    layout.seed_word = 0x801001B4u;
    layout.wait_fn = psx_lw(c, 0x80100040u, 0);
    layout.wait_ret_entry = 0xE1u;
    layout.wait_ret_chunk = 0xE2u;
    layout.wait_ret_end1 = 0xE3u;
    layout.wait_ret_end2 = 0xE4u;
    layout.report_fn = psx_lw(c, 0x80100044u, 0);
    layout.report_ret_chunk = 0xE5u;
    layout.report_ret_tail = 0xE6u;
    layout.text_head = 0xA001u;
    layout.text_chunk = 0xA002u;
    layout.text_tail = 0xA003u;
    psx_libetc_data_write(c, 0, &layout);
}
void harness_etc_half_dispatch(psx_cpu *c) {
    psx_libetc_halfdispatch_layout layout;
    layout.block = 0x80100100u;
    layout.ptr_a = 0x80100140u;
    layout.ptr_b = 0x80100144u;
    layout.counter = 0x80100148u;
    layout.handler_ret = 0xE7u;
    layout.kick_fn = psx_lw(c, 0x80100040u, 0);
    layout.kick_ret_entry = 0xE1u;
    layout.kick_ret_tail = 0xE2u;
    layout.report_fn = psx_lw(c, 0x80100044u, 0);
    layout.report_ret_entry = 0xE3u;
    layout.report_ret_stuck = 0xE4u;
    layout.text_entry = 0xA001u;
    layout.text_stuck = 0xA002u;
    psx_libetc_half_dispatch(c, 0, &layout);
}
void harness_etc_state_claim(psx_cpu *c) {
    psx_libetc_stateclaim_layout layout;
    layout.state = 0x80100100u;
    layout.name = 0xB001u;
    layout.report_fn = psx_lw(c, 0x80100040u, 0);
    layout.report_ret_busy = 0xE1u;
    layout.report_ret_block = 0xE2u;
    layout.format_fn = psx_lw(c, 0x80100044u, 0);
    layout.format_ret = 0xE3u;
    layout.copy_fn = psx_lw(c, 0x80100048u, 0);
    layout.copy_ret = 0xE4u;
    layout.open_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.open_ret = 0xE5u;
    layout.step_fn = psx_lw(c, 0x80100050u, 0);
    layout.step_ret_first = 0xE6u;
    layout.step_ret_again = 0xE7u;
    layout.claim_fn = psx_lw(c, 0x80100054u, 0);
    layout.claim_ret = 0xE8u;
    layout.text_busy = 0xA001u;
    layout.text_block = 0xA002u;
    psx_libetc_state_claim(c, 0, &layout);
}
void harness_etc_code_step(psx_cpu *c) {
    psx_libetc_codestep_layout layout;
    layout.kept = 0x80100100u;
    layout.counter = 0x80100104u;
    layout.field = 0x80100108u;
    layout.mask = 0x8010010Cu;
    layout.result = 0x80100114u;
    layout.mid_fn = psx_lw(c, 0x80100040u, 0);
    layout.mid_ret = 0xE1u;
    layout.step_fn = psx_lw(c, 0x80100044u, 0);
    layout.step_ret = 0xE2u;
    layout.probe_fn = psx_lw(c, 0x80100048u, 0);
    layout.probe_ret = 0xE3u;
    layout.next_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.next_ret = 0xE4u;
    layout.finish_fn = psx_lw(c, 0x80100050u, 0);
    layout.finish_ret4 = 0xE5u;
    layout.finish_ret_kept = 0xE6u;
    layout.finish_ret_clear = 0xE7u;
    psx_libetc_code_step(c, 0, &layout);
}
void harness_etc_state_drive(psx_cpu *c) {
    psx_libetc_statedrive_layout layout;
    layout.state = 0x80100100u;
    layout.name = 0xB001u;
    layout.report_fn = psx_lw(c, 0x80100040u, 0);
    layout.report_ret_busy = 0xE1u;
    layout.report_ret_block = 0xE2u;
    layout.format_fn = psx_lw(c, 0x80100044u, 0);
    layout.format_ret = 0xE3u;
    layout.copy_fn = psx_lw(c, 0x80100048u, 0);
    layout.copy_ret = 0xE4u;
    layout.open_fn = psx_lw(c, 0x8010004Cu, 0);
    layout.open_ret_first = 0xE5u;
    layout.open_ret_loop = 0xE6u;
    layout.close_fn = psx_lw(c, 0x80100058u, 0);
    layout.close_ret_first = 0xE7u;
    layout.close_ret_loop = 0xE8u;
    layout.step_fn = psx_lw(c, 0x80100050u, 0);
    layout.step_ret_first = 0xE9u;
    layout.step_ret_again = 0xEAu;
    layout.claim_fn = psx_lw(c, 0x80100054u, 0);
    layout.claim_ret = 0xEBu;
    layout.text_busy = 0xA001u;
    layout.text_block = 0xA002u;
    psx_libetc_state_drive(c, 0, &layout);
}
void harness_etc_call_abs12(psx_cpu *c) {
    psx_libetc_abs_layout layout;
    layout.callee = psx_lw(c, 0x80100050u, 0);
    layout.ret_pos = 0xE1u;
    layout.ret_neg = 0xE2u;
    psx_libetc_call_abs12(c, 0, &layout);
}

/* ---- the libcd test's conversions (tests/test_runtime.py) ---------------------------------------- */
void harness_pos_to_int(psx_cpu *c) { psx_libcd_pos_to_int(c, 0); }
void harness_int_to_pos(psx_cpu *c) { psx_libcd_int_to_pos(c, 0); }
void harness_cd_store_args3(psx_cpu *c) {
    static const psx_libcd_store3_layout layout = {0x801001A0u, 0x801001A4u, 0x801001A8u};
    psx_libcd_store_args3(c, 0, &layout);
}
void harness_cd_copy_words(psx_cpu *c) { psx_libcd_copy_words(c, 0); }
void harness_cd_clear_entries(psx_cpu *c) {
    static const psx_libcd_entries_layout layout = {0x80100140u};
    psx_libcd_clear_entries(c, 0, &layout);
}
void harness_cd_init_chain(psx_cpu *c) {
    psx_libcd_chain_layout layout;
    layout.first = psx_lw(c, 0x80100050u, 0);
    layout.second = psx_lw(c, 0x80100054u, 0);
    layout.ret1 = 0xB1u;
    layout.ret2 = 0xB2u;
    psx_libcd_init_chain(c, 0, &layout);
}
void harness_cd_install_handler(psx_cpu *c) {
    psx_libcd_install_layout layout;
    layout.clear_fn = psx_lw(c, 0x80100050u, 0);
    layout.clear_addr = 0x80100150u;
    layout.clear_count = 8u;
    layout.ret1 = 0xC1u;
    layout.ptr_word = 0x8010015Cu;
    layout.reg_fn = psx_lw(c, 0x80100054u, 0);
    layout.index = 3u;
    layout.handler = 0x1234u;
    layout.ret2 = 0xC2u;
    layout.answer = 0x5678u;
    psx_libcd_install_handler(c, 0, &layout);
}
void harness_cd_install_set(psx_cpu *c) {
    psx_libcd_install_set_layout layout;
    layout.set_ptr_word = 0x80100150u;
    layout.set_value = 0x100u;
    layout.zero_word = 0x8010015Cu;
    layout.clear_fn = psx_lw(c, 0x80100050u, 0);
    layout.clear_addr = 0x80100160u;
    layout.clear_count = 8u;
    layout.ret1 = 0xF1u;
    layout.reg_fn = psx_lw(c, 0x80100054u, 0);
    layout.index = 0u;
    layout.handler = 0x4321u;
    layout.ret2 = 0xF2u;
    layout.answer = 0x8765u;
    psx_libcd_install_set(c, 0, &layout);
}
void harness_cd_read_at(psx_cpu *c) {
    psx_libcd_readat_layout layout;
    layout.to_pos = psx_lw(c, 0x80100040u, 0);
    layout.ret1 = 0xF1u;
    layout.control = psx_lw(c, 0x80100044u, 0);
    layout.ret2 = 0xF2u;
    layout.start = psx_lw(c, 0x80100048u, 0);
    layout.ret3 = 0xF3u;
    layout.wait = psx_lw(c, 0x8010004Cu, 0);
    layout.ret4 = 0xF4u;
    psx_libcd_read_at(c, 0, &layout);
}
void harness_cd_dispatch8(psx_cpu *c) {
    static const psx_libcd_dispatch_layout layout = {0x80100148u, 0x801001A0u, 0xF1u};
    psx_libcd_dispatch8(c, 0, &layout);
}
void harness_cd_init_light(psx_cpu *c) {
    psx_libcd_light_layout layout;
    layout.words[0] = 0x80100160u;
    layout.words[1] = 0x80100164u;
    layout.words[2] = 0x80100168u;
    layout.words[3] = 0x8010016Cu;
    layout.first_fn = psx_lw(c, 0x80100050u, 0);
    layout.ret1 = 0xD1u;
    layout.reg_fn = psx_lw(c, 0x80100054u, 0);
    layout.index = 2u;
    layout.handler = 0x1234u;
    layout.ret2 = 0xD2u;
    psx_libcd_init_light(c, 0, &layout);
}
void harness_cd_mix(psx_cpu *c) {
    /* The register-address words live in the test's RAM window at DATA+0x70.. */
    static const psx_libcd_mix_layout layout = {0x80100070u, 0x80100074u, 0x80100078u, 0x8010007Cu};
    psx_libcd_mix(c, 0, &layout);
}
void harness_cd_volume_write(psx_cpu *c) {
    static const psx_libcd_mix_layout layout = {0x80100140u, 0x80100144u, 0x80100148u, 0x8010014Cu};
    psx_libcd_volume_write(c, 0, &layout);
}

/* The libcd waits test's layout: state in the test's RAM window at DATA+0x100.., the
 * guest helper and callback addresses in words at DATA+0x150.. the program fills. */
static psx_libcd_wait_layout wait_layout(psx_cpu *c) {
    psx_libcd_wait_layout l = {0x80100100u, 0x80100108u, 0x80100120u, 0x80100130u, 0x80100134u,
                               0x80100138u, 0x8010013Cu, 0, 0, 0, 0,
                               0x80100200u, 0x80100210u, 0x80100220u};
    l.vsync = psx_lw(c, 0x80100150u, 0);
    l.irq_live = psx_lw(c, 0x80100154u, 0);
    l.poll = psx_lw(c, 0x80100158u, 0);
    l.timeout_reset = psx_lw(c, 0x8010015Cu, 0);
    return l;
}
void harness_cd_sync(psx_cpu *c) { psx_libcd_wait_layout l = wait_layout(c); psx_libcd_sync(c, 0, &l); }
void harness_cd_ready(psx_cpu *c) { psx_libcd_wait_layout l = wait_layout(c); psx_libcd_ready(c, 0, &l); }
void harness_cd_datasync(psx_cpu *c) { psx_libcd_wait_layout l = wait_layout(c); psx_libcd_datasync(c, 0, &l); }
/* CD_cw's tables at DATA+0x300.. (inputs), its saved bytes and RAM ports inside
 * the returned window at DATA+0x1C0... */
static psx_libcd_cw_layout cw_layout(psx_cpu *c) {
    psx_libcd_cw_layout l = {0x801001F0u, 0x80100300u, 0x801003A0u, 0x801001C0u, 0x801001C4u,
                             0x801001C5u, 0x801001CCu, 0x801001D0u, 0, 0x801001F4u};
    l.cd_sync = psx_lw(c, 0x801001D4u, 0);
    return l;
}
void harness_cd_cw(psx_cpu *c) {
    psx_libcd_wait_layout w = wait_layout(c);
    psx_libcd_cw_layout l = cw_layout(c);
    psx_libcd_cw(c, 0, &w, &l);
}
void harness_cd_init(psx_cpu *c) {
    psx_libcd_wait_layout w = wait_layout(c);
    psx_libcd_cw_layout cw = cw_layout(c);
    psx_libcd_init_layout l = {0x801001F8u, 0x801001E8u, 0x801001ECu, 0x801001E4u, 0, 0, 0x80100ABCu, 0};
    l.enter_helper = psx_lw(c, 0x801001D8u, 0);
    l.install_helper = psx_lw(c, 0x801001DCu, 0);
    l.cd_cw = psx_lw(c, 0x801001E0u, 0);
    psx_libcd_cd_init(c, 0, &w, &cw, &l);
}
void harness_cdinit(psx_cpu *c) {
    psx_libcd_wait_layout w = wait_layout(c);
    psx_libcd_cdinit_layout l = {0, 0x8010019Cu, 0x801001A0u, 0x80100C00u, 0x80100C04u, 0x80100C08u};
    l.init_once = psx_lw(c, 0x80100198u, 0);
    psx_libcd_cdinit(c, 0, &w, &l);
}

/* The small-entries test's wrappers, over the same layout addresses. */
void harness_cd_get_status(psx_cpu *c) {
    psx_libcd_control_layout l = {0x801001F0u, 0x80100300u, 0, 0};
    psx_libcd_get_status(c, 0, &l);
}
void harness_cd_get_mode(psx_cpu *c) { psx_libcd_cw_layout l = cw_layout(c); psx_libcd_get_mode(c, 0, &l); }
void harness_cd_get_setloc(psx_cpu *c) { psx_libcd_cw_layout l = cw_layout(c); psx_libcd_get_setloc(c, 0, &l); }
void harness_cd_sync_callback(psx_cpu *c) {
    psx_libcd_wait_layout w = wait_layout(c);
    psx_libcd_sync_callback(c, 0, &w);
}
void harness_cd_data_callback(psx_cpu *c) {
    psx_libcd_wait_layout w = wait_layout(c);
    psx_libcd_data_callback(c, 0, &w);
}
void harness_cd_init_mode(psx_cpu *c) {
    psx_libcd_init_mode_layout l;
    l.cd_init = psx_lw(c, 0x801001D8u, 0);
    l.light_init = psx_lw(c, 0x801001DCu, 0);
    l.volume_tail = psx_lw(c, 0x801001E0u, 0);
    psx_libcd_init_mode(c, 0, &l);
}
void harness_cd_search_file(psx_cpu *c) {
    psx_libcd_search_layout l = {0x801001F0u, 0x801001C8u, 0x801001CCu, 0x80100100u, 0, 0, 0, 0};
    l.load_root = psx_lw(c, 0x801001D8u, 0);
    l.descend = psx_lw(c, 0x801001DCu, 0);
    l.load_entries = psx_lw(c, 0x801001E0u, 0);
    l.name_equal = psx_lw(c, 0x801001E4u, 0);
    psx_libcd_search_file(c, 0, &l);
}
void harness_cd_read_file(psx_cpu *c) {
    psx_libcd_read_layout l = {0x80100190u, 0x801001B0u, 0, 0, 0, 0, 0, 0, 0};
    l.string_copy = psx_lw(c, 0x801001C0u, 0);
    l.string_cat = psx_lw(c, 0x801001C4u, 0);
    l.search_file = psx_lw(c, 0x801001C8u, 0);
    l.control = psx_lw(c, 0x801001CCu, 0);
    l.read_sectors = psx_lw(c, 0x801001D0u, 0);
    l.pos_to_int = psx_lw(c, 0x801001D4u, 0);
    l.int_to_pos = psx_lw(c, 0x801001D8u, 0);
    psx_libcd_read_file(c, 0, &l);
}
void harness_cd_read_start(psx_cpu *c) {
    psx_libcd_read_start_layout l = {0x80100100u, 0x801001F0u, 0, 0, 0, 0, 0, 0, 0};
    l.sync_callback = psx_lw(c, 0x801001C0u, 0);
    l.data_callback = psx_lw(c, 0x801001C4u, 0);
    l.extra_callback = psx_lw(c, 0x801001C8u, 0);
    l.vsync = psx_lw(c, 0x801001CCu, 0);
    l.get_status = psx_lw(c, 0x801001D0u, 0);
    l.control_blocking = psx_lw(c, 0x801001D4u, 0);
    l.read_setup = psx_lw(c, 0x801001D8u, 0);
    psx_libcd_read_start(c, 0, &l);
}
void harness_cd_read_wait(psx_cpu *c) {
    psx_libcd_read_wait_layout l = {0x80100100u, 0, 0, 0};
    l.vsync = psx_lw(c, 0x801001C0u, 0);
    l.read_setup = psx_lw(c, 0x801001C4u, 0);
    l.cd_ready = psx_lw(c, 0x801001C8u, 0);
    psx_libcd_read_wait(c, 0, &l);
}
void harness_cd_read_setup(psx_cpu *c) {
    psx_libcd_read_setup_layout l = {0x80100100u, 0x80100198u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                     0x801001D0u, 0x801001D4u};
    l.sync_callback = psx_lw(c, 0x8010019Cu, 0);
    l.data_callback = psx_lw(c, 0x801001A0u, 0);
    l.extra_callback = psx_lw(c, 0x801001A4u, 0);
    l.vsync = psx_lw(c, 0x801001A8u, 0);
    l.get_status = psx_lw(c, 0x801001ACu, 0);
    l.control = psx_lw(c, 0x801001B0u, 0);
    l.control_no_result = psx_lw(c, 0x801001B4u, 0);
    l.get_setloc = psx_lw(c, 0x801001B8u, 0);
    l.get_mode = psx_lw(c, 0x801001BCu, 0);
    l.pos_to_int = psx_lw(c, 0x801001C0u, 0);
    l.interrupt_clear = psx_lw(c, 0x801001C4u, 0);
    psx_libcd_read_setup(c, 0, &l);
}
void harness_cd_sector_count(psx_cpu *c) {
    psx_libcd_sector_count_layout l = {0x80100100u, 0x80100198u, 0x8010019Cu, 0, 0, 0, 0};
    l.sync_callback = psx_lw(c, 0x801001A0u, 0);
    l.data_callback = psx_lw(c, 0x801001A4u, 0);
    l.extra_callback = psx_lw(c, 0x801001A8u, 0);
    l.control_blocking = psx_lw(c, 0x801001ACu, 0);
    psx_libcd_sector_count(c, 0, &l);
}
static psx_libcd_dma_layout harness_dma_layout(void) {
    psx_libcd_dma_layout l = {0x80100100u, 0x80100104u, 0x80100108u, 0x8010010Cu,
                              0x80100110u, 0x80100114u, 0x80100118u, 0x8010011Cu};
    return l;
}
void harness_cd_dma_sync(psx_cpu *c) {
    psx_libcd_dma_layout l = harness_dma_layout();
    psx_libcd_dma_sync(c, 0, &l);
}
void harness_cd_dma_async(psx_cpu *c) {
    psx_libcd_dma_layout l = harness_dma_layout();
    psx_libcd_dma_async(c, 0, &l);
}
void harness_cd_stream_start(psx_cpu *c) {
    psx_libcd_stream_start_layout l = {0x80100100u, 0, 0, 0, 0x80100110u, 0x80100114u};
    l.control = psx_lw(c, 0x80100104u, 0);
    l.extra_callback = psx_lw(c, 0x80100108u, 0);
    l.data_callback = psx_lw(c, 0x8010010Cu, 0);
    psx_libcd_stream_start(c, 0, &l);
}
void harness_cd_stream_setup(psx_cpu *c) {
    psx_libcd_stream_setup_layout l = {0x80100100u, 0x80100180u, 0};
    l.store_args = psx_lw(c, 0x801001A0u, 0);
    psx_libcd_stream_setup(c, 0, &l);
}
void harness_cd_stream_release(psx_cpu *c) {
    psx_libcd_stream_ring_layout l = {0x80100080u};
    psx_libcd_stream_release(c, 0, &l);
}
void harness_cd_stream_read(psx_cpu *c) {
    psx_libcd_stream_ring_layout l = {0x80100080u};
    psx_libcd_stream_read(c, 0, &l);
}
void harness_cd_stream_stop(psx_cpu *c) {
    psx_libcd_stream_stop_layout l = {0x80100100u, 0x80100104u, 0x80100108u, 0, 0, 0, 0, 0, 0};
    l.enter_critical = psx_lw(c, 0x8010010Cu, 0);
    l.exit_critical = psx_lw(c, 0x80100110u, 0);
    l.extra_callback = psx_lw(c, 0x80100114u, 0);
    l.data_callback = psx_lw(c, 0x80100118u, 0);
    l.mode_extra = psx_lw(c, 0x8010011Cu, 0);
    l.mode_data = psx_lw(c, 0x80100120u, 0);
    psx_libcd_stream_stop(c, 0, &l);
}
void harness_cd_stream_sector_count(psx_cpu *c) {
    psx_libcd_stream_sector_count_layout l = {0x80100080u, 0x80100180u};
    psx_libcd_stream_sector_count(c, 0, &l);
}
void harness_cd_stream_reset(psx_cpu *c) {
    psx_libcd_stream_reset_layout l = {0x80100080u, 0};
    l.clear_entries = psx_lw(c, 0x801001A0u, 0);
    psx_libcd_stream_reset(c, 0, &l);
}
void harness_gte_set_rot(psx_cpu *c) { psx_libgte_set_rot_matrix(c, 0); }
void harness_gte_set_trans(psx_cpu *c) { psx_libgte_set_trans_matrix(c, 0); }
void harness_gte_geom_offset(psx_cpu *c) { psx_libgte_set_geom_offset(c, 0); }
void harness_gte_geom_screen(psx_cpu *c) { psx_libgte_set_geom_screen(c, 0); }
static const psx_libgte_tables_layout harness_gte_tables = {0x80100300u, 0x80100400u};
void harness_gte_sqrt(psx_cpu *c) { psx_libgte_square_root0(c, 0, &harness_gte_tables); }
void harness_gte_normalize_long(psx_cpu *c) { psx_libgte_normalize_long(c, 0, &harness_gte_tables); }
void harness_gte_normalize_short(psx_cpu *c) { psx_libgte_normalize_short(c, 0, &harness_gte_tables); }
void harness_gte_normalize_lts(psx_cpu *c) { psx_libgte_normalize_long_to_short(c, 0, &harness_gte_tables); }
void harness_gte_rot_trans_pers(psx_cpu *c) { psx_libgte_rot_trans_pers(c, 0); }
void harness_gte_apply_rot_trans(psx_cpu *c) { psx_libgte_apply_rot_trans(c, 0); }
void harness_gte_set_depth_a(psx_cpu *c) { psx_libgte_set_depth_a(c, 0); }
void harness_gte_set_depth_b(psx_cpu *c) { psx_libgte_set_depth_b(c, 0); }
void harness_gte_store_depths(psx_cpu *c) { psx_libgte_store_depths(c, 0); }
void harness_gte_get_matrix(psx_cpu *c) { psx_libgte_get_matrix(c, 0); }
void harness_gte_apply_matrix_short(psx_cpu *c) { psx_libgte_apply_matrix_short(c, 0); }
void harness_gte_sqrt_scaled(psx_cpu *c) { psx_libgte_square_root_scaled(c, 0, &harness_gte_tables); }
void harness_gte_mul_matrix(psx_cpu *c) { psx_libgte_mul_matrix(c, 0); }
void harness_gte_mul_matrix2(psx_cpu *c) { psx_libgte_mul_matrix_into_second(c, 0); }
void harness_gte_mul_matrix3(psx_cpu *c) { psx_libgte_mul_matrix_into_third(c, 0); }
void harness_gte_apply_matrix_long(psx_cpu *c) { psx_libgte_apply_matrix_long(c, 0); }
static const psx_libgte_trig_layout harness_gte_trig = {0x80100400u};
void harness_gte_rot_matrix(psx_cpu *c) { psx_libgte_rot_matrix(c, 0, &harness_gte_trig); }
void harness_gte_rot_matrix_first(psx_cpu *c) { psx_libgte_rot_matrix_first(c, 0, &harness_gte_trig); }
void harness_gte_rot_matrix_first_neg(psx_cpu *c) { psx_libgte_rot_matrix_first_neg(c, 0, &harness_gte_trig); }
void harness_gte_rot_matrix_gte_second_neg(psx_cpu *c) { psx_libgte_rot_matrix_gte_second_neg(c, 0, &harness_gte_trig); }
void harness_gte_rot_matrix_gte_second(psx_cpu *c) { psx_libgte_rot_matrix_gte_second(c, 0, &harness_gte_trig); }
void harness_gte_rot_matrix_gte_first_neg(psx_cpu *c) { psx_libgte_rot_matrix_gte_first_neg(c, 0, &harness_gte_trig); }
void harness_gte_rot_trans_pers4(psx_cpu *c) { psx_libgte_rot_trans_pers4(c, 0); }
static const psx_libgte_atan_layout harness_gte_atan = {0x80100400u};
void harness_gte_arctan(psx_cpu *c) { psx_libgte_arctan(c, 0, &harness_gte_atan); }
void harness_gte_subdiv_packet(psx_cpu *c) { psx_libgte_subdiv_packet(c, 0); }
void harness_gte_subdiv_quad(psx_cpu *c) { psx_libgte_subdiv_quad(c, 0x80088E64u); }
void harness_gpu_texture_page(psx_cpu *c) { psx_libgpu_texture_page(c, 0); }
void harness_gpu_clut_id(psx_cpu *c) { psx_libgpu_clut_id(c, 0); }
void harness_gpu_rect_guard(psx_cpu *c) {
    static const psx_libgpu_guard_layout l = {0x80100280u, 0x80100290u,
                                              0x801002A0u, 0x801002B0u, 0x801002C0u};
    psx_libgpu_rect_guard(c, 0, &l);
}
static void harness_gpu_load_layout(psx_libgpu_load_layout *l, psx_cpu *c) {
    l->load_image = psx_lw(c, 0x80100250u, 0);
    l->attribute = psx_lw(c, 0x80100254u, 0);
}
void harness_gpu_load_clut_256(psx_cpu *c) {
    psx_libgpu_load_layout l; harness_gpu_load_layout(&l, c);
    psx_libgpu_load_clut_256(c, 0, &l);
}
void harness_gpu_load_clut_16(psx_cpu *c) {
    psx_libgpu_load_layout l; harness_gpu_load_layout(&l, c);
    psx_libgpu_load_clut_16(c, 0, &l);
}
void harness_gpu_load_texture(psx_cpu *c) {
    psx_libgpu_load_layout l; harness_gpu_load_layout(&l, c);
    psx_libgpu_load_texture(c, 0, &l);
}
void harness_gpu_set_prim20(psx_cpu *c) { psx_libgpu_set_prim20(c, 0); }
void harness_gpu_get_flag_word(psx_cpu *c) {
    static const psx_libgpu_flag_layout l = {0x80100260u};
    psx_libgpu_get_flag_word(c, 0, &l);
}
void harness_gpu_set_prim28(psx_cpu *c) {
    psx_libgpu_prim28_layout l;
    l.flag_getter = psx_lw(c, 0x80100264u, 0);
    psx_libgpu_set_prim28(c, 0, &l);
}
void harness_gpu_dispatch60(psx_cpu *c) {
    static const psx_libgpu_dispatch_layout l = {0x80100280u, 0x80100290u,
                                                 0x801002D0u, 0x80100240u};
    psx_libgpu_dispatch60(c, 0, &l);
}
void harness_gpu_fill_rect(psx_cpu *c) {
    psx_libgpu_queue_layout l;
    l.guard = psx_lw(c, 0x80100248u, 0);
    l.load_name = 0x801002D4u;
    l.table_word = 0x80100240u;
    psx_libgpu_fill_rect(c, 0, &l);
}
void harness_gpu_set_debug_level(psx_cpu *c) {
    static const psx_libgpu_debug_layout l = {0x80100282u, 0x80100290u, 0x801002D8u};
    psx_libgpu_set_debug_level(c, 0, &l);
}
void harness_gpu_set_state_word(psx_cpu *c) {
    static const psx_libgpu_debug_layout l = {0x80100282u, 0x80100290u, 0x801002DCu};
    psx_libgpu_set_state_word(c, 0, &l);
}
void harness_gpu_copy20(psx_cpu *c) {
    psx_libgpu_copy_layout l;
    l.copy = psx_lw(c, 0x80100258u, 0);
    l.source = 0x801002B8u;
    l.size = 20;
    psx_libgpu_copy_state(c, 0, &l);
}
void harness_gpu_clip_e3(psx_cpu *c) { psx_libgpu_limits_layout l; l.limits = 0x801002B0u; psx_libgpu_clip_word_e3(c, 0, &l); }
void harness_gpu_clip_e4(psx_cpu *c) { psx_libgpu_limits_layout l; l.limits = 0x801002B0u; psx_libgpu_clip_word_e4(c, 0, &l); }
void harness_gpu_window_word(psx_cpu *c) { psx_libgpu_window_word(c, 0); }
void harness_gpu_set_clip(psx_cpu *c) {
    psx_libgpu_clip_layout l;
    l.clip_lo = psx_lw(c, 0x80100258u, 0);
    l.clip_hi = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_set_clip(c, 0, &l);
}
void harness_gpu_set_offset(psx_cpu *c) {
    psx_libgpu_entry_layout l;
    l.entry = psx_lw(c, 0x80100258u, 0);
    psx_libgpu_set_offset(c, 0, &l);
}
void harness_gpu_set_window(psx_cpu *c) {
    psx_libgpu_entry_layout l;
    l.entry = psx_lw(c, 0x80100258u, 0);
    psx_libgpu_set_window(c, 0, &l);
}
void harness_gpu_set_mode_packet(psx_cpu *c) {
    psx_libgpu_mode_packet_layout l;
    l.mode = psx_lw(c, 0x80100258u, 0);
    l.window = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_set_mode_packet(c, 0, &l);
}
void harness_gpu_register_callback(psx_cpu *c) {
    psx_libgpu_deadline_layout l;
    l.sync = psx_lw(c, 0x80100258u, 0);
    l.deadline_word = 0x80100666u;
    psx_libgpu_register_callback(c, 0, &l);
}
void harness_gpu_tag_swap(psx_cpu *c) { psx_libgpu_tag_swap(c, 0); }
void harness_gpu_tag_terminate(psx_cpu *c) { psx_libgpu_tag_terminate(c, 0); }
void harness_gpu_prim_semi_trans(psx_cpu *c) { psx_libgpu_prim_semi_trans(c, 0); }
void harness_gpu_prim_header7(psx_cpu *c) { psx_libgpu_set_prim_header(c, 0, 7, 36); }
void harness_gpu_prim_header_word(psx_cpu *c) { psx_libgpu_set_prim_header_word(c, 0, 5, 0x48, 0x55555555u); }
void harness_gpu_draw_mode_prim(psx_cpu *c) { psx_libgpu_draw_mode_prim(c, 0); }
void harness_gpu_draw_mode_word(psx_cpu *c) { psx_libgpu_draw_mode_word(c, 0); }
void harness_gpu_offset_word(psx_cpu *c) { psx_libgpu_offset_word(c, 0); }
static void gpu_ports(psx_libgpu_port_layout *l) {
    l->ports_base = 0x80100294u;
    l->byte_base = 0x80100470u;
}
void harness_gpu_status(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_gpu_status(c, 0, &l); }
void harness_gpu_send_word(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_send_word(c, 0, &l); }
void harness_gpu_read_byte(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_read_byte(c, 0, &l); }
void harness_gpu_send_list(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_send_list(c, 0, &l); }
void harness_gpu_setup_transfer(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_setup_transfer(c, 0, &l); }
void harness_gpu_read_start(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_read_start(c, 0, &l); }
void harness_gpu_load_worker(psx_cpu *c) {
    psx_libgpu_transfer_layout l;
    l.limits = 0x801002B0u;
    l.ports_base = 0x80100294u;
    l.arm = psx_lw(c, 0x80100258u, 0);
    l.wait = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_load_image_worker(c, 0, &l);
}
void harness_gpu_store_worker(psx_cpu *c) {
    psx_libgpu_transfer_layout l;
    l.limits = 0x801002B0u;
    l.ports_base = 0x80100294u;
    l.arm = psx_lw(c, 0x80100258u, 0);
    l.wait = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_store_image_worker(c, 0, &l);
}
void harness_gpu_queue_submit(psx_cpu *c) {
    psx_libgpu_submit_layout l;
    l.state_base = 0x80100280u;
    l.ring_base = 0x80100270u;
    l.ports_base = 0x80100294u;
    l.queue_base = 0x80101000u;
    l.arm = psx_lw(c, 0x80100258u, 0);
    l.wait = psx_lw(c, 0x8010025Cu, 0);
    l.drain = psx_lw(c, 0x80100260u, 0);
    l.set_mode = psx_lw(c, 0x80100264u, 0);
    l.sync = psx_lw(c, 0x80100268u, 0);
    psx_libgpu_queue_submit(c, 0, &l);
}
void harness_gpu_queue_drain(psx_cpu *c) {
    psx_libgpu_drain_layout l;
    l.flag_word = 0x80100288u;
    l.ring_base = 0x80100270u;
    l.ports_base = 0x80100294u;
    l.queue_base = 0x80101000u;
    l.set_mode = psx_lw(c, 0x80100264u, 0);
    l.sync = psx_lw(c, 0x80100268u, 0);
    psx_libgpu_queue_drain(c, 0, &l);
}
void harness_gpu_mode_worker(psx_cpu *c) {
    psx_libgpu_reset_mode_layout l;
    l.ring_base = 0x80100270u;
    l.ports_base = 0x80100294u;
    l.extra_word = 0x8010026Cu;
    l.mirror_base = 0x80100400u;
    l.queue_base = 0x80101000u;
    l.set_mode = psx_lw(c, 0x80100264u, 0);
    l.fill = psx_lw(c, 0x80100258u, 0);
    l.get_mode = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_mode_worker(c, 0, &l);
}
void harness_gpu_deadline_check(psx_cpu *c) {
    psx_libgpu_deadline_check_layout l;
    l.ring_base = 0x80100270u;
    l.ports_base = 0x80100294u;
    l.extra_word = 0x8010026Cu;
    l.str_timeout = 0x801002E0u;
    l.tick = psx_lw(c, 0x80100258u, 0);
    l.print = psx_lw(c, 0x8010025Cu, 0);
    l.set_mode = psx_lw(c, 0x80100264u, 0);
    psx_libgpu_deadline_check(c, 0, &l);
}
void harness_gpu_list_dma(psx_cpu *c) {
    psx_libgpu_list_dma_layout l;
    l.ports_base = 0x80100294u;
    l.arm = psx_lw(c, 0x80100258u, 0);
    l.wait = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_list_dma_start(c, 0, &l);
}
void harness_gpu_get_gpu_mode(psx_cpu *c) { psx_libgpu_port_layout l; gpu_ports(&l); psx_libgpu_get_gpu_mode(c, 0, &l); }
static void gpu_direct_layout(psx_libgpu_direct_layout *l, psx_cpu *c) {
    l->table_word = 0x80100240u;
    l->ring_base = 0x80100270u;
    l->ports_base = 0x80100294u;
    l->str_name = 0x801002E0u;
    l->guard = psx_lw(c, 0x80100248u, 0);
    l->tick = psx_lw(c, 0x80100258u, 0);
    l->wait = psx_lw(c, 0x8010025Cu, 0);
    l->sync = psx_lw(c, 0x80100268u, 0);
    l->sync_arg = 0x80100666u;
    l->packet = 0x801002F0u;
}
void harness_gpu_load_direct(psx_cpu *c) {
    psx_libgpu_direct_layout l; gpu_direct_layout(&l, c); l.table_offset = 32;
    psx_libgpu_transfer_direct(c, 0, &l);
}
void harness_gpu_store_direct(psx_cpu *c) {
    psx_libgpu_direct_layout l; gpu_direct_layout(&l, c); l.table_offset = 28;
    psx_libgpu_transfer_direct(c, 0, &l);
}
void harness_gpu_move_direct(psx_cpu *c) {
    psx_libgpu_direct_layout l; gpu_direct_layout(&l, c); l.table_offset = 24;
    psx_libgpu_move_direct(c, 0, &l);
}
void harness_gpu_draw_sync(psx_cpu *c) {
    psx_libgpu_draw_sync_layout l;
    l.ring_base = 0x80100270u;
    l.ports_base = 0x80100294u;
    l.arm = psx_lw(c, 0x80100258u, 0);
    l.drain = psx_lw(c, 0x80100260u, 0);
    l.wait = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_draw_sync(c, 0, &l);
}
void harness_gpu_put_draw_env(psx_cpu *c) {
    psx_libgpu_draw_env_direct_layout l;
    l.limits = 0x801002B0u;
    l.ports_base = 0x80100294u;
    l.buffer_a = 0x80100400u;
    l.buffer_b = 0x80100440u;
    l.read_start = psx_lw(c, 0x80100258u, 0);
    l.setup = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_put_draw_env_direct(c, 0, &l);
}
void harness_gpu_set_draw_env_packet(psx_cpu *c) {
    psx_libgpu_draw_env_packet_layout l;
    l.limits = 0x801002B0u;
    l.clip_e3 = psx_lw(c, 0x80100258u, 0);
    l.clip_e4 = psx_lw(c, 0x8010025Cu, 0);
    l.offset_word = psx_lw(c, 0x80100260u, 0);
    l.mode_word = psx_lw(c, 0x80100264u, 0);
    l.window_word = psx_lw(c, 0x80100268u, 0);
    psx_libgpu_set_draw_env_packet(c, 0, &l);
}
void harness_gpu_set_draw_env_fill(psx_cpu *c) {
    psx_libgpu_draw_env_packet_layout l;
    l.limits = 0x801002B0u;
    l.clip_e3 = psx_lw(c, 0x80100258u, 0);
    l.clip_e4 = psx_lw(c, 0x8010025Cu, 0);
    l.offset_word = psx_lw(c, 0x80100260u, 0);
    l.mode_word = psx_lw(c, 0x80100264u, 0);
    l.window_word = psx_lw(c, 0x80100268u, 0);
    psx_libgpu_set_draw_env_packet_fill(c, 0, &l);
}
void harness_gpu_forward3(psx_cpu *c) {
    psx_libgpu_entry_layout l;
    l.entry = psx_lw(c, 0x80100258u, 0);
    psx_libgpu_forward3(c, 0, &l);
}
void harness_gpu_arm_deadline(psx_cpu *c) {
    psx_libgpu_deadline_layout l;
    l.sync = psx_lw(c, 0x8010025Cu, 0);
    l.deadline_word = 0x801002A8u;
    psx_libgpu_arm_deadline(c, 0, &l);
}
void harness_gpu_font_load(psx_cpu *c) {
    psx_libgpu_font_load_layout l;
    l.font_info = 0x80100390u;
    l.id_word = 0x801002F0u;
    l.streams = 0x80100380u;
    l.count_word = 0x80100244u;
    l.load_clut = psx_lw(c, 0x80100258u, 0);
    l.load_texture = psx_lw(c, 0x8010025Cu, 0);
    l.clear = psx_lw(c, 0x80100260u, 0);
    psx_libgpu_font_load(c, 0, &l);
}
void harness_gpu_set_draw_env(psx_cpu *c) {
    psx_libgpu_draw_env_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    l.getter = psx_lw(c, 0x80100258u, 0);
    l.copy = psx_lw(c, 0x8010025Cu, 0);
    psx_libgpu_set_draw_env(c, 0, &l);
}
void harness_gpu_font_print(psx_cpu *c) {
    psx_libgpu_print_layout l;
    l.structs = 0x80100380u;
    l.count_word = 0x80100244u;
    l.cur_word = 0x80100248u;
    l.jump_table = 0x80100600u;
    l.hex_word = 0x8010024Cu;
    l.strlen = psx_lw(c, 0x80100250u, 0);
    psx_libgpu_font_print(c, 0x80089EC0u, &l);
}
void harness_gpu_font_flush(psx_cpu *c) {
    psx_libgpu_font_layout l;
    l.structs = 0x80100380u;
    l.count_word = 0x80100244u;
    l.cur_word = 0x80100248u;
    l.prim_setup = psx_lw(c, 0x80100258u, 0);
    l.prim_set = psx_lw(c, 0x8010025Cu, 0);
    l.flush = psx_lw(c, 0x80100260u, 0);
    psx_libgpu_font_flush(c, 0, &l);
}
void harness_gpu_move_dispatch(psx_cpu *c) {
    psx_libgpu_move_layout l;
    l.guard = psx_lw(c, 0x80100264u, 0);
    l.load_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    l.packet = 0x801002F0u;
    psx_libgpu_move_dispatch(c, 0, &l);
}
void harness_gpu_store_linked(psx_cpu *c) {
    psx_libgpu_store_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002ECu;
    l.table_word = 0x80100240u;
    l.setup = psx_lw(c, 0x80100274u, 0);
    l.copy = psx_lw(c, 0x80100270u, 0);
    psx_libgpu_store_linked(c, 0, &l);
}
void harness_gpu_reset_graph(psx_cpu *c) {
    psx_libgpu_reset_layout l;
    l.state_base = 0x80100280u;
    l.print_word = 0x80100290u;
    l.str_name = 0x80100300u;
    l.table_word = 0x80100240u;
    l.fill = psx_lw(c, 0x80100268u, 0);
    l.reg = psx_lw(c, 0x80100278u, 0);
    l.str_reg = 0x80100304u;
    l.reg_arg = 0x80100248u;
    l.reset2 = psx_lw(c, 0x8010027Cu, 0);
    l.install = psx_lw(c, 0x80100250u, 0);
    l.getmode = psx_lw(c, 0x80100254u, 0);
    l.wtab = 0x80100310u;
    l.htab = 0x80100330u;
    psx_libgpu_reset_graph(c, 0, &l);
}
void harness_gpu_print_dispatch8(psx_cpu *c) {
    psx_libgpu_dispatch_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    psx_libgpu_print_dispatch8(c, 0, &l);
}
void harness_gpu_link_dispatch(psx_cpu *c) {
    psx_libgpu_link_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E4u;
    l.table_word = 0x80100240u;
    l.link_word = 0x801002F0u;
    l.link_next = 0x801002F4u;
    psx_libgpu_link_dispatch(c, 0, &l);
}
void harness_gpu_store_state(psx_cpu *c) {
    psx_libgpu_store_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E8u;
    l.table_word = 0x80100240u;
    l.setup = psx_lw(c, 0x80100274u, 0);
    l.copy = psx_lw(c, 0x80100270u, 0);
    psx_libgpu_store_state(c, 0, &l);
}
void harness_gpu_fill_flagged(psx_cpu *c) {
    psx_libgpu_queue_layout l;
    l.guard = psx_lw(c, 0x80100264u, 0);
    l.load_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    psx_libgpu_fill_rect_flagged(c, 0, &l);
}
void harness_gpu_dispatch_pair(psx_cpu *c) {
    psx_libgpu_table_layout l;
    l.table_word = 0x80100240u;
    psx_libgpu_dispatch_pair(c, 0, &l);
}
void harness_gpu_copy_state(psx_cpu *c) {
    psx_libgpu_copy_layout l;
    l.copy = psx_lw(c, 0x80100270u, 0);
    l.source = 0x801002E8u;
    l.size = 92;
    psx_libgpu_copy_state(c, 0, &l);
}
void harness_gpu_dispatch8(psx_cpu *c) {
    psx_libgpu_queue_layout l;
    l.guard = psx_lw(c, 0x80100264u, 0);
    l.load_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    psx_libgpu_dispatch8(c, 0, &l);
}
void harness_gpu_set_mode_byte(psx_cpu *c) {
    psx_libgpu_mode_layout l;
    l.mode_byte = 0x80100281u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E4u;
    l.table_word = 0x80100240u;
    l.sync = psx_lw(c, 0x8010026Cu, 0);
    psx_libgpu_set_mode_byte(c, 0, &l);
}
void harness_gpu_fill_bytes(psx_cpu *c) { psx_libgpu_fill_bytes(c, 0); }
void harness_gpu_set_display(psx_cpu *c) {
    psx_libgpu_display_layout l;
    l.debug_base = 0x80100282u;
    l.print_word = 0x80100290u;
    l.str_name = 0x801002E0u;
    l.table_word = 0x80100240u;
    l.fill = psx_lw(c, 0x80100268u, 0);
    psx_libgpu_set_display(c, 0, &l);
}
void harness_gpu_load_image(psx_cpu *c) {
    psx_libgpu_queue_layout l;
    l.guard = psx_lw(c, 0x80100248u, 0);
    l.load_name = 0x801002C0u;
    l.table_word = 0x80100240u;
    psx_libgpu_load_image(c, 0, &l);
}
void harness_gte_subdiv_transform(psx_cpu *c) {
    psx_libgte_subdiv_layout l;
    l.transform4 = psx_lw(c, 0x80100240u, 0);
    l.store_depths = psx_lw(c, 0x80100244u, 0);
    l.subdiv = psx_lw(c, 0x80100248u, 0);
    psx_libgte_subdiv_transform(c, 0, &l);
}
void harness_gte_set_depth_range(psx_cpu *c) {
    psx_libgte_depth_range_layout l = {0, 0};
    l.set_depth_a = psx_lw(c, 0x80100230u, 0);
    l.set_depth_b = psx_lw(c, 0x80100234u, 0);
    psx_libgte_set_depth_range(c, 0, &l);
}
void harness_gte_init_geom(psx_cpu *c) {
    psx_libgte_init_layout l = {0x801001A4u, 0};
    l.helper = psx_lw(c, 0x801001A0u, 0);
    psx_libgte_init_geom(c, 0, &l);
}
void harness_cd_stream_handler(psx_cpu *c) {
    psx_libcd_stream_handler_layout l = {0x80100080u, 0x80100100u, 0x80100104u, 0x80100108u,
                                         0x8010010Cu, 0x80100110u, 0x80100114u, 0x80100118u,
                                         0x8010011Cu, 0x80100120u, 0x80100124u, 0x80100128u,
                                         0, 0, 0};
    l.data_wait = psx_lw(c, 0x80100130u, 0);
    l.dma_start = psx_lw(c, 0x80100134u, 0);
    l.sector_count = psx_lw(c, 0x80100138u, 0);
    psx_libcd_stream_handler(c, 0, &l);
}
void harness_cd_read_data(psx_cpu *c) {
    psx_libcd_read_data_layout l = {0x80100100u, 0x801001A4u, 0x801001A8u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                    0x801001F8u};
    l.extra_callback = psx_lw(c, 0x801001ACu, 0);
    l.dma_sync = psx_lw(c, 0x801001B0u, 0);
    l.dma_async = psx_lw(c, 0x801001B4u, 0);
    l.data_sync = psx_lw(c, 0x801001B8u, 0);
    l.pos_to_int = psx_lw(c, 0x801001BCu, 0);
    l.vsync = psx_lw(c, 0x801001C0u, 0);
    l.read_setup = psx_lw(c, 0x801001C4u, 0);
    l.data_callback = psx_lw(c, 0x801001C8u, 0);
    l.sync_callback = psx_lw(c, 0x801001CCu, 0);
    l.control_blocking = psx_lw(c, 0x801001D0u, 0);
    psx_libcd_read_data(c, 0, &l);
}

/* The CdControl test's layout: status byte in the window, flag table outside it,
 * CD_cw/CD_sync stub addresses in words the program fills. */
static void control_layouts(psx_cpu *c, psx_libcd_wait_layout *w, psx_libcd_control_layout *l) {
    *w = wait_layout(c);
    l->status_byte = 0x801001F0u;
    l->setloc_flags = 0x80100300u;
    l->cd_cw = psx_lw(c, 0x801001E0u, 0);
    l->cd_sync = psx_lw(c, 0x801001E4u, 0);
}
void harness_cd_control(psx_cpu *c) {
    psx_libcd_wait_layout w; psx_libcd_control_layout l;
    control_layouts(c, &w, &l);
    psx_libcd_control(c, 0, &w, &l);
}
void harness_cd_control_no_result(psx_cpu *c) {
    psx_libcd_wait_layout w; psx_libcd_control_layout l;
    control_layouts(c, &w, &l);
    psx_libcd_control_no_result(c, 0, &w, &l);
}
void harness_cd_control_blocking(psx_cpu *c) {
    psx_libcd_wait_layout w; psx_libcd_control_layout l;
    control_layouts(c, &w, &l);
    psx_libcd_control_blocking(c, 0, &w, &l);
}

/* ---- native libpad test wrappers ---------------------------------------------------------------- */
void harness_pad_init_direct(psx_cpu *c) { psx_libpad_init_direct(c, 0); }
void harness_pad_start_com(psx_cpu *c) { psx_libpad_start_com(c, 0); }
void harness_pad_stop_com(psx_cpu *c) { psx_libpad_stop_com(c, 0); }
void harness_pad_get_state(psx_cpu *c) { psx_libpad_get_state(c, 0); }
void harness_pad_vblank_flag(psx_cpu *c) { psx_libpad_vblank_flag(c, 0); }
void harness_pad_set_act(psx_cpu *c) { psx_libpad_set_act(c, 0); }
void harness_pad_set_act_align(psx_cpu *c) { psx_libpad_set_act_align(c, 0); }
void harness_pad_set_main_mode(psx_cpu *c) { psx_libpad_set_main_mode(c, 0); }
void harness_pad_info_mode(psx_cpu *c) { psx_libpad_info_mode(c, 0); }

/* ---- direct-disc libcd test wrappers ------------------------------------------------------------ */
void harness_cd_direct_init(psx_cpu *c) { psx_libcd_direct_init(c, 0); }
void harness_cd_direct_int_to_pos(psx_cpu *c) { psx_libcd_direct_int_to_pos(c, 0); }
void harness_cd_direct_pos_to_int(psx_cpu *c) { psx_libcd_direct_pos_to_int(c, 0); }
void harness_cd_direct_mix(psx_cpu *c) { psx_libcd_direct_mix(c, 0); }
void harness_cd_direct_sync_cb(psx_cpu *c) { psx_libcd_direct_sync_callback(c, 0); }
void harness_cd_direct_data_cb(psx_cpu *c) { psx_libcd_direct_data_callback(c, 0); }
void harness_cd_direct_control(psx_cpu *c) { psx_libcd_direct_control(c, 0); }
void harness_cd_direct_control_f(psx_cpu *c) { psx_libcd_direct_control_f(c, 0); }
void harness_cd_direct_control_b(psx_cpu *c) { psx_libcd_direct_control_b(c, 0); }
void harness_cd_direct_sync(psx_cpu *c) { psx_libcd_direct_sync(c, 0); }
void harness_cd_direct_ready(psx_cpu *c) { psx_libcd_direct_ready(c, 0); }
void harness_cd_direct_get_sector(psx_cpu *c) { psx_libcd_direct_get_sector(c, 0); }
void harness_cd_direct_data_sync(psx_cpu *c) { psx_libcd_direct_data_sync(c, 0); }
void harness_cd_direct_search_file(psx_cpu *c) { psx_libcd_direct_search_file(c, 0); }
void harness_cd_direct_read_file(psx_cpu *c) { psx_libcd_direct_read_file(c, 0); }
void harness_cd_direct_read(psx_cpu *c) { psx_libcd_direct_read(c, 0); }
void harness_cd_direct_read_sync(psx_cpu *c) { psx_libcd_direct_read_sync(c, 0); }
void harness_cd_direct_st_set_ring(psx_cpu *c) { psx_libcd_direct_st_set_ring(c, 0); }
void harness_cd_direct_st_set_stream(psx_cpu *c) { psx_libcd_direct_st_set_stream(c, 0); }
void harness_cd_direct_stream_start(psx_cpu *c) { psx_libcd_direct_stream_start(c, 0); }
void harness_cd_direct_stream_stop(psx_cpu *c) { psx_libcd_direct_stream_stop(c, 0); }
void harness_cd_direct_st_get_next(psx_cpu *c) { psx_libcd_direct_st_get_next(c, 0); }
void harness_cd_direct_st_free_ring(psx_cpu *c) { psx_libcd_direct_st_free_ring(c, 0); }
void harness_cd_direct_st_cd_interrupt(psx_cpu *c) { psx_libcd_direct_st_cd_interrupt(c, 0); }

/* ---- native libmcrd test wrappers --------------------------------------------------------------- */
void harness_mcrd_init(psx_cpu *c) { psx_libmcrd_init(c, 0); }
void harness_mcrd_end(psx_cpu *c) { psx_libmcrd_end(c, 0); }
void harness_mcrd_start(psx_cpu *c) { psx_libmcrd_start(c, 0); }
void harness_mcrd_stop(psx_cpu *c) { psx_libmcrd_stop(c, 0); }
void harness_mcrd_exist(psx_cpu *c) { psx_libmcrd_exist(c, 0); }
void harness_mcrd_accept(psx_cpu *c) { psx_libmcrd_accept(c, 0); }
void harness_mcrd_read_file(psx_cpu *c) { psx_libmcrd_read_file(c, 0); }
void harness_mcrd_write_file(psx_cpu *c) { psx_libmcrd_write_file(c, 0); }
void harness_mcrd_sync(psx_cpu *c) { psx_libmcrd_sync(c, 0); }
void harness_mcrd_create_file(psx_cpu *c) { psx_libmcrd_create_file(c, 0); }
void harness_mcrd_format(psx_cpu *c) { psx_libmcrd_format(c, 0); }

/* ---- direct libgpu test wrappers ---------------------------------------------------------------- */
void harness_gpu_direct_reset_graph(psx_cpu *c) { psx_libgpu_direct_reset_graph(c, 0, 0); }
void harness_gpu_direct_init_env(psx_cpu *c) { psx_libgpu_direct_init_guest_env(c->r[4]); }
void harness_gpu_direct_get_stat(psx_cpu *c) { c->r[2] = psx_gpu_stat(c->cycles); }
void harness_gpu_direct_set_disp_mask(psx_cpu *c) { psx_libgpu_direct_set_disp_mask(c, 0); }
void harness_gpu_direct_draw_sync(psx_cpu *c) { psx_libgpu_direct_draw_sync(c, 0); }
void harness_gpu_direct_clear_image(psx_cpu *c) { psx_libgpu_direct_clear_image(c, 0); }
void harness_gpu_direct_load_image(psx_cpu *c) { psx_libgpu_direct_load_image(c, 0); }
void harness_gpu_direct_store_image(psx_cpu *c) { psx_libgpu_direct_store_image(c, 0); }
void harness_gpu_direct_move_image(psx_cpu *c) { psx_libgpu_direct_move_image(c, 0); }
void harness_gpu_direct_clear_otag_r(psx_cpu *c) { psx_libgpu_direct_clear_otag_r(c, 0); }
void harness_gpu_direct_draw_otag(psx_cpu *c) { psx_libgpu_direct_draw_otag(c, 0); }
void harness_gpu_direct_put_draw_env(psx_cpu *c) { psx_libgpu_direct_put_draw_env(c, 0); }
void harness_gpu_direct_put_disp_env(psx_cpu *c) { psx_libgpu_direct_put_disp_env(c, 0); }

/* ---- direct libpress test wrappers -------------------------------------------------------------- */
void harness_press_reset(psx_cpu *c) { psx_libpress_dec_dct_reset(c, 0); }
void harness_press_set_iq(psx_cpu *c) { psx_libpress_dec_dct_set_iq(c, 0); }
void harness_press_in(psx_cpu *c) { psx_libpress_dec_dct_in(c, 0); }
void harness_press_out(psx_cpu *c) { psx_libpress_dec_dct_out(c, 0); }
void harness_press_in_sync(psx_cpu *c) { psx_libpress_dec_dct_in_sync(c, 0); }
void harness_press_out_sync(psx_cpu *c) { psx_libpress_dec_dct_out_sync(c, 0); }
void harness_press_in_cb(psx_cpu *c) { psx_libpress_dec_dct_in_callback(c, 0); }
void harness_press_out_cb(psx_cpu *c) { psx_libpress_dec_dct_out_callback(c, 0); }

/* ---- direct libspu test wrappers ---------------------------------------------------------------- */
void harness_spu_init(psx_cpu *c) { psx_libspu_init(c, 0, 0); }
void harness_spu_set_tsa(psx_cpu *c) { psx_libspu_set_transfer_start_addr(c, 0); }
void harness_spu_write(psx_cpu *c) { psx_libspu_write(c, 0); }
void harness_spu_read(psx_cpu *c) { psx_libspu_read(c, 0); }
void harness_spu_is_done(psx_cpu *c) { psx_libspu_is_transfer_completed(c, 0); }
void harness_spu_set_rev(psx_cpu *c) { psx_libspu_set_reverb(c, 0); }
void harness_spu_set_rev_param(psx_cpu *c) { psx_libspu_set_reverb_mode_param(c, 0); }
void harness_spu_set_rev_depth(psx_cpu *c) { psx_libspu_set_reverb_depth(c, 0); }
void harness_spu_set_rev_voice(psx_cpu *c) { psx_libspu_set_reverb_voice(c, 0); }
void harness_spu_set_key(psx_cpu *c) { psx_libspu_set_key(c, 0); }
void harness_spu_key_on_attr(psx_cpu *c) { psx_libspu_set_key_on_with_attr(c, 0); }
void harness_spu_keys_status(psx_cpu *c) { psx_libspu_get_all_keys_status(c, 0); }
void harness_spu_voice_attr(psx_cpu *c) { psx_libspu_set_voice_attr(c, 0); }
void harness_spu_common_attr(psx_cpu *c) { psx_libspu_set_common_attr(c, 0); }

/* ---- psx_gpu_hw_sink test probe (records counts & last triangle without SDL3) ------------------- */
static uint32_t hw_probe_counts[5]; /* reset, upload, fill, copy, tri */
static psx_gpu_hw_draw_state hw_probe_last_st;
static psx_gpu_hw_vtx hw_probe_last_v[3];
static void hw_probe_reset(void) { hw_probe_counts[0]++; }
static void hw_probe_upload(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram) {
    (void)x; (void)y; (void)w; (void)h; (void)vram;
    hw_probe_counts[1]++;
}
static void hw_probe_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint8_t r, uint8_t g, uint8_t b, uint16_t hw) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b; (void)hw;
    hw_probe_counts[2]++;
}
static void hw_probe_copy(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                          uint8_t ms, uint8_t mc, const uint16_t *vram) {
    (void)sx; (void)sy; (void)dx; (void)dy; (void)w; (void)h; (void)ms; (void)mc; (void)vram;
    hw_probe_counts[3]++;
}
static void hw_probe_tri(const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st) {
    hw_probe_counts[4]++;
    hw_probe_last_st = *st;
    memcpy(hw_probe_last_v, v, sizeof hw_probe_last_v);
}
static const psx_gpu_hw_sink hw_probe_sink = {
    hw_probe_reset, hw_probe_upload, hw_probe_fill, hw_probe_copy, hw_probe_tri,
};
void harness_gpu_direct_draw_prim(psx_cpu *c) { psx_libgpu_direct_draw_prim(c, 0); }
void harness_gpu_hw_stats(psx_cpu *c) {
    uint32_t dst = c->r[4];
    for (int i = 0; i < 5; i++) psx_sw(c, dst + (uint32_t)i * 4u, hw_probe_counts[i], 0);
    psx_sw(c, dst + 20u, (uint32_t)(uint16_t)hw_probe_last_st.clip_x2 | ((uint32_t)(uint16_t)hw_probe_last_st.clip_y2 << 16), 0);
    psx_sw(c, dst + 24u, hw_probe_last_st.tpage, 0);
    psx_sw(c, dst + 28u, (uint32_t)hw_probe_last_st.textured | ((uint32_t)hw_probe_last_st.abe << 1) |
                         ((uint32_t)hw_probe_last_st.is_rect << 2), 0);
    psx_sw(c, dst + 32u, (uint32_t)(int)hw_probe_last_v[2].x | ((uint32_t)(int)hw_probe_last_v[2].y << 16), 0);
    c->r[2] = hw_probe_counts[4];
}

void harness_gte_set_widescreen(psx_cpu *c) {
    psx_gte_set_widescreen((int)c->r[4], (int)c->r[5]);
    c->r[2] = (uint32_t)psx_gte_widescreen_enabled();
}

void harness_gte_rtps_count(psx_cpu *c) {
    c->r[2] = (uint32_t)psx_gte_rtps_count();
}

static uint32_t harness_frame_hook_addr;
static void harness_on_game_frame(psx_cpu *c, uint64_t frame) {
    (void)c;
    if (!harness_frame_hook_addr) return;
    psx_mouse_delta md;
    psx_mouse_consume(&md);
    psx_sw(c, harness_frame_hook_addr + 0u, (uint32_t)frame, 0);
    psx_sw(c, harness_frame_hook_addr + 4u, (uint32_t)(int32_t)(md.dx * 100.0f), 0);
    psx_sw(c, harness_frame_hook_addr + 8u, (uint32_t)(int32_t)(md.dy * 100.0f), 0);
    psx_sw(c, harness_frame_hook_addr + 12u, (uint32_t)(int32_t)(md.wheel_y * 100.0f), 0);
    psx_sw(c, harness_frame_hook_addr + 16u, md.buttons, 0);
}

void harness_mouse_setup(psx_cpu *c) {
    harness_frame_hook_addr = c->r[4];
    psx_mouse_set_config(1, 1.5f, 1);
    psx_mouse_reset_deltas();
    psx_mouse_push(12.5f, -4.0f, 1.0f, PSX_MOUSE_LEFT | PSX_MOUSE_RIGHT, 1);
    psx_mouse_push(2.5f, 1.0f, 0.5f, PSX_MOUSE_LEFT | PSX_MOUSE_RIGHT, 1);
    psx_game_frame_hook = harness_on_game_frame;
    c->r[2] = (uint32_t)(psx_mouse_is_enabled() | (psx_mouse_invert_y() << 1));
}

void harness_wait_one_vblank(psx_cpu *c) {
    uint64_t f0 = psx_frames;
    while (psx_frames == f0) psx_wait_event(c, 0);
    c->r[2] = (uint32_t)psx_frames;
}

/* ---- HARNESS_SOUND: the SPU mix, written while the program runs --------------------------------- */
static FILE *sound_capture;
static void sound_sink(const int16_t *stereo, unsigned pairs) {
    if (sound_capture) fwrite(stereo, sizeof(int16_t) * 2, pairs, sound_capture);
}

int main(int argc, char **argv) {
    if (argc < 7) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    static uint8_t image[PSX_RAM_SIZE];
    size_t size = fread(image, 1, sizeof image, f);
    fclose(f);
    uint32_t base = (uint32_t)strtoul(argv[2], NULL, 0);
    uint32_t regs[32];
    f = fopen(argv[3], "r");
    if (!f) return 1;
    for (int i = 0; i < 32; i++)
        if (fscanf(f, "%x", &regs[i]) != 1) return 1;
    fclose(f);
    uint32_t window = (uint32_t)strtoul(argv[4], NULL, 0), length = (uint32_t)strtoul(argv[5], NULL, 0);

    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_poll_threshold = UINT64_MAX;
    if (getenv("HARNESS_TRACE")) psx_trace = fopen(getenv("HARNESS_TRACE"), "w");
    if (getenv("HARNESS_SOUND")) {
        sound_capture = fopen(getenv("HARNESS_SOUND"), "wb");
        if (sound_capture) psx_spu_sink = sound_sink;
    }
    if (getenv("HARNESS_DISC") && psx_cdrom_open(getenv("HARNESS_DISC"))) return 1;
    if (getenv("HARNESS_INSTANT_CD")) psx_libcd_direct_set_instant(1);
    if (getenv("HARNESS_CARD") && psx_card_open(0, getenv("HARNESS_CARD"))) return 1;
    if (getenv("HARNESS_CARD2") && psx_card_open(1, getenv("HARNESS_CARD2"))) return 1;
    if (getenv("HARNESS_DISABLE_DEVICE")) {
        uint32_t mask = 0;
        if (psx_device_parse_mask(getenv("HARNESS_DISABLE_DEVICE"), &mask)) return 2;
        psx_device_disable(mask);
    }
    if (getenv("HARNESS_GPU_HW_PROBE")) psx_gpu_hw = &hw_probe_sink;
    for (int e = 6; e < argc; e++) {
        uint32_t entry = (uint32_t)strtoul(argv[e], NULL, 0);
        static psx_cpu cpu;
        psx_cpu *c = &cpu;
        psx_memory_reset();
        memcpy(psx_ram + (base & (PSX_RAM_SIZE - 1)), image, size);
        psx_devices_reset();
        if (getenv("HARNESS_PAD")) psx_pad_buttons[0] = (uint16_t)strtoul(getenv("HARNESS_PAD"), NULL, 0);
        memset(c, 0, sizeof *c);
        memcpy(c->r, regs, sizeof regs);
        psx_bios_init(c);
        psx_stop_kind stop = psx_run_from(c, entry);
        printf("%08x %d %08x\n", entry, (int)stop, stop == PSX_STOP_EXIT ? 0 : psx_last_run.stop_pc);
        if (getenv("HARNESS_VERBOSE")) fprintf(stderr, "%08x: %s (%llu cycles, %llu frames)\n", entry,
                                               psx_last_run.message, (unsigned long long)c->cycles,
                                               (unsigned long long)psx_frames);
        for (int i = 0; i < 32; i++) printf("%08x ", c->r[i]);
        printf("%08x %08x\n", c->hi, c->lo);
        for (uint32_t i = 0; i < length; i++) printf("%02x", psx_ram[(window + i) & (PSX_RAM_SIZE - 1)]);
        printf("\n");
    }
    return 0;
}
