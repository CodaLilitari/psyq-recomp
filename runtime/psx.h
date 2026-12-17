/* psyq-recomp runtime: the CPU context and the calls recompiled code makes.
 *
 * Recompiled functions take a psx_cpu and run the guest's instructions on it.
 * Memory accesses go through the inline functions below: RAM is a plain array,
 * everything else (scratchpad, I/O registers, the kernel area, cache control)
 * goes to the runtime's slow path, which is where the baseline's device models
 * and the logs hook in. Written from psx-spx; see docs/architecture.md.
 */
#ifndef PSX_H
#define PSX_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)       /* clang for the MSVC target defines only __clang__ */
#define PSX_NORETURN __attribute__((noreturn))
#define PSX_UNLIKELY(x) __builtin_expect(!!(x), 0)
#elif defined(_MSC_VER)
#define PSX_NORETURN __declspec(noreturn)
#define PSX_UNLIKELY(x) (x)
#else
#define PSX_NORETURN
#define PSX_UNLIKELY(x) (x)
#endif

enum { PSX_RAM_SIZE = 0x200000, PSX_SCRATCH_SIZE = 0x400, PSX_KERNEL_END = 0x10000 };

/* COP0 registers that matter on the PS1 (psx-spx, "COP0 - Register Summary"). */
enum { COP0_BPC = 3, COP0_BDA = 5, COP0_JUMPDEST = 6, COP0_DCIC = 7, COP0_BADVADDR = 8, COP0_BDAM = 9,
       COP0_BPCM = 11, COP0_SR = 12, COP0_CAUSE = 13, COP0_EPC = 14, COP0_PRID = 15 };

typedef struct psx_cpu {
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t cop0[32];
    uint32_t gte_data[32];
    uint32_t gte_ctrl[32];
    uint32_t pc;              /* the guest instruction that last entered the runtime, for logs */
    uint64_t cycles;          /* virtual time in CPU cycles, estimated per basic block (recomp/mips/emit.py) */
} psx_cpu;

typedef void (*psx_func)(psx_cpu *c);

typedef struct psx_function {
    uint32_t address;
    psx_func func;
} psx_function;

/* Code a game loads at run time, recompiled ahead of time (recomp/psxrecomp.py --overlay). Overlays
 * can share a region of RAM; a call into one goes to the overlay whose code is there now, recognised
 * by the first word of the function called and by sample code words spread across it. */
typedef struct psx_overlay_function {
    uint32_t address;
    psx_func func;
    uint32_t first_word;
} psx_overlay_function;

typedef struct psx_overlay {
    const char *name;
    uint32_t base, size;
    const psx_overlay_function *functions;   /* sorted by address */
    unsigned function_count;
    const uint32_t *samples;                 /* address, word pairs, code only */
    unsigned sample_count;
} psx_overlay;

extern uint8_t psx_ram[PSX_RAM_SIZE];
extern int psx_cache_isolated;      /* SR.IsC: stores go to the cache, not to memory */
extern uint64_t psx_next_event;     /* virtual time of the next device event or runtime check */

/* Slow paths and services (runtime). */
uint32_t psx_read_slow(psx_cpu *c, uint32_t address, int size, uint32_t pc);
void psx_write_slow(psx_cpu *c, uint32_t address, uint32_t value, int size, uint32_t pc);
void psx_call(psx_cpu *c, uint32_t target, uint32_t pc);           /* jalr, jr to a register, external */
void psx_syscall(psx_cpu *c, uint32_t pc);
PSX_NORETURN void psx_break(psx_cpu *c, uint32_t pc, uint32_t code);
PSX_NORETURN void psx_overflow(psx_cpu *c, uint32_t pc);
PSX_NORETURN void psx_invalid(psx_cpu *c, uint32_t pc, const char *why);
PSX_NORETURN void psx_bad_jump(psx_cpu *c, uint32_t pc, uint32_t target);
void psx_events(psx_cpu *c, uint32_t pc);     /* device events, interrupts, wait detection */
void psx_wait_event(psx_cpu *c, uint32_t pc); /* advance the clock to the next event and run it:
                                               what a native replacement's wait loop calls */
uint32_t psx_mfc0(psx_cpu *c, int reg, uint32_t pc);
void psx_mtc0(psx_cpu *c, int reg, uint32_t value, uint32_t pc);
void psx_rfe(psx_cpu *c, uint32_t pc);
uint32_t gte_read_data(psx_cpu *c, int reg);
uint32_t gte_read_ctrl(psx_cpu *c, int reg);
void gte_write_data(psx_cpu *c, int reg, uint32_t value);
void gte_write_ctrl(psx_cpu *c, int reg, uint32_t value);
void gte_command(psx_cpu *c, uint32_t command, uint32_t pc);

/* Native library replacements (Phase 4). A replacement takes its arguments as the game passed
 * them (a0..a3 and the stack, result in v0) and works on guest addresses. The library's own
 * data words differ per game, so each replacement takes a layout of guest addresses that the
 * game's project supplies from its identification work. */

/* libetc VSync's data words (in the guest's library data area). */
typedef struct psx_libetc_vsync_layout {
    uint32_t counter;       /* the vblank counter, incremented by the game's vblank handler */
    uint32_t last_counter;  /* the counter value the last waiting call left behind */
    uint32_t last_timer;    /* the timer value the last waiting call left behind */
    uint32_t gpustat_ptr;   /* a word holding the GPUSTAT address (1F801814h) */
    uint32_t timer_ptr;     /* a word holding the timer 1 value address (1F801110h) */
} psx_libetc_vsync_layout;

/* libetc VSync(mode) in a0, result in v0: mode < 0 returns the vblank counter at once;
 * mode == 1 returns the timer ticks since the last waiting call; mode == 0 waits for the
 * next vblank; mode > 1 waits until the counter has advanced mode - 1 past the last wait,
 * then for the following vblank edge. Waiting runs device events, so interrupts are taken
 * exactly as they are inside recompiled code. */
void psx_libetc_vsync(psx_cpu *c, uint32_t pc, const psx_libetc_vsync_layout *layout);

/* The mode swap's data: a word holding the address of the mode
 * halfword. */
typedef struct psx_libetc_swap_layout {
    uint32_t ptr_word;
} psx_libetc_swap_layout;

/* The mode swap: answer the halfword the layout's pointer names,
 * storing a0's low halfword there in its place. */
void psx_libetc_swap_halfword(psx_cpu *c, uint32_t pc, const psx_libetc_swap_layout *layout);

/* The halfword getter's data: the halfword's own address. */
typedef struct psx_libetc_halfword_layout {
    uint32_t addr;
} psx_libetc_halfword_layout;

/* The halfword getter: answer the halfword at the layout's address. */
void psx_libetc_get_halfword(psx_cpu *c, uint32_t pc, const psx_libetc_halfword_layout *layout);

/* A full word's own address, for the word swap and getter. */
typedef struct psx_libetc_word_layout {
    uint32_t addr;
} psx_libetc_word_layout;

/* The word swap: answer the word at the layout's address,
 * storing a0 there in its place. */
void psx_libetc_swap_word(psx_cpu *c, uint32_t pc, const psx_libetc_word_layout *layout);
/* The word getter: answer the word at the layout's address. */
void psx_libetc_get_word(psx_cpu *c, uint32_t pc, const psx_libetc_word_layout *layout);

/* The timer mark's data: the timer value register and the two
 * destination words (the timer reading at the first, the argument
 * at the second). */
typedef struct psx_libetc_timer_mark_layout {
    uint32_t timer;
    uint32_t words;
} psx_libetc_timer_mark_layout;

/* Store the current timer halfword at the first word and a0 at the
 * second. */
void psx_libetc_store_timer_mark(psx_cpu *c, uint32_t pc, const psx_libetc_timer_mark_layout *layout);

/* The state check on the struct at a0: answer 0 only when its
 * halfword at +230 is nonzero and its byte at +70 is 255, else 1. */
void psx_libetc_check_state(psx_cpu *c, uint32_t pc);

/* The control-bit setters' data: a word holding the control
 * register's address. */
typedef struct psx_libetc_control_layout {
    uint32_t ptr_word;
} psx_libetc_control_layout;

/* Mask the control word with 0xF0FFFFFF and set 0x20000000 (the
 * first) or 0x22000000 (the second). */
void psx_libetc_control_bits20(psx_cpu *c, uint32_t pc, const psx_libetc_control_layout *layout);
void psx_libetc_control_bits22(psx_cpu *c, uint32_t pc, const psx_libetc_control_layout *layout);

/* The timer-mark check, over the mark layout: read the timer; when
 * it has wrapped below the marked word, add the timer's target (at
 * +8, or 0x10000 when the target is zero); when the mode halfword
 * (at +4) lacks bit 0x200 the difference shifts down 3; answer 1
 * once the difference reaches the marked interval word. */
void psx_libetc_timer_elapsed(psx_cpu *c, uint32_t pc, const psx_libetc_timer_mark_layout *layout);

/* The halfword table store's data: the word holding the table's
 * address and the word holding the shift count. */
typedef struct psx_libetc_table_half_layout {
    uint32_t table_word;
    uint32_t shift_word;
} psx_libetc_table_half_layout;

/* Store a halfword into the table at index a0: a1 as-is when a2 is
 * zero, else a1 shifted down by the shift word's value. */
void psx_libetc_table_store_half(psx_cpu *c, uint32_t pc, const psx_libetc_table_half_layout *layout);

/* The change-only store's data: the table's base address. */
typedef struct psx_libetc_changed_layout {
    uint32_t table;
} psx_libetc_changed_layout;

/* Store a1 into the table word at index a0 only when it differs. */
void psx_libetc_store_changed(psx_cpu *c, uint32_t pc, const psx_libetc_changed_layout *layout);

/* Zero a1 words at a0. */
void psx_libetc_clear_words(psx_cpu *c, uint32_t pc);

/* The state tick's data: a word holding the completion callback. */
typedef struct psx_libetc_tick_layout {
    uint32_t callback_word;
} psx_libetc_tick_layout;

/* Tick the channel struct at a0: bump its counter at +76, then run
 * its state byte (+70) and sub-count (+74): state 1 counts to 2,
 * then sets +73 to 2 and the state to 255; other nonzero states
 * count to 4, then run the callback when +73 is set. Afterwards,
 * unless the byte at the +60 word's address is 243, write 255 and
 * 0 to the +48 word's address and clear the byte at +232. */
void psx_libetc_state_tick(psx_cpu *c, uint32_t pc, const psx_libetc_tick_layout *layout);

/* The value adjust's data: the base word of its parameter block
 * (table pointer at +0, enable at +36, shift at +40, modulus at
 * +44, mask source at +48). */
typedef struct psx_libetc_adjust_layout {
    uint32_t base_word;
} psx_libetc_adjust_layout;

/* Adjust a1 and maybe store it: when enabled, round a1 up by the
 * modulus and mask it unless it divides evenly (a zero modulus
 * breaks, as in the guest); shift the result down; a0 of -2
 * answers it unshifted, -1 answers it shifted to 16 bits, and any
 * other a0 stores the shifted halfword into the table and answers
 * the unshifted value. */
void psx_libetc_adjust_value(psx_cpu *c, uint32_t pc, const psx_libetc_adjust_layout *layout);

/* A fixed busy delay: sixty rounds of a multiply-by-13 on the
 * stack, no arguments and no answer. */
void psx_libetc_busy_delay(psx_cpu *c, uint32_t pc);

/* One-call wrappers: each keeps the guest body's frame (sp drops
 * 24, ra saved at sp+16), leaves layout.ret in ra for the callee,
 * runs layout.callee and answers as it does. The other fields
 * serve one shape each. */
typedef struct psx_libetc_call_layout {
    uint32_t callee;
    uint32_t ret;
    uint32_t a0_value;
    uint32_t a1_value;
    uint32_t word;
    uint32_t a2_value;
    uint32_t word2;
} psx_libetc_call_layout;

/* The arguments go to the callee unchanged. */
void psx_libetc_call_plain(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* The original a0 moves to a1 and layout.a0_value takes a0. */
void psx_libetc_call_shifted(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* a0 and a1 become layout.a0_value and layout.a1_value. */
void psx_libetc_call_fixed(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* a0 and a1 are stored at layout.word and layout.word+4 first,
 * then passed to the callee unchanged. */
void psx_libetc_call_store_pair(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* After the call, v0 answers the inverted word at layout.word. */
void psx_libetc_call_invert_word(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* a2 becomes layout.a2_value; afterwards v0 answers whether the
 * callee's unsigned answer was under 1. */
void psx_libetc_call_arg2_bool(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* Zero layout.word and layout.word2 first, then run the callee
 * with the arguments unchanged. */
void psx_libetc_call_zero_pair(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);
/* No frame: v0 takes the word at layout.word, then a tail call
 * to layout.callee (ra stays the caller's). */
void psx_libetc_tail_call_loaded(psx_cpu *c, uint32_t pc, const psx_libetc_call_layout *layout);

/* One callee with two call sites, for the signed-angle wrapper. */
typedef struct psx_libetc_abs_layout {
    uint32_t callee;
    uint32_t ret_pos;
    uint32_t ret_neg;
} psx_libetc_abs_layout;

/* Run the callee on a0's magnitude to 12 bits; a negative a0
 * negates the callee's answer. */
void psx_libetc_call_abs12(psx_cpu *c, uint32_t pc, const psx_libetc_abs_layout *layout);

/* The ranged adjust's parts: the adjust callee and its return
 * address, a halfword cell, a shift word, and the range
 * [base, base + span]. */
typedef struct psx_libetc_range_layout {
    uint32_t callee, ret, half_addr, shift_word, base, span;
} psx_libetc_range_layout;

/* Out of range (unsigned) answers 0; otherwise run the callee
 * with (-1, a0), keep its answer in the halfword cell, and
 * answer it read back and shifted up by the shift word. */
void psx_libetc_adjust_range(psx_cpu *c, uint32_t pc, const psx_libetc_range_layout *layout);

/* A word holding a flag block's address. */
typedef struct psx_libetc_flag_layout {
    uint32_t ptr_word;
} psx_libetc_flag_layout;

/* Answer 1 only when bit 0 of both block+4 and block+0 is set. */
void psx_libetc_flag_pair(psx_cpu *c, uint32_t pc, const psx_libetc_flag_layout *layout);

/* A wait then two calls: spin while wait_word is nonzero, run
 * first with (a0_value, 0), then second. */
typedef struct psx_libetc_wait_layout {
    uint32_t wait_word, first, ret1, second, ret2, a0_value;
} psx_libetc_wait_layout;

void psx_libetc_wait_call2(psx_cpu *c, uint32_t pc, const psx_libetc_wait_layout *layout);

/* A pending-value word, its consumer and the return address. */
typedef struct psx_libetc_flush_layout {
    uint32_t word, callee, ret;
} psx_libetc_flush_layout;

/* When the word is not negative, run the callee on it and mark
 * the word -1. */
void psx_libetc_flush_word(psx_cpu *c, uint32_t pc, const psx_libetc_flush_layout *layout);

/* The clamped call's parts: a clamp limit for a1, the callee,
 * and two words — the flag tested after the call and the word
 * cleared when it is zero. */
typedef struct psx_libetc_clamp_layout {
    uint32_t callee, ret, flag_word, clear_word, limit;
} psx_libetc_clamp_layout;

/* Clamp a1 at the limit (unsigned), run the callee on
 * (a0, clamped), answer the clamped value, and clear
 * clear_word when flag_word reads zero. */
void psx_libetc_clamp_call(psx_cpu *c, uint32_t pc, const psx_libetc_clamp_layout *layout);

/* Zero the halfword at block+10 (the block from the layout's
 * pointer word), then a ten-count busy delay on the stack. */
void psx_libetc_clear_half_delay(psx_cpu *c, uint32_t pc, const psx_libetc_flag_layout *layout);

/* A reset chain: run first, clear three words at block and set
 * -1 at block+16, run second, then third with two fixed
 * arguments. */
typedef struct psx_libetc_chain3_layout {
    uint32_t first, ret1, block, second, ret2, third, ret3;
    uint32_t a0_value, a1_value;
} psx_libetc_chain3_layout;

void psx_libetc_reset_chain(psx_cpu *c, uint32_t pc, const psx_libetc_chain3_layout *layout);

/* A six-byte template's address for the code formatter. */
typedef struct psx_libetc_format_layout {
    uint32_t src;
} psx_libetc_format_layout;

/* Copy the template's six bytes to a1, then write a0's two
 * nibbles as '0'-based digits at a1+2 and a1+3. */
void psx_libetc_format_code(psx_cpu *c, uint32_t pc, const psx_libetc_format_layout *layout);

/* Map a0: 0 to 0, 1 to 2, 2 to 1, 4 to 3, anything else to
 * itself with 0x8000 set. */
void psx_libetc_map_code(psx_cpu *c, uint32_t pc);

/* Copy a2 bytes from a1 to a0 (backwards when a0 is not below
 * a1, so overlap is safe); the forward walk answers its end
 * pointer, the backward one a0. A count that reads negative
 * copies nothing. */
void psx_libetc_move_bytes(psx_cpu *c, uint32_t pc);

/* A guarded block's parts, shared by its init/open/start
 * entries: the block (guarded by its first halfword), three
 * register-address words and the dispatch table word. */
typedef struct psx_libetc_blockinit_layout {
    uint32_t block, ptr_a, ptr_b, ptr_c;
    uint32_t clear_fn, clear_count, ret1, ser_fn, ret2, next;
} psx_libetc_blockinit_layout;

/* When the block's guard halfword is set, answer 0. Otherwise
 * zero through ptr_b, copy that halfword through ptr_a, write
 * 0x33333333 through ptr_c, clear the block through clear_fn,
 * run ser_fn on block+56, then tail into next with this frame
 * left in place for it. */
void psx_libetc_block_init(psx_cpu *c, uint32_t pc, const psx_libetc_blockinit_layout *layout);

typedef struct psx_libetc_blockopen_layout {
    uint32_t block, ser_fn, ret1, ptr_b, ptr_c, sync_fn, ret2;
} psx_libetc_blockopen_layout;

/* When the guard halfword is set, answer 0. Otherwise run
 * ser_fn on block+56, raise the guard, copy the halfword at
 * block+0x32 through ptr_b and the word at block+0x34 through
 * ptr_c, run sync_fn, and answer the block. */
void psx_libetc_block_open(psx_cpu *c, uint32_t pc, const psx_libetc_blockopen_layout *layout);

typedef struct psx_libetc_blockstart_layout {
    uint32_t block2, first_fn, ret0, ser_fn, ser_ret;
    uint32_t install_a, a_ret, table_word, install_b, b_ret;
    uint32_t stub_fn, stub_ret, sync_fn, sync_ret;
} psx_libetc_blockstart_layout;

/* The init's second half (also enterable directly): run
 * first_fn when v0 is nonzero; store block2+0xFDC at block2
 * and run ser_fn on block2-4; raise the guard halfword at
 * block2-0x3C; run the two installs, keeping each answer in
 * the dispatch table (at +0x14, then +4); run the stub and
 * the sync; answer block2-0x3C and tear down the caller's
 * 24-byte frame (ra at +20, s0 at +16). */
void psx_libetc_block_start(psx_cpu *c, uint32_t pc, const psx_libetc_blockstart_layout *layout);

/* A one-shot init's parts: a guard word, then enter, a
 * registration on a fixed argument, an open on three fixed
 * arguments whose answer is kept and handed to use, then exit. */
typedef struct psx_libetc_once_layout {
    uint32_t guard_word, enter_fn, enter_ret;
    uint32_t reg_fn, reg_arg, reg_ret;
    uint32_t open_fn, open_a0, open_a1, open_a2, open_ret;
    uint32_t keep_word, use_fn, use_ret, exit_fn, exit_ret;
} psx_libetc_once_layout;

/* When the guard word is already set, return at once (the
 * answer is whatever it holds). Otherwise set it to 1 and run
 * the sequence. */
void psx_libetc_once_init(psx_cpu *c, uint32_t pc, const psx_libetc_once_layout *layout);

/* A block set-up's parts: enter, two function addresses to
 * plant in the block, two registrations of it, then exit. */
typedef struct psx_libetc_bsetup_layout {
    uint32_t block, enter_fn, enter_ret, fn_a, fn_b;
    uint32_t reg_fn, reg_ret, reg2_fn, reg2_ret, exit_fn, exit_ret;
} psx_libetc_bsetup_layout;

/* Run enter; plant fn_a at block+4 and fn_b at block+8, clear
 * block+0 and block+12, register (1, block) twice, run exit;
 * answer 1. */
void psx_libetc_block_setup(psx_cpu *c, uint32_t pc, const psx_libetc_bsetup_layout *layout);

/* A mode-selected call's parts: the mode word, the main callee
 * with three return addresses, an alternate callee, a
 * halfword cell and a shift word. */
typedef struct psx_libetc_mode_layout {
    uint32_t mode_word, main_fn, ret1, ret2, ret3;
    uint32_t alt_fn, alt_ret, half_addr, shift_word;
} psx_libetc_mode_layout;

/* When the mode word reads zero, run main_fn on (2, s),
 * (1, s) and (3, a0, a1) with s the halfword cell shifted by
 * the shift word; otherwise run alt_fn on (a0, a1). Both
 * answer the original a1. */
void psx_libetc_mode_call(psx_cpu *c, uint32_t pc, const psx_libetc_mode_layout *layout);

/* A polling dispatch's parts: the poll and middle callees, a
 * state block and an output pair. */
typedef struct psx_libetc_poll_layout {
    uint32_t poll_fn, ret1, mid_fn, mid_ret, ret2, state, out_pair, cb_ret;
} psx_libetc_poll_layout;

/* Poll; a nonzero answer returns at once. Run the middle
 * callee and poll again; a zero answer now answers 1.
 * Otherwise mark state+8, move the pair at state to out_pair,
 * clear it, and run the callback at state+0x40 on the moved
 * pair when set. */
void psx_libetc_poll_state(psx_cpu *c, uint32_t pc, const psx_libetc_poll_layout *layout);

/* A range list word and a shift word. */
typedef struct psx_libetc_ranges_layout {
    uint32_t list_word, shift_word;
} psx_libetc_ranges_layout;

/* With v = a0 shifted up by the shift word, walk the 8-byte
 * entries at the list: bit 31 skips, bit 30 answers 0, else
 * answer 1 unless v falls past base+length (base the entry's
 * low 28 bits, length its second word), which walks on. A
 * null list answers 0. */
void psx_libetc_range_search(psx_cpu *c, uint32_t pc, const psx_libetc_ranges_layout *layout);

/* A guarded block base, three pointer words, and two service
 * stubs with their return addresses. */
typedef struct psx_libetc_blockclose_layout {
    uint32_t block, word_low, word_mid, word_high, stub_a, ret_a, stub_b, ret_b;
} psx_libetc_blockclose_layout;

/* With the guard halfword at the block clear, answer 0. Else
 * run stub A; copy the halfword through the mid word to
 * block+0x32 and the word through the high word to block+0x34;
 * zero that halfword and copy it back through the low word;
 * mask the word through the high word with 0x77777777; run
 * stub B; clear the guard and answer the block. */
void psx_libetc_block_close(psx_cpu *c, uint32_t pc, const psx_libetc_blockclose_layout *layout);

/* A saved-return cell, a stub, a BIOS vector and number, two
 * six-word sets, and two tail stubs, each call with its return
 * address. */
typedef struct psx_libetc_patchcheck_layout {
    uint32_t saved_word, stub_a, ret_a, bios_vec, bios_no, ret_b,
        check_words, patch_words, tail_a, tail_ret_a, tail_b, tail_ret_b;
} psx_libetc_patchcheck_layout;

/* Save the return address in the cell, run stub A, then the
 * BIOS vector with its number in t1; the destination is the
 * answer's word at +0x18 plus 0x28. When its six words match
 * the check set, overwrite them with the patch set. Either
 * way run the two tail stubs and take the return address back
 * from the cell. */
void psx_libetc_check_patch(psx_cpu *c, uint32_t pc, const psx_libetc_patchcheck_layout *layout);

/* Three state words and a callee with two return addresses. */
typedef struct psx_libetc_confirm_layout {
    uint32_t word_a, word_b, word_c, callee, ret, retry_ret;
} psx_libetc_confirm_layout;

/* Answer 1 at once when word A or word B already reads 1.
 * Else run the callee on the word C value: with a0 other than
 * 1, an answer of 1 is stored to word B and any other answer
 * passes through; with a0 at 1, retry while the callee
 * answers 0, then store 1 to word B and answer 1. */
void psx_libetc_state_confirm(psx_cpu *c, uint32_t pc, const psx_libetc_confirm_layout *layout);

/* A gate word, a delay callee, a base pointer word, a callback
 * word and a fallback callee, the calls with return addresses. */
typedef struct psx_libetc_drain_layout {
    uint32_t gate_word, delay_fn, delay_ret, base_word, cb_word, cb_ret,
        fallback_fn, fallback_ret;
} psx_libetc_drain_layout;

/* With the gate word clear, run the delay. Clear bits 4-5 of
 * the halfword at base+0x1aa and spin while they read back
 * set (up to 0xf01 laps). Then run the callback word's
 * function on 0xf0000000 when set, else the fallback on
 * (0xf0000009, 0x20). */
void psx_libetc_drain_finish(psx_cpu *c, uint32_t pc, const psx_libetc_drain_layout *layout);

/* A saved-return cell, a stub, a BIOS vector and number, two
 * pointer cells and a tail stub, the calls with return
 * addresses. */
typedef struct psx_libetc_plantclear_layout {
    uint32_t saved_word, stub_a, ret_a, bios_vec, bios_no, ret_b,
        cell_a, cell_b, tail_fn, tail_ret;
} psx_libetc_plantclear_layout;

/* Save the return address, run stub A and the BIOS vector;
 * from the base at the answer's +0x16c word, plant base+0x884
 * and base+0x894 in the two cells, zero the eleven words at
 * base+0x594, run the tail stub and take the return address
 * back. */
void psx_libetc_plant_and_clear(psx_cpu *c, uint32_t pc, const psx_libetc_plantclear_layout *layout);

/* A saved-return cell, a stub, a BIOS vector and number and
 * two tail stubs, the calls with return addresses. */
typedef struct psx_libetc_tableclear_layout {
    uint32_t saved_word, stub_a, ret_a, bios_vec, bios_no, ret_b,
        tail_a, tail_ret_a, tail_b, tail_ret_b;
} psx_libetc_tableclear_layout;

/* Save the return address, run stub A and the BIOS vector;
 * zero the nine words at the answer's +0x16c word plus 0x62c,
 * run the two tail stubs and take the return address back. */
void psx_libetc_table_clear(psx_cpu *c, uint32_t pc, const psx_libetc_tableclear_layout *layout);

/* A seven-call sequence's callees with their return addresses
 * and the done word. */
typedef struct psx_libetc_initseq_layout {
    uint32_t clear_fn, clear_ret, stub_a, ret_a, plant_fn, plant_ret,
        stub_b, ret_b, stub_c, ret_c, setup_fn, setup_ret,
        final_fn, final_ret, done_word;
} psx_libetc_initseq_layout;

/* Keep the four arguments across the clear, stub A, the
 * plant, stub B, stub C on 0 and the set-up; then run the
 * final callee on the kept arguments, mark the done word 1
 * and answer 1. */
void psx_libetc_init_sequence(psx_cpu *c, uint32_t pc, const psx_libetc_initseq_layout *layout);

/* A word holding a table's address. */
typedef struct psx_libetc_entrymode_layout {
    uint32_t table_word;
} psx_libetc_entrymode_layout;

/* With a0's low halfword at 3 or above, answer 0. Else clear
 * the entry's halfword at +4 (entries stride 16), store a1's
 * halfword at +8, build a mode from a2's bits 0, 4 and 12
 * (0x48, or 0x49 under bit 4 for entries under 2, or 0x248
 * for entry 2 without bit 0; plus 0x100 for entries under 2
 * without bit 0, plus 0x10 under bit 12), store it at +4 and
 * answer 1. */
void psx_libetc_entry_mode(psx_cpu *c, uint32_t pc, const psx_libetc_entrymode_layout *layout);

/* A state block, a mask word, five sequence callees and a
 * busy reporter with its fixed argument, the calls with
 * return addresses. */
typedef struct psx_libetc_codeclaim_layout {
    uint32_t state, mask_word, format_fn, format_ret, mid_a, ret_a,
        mid_b, ret_b, mid_c, ret_c, map_fn, map_ret,
        busy_fn, busy_arg, busy_ret;
} psx_libetc_codeclaim_layout;

/* With the state word set, run the busy reporter on its
 * argument and answer -1. Else set the mask bit the state's
 * +0xc word names, format a0 into a stack buffer through the
 * format callee, run the three middle callees (the second on
 * the buffer), map the third's answer through the map callee
 * and answer that. */
void psx_libetc_code_claim(psx_cpu *c, uint32_t pc, const psx_libetc_codeclaim_layout *layout);

/* A state block, a claim mark and name, a claim callee, a
 * busy reporter and its four refusal texts, the calls with
 * return addresses. */
typedef struct psx_libetc_markclaim_layout {
    uint32_t state, mark, name, claim_fn, claim_ret, busy_fn, busy_ret,
        text_neg, text_busy, text_a2, text_a1;
} psx_libetc_markclaim_layout;

/* Refuse with a report (answering 0) when the state word at
 * +0x10 reads negative, when the state word itself reads
 * above zero, or when a2 or a1 carries low-seven bits. Else
 * mark the state, clear its next two words, keep a1, a2 and
 * a0 at +0x14, +0x18 and +0x1c, run the claim callee on the
 * name and answer 1. */
void psx_libetc_marked_claim(psx_cpu *c, uint32_t pc, const psx_libetc_markclaim_layout *layout);

/* A base pointer word, a mode word, a flag word, a value
 * word and a check callee with its return address. */
typedef struct psx_libetc_modebit_layout {
    uint32_t base_word, mode_word, flag_word, value_word, check_fn, check_ret;
} psx_libetc_modebit_layout;

/* Answer the mode word. On a0 of 0, clear bit 7 of the
 * halfword at base+0x1aa and the mode word. On 1, set both
 * when the flag word already reads 1 or the check callee on
 * the value word answers 0, else clear both. Any other a0
 * only reads the mode word back. */
void psx_libetc_mode_bit(psx_cpu *c, uint32_t pc, const psx_libetc_modebit_layout *layout);

/* A state word, a busy reporter with its fixed argument and
 * four attempt callees, the calls with return addresses. */
typedef struct psx_libetc_retry_layout {
    uint32_t state, busy_fn, busy_arg, busy_ret, fn_a, ret_a,
        fn_b, ret_b, fn_c, ret_c, fn_d, ret_d;
} psx_libetc_retry_layout;

/* With the state word set, run the busy reporter and answer
 * -1. Else fill a 128-byte stack buffer with 0xff and try
 * up to 15 times: callee A, callee B, callee C on (a0, the
 * attempt index, the buffer), callee D; a nonzero answer
 * from D answers 0, fifteen failures answer 1. */
void psx_libetc_buffer_retry(psx_cpu *c, uint32_t pc, const psx_libetc_retry_layout *layout);

/* Three callees and a finisher with their return addresses,
 * a state base and a kept word. */
typedef struct psx_libetc_reset_layout {
    uint32_t first_fn, first_ret, second_fn, second_ret, once_fn, once_ret,
        base, keep_word, call_fn, call_ret;
} psx_libetc_reset_layout;

/* Run the first callee, the second on the kept a0; with a0
 * at zero fill the 24 halfwords ending at base+0xe2 with
 * 0xc000; run the once callee; zero the words at base+0x8c
 * and +0x90 and the block at +0x9c (word, two halfwords, two
 * words), plant the kept word's value at +0x94, run the
 * finisher on (0xd1, that value, 0), and zero nine more
 * words across the base. The answer is the finisher's. */
void psx_libetc_state_reset(psx_cpu *c, uint32_t pc, const psx_libetc_reset_layout *layout);

/* A state block and its slot word, a clear word, two claim
 * names, and claim, open and close callees with their return
 * addresses. */
typedef struct psx_libetc_slotstate_layout {
    uint32_t state, slot_word, clear_word, name_init, name_open,
        claim_fn, claim_ret_init, claim_ret_open,
        open_fn, open_ret, close_fn, close_ret;
} psx_libetc_slotstate_layout;

/* Drive the word at a0 as a state: 0 clears the clear word,
 * claims under the init name, becomes 10 and answers 0; 10
 * answers 1 while the state word is set, else opens through
 * the open callee on (state+0x1c, 0x8001), keeping its
 * answer at state+0xc — a negative answer plants 5 in the
 * state word and answers 1, else it falls into the 11 case;
 * 11 claims under the open name, becomes 20 and answers 0;
 * 20 closes the slot word's value through the close callee,
 * plants -1 there and answers 1; anything else answers 0. */
void psx_libetc_slot_state(psx_cpu *c, uint32_t pc, const psx_libetc_slotstate_layout *layout);

/* A state block, a claim mark and name, claim, format, copy
 * and busy callees with their return addresses, and four
 * refusal texts. */
typedef struct psx_libetc_argsclaim_layout {
    uint32_t state, mark, name, claim_fn, claim_ret, format_fn, format_ret,
        copy_fn, copy_ret, busy_fn, busy_ret,
        text_busy, text_state, text_a4, text_a3;
} psx_libetc_argsclaim_layout;

/* Refuse with a report (answering 0) when the state word
 * reads above zero, when the word at state+0x10 reads
 * nonnegative, or when the stack fifth argument or a3
 * carries low-seven bits. Else format a0 at state+0x20,
 * copy it to a1, mark the state, clear its next two words,
 * keep a0, a3, the stack argument and a2 at +0xc, +0x14,
 * +0x18 and +0x1c, claim under the name and answer 1. */
void psx_libetc_args_claim(psx_cpu *c, uint32_t pc, const psx_libetc_argsclaim_layout *layout);

/* A state block: the words at +0x0 and +0x4 hold a pending
 * pair, the word at +0x8 is a done flag, and the words at
 * +0x48 and +0x4c hold the result pair. */
typedef struct psx_libetc_statesync_layout {
    uint32_t state;
} psx_libetc_statesync_layout;

/* Answer -1 when the first and done words both read zero.
 * Else, with a0 nonzero (a poll): while the done word reads
 * zero, copy the pending pair to *a1 and *a2 where those
 * pointers are set and answer 0; once it reads set, copy
 * the result pair, clear the done word and answer 1. With
 * a0 zero (a wait), spin on the done word first, then do
 * the same result copy, clear and answer. */
void psx_libetc_state_sync(psx_cpu *c, uint32_t pc, const psx_libetc_statesync_layout *layout);

/* A slot block, a result word, a counter word, six callees
 * with their return addresses, and a chain flag. */
typedef struct psx_libetc_codestate_layout {
    uint32_t slot, result, counter,
        loop_fn, loop_ret, mid_fn, mid_ret,
        wait_fn, wait_ret, probe_fn, probe_ret,
        next_fn, next_ret, finish_fn, finish_ret, chain;
} psx_libetc_codestate_layout;

/* Drive the word at a0 as a code. 0 clears the counter
 * word, becomes 10 and answers 0 — or, with chain set,
 * falls into the 10 case at once. 10 runs the loop callee
 * on (slot[0], slot[1], 0) until its answer matches
 * slot[1] read again after the call, runs the middle
 * callee, then runs the wait callee on (slot[0], slot[3],
 * slot[2]) until it answers 0; the code becomes 30 and
 * the answer is 0. 30 runs the probe callee: a 0 answer
 * from it answers 0 at once; else the next callee runs —
 * a nonzero answer counts the counter word up, and while
 * the new count reads below 4 the code becomes 10 with
 * answer 0; otherwise the finish callee runs on that
 * answer (or on 0 when the next callee answered 0), its
 * own answer lands in the result word and the answer is
 * 1. Any other code answers 0 untouched. */
void psx_libetc_code_state(psx_cpu *c, uint32_t pc, const psx_libetc_codestate_layout *layout);

/* A guarded table block, the word holding the mask
 * pointer, and two notify callees — the first called once
 * for index 0, the set callee for indices 0, 4, 5 and 6,
 * each with its own return address. */
typedef struct psx_libetc_idxtoggle_layout {
    uint32_t block, mask_ptr,
        first_fn, first_ret, set_fn,
        set3_ret, set0_ret, set1_ret, set2_ret;
} psx_libetc_idxtoggle_layout;

/* Set or clear the table entry at block+4+4*a0 to a1,
 * answering the old entry. When a1 already equals the
 * entry, or the halfword at block reads zero, nothing
 * else happens. Else the halfword behind the pointer in
 * mask_ptr is saved and cleared; the entry and the
 * halfword at block+0x30 gain or lose bit a0 (gain for a
 * nonzero a1, lose for zero, and the entry keeps a1 or 0
 * to match), and the saved halfword follows the same bit
 * change. Then, with off = (a1 == 0): index 0 calls the
 * first callee on (off) and the set callee on (3, off);
 * index 4 the set callee on (0, off), index 5 on (1, off)
 * and index 6 on (2, off). The saved halfword is written
 * back behind the pointer last. */
void psx_libetc_index_toggle(psx_cpu *c, uint32_t pc, const psx_libetc_idxtoggle_layout *layout);

/* The word holding the control pointer, the handler
 * table, the word holding the report list pointer, the
 * handler return address, and the report callee with its
 * two return addresses and two texts. */
typedef struct psx_libetc_dispatch_layout {
    uint32_t ctl_ptr, table, list_ptr, handler_ret,
        report_fn, report_ret_head, report_ret_line,
        text_head, text_line;
} psx_libetc_dispatch_layout;

/* Dispatch the pending bits in the top byte of the word
 * behind the control pointer (bits 24..30, seven
 * sources). For each set bit in order, the control word
 * is rewritten keeping only that bit in its top byte,
 * then the handler pointer at table+4*bit runs when it
 * is nonzero; the scan repeats while the reread control
 * word still shows pending bits. At the end, when the
 * control word's top byte reads exactly 0x80 or its bit
 * 15 is set, the report callee runs once on the head
 * text and the control word, then once per source on the
 * line text, the source index and the first word of the
 * 16-byte list entry behind list_ptr. */
void psx_libetc_pending_dispatch(psx_cpu *c, uint32_t pc, const psx_libetc_dispatch_layout *layout);

/* Three pointer words (a flags-byte block, the DMA
 * enable word and a status byte), and the timeout report
 * callee with its return address and text. */
typedef struct psx_libetc_dmastart_layout {
    uint32_t flags_ptr, enable_ptr, status_ptr,
        report_fn, report_ret, text_timeout;
} psx_libetc_dmastart_layout;

/* Start DMA channel a0: poll its control register's busy
 * bit (0x1f801088+16*a0, bit 24) up to 0x10000 times,
 * reporting the timeout text with the control word on a
 * timeout and carrying on regardless. Move bit a0 of the
 * byte two past the flags pointer (set when the sixth
 * stack argument byte reads 1, cleared otherwise), set
 * the channel's enable bit (4*a0+3) in the word behind
 * enable_ptr, write the address register from a1 and the
 * block register from (a2 << 16) | a3, wait for bit 6 of
 * the byte behind status_ptr, write the control register
 * from the fifth stack argument and answer it read
 * back. */
void psx_libetc_dma_start(psx_cpu *c, uint32_t pc, const psx_libetc_dmastart_layout *layout);

/* The slot word, a claim name, seven callees with their
 * return addresses (the step callee has two), and two
 * report texts. */
typedef struct psx_libetc_slotclaim_layout {
    uint32_t slot, name,
        report_fn, report_ret_busy, report_ret_block,
        format_fn, format_ret, copy_fn, copy_ret,
        mid_fn, mid_ret, open_fn, open_ret,
        step_fn, step_ret_first, step_ret_again,
        claim_fn, claim_ret, sync_fn, sync_ret,
        text_busy, text_block;
} psx_libetc_slotclaim_layout;

/* Claim the slot for code a0. While the slot word reads
 * nonnegative, report the busy text and answer -1. Else
 * format a0 at slot+0x10, copy it to a1, keep a0 at
 * slot-4, and attempt: run the middle callee, then the
 * open callee on (slot+0x10, a2 | 0x8000), keeping its
 * answer in the slot — a nonnegative answer answers 0.
 * Else run the step callee on 0, keeping its answer at
 * slot+0x44; while the word at slot-0x10 reads above 0,
 * report the block text, and while it reads at or below
 * 0, plant 2 there, clear the next two words, keep a0
 * at slot-4 again and claim under the name. Then sync
 * on (0, 0, &out) through the sync callee, run the step
 * callee on the kept word, and read out: 3 retries the
 * attempt at once, 2 retries while a counter stays
 * below 5, anything else is the answer with 0 answered
 * as 5. */
void psx_libetc_slot_claim(psx_cpu *c, uint32_t pc, const psx_libetc_slotclaim_layout *layout);

/* An entry table, a shift word, a flag word, a saved
 * word, a range base and an argument word, and three
 * callees with their return addresses (the mode callee
 * has three). */
typedef struct psx_libetc_rangewalk_layout {
    uint32_t table, shift_word, flag_word, saved_word, range_base, arg_word,
        check_fn, check_ret, mode_fn, mode_ret2, mode_ret1, mode_ret3,
        wait_fn, wait_ret;
} psx_libetc_rangewalk_layout;

/* Walk the range for entry a0 in 0x400 chunks, answering
 * -1 when a0 reads 10 or above (unsigned) or when the
 * check callee answers nonzero on the entry. Index 0
 * walks from cursor 0xfff0 << shift for 0x10 << shift;
 * any other index from entry << shift for
 * (0x10000 - entry) << shift, with shift from the shift
 * word. A flag word reading 1 is cleared for the walk
 * and restored after; a nonzero saved word is stashed,
 * cleared and restored likewise. Each chunk runs the
 * mode callee on (2, cursor), (1, cursor) and (3, range
 * base, chunk), then the wait callee on the argument
 * word's value, advancing the cursor by 0x400. Answers
 * 0. */
void psx_libetc_range_walk(psx_cpu *c, uint32_t pc, const psx_libetc_rangewalk_layout *layout);

/* The word holding the register-block pointer, the seed
 * halfword's address, and two callees with their return
 * addresses (the wait callee has four) and three report
 * texts. */
typedef struct psx_libetc_datawrite_layout {
    uint32_t regs_ptr, seed_word,
        wait_fn, wait_ret_entry, wait_ret_chunk, wait_ret_end1, wait_ret_end2,
        report_fn, report_ret_chunk, report_ret_tail,
        text_head, text_chunk, text_tail;
} psx_libetc_datawrite_layout;

/* Write a1 bytes of halfwords from a0 to the data
 * register at block+0x1a8, in 0x40-byte chunks. The seed
 * halfword lands at block+0x1a6 and the wait callee runs
 * once first; the status halfword at block+0x1ae is
 * saved masked to 11 bits. Per chunk the control
 * halfword at block+0x1aa is set to (old & 0xffcf) |
 * 0x10, the wait callee runs, status bit 0x400 is polled
 * up to 0xf00 times (a timeout reports the head and
 * chunk texts and carries on), and the wait callee runs
 * twice more. At the end the control bits are cleared
 * back off and the status field is polled until it reads
 * as saved, again with a reported timeout (head and tail
 * texts). */
void psx_libetc_data_write(psx_cpu *c, uint32_t pc, const psx_libetc_datawrite_layout *layout);

/* A handler block (guard halfword at +0, state halfword
 * at +2, eleven handler words at +4, mask halfword at
 * +0x30), two halfword pointer words, a stuck counter
 * word, the handler return address, and two callees with
 * their return addresses and two report texts. */
typedef struct psx_libetc_halfdispatch_layout {
    uint32_t block, ptr_a, ptr_b, counter, handler_ret,
        kick_fn, kick_ret_entry, kick_ret_tail,
        report_fn, report_ret_entry, report_ret_stuck,
        text_entry, text_stuck;
} psx_libetc_halfdispatch_layout;

/* Dispatch the set bits of (halfword behind ptr_a) &
 * (halfword behind ptr_b) & (mask halfword at block+0x30)
 * over the eleven handler words at block+4. While the
 * guard halfword at block reads zero, first report the
 * entry text with the ptr_a halfword and run the kick
 * callee. The halfword at block+2 is set to 1 for the
 * call; per set bit, in order, the complement of the bit
 * is written behind ptr_a and the handler runs when
 * nonzero, rescanning while the intersection still reads
 * nonzero. At the end, a still-nonzero raw intersection
 * (without the mask) counts the counter word up, and
 * once the old count reads 2049 or above it reports the
 * stuck text with both halfwords, zeroes the counter and
 * clears the halfword behind ptr_a; a clean intersection
 * just zeroes the counter. The block+2 halfword is
 * cleared and the kick callee runs last. */
void psx_libetc_half_dispatch(psx_cpu *c, uint32_t pc, const psx_libetc_halfdispatch_layout *layout);

/* A state block, a claim name, six callees with their
 * return addresses (the step callee has two), and two
 * report texts. Words at state-4 (mask), state+0x4c
 * (result) and state+0x54 (kept) belong to the block. */
typedef struct psx_libetc_stateclaim_layout {
    uint32_t state, name,
        report_fn, report_ret_busy, report_ret_block,
        format_fn, format_ret, copy_fn, copy_ret,
        open_fn, open_ret,
        step_fn, step_ret_first, step_ret_again,
        claim_fn, claim_ret,
        text_busy, text_block;
} psx_libetc_stateclaim_layout;

/* Claim the state block for code a0. While the word at
 * state reads nonzero, report the busy text and answer
 * -1. Else format a0 in a frame buffer, copy it to a1,
 * set bit (word at state+0xc) in the mask word at
 * state-4, and attempt: run the open callee on the
 * buffer — a nonzero answer answers 0. Else run the step
 * callee on 0, keeping its answer at state+0x54; while
 * the state word reads above 0, report the block text,
 * and while it reads at or below 0, plant 2 there, clear
 * the next two words, keep a0 at state+0xc and claim
 * under the name. Then wait out the done word at state+8
 * (skipped when both it and the state word read zero),
 * take the result word at state+0x4c and clear the done
 * word, run the step callee on the kept word, and read
 * the result: 3 retries the attempt at once, 2 retries
 * while a counter stays below 4, anything else is the
 * answer with 0 answered as 5. */
void psx_libetc_state_claim(psx_cpu *c, uint32_t pc, const psx_libetc_stateclaim_layout *layout);

/* A kept word, a counter word, a field word, a mask word
 * and a result word, and five callees with their return
 * addresses (the finish callee has three). */
typedef struct psx_libetc_codestep_layout {
    uint32_t kept, counter, field, mask, result,
        mid_fn, mid_ret, step_fn, step_ret,
        probe_fn, probe_ret, next_fn, next_ret,
        finish_fn, finish_ret4, finish_ret_kept, finish_ret_clear;
} psx_libetc_codestep_layout;

/* Drive the word at a0 as a code. 0 clears the kept and
 * counter words and falls into the 10 case; 10 runs the
 * middle callee, the step callee on the field word, then
 * counts the code up to 11 and answers 0; 11 runs the
 * probe callee and answers 0 while it answers 0, else
 * runs the next callee and keeps its answer: 4 finishes
 * on 4; 0 finishes on 4 while the field's bit is clear in
 * the mask word (planting 4 in the kept word first) and
 * on the kept 0 while it is set; 1 or 2 counts the counter
 * word up, and while the new count reads below 5 the code
 * becomes 10 with answer 0; every other answer (3, above
 * 4, negative, or an exhausted count) clears the field's
 * bit in the mask word and finishes on the kept word. A
 * finish stores the finish callee's answer in the result
 * word and answers 1. Negative and other codes answer 0
 * untouched. */
void psx_libetc_code_step(psx_cpu *c, uint32_t pc, const psx_libetc_codestep_layout *layout);

/* A state block, a claim name, and seven callees with
 * their return addresses (open, close and step have two
 * each), and two report texts. Words at state-4 (mask),
 * state+0x4c (result) and state+0x54 (kept) belong to the
 * block. */
typedef struct psx_libetc_statedrive_layout {
    uint32_t state, name,
        report_fn, report_ret_busy, report_ret_block,
        format_fn, format_ret, copy_fn, copy_ret,
        open_fn, open_ret_first, open_ret_loop,
        close_fn, close_ret_first, close_ret_loop,
        step_fn, step_ret_first, step_ret_again,
        claim_fn, claim_ret,
        text_busy, text_block;
} psx_libetc_statedrive_layout;

/* Drive the state block for code a0. While the word at
 * state reads nonzero, report the busy text and answer
 * -1. Else format a0 in a frame buffer, copy it to a1,
 * set bit (word at state+0xc) in the mask word at
 * state-4, and run the open callee on (buffer, 1, field
 * word): a nonnegative answer runs the close callee on
 * it and answers 6. Else attempt with the open callee on
 * (buffer, (a2 << 16) | 0x200): a nonnegative answer
 * runs the close callee on it and answers 0. Else run
 * the step callee on 0, keeping its answer at state+0x54;
 * while the state word reads above 0, report the block
 * text, and while it reads at or below 0, plant 2 there,
 * clear the next two words, keep a0 at state+0xc and
 * claim under the name. Then wait out the done word at
 * state+8 (skipped when both it and the state word read
 * zero), take the result word at state+0x4c and clear the
 * done word, run the step callee on the kept word, and
 * read the result: 0 answers 7, 3 retries the attempt at
 * once, 2 retries while a counter stays below 4, and
 * anything else is the answer. */
void psx_libetc_state_drive(psx_cpu *c, uint32_t pc, const psx_libetc_statedrive_layout *layout);

/* The triple call's parts: one callee with three return
 * addresses, a halfword cell and a shift word. */
typedef struct psx_libetc_triple_layout {
    uint32_t callee, ret1, ret2, ret3, half_addr, shift_word;
} psx_libetc_triple_layout;

/* With s = the halfword cell shifted up by the shift word, run
 * the callee on (2, s), (0, s) and (3, a0, a1); answer the
 * original a1. */
void psx_libetc_triple_call(psx_cpu *c, uint32_t pc, const psx_libetc_triple_layout *layout);

/* A state claim's parts: the state block, the busy reporter and
 * its fixed argument, the claim callee and its fixed argument,
 * and the claim mark. */
typedef struct psx_libetc_claim_layout {
    uint32_t block;
    uint32_t busy_fn, busy_arg, busy_ret;
    uint32_t claim_fn, claim_arg, claim_ret, mark;
} psx_libetc_claim_layout;

/* When the block's first word reads above zero, run the busy
 * reporter on its argument and answer 0; otherwise mark the
 * block, clear its next two words, keep a0 at block+12, run
 * the claim callee on its argument and answer 1. Both calls
 * take the original a0 in a1. */
void psx_libetc_claim_state(psx_cpu *c, uint32_t pc, const psx_libetc_claim_layout *layout);

/* A table pointer word and a pair of halfword cells. */
typedef struct psx_libetc_fields_layout {
    uint32_t table_word, cells;
} psx_libetc_fields_layout;

/* By the flag word at a0: copy the halfword at a0+8 to
 * table+0x184 and the first cell when the word is zero or has
 * bit 1, and the halfword at a0+10 to table+0x186 and the
 * second cell when it is zero or has bit 2. Answers 0. */
void psx_libetc_copy_fields(psx_cpu *c, uint32_t pc, const psx_libetc_fields_layout *layout);

/* Table calls: the callee is the word at table + entry_off, where
 * table is itself the word at table_word. The frame matches the
 * one-call wrappers above. */
typedef struct psx_libetc_table_call_layout {
    uint32_t table_word;
    uint32_t entry_off;
    uint32_t ret;
    uint32_t a0_value;
} psx_libetc_table_call_layout;

/* The arguments go to the table entry unchanged. */
void psx_libetc_call_table(psx_cpu *c, uint32_t pc, const psx_libetc_table_call_layout *layout);
/* The original a0 moves to a1 and layout.a0_value takes a0. */
void psx_libetc_call_table_shifted(psx_cpu *c, uint32_t pc, const psx_libetc_table_call_layout *layout);

/* The mask pair's data: a word holding the control block's
 * address and the mask table's base; the controlled word is at
 * block+4, the mask for index i at table+4*i. */
typedef struct psx_libetc_mask_layout {
    uint32_t ptr_word;
    uint32_t table;
} psx_libetc_mask_layout;

/* Set a0's mask bits in the controlled word; answer whether
 * a0 (to 16 bits) is under 3. */
void psx_libetc_mask_set(psx_cpu *c, uint32_t pc, const psx_libetc_mask_layout *layout);
/* Clear a0's mask bits in the controlled word; answer 1. */
void psx_libetc_mask_clear(psx_cpu *c, uint32_t pc, const psx_libetc_mask_layout *layout);

/* Three-call sequences: three callees and the return address
 * each is given, in the one-call wrappers' frame. The word and
 * a0_value fields serve one shape each. */
typedef struct psx_libetc_call3_layout {
    uint32_t first, second, third;
    uint32_t ret1, ret2, ret3;
    uint32_t word;
    uint32_t a0_value;
} psx_libetc_call3_layout;

/* Run the three; the second takes a0 = 0; answer 1. */
void psx_libetc_call3_zero(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *layout);
/* Run the three; the second takes (a0_value, word); answer 1. */
void psx_libetc_call3_args(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *layout);
/* Run the three with the arguments unchanged, then zero word. */
void psx_libetc_call3_clear(psx_cpu *c, uint32_t pc, const psx_libetc_call3_layout *layout);

/* libcd's position conversions: three BCD bytes (minutes, seconds, frames at 75 a second)
 * at a0 to a sector number in v0, counting the two-second pregap; and back, from a sector
 * in a0 to the bytes at a1, returning a1. Pure: no device, no library state. */
void psx_libcd_pos_to_int(psx_cpu *c, uint32_t pc);
void psx_libcd_int_to_pos(psx_cpu *c, uint32_t pc);

/* libcd CdMix's register-address words (in the guest's library data area): each holds
 * the address of one CD controller port, 1F801800h..03h in some order. */
typedef struct psx_libcd_mix_layout {
    uint32_t port0_word;   /* index/status port (1F801800h) */
    uint32_t port1_word;   /* command port (1F801801h) */
    uint32_t port2_word;   /* data port (1F801802h) */
    uint32_t port3_word;   /* 1F801803h */
} psx_libcd_mix_layout;

/* libcd CdMix(atv) in a0, 1 in v0: the four volume bytes to the controller's volume
 * registers — index 2, left volumes, index 3, right volumes, apply. The port addresses
 * are read from the layout words each call, as the library does. */
void psx_libcd_mix(psx_cpu *c, uint32_t pc, const psx_libcd_mix_layout *layout);

/* The volume write CdMix runs, on its own: index 2, byte 0 to
 * port 2, byte 1 to port 3, index 3, byte 2 to port 1, byte 3
 * to port 2, apply (0x20) to port 3; answers 0. */
void psx_libcd_volume_write(psx_cpu *c, uint32_t pc, const psx_libcd_mix_layout *layout);

/* libcd's completion waits work on state the guest interrupt handler maintains, all in
 * the guest's library data area, plus three small guest helpers they call: the vblank
 * counter (VSync(-1)), a live-interrupts test, and the controller poll used to dispatch
 * callbacks by hand while interrupts are not delivering. The game names them all. */
typedef struct psx_libcd_wait_layout {
    uint32_t sync_bytes;      /* 3 bytes: command, data-ready and data-end result codes */
    uint32_t results;         /* 3 x 8 response bytes in the same order */
    uint32_t deadline;        /* {vblank deadline, iteration counter, caller's name} */
    uint32_t data_callback;   /* word holding the data callback, or 0 for none */
    uint32_t sync_callback;   /* word holding the command callback, or 0 for none */
    uint32_t port0_word;      /* word holding the index port address (1F801800h) */
    uint32_t dma_busy_word;   /* word holding a register whose 01000000h bit is DMA busy */
    uint32_t vsync;           /* guest VSync entry, called with -1 */
    uint32_t irq_live;        /* guest helper: nonzero when interrupts are not delivering */
    uint32_t poll;            /* guest helper: poll the controller, interrupt bits back */
    uint32_t timeout_reset;   /* guest helper run after a timeout */
    uint32_t sync_reason;     /* CD_sync's name string, stored into the deadline block */
    uint32_t ready_reason;    /* CD_ready's */
    uint32_t datasync_reason; /* CD_datasync's */
} psx_libcd_wait_layout;

/* libcd CD_sync(mode, result) in a0/a1, result code in v0: returns the command code
 * (2 or 5, leaving 2 in the byte) with the 8 response bytes copied to result, 0 at
 * once when mode is nonzero and nothing has finished, -1 on the 960-vblank timeout.
 * CD_ready the same for the two data codes (either nonzero code, byte cleared).
 * CD_datasync reports the DMA busy bit instead: 0 idle, 1 busy, -1 on timeout.
 * Waiting runs device events, as inside recompiled code. The timeout's message is
 * not printed; the reset helper still runs. */
void psx_libcd_sync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *layout);
void psx_libcd_ready(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *layout);
void psx_libcd_datasync(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *layout);

/* libcd CD_cw's own state, beside the waits': per-command tables and saved bytes in
 * the guest's library data area. The game names them all. */
typedef struct psx_libcd_cw_layout {
    uint32_t debug_word;    /* word holding the library's debug level */
    uint32_t param_counts;  /* per-command parameter counts, a word per command byte */
    uint32_t second_flags;  /* per-command second-response flags, same indexing */
    uint32_t saved_setloc;  /* 4 bytes: the last Setloc parameters */
    uint32_t saved_mode;    /* byte: the last Setmode parameter */
    uint32_t last_command;  /* byte: the last command written */
    uint32_t port1_word;    /* word holding the command port address (1F801801h) */
    uint32_t port2_word;    /* word holding the data port address (1F801802h) */
    uint32_t cd_sync;       /* guest CD_sync entry, called with (0, 0) before sending */
    uint32_t cw_reason;     /* CD_cw's name string, stored into the deadline block */
} psx_libcd_cw_layout;

/* libcd CD_cw(command, params, result, nowait) in a0..a3: answers -2 without sending
 * when the command takes parameters and none are given; first drains any pending
 * command through CD_sync, saves Setloc/Setmode parameters, clears the result codes,
 * writes index 0, the parameters and the command. With nowait set it answers 0 at
 * once; otherwise it waits like CD_sync for the command code, copies the 8 response
 * bytes to result, and answers 0, or -1 for code 5 and on the timeout. The debug and
 * timeout messages are not printed. */
void psx_libcd_cw(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                  const psx_libcd_cw_layout *layout);

/* The CdControl sends' own state: the status byte whose 0x10 bit asks for a Getstat
 * first, and the per-command words saying a Setloc goes first. */
typedef struct psx_libcd_control_layout {
    uint32_t status_byte;   /* byte (its 0x10 bit) */
    uint32_t setloc_flags;  /* per-command words, indexed by 4 * command byte */
    uint32_t cd_cw;         /* guest CD_cw entry */
    uint32_t cd_sync;       /* guest CD_sync entry (the blocking form) */
} psx_libcd_control_layout;

/* The CdControl family, (command, params, result) in a0..a2: up to four tries of
 * Getstat first (unless the command is Getstat, and only while the status byte's
 * 0x10 bit is set), a Setloc with the same parameters when the command's flag word
 * says so, then the command itself, all through CD_cw with the command callback
 * held off until the main send. The plain form answers 1 when a try succeeds, else
 * 0. The no-result form drops result and does not wait for the main command's
 * answer. The blocking form then waits in CD_sync and answers whether it said 2. */
void psx_libcd_control(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                       const psx_libcd_control_layout *layout);
void psx_libcd_control_no_result(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                                  const psx_libcd_control_layout *layout);
void psx_libcd_control_blocking(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                                const psx_libcd_control_layout *layout);

/* CD_init's own state: the words it clears and writes while resetting the controller. */
typedef struct psx_libcd_init_layout {
    uint32_t status_byte;    /* byte (cleared as a word, read for its 0x10 bit) */
    uint32_t clear_word;     /* word cleared beside it */
    uint32_t port3_word;     /* word holding 1F801803h */
    uint32_t com_delay_word; /* word holding the COM_DELAY address (1F801020h) */
    uint32_t enter_helper;   /* guest helper called before installing (arguments pass through) */
    uint32_t install_helper; /* guest helper called with (2, handler) */
    uint32_t handler;        /* the CD interrupt handler it installs */
    uint32_t cd_cw;          /* guest CD_cw entry */
} psx_libcd_init_layout;

/* libcd CD_init: clears the saved bytes, callbacks and status, installs the CD
 * interrupt handler through the guest helpers, acknowledges every pending CD
 * interrupt, primes the result codes (2, 0, 0) and COM_DELAY, then Getstat (again
 * while the status bit is set), Init and Demute through CD_cw and a final CD_sync.
 * Answers 0, or -1 at the first step that fails. Its banner print is skipped. */
void psx_libcd_cd_init(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                       const psx_libcd_cw_layout *cw, const psx_libcd_init_layout *layout);

/* CdInit's own pieces: the guest combiner it retries, and the internal callbacks it
 * installs on success. */
typedef struct psx_libcd_cdinit_layout {
    uint32_t init_once;     /* guest combiner (CD_init plus its tail), 1 on success */
    uint32_t third_callback; /* word the third internal callback goes into */
    uint32_t third_clear;   /* word cleared beside it */
    uint32_t sync_fn;       /* internal command-completion callback */
    uint32_t data_fn;       /* internal data callback */
    uint32_t third_fn;      /* internal third callback */
} psx_libcd_cdinit_layout;

/* libcd CdInit: tries the guest combiner up to five times; on the first success it
 * installs the three internal callbacks (the third word's neighbour cleared) and
 * answers 1, else answers 0. The failure print is skipped. */
void psx_libcd_cdinit(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait,
                      const psx_libcd_cdinit_layout *layout);

/* The library's small getters and callback registration, over the layouts above:
 * the status byte, the saved mode byte, the saved Setloc bytes' address, and the
 * two callback words (registration stores a0 and answers the previous word). */
void psx_libcd_get_status(psx_cpu *c, uint32_t pc, const psx_libcd_control_layout *layout);
void psx_libcd_get_mode(psx_cpu *c, uint32_t pc, const psx_libcd_cw_layout *layout);
void psx_libcd_get_setloc(psx_cpu *c, uint32_t pc, const psx_libcd_cw_layout *layout);
void psx_libcd_sync_callback(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait);
void psx_libcd_data_callback(psx_cpu *c, uint32_t pc, const psx_libcd_wait_layout *wait);

/* The mode-selected init's guest pieces. */
typedef struct psx_libcd_init_mode_layout {
    uint32_t cd_init;     /* guest CD_init entry */
    uint32_t light_init;  /* guest light init: callbacks cleared, handler installed */
    uint32_t volume_tail; /* guest volume setup */
} psx_libcd_init_mode_layout;

/* The mode-selected init, mode in a0: mode 2 runs only the light init; the others
 * run CD_init and, for mode 1, the volume setup too. Answers 1, or 0 at the first
 * failing step. */
void psx_libcd_init_mode(psx_cpu *c, uint32_t pc, const psx_libcd_init_mode_layout *layout);

/* CdSearchFile's state and guest helpers: the disc-change cache pair, the parsed
 * 24-byte directory records (records names their name field; a record starts 8
 * bytes before it), and the root/directory/entry loaders plus the name compare. */
typedef struct psx_libcd_search_layout {
    uint32_t debug_word;   /* word holding the library's debug level */
    uint32_t cache_key;    /* word: the disc id the cached root belongs to */
    uint32_t disc_id;      /* word: the current disc id */
    uint32_t records;      /* name field of the first parsed directory record */
    uint32_t load_root;    /* guest root-directory loader, nonzero on success */
    uint32_t descend;      /* guest directory descent (context, name), -1 when missing */
    uint32_t load_entries; /* guest entry loader (context), nonzero on success */
    uint32_t name_equal;   /* guest 12-character name equality (record name, name) */
} psx_libcd_search_layout;

/* libcd CdSearchFile(info, name): refreshes the cached root when the disc id has
 * changed, walks the backslash path (up to eight directories) through the guest
 * helpers, then scans up to 64 parsed records for the final component. On a match
 * it copies the 24-byte record to info and answers the record's address, else 0.
 * Its debug and error prints are skipped. */
void psx_libcd_search_file(psx_cpu *c, uint32_t pc, const psx_libcd_search_layout *layout);

/* CdReadFile's static file record and guest pieces. The record's first bytes are
 * the position CdSearchFile filled, its word at +4 the remaining size. */
typedef struct psx_libcd_read_layout {
    uint32_t file_info;    /* the static record shared with CdSearchFile */
    uint32_t version;      /* the ";1" suffix appended when missing */
    uint32_t string_copy;  /* guest string copy (dest, source) */
    uint32_t string_cat;   /* guest string append (dest, source) */
    uint32_t search_file;  /* guest CdSearchFile entry */
    uint32_t control;      /* guest plain CdControl send */
    uint32_t read_sectors; /* guest sector reader (sectors, dest, 128) */
    uint32_t pos_to_int;   /* guest position conversion */
    uint32_t int_to_pos;   /* guest position conversion back */
} psx_libcd_read_layout;

/* libcd CdReadFile(name, dest, size): with a name, uppercases it, appends ";1"
 * when the version separator is missing and searches for it; with no name it
 * continues the previous file. Size 0 (or past the end) reads what remains. It
 * sends Setloc, reads whole 2048-byte sectors through the guest reader, advances
 * the static record (size reduced by the sector count, as the guest does), and
 * answers the size read, else 0. */
void psx_libcd_read_file(psx_cpu *c, uint32_t pc, const psx_libcd_read_layout *layout);

/* The sector-read start's state and guest helpers. Its state words hold, in order,
 * the sector count, the destination, the current destination, the mode, the
 * sector word count, the remaining count, two vblank stamps, the start sector,
 * and the three callbacks it saved while clearing them. */
typedef struct psx_libcd_read_start_layout {
    uint32_t read_state;       /* the read-state words */
    uint32_t extra_word;       /* word whose low bit enables the third callback */
    uint32_t sync_callback;    /* guest sync-callback registration */
    uint32_t data_callback;    /* guest data-callback registration */
    uint32_t extra_callback;   /* guest third-callback registration */
    uint32_t vsync;            /* guest VSync entry */
    uint32_t get_status;       /* guest status getter */
    uint32_t control_blocking; /* guest blocking CdControl send */
    uint32_t read_setup;       /* guest read set-up (0), remaining sectors or -1 */
} psx_libcd_read_start_layout;

/* libcd's sector-read start (sectors, dest, mode): records the request, chooses
 * the sector word count (512, 585 or 582 words) from the mode's 0x30 bits and
 * sets its 0x20 bit, clears the callbacks (saving the old ones in the state),
 * stamps the vblank count, pauses through the blocking send when the status
 * byte has any 0xe0 bit, then runs the guest read set-up and answers whether
 * its result was positive. */
void psx_libcd_read_start(psx_cpu *c, uint32_t pc, const psx_libcd_read_start_layout *layout);

/* The read-completion wait's read state and guest helpers. */
typedef struct psx_libcd_read_wait_layout {
    uint32_t read_state;  /* the read-state words */
    uint32_t vsync;       /* guest VSync entry */
    uint32_t read_setup;  /* guest read set-up (1), remaining sectors or -1 */
    uint32_t cd_ready;    /* guest CdReady entry */
} psx_libcd_read_wait_layout;

/* libcd's read-completion wait (mode, result): watches the remaining sector
 * count in the read state, restarting the guest read set-up when the count is
 * negative or its activity stamp is 60 vblanks old, and answering -1 once the
 * start stamp is 1200 vblanks old. In mode 0 it loops while the count it took
 * is positive; it finishes through CdReady(1, result) and answers that count. */
void psx_libcd_read_wait(psx_cpu *c, uint32_t pc, const psx_libcd_read_wait_layout *layout);

/* The read set-up's state, guest helpers and the two callbacks it installs. */
typedef struct psx_libcd_read_setup_layout {
    uint32_t read_state;        /* the read-state words */
    uint32_t extra_word;        /* word whose low bit enables the third callback */
    uint32_t sync_callback;     /* guest sync-callback registration */
    uint32_t data_callback;     /* guest data-callback registration */
    uint32_t extra_callback;    /* guest third-callback registration */
    uint32_t vsync;             /* guest VSync entry */
    uint32_t get_status;        /* guest status getter */
    uint32_t get_mode;          /* guest saved-mode getter */
    uint32_t get_setloc;        /* guest saved-Setloc address */
    uint32_t control;           /* guest plain CdControl send */
    uint32_t control_no_result; /* guest CdControl send without a result */
    uint32_t pos_to_int;        /* guest position conversion */
    uint32_t interrupt_clear;   /* guest interrupt-clear entry */
    uint32_t data_read_callback;  /* callback installed for read data */
    uint32_t extra_read_callback; /* callback installed for sector counting */
} psx_libcd_read_setup_layout;

/* libcd's read set-up (restart): clears the callbacks, and on a busy status
 * byte (its 0x10 bit) sends Getstat, restamps the start and answers -1. When
 * asked to restart it pauses and resends the saved Setloc. It then clears the
 * interrupts, resends Setmode unless the read state's mode already matches on
 * a fresh start, installs the read callbacks, sends ReadN, and answers the
 * sector count it left remaining, else -1. Its two warning prints are skipped. */
void psx_libcd_read_setup(psx_cpu *c, uint32_t pc, const psx_libcd_read_setup_layout *layout);

/* The sector-count callback's read state, callback words and guest helpers. */
typedef struct psx_libcd_sector_count_layout {
    uint32_t read_state;       /* the read-state words */
    uint32_t extra_word;       /* word whose low bit enables the third callback */
    uint32_t completion_word;  /* word holding the completion callback */
    uint32_t sync_callback;    /* guest sync-callback registration */
    uint32_t data_callback;    /* guest data-callback registration */
    uint32_t extra_callback;   /* guest third-callback registration */
    uint32_t control_blocking; /* guest blocking CdControl send */
} psx_libcd_sector_count_layout;

/* libcd's sector-count callback: advances the current destination by the
 * sector word count, counts one sector off the remaining count and advances
 * the current sector. While sectors remain it answers that count. At zero it
 * restores the saved data, third (when enabled) and sync callbacks, pauses,
 * and calls the completion callback, when one is installed, with the result
 * pointer the data callback saved in the read state. */
void psx_libcd_sector_count(psx_cpu *c, uint32_t pc, const psx_libcd_sector_count_layout *layout);

/* The read data callback's read state, guest helpers and sector-count callback. */
typedef struct psx_libcd_read_data_layout {
    uint32_t read_state;       /* the read-state words */
    uint32_t extra_word;       /* word whose low bit enables the third callback */
    uint32_t completion_word;  /* word holding the completion callback */
    uint32_t sync_callback;    /* guest sync-callback registration */
    uint32_t data_callback;    /* guest data-callback registration */
    uint32_t extra_callback;   /* guest third-callback registration */
    uint32_t vsync;            /* guest VSync entry */
    uint32_t control_blocking; /* guest blocking CdControl send */
    uint32_t read_setup;       /* guest read set-up (1), remaining sectors or -1 */
    uint32_t pos_to_int;       /* guest position conversion */
    uint32_t dma_sync;         /* guest synchronous sector DMA (dest, words) */
    uint32_t dma_async;        /* guest asynchronous sector DMA (dest, words) */
    uint32_t data_sync;        /* guest CdDataSync entry */
    uint32_t sector_count;     /* sector-count callback to reinstall */
} psx_libcd_read_data_layout;

/* libcd's read data callback (code, result): saves the result pointer in the
 * read state. A code other than 1 fails the read. For a 512-word sector it
 * first transfers the three header words and fails the read when their sector
 * is not the current one. It then transfers the sector: asynchronously when
 * the sector-count callback is enabled (that callback advances the state), or
 * synchronously and advances the state itself. It restamps activity, restarts
 * a failed read, and at the end (or the 1200-vblank deadline) restores the
 * callbacks, pauses and calls the completion callback. Its warning print on
 * a header mismatch is skipped. */
void psx_libcd_read_data(psx_cpu *c, uint32_t pc, const psx_libcd_read_data_layout *layout);

/* The sector DMA entries' register-address words, in the order the guest
 * helpers read them from the library data. */
typedef struct psx_libcd_dma_layout {
    uint32_t cd_index_word;   /* word holding the CD index/status port address */
    uint32_t cd_port3_word;   /* word holding the CD port-3 address */
    uint32_t cd_delay_word;   /* word holding the CDROM_DELAY address */
    uint32_t com_delay_word;  /* word holding the COM_DELAY address */
    uint32_t dpcr_word;       /* word holding the DPCR address */
    uint32_t dma_madr_word;   /* word holding the CD DMA MADR address */
    uint32_t dma_bcr_word;    /* word holding the CD DMA BCR address */
    uint32_t dma_chcr_word;   /* word holding the CD DMA CHCR address */
} psx_libcd_dma_layout;

/* libcd's sector DMA entries (dest, words): both select CD index 0, request
 * the data FIFO, set the CD and common delays, enable the CD DMA channel in
 * DPCR, load its address and count, wait for the FIFO, and start it. The
 * synchronous entry restores COM_DELAY after the channel goes idle; the
 * asynchronous entry leaves the transfer running. Both answer 1. */
void psx_libcd_dma_sync(psx_cpu *c, uint32_t pc, const psx_libcd_dma_layout *layout);
void psx_libcd_dma_async(psx_cpu *c, uint32_t pc, const psx_libcd_dma_layout *layout);

/* The streaming start's mode-flag word, guest send and callbacks it installs. */
typedef struct psx_libcd_stream_start_layout {
    uint32_t mode_flag_word;  /* word set from the mode's streaming bits */
    uint32_t control;         /* guest plain CdControl send */
    uint32_t extra_callback;  /* guest third-callback registration */
    uint32_t data_callback;   /* guest data-callback registration */
    uint32_t stream_extra;    /* third callback installed for streaming */
    uint32_t stream_data;     /* data callback installed for streaming */
} psx_libcd_stream_start_layout;

/* libcd's streaming start (mode): sends Setmode with the mode's low byte.
 * When the mode has its 0x100 bit, it records whether its 0x20 bit was clear
 * in the layout's flag word and installs the two streaming callbacks. It then
 * sends ReadS and answers that send's result. */
void psx_libcd_stream_start(psx_cpu *c, uint32_t pc, const psx_libcd_stream_start_layout *layout);

/* The streaming set-up's two state blocks and its guest store helper. */
typedef struct psx_libcd_stream_setup_layout {
    uint32_t state;       /* the streaming state words */
    uint32_t user_state;  /* words holding the caller's callback and fifth argument */
    uint32_t store_args;  /* guest helper storing its three arguments in the state */
} psx_libcd_stream_setup_layout;

/* libcd's streaming set-up (mode, arg1, arg2, callback, arg4): stores the
 * first three arguments through the guest helper (with 1 in place of the
 * mode), clears the ring counters and pending words in the streaming state,
 * and records the mode's low bit, the callback and the fifth argument. */
void psx_libcd_stream_setup(psx_cpu *c, uint32_t pc, const psx_libcd_stream_setup_layout *layout);

/* The streaming ring entries' state block. Its words include the read index,
 * a flag word, the ring base pointer and the base index. */
typedef struct psx_libcd_stream_ring_layout {
    uint32_t state;  /* the streaming state words */
} psx_libcd_stream_ring_layout;

/* libcd's streaming ring release (pointer): turns the pointer back into a
 * ring index by its 2016-byte stride from the base entry. When that entry is
 * not in state 4 it answers 1; otherwise it clears the state halfwords of
 * the entry and the next count-1 entries (the signed halfword at entry+6),
 * leaves the read index after them, and answers 0. */
void psx_libcd_stream_release(psx_cpu *c, uint32_t pc, const psx_libcd_stream_ring_layout *layout);

/* libcd's streaming ring read (data_out, header_out): when the read entry is
 * in state 1 it wraps the read index to 0, clearing that entry first when
 * the state's flag word is set. When the resulting entry is in state 2 it
 * marks it 4, stores its computed data pointer and entry pointer, and
 * answers 0; otherwise it answers 1. */
void psx_libcd_stream_read(psx_cpu *c, uint32_t pc, const psx_libcd_stream_ring_layout *layout);

/* The streaming stop's mode word, CD port words, critical-section entries
 * and the two callback pairs it can clear. */
typedef struct psx_libcd_stream_stop_layout {
    uint32_t mode_word;       /* word selecting the callback pair when it is 1 */
    uint32_t cd_index_word;   /* word holding the CD index/status port address */
    uint32_t cd_port3_word;   /* word holding the CD port-3 address */
    uint32_t enter_critical;  /* guest critical-section entry */
    uint32_t exit_critical;   /* guest critical-section exit */
    uint32_t extra_callback;  /* guest third-callback registration */
    uint32_t data_callback;   /* guest data-callback registration */
    uint32_t mode_extra;      /* guest mode-selected third-callback registration */
    uint32_t mode_data;       /* guest mode-selected data-callback store */
} psx_libcd_stream_stop_layout;

/* libcd's streaming stop: inside a critical section it clears the two
 * streaming callbacks (the mode-selected pair when the layout's mode word
 * is 1, otherwise the usual third and data callbacks), selects CD index 0,
 * and writes 0 to CD port 3 before leaving the critical section. */
void psx_libcd_stream_stop(psx_cpu *c, uint32_t pc, const psx_libcd_stream_stop_layout *layout);

/* The streaming sector-count callback's two state blocks. */
typedef struct psx_libcd_stream_sector_count_layout {
    uint32_t state;       /* the streaming state words */
    uint32_t user_state;  /* copied entry fields and the user callback word */
} psx_libcd_stream_sector_count_layout;

/* libcd's streaming sector-count callback: marks the current ring entry 2,
 * copies its trailing unaligned word and its word at +8 to the user state,
 * replaces the current index with the state's next index, calls the user
 * callback when one is installed, and clears the pending word. */
void psx_libcd_stream_sector_count(psx_cpu *c, uint32_t pc,
                                   const psx_libcd_stream_sector_count_layout *layout);

/* The streaming reset's state and guest ring-clear helper. */
typedef struct psx_libcd_stream_reset_layout {
    uint32_t state;         /* the streaming state words */
    uint32_t clear_entries; /* guest helper clearing ring entries (first, count) */
} psx_libcd_stream_reset_layout;

/* libcd's streaming reset: clears the read, current and next indexes and
 * the pending word, clears the ring entries through the guest helper with
 * the count saved in the state, then clears the remaining state words and
 * the halfword at state+4. */
void psx_libcd_stream_reset(psx_cpu *c, uint32_t pc, const psx_libcd_stream_reset_layout *layout);

/* Three state words for the argument store. */
typedef struct psx_libcd_store3_layout {
    uint32_t word0;
    uint32_t word1;
    uint32_t word2;
} psx_libcd_store3_layout;

/* Store a0, a1 and a2 into the layout's three words. */
void psx_libcd_store_args3(psx_cpu *c, uint32_t pc, const psx_libcd_store3_layout *layout);

/* Copy a2 words from a1 to a0. */
void psx_libcd_copy_words(psx_cpu *c, uint32_t pc);

/* A word holding the ring base for the entry clear. */
typedef struct psx_libcd_entries_layout {
    uint32_t base_word;
} psx_libcd_entries_layout;

/* Zero the first word of a1 32-byte ring entries starting at
 * entry a0, off the base the layout's word holds. */
void psx_libcd_clear_entries(psx_cpu *c, uint32_t pc, const psx_libcd_entries_layout *layout);

/* Two callees and their return addresses, for the init chain. */
typedef struct psx_libcd_chain_layout {
    uint32_t first, second;
    uint32_t ret1, ret2;
} psx_libcd_chain_layout;

/* Run the first callee; if it answers nonzero, answer 0; else
 * run the second and answer whether its answer was under 1. */
void psx_libcd_init_chain(psx_cpu *c, uint32_t pc, const psx_libcd_chain_layout *layout);

/* The handler install's parts: a clear of count words at an
 * address through clear_fn, a zero through ptr_word's address,
 * then reg_fn(index, handler); the answer is a fixed word. */
typedef struct psx_libcd_install_layout {
    uint32_t clear_fn, clear_addr, clear_count, ret1;
    uint32_t ptr_word, reg_fn, index, handler, ret2, answer;
} psx_libcd_install_layout;

void psx_libcd_install_handler(psx_cpu *c, uint32_t pc, const psx_libcd_install_layout *layout);

/* The light init's parts: four words to zero, a first call with
 * the arguments unchanged, then reg_fn(index, handler). */
typedef struct psx_libcd_light_layout {
    uint32_t words[4];
    uint32_t first_fn, ret1, reg_fn, index, handler, ret2;
} psx_libcd_light_layout;

void psx_libcd_init_light(psx_cpu *c, uint32_t pc, const psx_libcd_light_layout *layout);

/* A sibling install: set set_value through set_ptr_word's
 * address, zero zero_word, clear count words at an address
 * through clear_fn, then reg_fn(index, handler); the answer is
 * a fixed word. */
typedef struct psx_libcd_install_set_layout {
    uint32_t set_ptr_word, set_value, zero_word;
    uint32_t clear_fn, clear_addr, clear_count, ret1;
    uint32_t reg_fn, index, handler, ret2, answer;
} psx_libcd_install_set_layout;

void psx_libcd_install_set(psx_cpu *c, uint32_t pc, const psx_libcd_install_set_layout *layout);

/* Four callees and their return addresses, for the composed
 * sector read. */
typedef struct psx_libcd_readat_layout {
    uint32_t to_pos, ret1, control, ret2, start, ret3, wait, ret4;
} psx_libcd_readat_layout;

/* Convert a1 to a position in a stack buffer, send command 2
 * with it and no result, start a read of a0 sectors to a2 in
 * mode 0x80, wait, and answer whether the wait's answer was
 * under 1. */
void psx_libcd_read_at(psx_cpu *c, uint32_t pc, const psx_libcd_readat_layout *layout);

/* A dispatch counter word, the slot table and the return
 * address each slot call is given. */
typedef struct psx_libcd_dispatch_layout {
    uint32_t counter_word, slots, ret;
} psx_libcd_dispatch_layout;

/* Bump the counter, then run each nonzero of the eight slot
 * words in order, with the caller's arguments. */
void psx_libcd_dispatch8(psx_cpu *c, uint32_t pc, const psx_libcd_dispatch_layout *layout);

/* A counter word, a report string, and the report plus two
 * service stubs with their return addresses. */
typedef struct psx_libcd_waitcount_layout {
    uint32_t counter_word, text, report, report_ret, stub_a, ret_a, stub_b, ret_b;
} psx_libcd_waitcount_layout;

/* Wait while the counter word reads below a0 (signed), for up
 * to a1<<15 laps of a stack-cell countdown; on timeout run the
 * report on the text, then stub A on 0 and stub B on (3, 0).
 * Met or already past the count, it answers 0. */
void psx_libcd_wait_count(psx_cpu *c, uint32_t pc, const psx_libcd_waitcount_layout *layout);

/* An indexed word table and a word holding a control word's
 * address. */
typedef struct psx_libcd_swap_layout {
    uint32_t table, control_word;
} psx_libcd_swap_layout;

/* Answer the word at table[a0], replacing it with a1 when it
 * differs; the control word through the pointer is masked to
 * 24 bits and gains bit 23, with bit a0+16 set for a nonzero
 * value and cleared for zero. */
void psx_libcd_indexed_swap(psx_cpu *c, uint32_t pc, const psx_libcd_swap_layout *layout);

/* An entry table and the match callee with its return
 * address. */
typedef struct psx_libcd_entrysearch_layout {
    uint32_t table, match_fn, match_ret;
} psx_libcd_entrysearch_layout;

/* Walk up to 128 entries of 0x2c bytes whose first word is a
 * key: a zero key or the end answers -1. On a key equal to a0,
 * the match callee runs with (a1, entry+8); its zero answer
 * confirms, answering the index plus one. */
void psx_libcd_entry_search(psx_cpu *c, uint32_t pc, const psx_libcd_entrysearch_layout *layout);

/* Four words holding port addresses and a state block. */
typedef struct psx_libcd_portcycle_layout {
    uint32_t port0_word, port1_word, port2_word, port3_word, state;
} psx_libcd_portcycle_layout;

/* Select index 1, and while the status byte's low three bits
 * read nonzero, send 7 to the next two ports and re-read;
 * then clear the state bytes, mark state 2, idle the ports
 * and store 0x1325 through the fourth pointer. */
void psx_libcd_port_cycle(psx_cpu *c, uint32_t pc, const psx_libcd_portcycle_layout *layout);

/* Eight words holding port and channel-register addresses,
 * in write order (the first is also the polled status). */
typedef struct psx_libcd_kick_layout {
    uint32_t words[8];
} psx_libcd_kick_layout;

/* Program the channel through the eight pointers: port
 * index 0, 0x80 to the second, 0x21020843 to the third,
 * 0x1325 to the fourth, bit 15 set in the fifth, a0 in the
 * sixth, a1 with bit 16 in the seventh; poll status bit 6
 * through the first; kick 0x11400100 through the eighth,
 * sink its read-back on the stack and answer 0. */
void psx_libcd_channel_kick(psx_cpu *c, uint32_t pc, const psx_libcd_kick_layout *layout);

/* The interrupt handler body's parts: the port pointer word,
 * a two-byte state, the status callee, and two callback words
 * with their second arguments, the calls with return
 * addresses. */
typedef struct psx_libcd_handler_layout {
    uint32_t port0_word, state, status_fn, status_ret,
        cb_a_word, cb_a_arg2, cb_a_ret, cb_b_word, cb_b_arg2, cb_b_ret;
} psx_libcd_handler_layout;

/* Keep the port byte's low two bits from the pointer in v0.
 * Loop on the status callee: a zero answer restores the kept
 * bits to the port and returns; bit 2 runs callback A on
 * (state byte 1, its second argument) when set; bit 1 runs
 * callback B on (state byte 0, its second) when set, and
 * loops either way. */
void psx_libcd_handler_body(psx_cpu *c, uint32_t pc, const psx_libcd_handler_layout *layout);

/* The waiting twin of the channel kick: 0x2000943 and
 * 0x1323 in the program, the status poll from the first
 * read, the 0x11000000 kick, a poll for the channel word's
 * bit 24 to clear, then 0x1325 restored; answers 0. */
void psx_libcd_channel_kick_wait(psx_cpu *c, uint32_t pc, const psx_libcd_kick_layout *layout);

/* A base pointer word and the four CD port pointer words. */
typedef struct psx_libcd_voltail_layout {
    uint32_t base_word, port0_word, port2_word, port3_word, port1_word;
} psx_libcd_voltail_layout;

/* When the halfwords at base+0x1b8 and +0x1ba both read
 * zero, plant 0x3fff at base+0x180 and +0x182; always plant
 * 0x3fff at +0x1b0 and +0x1b2 and 0xc001 at +0x1aa. Then
 * send the four stack bytes 0x80, 0, 0x80, 0 to the CD
 * ports under indices 2 and 3 and 0x20 last; answer 0. */
void psx_libcd_volume_tail(psx_cpu *c, uint32_t pc, const psx_libcd_voltail_layout *layout);

/* A read callee and a wait callee, each with two return
 * addresses, and a copy destination. */
typedef struct psx_libcd_dread_layout {
    uint32_t read_fn, read_ret1, read_ret2, wait_fn, wait_ret1, wait_ret2, dest;
} psx_libcd_dread_layout;

/* Read into a 0x800 stack buffer and wait; on any failure
 * answer 0. Read again at the buffer word +0x18 and wait;
 * then copy the buffer's fifteen words at +0x20 to the
 * destination, zero the words at dest+0x20 and +0x24 and
 * answer the destination. */
void psx_libcd_double_read(psx_cpu *c, uint32_t pc, const psx_libcd_dread_layout *layout);

/* The streaming data handler's state blocks, CD/DMA port words and guest entries. */
typedef struct psx_libcd_stream_handler_layout {
    uint32_t state;              /* the streaming state words */
    uint32_t start_flag_word;    /* word recording the streaming start's mode bit */
    uint32_t entry_word;         /* word holding the current ring entry pointer */
    uint32_t user_callback_word; /* word holding the caller's streaming callback */
    uint32_t status_word;        /* word receiving the handler's status codes */
    uint32_t cd_index_word;      /* word holding the CD index/status port address */
    uint32_t cd_data_word;       /* word holding the CD data port address */
    uint32_t cd_port3_word;      /* word holding the CD port-3 address */
    uint32_t delay_word;         /* word holding the first delay register address */
    uint32_t delay2_word;        /* word holding the second delay register address */
    uint32_t dma_busy_word;      /* word holding the CD DMA channel control address */
    uint32_t dma_done_word;      /* word holding the address polled for DMA completion */
    uint32_t data_wait;          /* guest data-ready wait (mode, result) */
    uint32_t dma_start;          /* guest DMA start (channel, dest, ?, words, stack ctrl/flag) */
    uint32_t sector_count;       /* guest streaming sector-count callback */
} psx_libcd_stream_handler_layout;

/* libcd's streaming data handler, called through the data callback when a
 * streamed sector arrives: waits for the sector header, moves it into the
 * current ring entry (by DMA, or by copying words when the state's sector
 * pointer word is set), checks it against the stream state, then moves the
 * sector's 504 data words the same way and marks the entry. Mismatches and
 * a full ring drop the sector with a status code in the layout's status
 * word; some paths call the user callback or the sector-count callback. */
void psx_libcd_stream_handler(psx_cpu *c, uint32_t pc,
                              const psx_libcd_stream_handler_layout *layout);

/* libgte's rotation-matrix setter (matrix): copies the matrix's five packed
 * words into GTE control registers 0..4. */
void psx_libgte_set_rot_matrix(psx_cpu *c, uint32_t pc);

/* libgte's translation-vector setter (matrix): copies the three words at
 * matrix+20 into GTE control registers 5..7. */
void psx_libgte_set_trans_matrix(psx_cpu *c, uint32_t pc);

/* libgte's geometry-offset setter (x, y): the offsets shifted up 16 bits
 * into GTE control registers 24 and 25 (OFX, OFY). */
void psx_libgte_set_geom_offset(psx_cpu *c, uint32_t pc);

/* libgte's projection-plane setter (h): GTE control register 26 (H). */
void psx_libgte_set_geom_screen(psx_cpu *c, uint32_t pc);

/* The two guest tables libgte's square root and normalize scale by, at the
 * addresses the guest's own displacements name for its zero entry. */
typedef struct psx_libgte_tables_layout {
    uint32_t sqrt_table;   /* square-root table (halfwords) */
    uint32_t rsqrt_table;  /* reciprocal-root table (halfwords) */
} psx_libgte_tables_layout;

/* libgte's square root (value): the leading-zero count made even picks a
 * normalizing shift, the table gives the normalized root, and a second
 * shift puts it back; zero answers 0. Trapping arithmetic traps as the
 * guest's does. */
void psx_libgte_square_root0(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *layout);

/* libgte's vector normalize, long and short forms (in, out): the components
 * are squared and summed in the GTE, scaled by the reciprocal root of the
 * sum from the layout's table (through GPF), shifted back by the count,
 * and stored to out; the sum is left in the answer register. */
void psx_libgte_normalize_long(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *layout);
void psx_libgte_normalize_short(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *layout);

/* The register entry into the same body: components in and
 * out in t0, t1 and t2. */
void psx_libgte_normalize_regs(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *layout);

/* The long-in/short-out normalize some library copies carry beside the long
 * and short forms: same body, word loads in, halfword stores out. */
void psx_libgte_normalize_long_to_short(psx_cpu *c, uint32_t pc,
                                        const psx_libgte_tables_layout *layout);

/* libgte's scaled square root (value): the square root's normalization and
 * table, but the shift back starts from 31 and the widened root is shifted
 * down 12, so the answer carries the root at a fixed scale; zero answers 0. */
void psx_libgte_square_root_scaled(psx_cpu *c, uint32_t pc, const psx_libgte_tables_layout *layout);

/* The word libgte's geometry init parks its return address in while it runs
 * its guest set-up helper, and that helper's address. */
typedef struct psx_libgte_init_layout {
    uint32_t return_word;  /* word the return address is parked in */
    uint32_t helper;       /* guest set-up helper run first */
} psx_libgte_init_layout;

/* libgte's geometry init: parks the return address, runs the guest helper,
 * enables COP2 in the COP0 status register, and loads the default geometry
 * state (ZSF3, ZSF4, H, DQA, DQB and zero offsets). It answers the new
 * status register. */
void psx_libgte_init_geom(psx_cpu *c, uint32_t pc, const psx_libgte_init_layout *layout);

/* libgte's matrix composition (a, b): installs a's rotation matrix,
 * multiplies each column of b's by it, and writes the packed product over
 * a's rotation part (a's translation words keep their values); answers a. */
void psx_libgte_mul_matrix(psx_cpu *c, uint32_t pc);

/* The same composition with the product written over the second matrix,
 * which is also the answer; the first keeps its values. */
void psx_libgte_mul_matrix_into_second(psx_cpu *c, uint32_t pc);

/* The same composition with the product written to a third matrix, which
 * is also the answer; both inputs keep their values. */
void psx_libgte_mul_matrix_into_third(psx_cpu *c, uint32_t pc);

/* libgte's apply-matrix entry for a long vector (matrix, vector, out):
 * installs the matrix, splits each long component into high and low
 * 15-bit parts, multiplies both (MVMVA over the IR vector, no translation;
 * the highs unshifted, the lows with the 12-bit fraction shift), and
 * stores the recombined long results at out, which is also the answer. */
void psx_libgte_apply_matrix_long(psx_cpu *c, uint32_t pc);

/* The packed sine/cosine table libgte's rotation builder reads: the word at
 * |angle| masked to 12 bits holds sine low, cosine high. */
typedef struct psx_libgte_trig_layout {
    uint32_t trig_table;  /* packed sine/cosine words */
} psx_libgte_trig_layout;

/* The quarter-wave sine table: signed halfwords by index. */
typedef struct psx_libgte_sine_layout {
    uint32_t sine_table;
} psx_libgte_sine_layout;

/* Sine of a0 (a full turn in 4096) by quadrant over the
 * quarter-wave table: mirrored past 1024, negated past 2048. */
void psx_libgte_sine_quadrant(psx_cpu *c, uint32_t pc, const psx_libgte_sine_layout *layout);

/* Cosine of a0 by quadrant over the same table: the argument
 * is made positive and masked to 12 bits first. */
void psx_libgte_cosine_quadrant(psx_cpu *c, uint32_t pc, const psx_libgte_sine_layout *layout);

/* libgte's rotation-matrix builder (angles, matrix): three halfword angles
 * at angles become the nine halfword elements at matrix, through the
 * layout's table; it answers matrix. */
void psx_libgte_rot_matrix(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* The second builder, with the first angle in the middle role: its sine
 * stands alone at offset 14 and the products combine in the other order. */
void psx_libgte_rot_matrix_first(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* The third builder: again the first angle in the middle role, but its
 * negated sine stands alone at offset 10 and the products combine in the
 * third order. */
void psx_libgte_rot_matrix_first_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* The first GTE builder: the same table, but the products run through four
 * GPF commands and the elements go out as packed words; the second angle
 * is in the middle role with its negated sine alone at offset 12. */
void psx_libgte_rot_matrix_gte_second_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* The second GTE builder: the same fetch and GPF runs, combining in the
 * plain builder's web (the second angle's sine alone, positive, at
 * offset 4). */
void psx_libgte_rot_matrix_gte_second(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* The third GTE builder: the GPF twin of the third plain builder (the
 * first angle in the middle role, its negated sine alone at offset 10). */
void psx_libgte_rot_matrix_gte_first_neg(psx_cpu *c, uint32_t pc, const psx_libgte_trig_layout *layout);

/* libgte's one-vertex rotate, translate and perspective (vector, sxy, ir0,
 * flag): the packed short vector runs through RTPS; the new screen point,
 * interpolation factor and GTE flags land at the three outputs, and the
 * projected depth shifted down 2 is the answer. */
void psx_libgte_rot_trans_pers(psx_cpu *c, uint32_t pc);

/* The four-vertex form: a0..a2 through RTPT and NCLIP, then (front faces
 * only) a3 through RTPS and AVSZ4; the seven result pointers are the
 * stack arguments at sp+16..sp+40 and the clip result is the answer. */
void psx_libgte_rot_trans_pers4(psx_cpu *c, uint32_t pc);

/* The address of libgte's arctangent table (halfwords) in the game's copy. */
typedef struct psx_libgte_atan_layout {
    uint32_t atan_table;
} psx_libgte_atan_layout;

/* The arctangent of a0/a1 in 4096ths of a turn, through the layout's
 * table and guarded divides; both arguments zero answers 0. */
void psx_libgte_arctan(psx_cpu *c, uint32_t pc, const psx_libgte_atan_layout *layout);

/* The subdivision leaf: one six-word ordering-table packet at a0 from the
 * +16 words of the context at a1 and the vertex structures in t0..t3,
 * linked at the head a1+20 points to; a0 ends past the packet. */
void psx_libgte_subdiv_packet(psx_cpu *c, uint32_t pc);

/* The quad subdivision over the work area at a3 (source pointers at +120):
 * early-outs when all four vertices are nearer than half the projection
 * plane or all outside one screen side (bounds at a1+4/a1+8), midpoint
 * split with two RTPT runs, four packets through the leaf above at the
 * depth a1's first word names, else recursion into the next 140-byte
 * frame. Answers the advanced packet cursor. */
void psx_libgte_subdiv_quad(psx_cpu *c, uint32_t pc);

/* The three entries the transform-and-subdivide wrapper runs, at their
 * addresses in the game's library copy. */
typedef struct psx_libgte_subdiv_layout {
    uint32_t transform4;    /* the four-vertex transform entry */
    uint32_t store_depths;  /* the depth FIFO reader */
    uint32_t subdiv;        /* the quad subdivision */
} psx_libgte_subdiv_layout;

/* The wrapper: copies a0..a3's vectors into the work structure the
 * fourth stack argument names, transforms them, and for a front face
 * stores the depths, installs the third stack argument and the word the
 * first points to in the context, and subdivides from the packet cursor
 * the second names. Answers the advanced cursor. */
void psx_libgte_subdiv_transform(psx_cpu *c, uint32_t pc, const psx_libgte_subdiv_layout *layout);

/* libgpu's texture-page identifier (colour mode, semi-transparency mode,
 * x, y), packed into the GPU's texture-page bit layout. */
void psx_libgpu_texture_page(psx_cpu *c, uint32_t pc);

/* The addresses the image load needs from the game's library copy: the
 * debug guard entry, the name string it is guarded under, and the word
 * holding the queue-table pointer. */
typedef struct psx_libgpu_queue_layout {
    uint32_t guard;
    uint32_t load_name;
    uint32_t table_word;
} psx_libgpu_queue_layout;

/* The image load (rect, data): guard the rect, then dispatch through the
 * queue table with command 8; the worker's answer is the answer. */
void psx_libgpu_load_image(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *layout);

/* The addresses the rect debug guard needs: the debug level byte (with
 * the x/y limit halfwords at +2/+4), the word holding the print routine,
 * and the three format strings. */
typedef struct psx_libgpu_guard_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_warn;
    uint32_t str_info;
    uint32_t str_rect;
} psx_libgpu_guard_layout;

/* The rect debug guard (name, rect): debug level 1 checks and warns,
 * level 2 always reports, anything else returns at once. */
void psx_libgpu_rect_guard(psx_cpu *c, uint32_t pc, const psx_libgpu_guard_layout *layout);

/* The two entries the load wrappers run: the image load and the
 * attribute assembler (CLUT or texture-page), at their addresses in
 * the game's library copy. */
typedef struct psx_libgpu_load_layout {
    uint32_t load_image;
    uint32_t attribute;
} psx_libgpu_load_layout;

/* Load a 256- or 16-wide one-row image from a0 at (a1, a2) and answer
 * its CLUT identifier as a halfword. */
void psx_libgpu_load_clut_256(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *layout);
void psx_libgpu_load_clut_16(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *layout);

/* Load the texture from a0 into the mode-scaled rect (a3, stack5,
 * stack6 scaled by the colour mode a1, stack7) and answer the
 * texture-page identifier as a halfword. */
void psx_libgpu_load_texture(psx_cpu *c, uint32_t pc, const psx_libgpu_load_layout *layout);

/* The 20-byte structure setter: a1, a2, a3 and the stack word into the
 * first four halfwords at a0, the rest zeroed; answers a0. */
void psx_libgpu_set_prim20(psx_cpu *c, uint32_t pc);

/* The address of the flag word the getter answers, in the game's copy. */
typedef struct psx_libgpu_flag_layout {
    uint32_t flag_word;
} psx_libgpu_flag_layout;

/* The flag-word getter: answers the layout's word. */
void psx_libgpu_get_flag_word(psx_cpu *c, uint32_t pc, const psx_libgpu_flag_layout *layout);

/* The flag-word getter entry the 28-byte structure setter runs, at its
 * address in the game's library copy. */
typedef struct psx_libgpu_prim28_layout {
    uint32_t flag_getter;
} psx_libgpu_prim28_layout;

/* The 28-byte structure setter: a1, a2, a3 and the stack word into the
 * structure at a0 (a1/a2 twice), constants at +20/+22, an under-limit
 * byte at +23 from the getter's answer, the rest zeroed; answers a0. */
void psx_libgpu_set_prim28(psx_cpu *c, uint32_t pc, const psx_libgpu_prim28_layout *layout);

/* The addresses the one-rect dispatch needs: the debug level byte, the
 * word holding the print routine, its name string, and the word holding
 * the queue-table pointer. */
typedef struct psx_libgpu_dispatch_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
} psx_libgpu_dispatch_layout;

/* The one-rect dispatch: an optional debug print at level 2 and up,
 * then the queue table's +60 worker with the arguments as given. */
void psx_libgpu_dispatch60(psx_cpu *c, uint32_t pc, const psx_libgpu_dispatch_layout *layout);

/* The fill dispatch: guard the rect at a0 (the queue layout's guard and
 * name), then the table's +8 worker with its +12 word, command 8 and
 * the packed colour bytes (a3, a2, a1 high to low). */
void psx_libgpu_fill_rect(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *layout);

/* The addresses the debug setters need: the debug level byte (the state
 * word sits ten bytes past it), the word holding the print routine, and
 * the entry's report string. */
typedef struct psx_libgpu_debug_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
} psx_libgpu_debug_layout;

/* The debug-level setter: store a0's low byte, report the state when it
 * is nonzero, and answer the previous level byte either way. */
void psx_libgpu_set_debug_level(psx_cpu *c, uint32_t pc, const psx_libgpu_debug_layout *layout);

/* The state-word setter: optional level-2 print, then exchange the word
 * ten bytes past the debug base with a0 and answer what was there. */
void psx_libgpu_set_state_word(psx_cpu *c, uint32_t pc, const psx_libgpu_debug_layout *layout);

/* The byte fill: a1's low byte, a2 times from a0 on. */
void psx_libgpu_fill_bytes(psx_cpu *c, uint32_t pc);

/* The addresses the display setter needs: the debug level byte (its
 * scratch fill lands 106 bytes past it), the print pointer word, its
 * name string, the queue-table word, and the byte-fill entry. */
typedef struct psx_libgpu_display_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t fill;
} psx_libgpu_display_layout;

/* The guard, its name, the queue-table word, and the packet address,
 * for the move dispatch. */
typedef struct psx_libgpu_move_layout {
    uint32_t guard;
    uint32_t load_name;
    uint32_t table_word;
    uint32_t packet;
} psx_libgpu_move_layout;

/* The move dispatch: guard the rect; -1 on an empty width or height;
 * else build the packet and run the +8 worker with (its +24 word,
 * the packet less 8, 20, 0). */
void psx_libgpu_move_dispatch(psx_cpu *c, uint32_t pc, const psx_libgpu_move_layout *layout);

/* The addresses the font flush needs: the 48-byte stream array, the
 * stream-count word, the current-index word, the prim set-up entry,
 * the prim entry, and the flush entry. */
typedef struct psx_libgpu_font_layout {
    uint32_t structs;
    uint32_t count_word;
    uint32_t cur_word;
    uint32_t prim_setup;
    uint32_t prim_set;
    uint32_t flush;
} psx_libgpu_font_layout;

/* The font flush: render a text stream into character packets,
 * answering stream+16 (0 when the current stream has no text). */
void psx_libgpu_font_flush(psx_cpu *c, uint32_t pc, const psx_libgpu_font_layout *layout);

/* The addresses the formatted print needs: the stream array (as for
 * the font flush), the count and current-index words, the conversion
 * jump table, the word holding the hex-digit string, and the
 * string-length entry. */
typedef struct psx_libgpu_print_layout {
    uint32_t structs;
    uint32_t count_word;
    uint32_t cur_word;
    uint32_t jump_table;
    uint32_t hex_word;
    uint32_t strlen;
} psx_libgpu_print_layout;

/* The formatted print: append to a text stream, answering the used
 * count, or -1 when the stream is missing or full. */
void psx_libgpu_font_print(psx_cpu *c, uint32_t pc, const psx_libgpu_print_layout *layout);

/* The addresses the draw-environment setter needs: the debug level
 * byte (the cached environment is 106 bytes past it), the print
 * pointer word and name, the queue-table word, the flag getter, and
 * the copy entry. */
typedef struct psx_libgpu_draw_env_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t getter;
    uint32_t copy;
} psx_libgpu_draw_env_layout;

/* The draw-environment setter: the 0x05 command always; the mode
 * word when the clip or mode word differs from the cached copy; the
 * 0x06/0x07 window when the display rect differs or env+18 is 8;
 * then the copy. Answers a0. */
void psx_libgpu_set_draw_env(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_layout *layout);

/* The addresses the font load needs: the font-info block, the
 * identifier word (two halfwords), the stream array and its count
 * word, and the CLUT load, texture load, and clear entries. */
typedef struct psx_libgpu_font_load_layout {
    uint32_t font_info;
    uint32_t id_word;
    uint32_t streams;
    uint32_t count_word;
    uint32_t load_clut;
    uint32_t load_texture;
    uint32_t clear;
} psx_libgpu_font_load_layout;

/* The font load: both loads, the identifier halfwords, the count
 * reset, and the 384-byte stream clear. */
void psx_libgpu_font_load(psx_cpu *c, uint32_t pc, const psx_libgpu_font_load_layout *layout);

/* The tag swap: link the packet at a1 behind the one at a0. */
void psx_libgpu_tag_swap(psx_cpu *c, uint32_t pc);

/* The tag terminator: set the low 24 bits of the word at a0. */
void psx_libgpu_tag_terminate(psx_cpu *c, uint32_t pc);

/* The semi-transparency setter: bit 1 of the byte at a0+7 from a1. */
void psx_libgpu_prim_semi_trans(psx_cpu *c, uint32_t pc);

/* A packet header: the count byte at a0+3, the code byte at a0+7. */
void psx_libgpu_set_prim_header(psx_cpu *c, uint32_t pc, uint32_t count, uint32_t code);

/* A packet header with a fixed word: as above, plus the given
 * word stored at a0+20. */
void psx_libgpu_set_prim_header_word(psx_cpu *c, uint32_t pc, uint32_t count, uint32_t code, uint32_t word);

/* The draw-mode word (0xE1000000-based) from two flags and a2. */
void psx_libgpu_draw_mode_word(psx_cpu *c, uint32_t pc);

/* A draw-mode packet: count byte 1 at a0+3 and the mode word at
 * a0+4 (0xE1000000, bit 9 when a2 is nonzero, bit 10 when a1
 * is, and a3 under the 0x9FF mask). */
void psx_libgpu_draw_mode_prim(psx_cpu *c, uint32_t pc);

/* The offset word (0xE5000000-based) from a0 and a1. */
void psx_libgpu_offset_word(psx_cpu *c, uint32_t pc);

/* The port-pointer words (five consecutive) and the byte-mirror
 * base, for the direct GPU/DMA layer. */
typedef struct psx_libgpu_port_layout {
    uint32_t ports_base;
    uint32_t byte_base;
} psx_libgpu_port_layout;

/* The status read: the word at the +4 pointer's address. */
void psx_libgpu_gpu_status(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The word send: a0 to the +4 pointer, its low byte mirrored by
 * top byte. */
void psx_libgpu_send_word(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The byte read at the byte base plus a0. */
void psx_libgpu_read_byte(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The list send: a header word, then a1 words from a0. Answers 0. */
void psx_libgpu_send_list(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The transfer set-up: four words through the +4..+16 pointers. */
void psx_libgpu_setup_transfer(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The read start: a0 | 0x10000000 out; the first word back, low 24. */
void psx_libgpu_read_start(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The image-transfer worker's data: the dimension limit halfwords,
 * the port-pointer words, and the deadline arm and wait entries. */
typedef struct psx_libgpu_transfer_layout {
    uint32_t limits;
    uint32_t ports_base;
    uint32_t arm;
    uint32_t wait;
} psx_libgpu_transfer_layout;

/* The image load worker (rect at a0, data at a1): arm the deadline,
 * clamp the rect's width and height in place against the limits,
 * wait for the DMA-ready status bit, then send the A0 transfer —
 * the remainder words by CPU, the 16-word blocks by DMA. An empty
 * area, or a wait that reports an error, answers -1; else 0. */
void psx_libgpu_load_image_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_transfer_layout *layout);

/* The image store worker: the load worker's mirror, reading the C0
 * transfer back into the buffer at a1. */
void psx_libgpu_store_image_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_transfer_layout *layout);

/* The queue submission's data: the state base (its +1 byte picks the
 * path, +8 takes a 1, +12 is a busy word), the ring's three words
 * (next-free and done indices, then the saved mode), the port
 * pointers, the 64 queue slots (96 bytes each: the callback, the
 * data pointer, the second argument, then the inline copy area),
 * and the entries it runs. */
typedef struct psx_libgpu_submit_layout {
    uint32_t state_base;
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t queue_base;
    uint32_t arm;
    uint32_t wait;
    uint32_t drain;
    uint32_t set_mode;
    uint32_t sync;
} psx_libgpu_submit_layout;

/* The queue submission (callback a0, its arguments a1 and a3, a byte
 * count a2): when the machine is idle the callback runs at once
 * after a status spin and the answer is 0; otherwise the call is
 * stored in the next ring slot (copying a2 bytes of a1 inline when
 * a2 is nonzero), the drain runs, and the answer is the backlog.
 * A full ring waits through the wait entry and the drain, and a
 * failed wait answers -1. */
void psx_libgpu_queue_submit(psx_cpu *c, uint32_t pc, const psx_libgpu_submit_layout *layout);

/* The queue drain's data: the completion flag word (the gate at +0,
 * the callback pointer at +4), the ring words (its own saved mode
 * at +12), the port pointers, the queue slots, and its entries. */
typedef struct psx_libgpu_drain_layout {
    uint32_t flag_word;
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t queue_base;
    uint32_t set_mode;
    uint32_t sync;
} psx_libgpu_drain_layout;

/* The queue drain: while the DMA channel is busy it answers 1 at
 * once. Otherwise it runs the queued callbacks in ring order (a
 * status spin before each; entering the last slot with no
 * completion callback pending unregisters it through the sync
 * entry), stopping when the ring empties or the channel turns busy.
 * When the ring ends empty and idle with the completion flag set,
 * it clears the flag and runs the completion callback. It answers
 * the backlog. */
void psx_libgpu_queue_drain(psx_cpu *c, uint32_t pc, const psx_libgpu_drain_layout *layout);

/* The mode worker's data: the ring words (its saved mode at +16),
 * the port pointers, the extra control pointer word, the two areas
 * modes 0 and 5 clear, and its entries. */
typedef struct psx_libgpu_reset_mode_layout {
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t extra_word;
    uint32_t mirror_base;
    uint32_t queue_base;
    uint32_t set_mode;
    uint32_t fill;
    uint32_t get_mode;
} psx_libgpu_reset_mode_layout;

/* The mode worker (the mode in a0's low three bits): zero the ring,
 * then by mode — 1 and 3 restart the channel and set the control
 * bit, 0 and 5 do that minus the restarts and clear the mirror and
 * queue areas through the fill entry, the rest do nothing — wrapped
 * in the mode entry as usual. Mode 0 answers the get-mode entry's
 * answer; the others answer 0. */
void psx_libgpu_mode_worker(psx_cpu *c, uint32_t pc, const psx_libgpu_reset_mode_layout *layout);

/* The deadline check's data: the ring words (its saved mode at +16,
 * the deadline at +20, the poll counter at +24), the port pointers,
 * the extra control pointer word, the timeout message string, and
 * its entries. */
typedef struct psx_libgpu_deadline_check_layout {
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t extra_word;
    uint32_t str_timeout;
    uint32_t tick;
    uint32_t print;
    uint32_t set_mode;
} psx_libgpu_deadline_check_layout;

/* The deadline check: ask the tick entry for the time; while the
 * deadline holds and the poll counter (incremented each call) has
 * not passed 0xF0000, answer 0. On timeout it prints the backlog and
 * the port words through the print entry, resets the ring and the
 * channel like the mode worker's restart path, and answers -1. */
void psx_libgpu_deadline_check(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_check_layout *layout);

/* The list DMA starter's data: the second channel's pointer words
 * past the port base (+20 address, +24 count, +28 control, +32 the
 * enable read-modify-write) and the arm and wait entries. */
typedef struct psx_libgpu_list_dma_layout {
    uint32_t ports_base;
    uint32_t arm;
    uint32_t wait;
} psx_libgpu_list_dma_layout;

/* The list DMA start (list at a0, word count a1): set the enable
 * bit, stop the channel, point it at the list's last word with the
 * count, start it backwards (0x11000002), arm the deadline, then
 * poll the wait entry while the channel's busy bit holds. Answers
 * the count, or -1 when the wait fails. */
void psx_libgpu_list_dma_start(psx_cpu *c, uint32_t pc, const psx_libgpu_list_dma_layout *layout);

/* The GPU mode probe: send the 0x10000007 info command and read the
 * answer back. An answer of 2 answers 1 (or 2, first sending
 * 0x09000001, when a0's bit 3 is set); anything else pushes the
 * status-derived E1 draw-mode word out and answers 0. */
void psx_libgpu_get_gpu_mode(psx_cpu *c, uint32_t pc, const psx_libgpu_port_layout *layout);

/* The direct transfer fronts' data: the queue-table word, the ring
 * words the inline arm writes (deadline at +20, counter at +24),
 * the port pointers, the guard's name string, the entries, the sync
 * entry's callback argument, the table offset of the worker, and
 * (for the move front) the packet address. */
typedef struct psx_libgpu_direct_layout {
    uint32_t table_word;
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t str_name;
    uint32_t guard;
    uint32_t tick;
    uint32_t wait;
    uint32_t sync;
    uint32_t sync_arg;
    uint32_t table_offset;
    uint32_t packet;
} psx_libgpu_direct_layout;

/* The direct image transfer (rect at a0, data at a1): guard the
 * rect, arm the deadline inline, wait for the DMA channel and the
 * status through the wait entry, register through the sync entry,
 * then run the table worker at the layout's offset directly.
 * Answers 0, or -1 when the wait fails. */
void psx_libgpu_transfer_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *layout);

/* The direct image move (rect at a0, destination x in a1, y in a2):
 * the transfer front's wait, then an empty width or height answers
 * -1; otherwise the packet is built at the layout's address and
 * the table's +24 word runs with the packet less 8. */
void psx_libgpu_move_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_direct_layout *layout);

/* The draw sync's data: the ring words, the port pointers, and the
 * arm, drain and wait entries. */
typedef struct psx_libgpu_draw_sync_layout {
    uint32_t ring_base;
    uint32_t ports_base;
    uint32_t arm;
    uint32_t drain;
    uint32_t wait;
} psx_libgpu_draw_sync_layout;

/* The draw sync: with a0 zero it blocks — arm the deadline, drain
 * and wait until the ring empties, then wait until the channel is
 * idle and the status ready — answering 0, or -1 when the wait
 * fails. With a0 nonzero it drains once if a backlog exists and
 * answers the backlog, or 1 while the machinery is still busy with
 * an empty ring. */
void psx_libgpu_draw_sync(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_sync_layout *layout);

/* The direct draw-environment writer's data: the dimension limit
 * halfwords, the port pointers, its two static packet buffers, and
 * the read-start and transfer set-up entries. */
typedef struct psx_libgpu_draw_env_direct_layout {
    uint32_t limits;
    uint32_t ports_base;
    uint32_t buffer_a;
    uint32_t buffer_b;
    uint32_t read_start;
    uint32_t setup;
} psx_libgpu_draw_env_direct_layout;

/* The direct draw-environment writer (environment at a0, flags in
 * a1): clamp the width and height in place to one below the limits;
 * on the wide path (either low halfword not a multiple of 64) fill
 * buffer A with the full E1/E3/E4/E5/E6 set plus the flags words,
 * seed buffer B and correct its E3/E4/E5 words through three
 * read-start calls (3, 4, 5); on the narrow path fill the short
 * form. Either way the set-up entry sends buffer A and the answer
 * is 0. */
void psx_libgpu_put_draw_env_direct(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_direct_layout *layout);

/* The draw-environment packet builder's data: the dimension limit
 * halfwords and the word entries it composes. */
typedef struct psx_libgpu_draw_env_packet_layout {
    uint32_t limits;
    uint32_t clip_e3;
    uint32_t clip_e4;
    uint32_t offset_word;
    uint32_t mode_word;
    uint32_t window_word;
} psx_libgpu_draw_env_packet_layout;

/* Build the draw-environment packet at a0 from the environment at
 * a1: the E3 word of the top-left, the E4 word of the far corner
 * (origin plus size minus one, 16-bit), the offset word of +8, the
 * draw-mode word of (+23, +22, +20), the window word of +12, and
 * 0xE6000000. When the byte at +24 is set, a coloured rectangle
 * follows: 0x60000000 with the bytes at +27..+25, the rect's origin
 * less the offset, and its size clamped to one below the limits
 * (on a stack copy). The count byte at a0+3 ends at 6 or 9. */
void psx_libgpu_set_draw_env_packet(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_packet_layout *layout);

/* The split variant of the packet builder: its coloured rectangle
 * chooses the 0x60 command with the origin adjusted on the wide
 * path (rect x or width not a multiple of 64), or the 0x02 command
 * with the origin as-is on the narrow path. */
void psx_libgpu_set_draw_env_packet_fill(psx_cpu *c, uint32_t pc, const psx_libgpu_draw_env_packet_layout *layout);

/* One entry address, for plain forwarders. */
typedef struct psx_libgpu_entry_layout {
    uint32_t entry;
} psx_libgpu_entry_layout;

/* The three-argument forwarder (a3 = a2, a2 = 0). */
void psx_libgpu_forward3(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *layout);

/* The sync entry and the deadline word it arms. */
typedef struct psx_libgpu_deadline_layout {
    uint32_t sync;
    uint32_t deadline_word;
} psx_libgpu_deadline_layout;

/* The deadline arm: sync(-1) + 240 into the deadline word. */
void psx_libgpu_arm_deadline(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_layout *layout);

/* The two limit halfwords the clip words clamp against. */
typedef struct psx_libgpu_limits_layout {
    uint32_t limits;
} psx_libgpu_limits_layout;

/* The 0xE3 and 0xE4 clip words (clamped components). */
void psx_libgpu_clip_word_e3(psx_cpu *c, uint32_t pc, const psx_libgpu_limits_layout *layout);
void psx_libgpu_clip_word_e4(psx_cpu *c, uint32_t pc, const psx_libgpu_limits_layout *layout);

/* The texture-window word from the 8-byte struct at a0 (0 if none). */
void psx_libgpu_window_word(psx_cpu *c, uint32_t pc);

/* The two clip entries, for the clip packet. */
typedef struct psx_libgpu_clip_layout {
    uint32_t clip_lo;
    uint32_t clip_hi;
} psx_libgpu_clip_layout;

/* The clip packet (E3 origin, E4 far corner). */
void psx_libgpu_set_clip(psx_cpu *c, uint32_t pc, const psx_libgpu_clip_layout *layout);

/* The offset packet through one entry. */
void psx_libgpu_set_offset(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *layout);

/* The window packet through one entry. */
void psx_libgpu_set_window(psx_cpu *c, uint32_t pc, const psx_libgpu_entry_layout *layout);

/* The mode and window entries, for the mode packet. */
typedef struct psx_libgpu_mode_packet_layout {
    uint32_t mode;
    uint32_t window;
} psx_libgpu_mode_packet_layout;

/* The mode packet (draw-mode word, then window word). */
void psx_libgpu_set_mode_packet(psx_cpu *c, uint32_t pc, const psx_libgpu_mode_packet_layout *layout);

/* The callback registration: sync(2, callback). */
void psx_libgpu_register_callback(psx_cpu *c, uint32_t pc, const psx_libgpu_deadline_layout *layout);

/* The print-then-+8 dispatch: optional level-2 print, then the +8
 * worker with (the table's +24 word, a0, 0, 0). */
void psx_libgpu_print_dispatch8(psx_cpu *c, uint32_t pc, const psx_libgpu_dispatch_layout *layout);

/* The addresses the link dispatch needs: the debug level byte, the
 * print pointer word, its name string, the queue-table word, the link
 * word it tags, and the address the tag points to. */
typedef struct psx_libgpu_link_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t link_word;
    uint32_t link_next;
} psx_libgpu_link_layout;

/* The link dispatch: optional level-2 print with (a0, a1), the +44
 * worker, then the two tag writes. Answers a0. */
void psx_libgpu_link_dispatch(psx_cpu *c, uint32_t pc, const psx_libgpu_link_layout *layout);

/* The addresses the state store needs: the debug level byte (the
 * state copy lands 14 bytes past it), the print pointer word, its
 * name string, the queue-table word, the set-up entry, and the copy
 * entry. */
typedef struct psx_libgpu_store_layout {
    uint32_t debug_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t setup;
    uint32_t copy;
} psx_libgpu_store_layout;

/* The linked store: the state store's two-argument sibling; a0's low
 * 24 bits are merged into the word at a1+28 and a1 is what is stored. */
void psx_libgpu_store_linked(psx_cpu *c, uint32_t pc, const psx_libgpu_store_layout *layout);

/* The addresses the graphics reset needs: the state base (the debug
 * level is two bytes in), the print pointer word and name for the
 * light path, the queue-table word, the byte fill, the register entry
 * with its string and argument, the second reset entry, the install
 * entry, the mode entry, and the two dimension tables. */
typedef struct psx_libgpu_reset_layout {
    uint32_t state_base;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t fill;
    uint32_t reg;
    uint32_t str_reg;
    uint32_t reg_arg;
    uint32_t reset2;
    uint32_t install;
    uint32_t getmode;
    uint32_t wtab;
    uint32_t htab;
} psx_libgpu_reset_layout;

/* The graphics reset: full state initialisation for modes 0, 3, 5
 * (answering the mode byte), the +52 worker for the rest. */
void psx_libgpu_reset_graph(psx_cpu *c, uint32_t pc, const psx_libgpu_reset_layout *layout);

/* The state store: optional level-2 print, the set-up entry, the
 * tag-bit write at a0+28, the +8 worker, and the 92-byte state copy.
 * Answers a0. */
void psx_libgpu_store_state(psx_cpu *c, uint32_t pc, const psx_libgpu_store_layout *layout);

/* The flagged fill: the fill dispatch with the colour's top bit set. */
void psx_libgpu_fill_rect_flagged(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *layout);

/* Just the queue-table word, for dispatches that need nothing else. */
typedef struct psx_libgpu_table_layout {
    uint32_t table_word;
} psx_libgpu_table_layout;

/* The pair dispatch: the +60 worker with 0, then the +20 worker with
 * (a0+4, the byte at a0+3). */
void psx_libgpu_dispatch_pair(psx_cpu *c, uint32_t pc, const psx_libgpu_table_layout *layout);

/* The copy entry, its fixed source, and the byte count, for the
 * state copies. */
typedef struct psx_libgpu_copy_layout {
    uint32_t copy;
    uint32_t source;
    uint32_t size;
} psx_libgpu_copy_layout;

/* The state copy: the copy entry with (a0, the source, the size);
 * answers a0. */
void psx_libgpu_copy_state(psx_cpu *c, uint32_t pc, const psx_libgpu_copy_layout *layout);

/* The +8 dispatch: guard the rect at a0, then the table's +8 worker
 * with (the table's +28 word, the rect, 8, a1). */
void psx_libgpu_dispatch8(psx_cpu *c, uint32_t pc, const psx_libgpu_queue_layout *layout);

/* The addresses the mode-byte setter needs: the mode byte (the debug
 * level is the byte after it), the print pointer word, its name
 * string, the queue-table word, and the sync entry. */
typedef struct psx_libgpu_mode_layout {
    uint32_t mode_byte;
    uint32_t print_word;
    uint32_t str_name;
    uint32_t table_word;
    uint32_t sync;
} psx_libgpu_mode_layout;

/* The mode-byte setter: optional level-2 print; on change, the table's
 * +52 worker with 1, the store, and the sync entry with (2, 0).
 * Answers the byte that was there on entry. */
void psx_libgpu_set_mode_byte(psx_cpu *c, uint32_t pc, const psx_libgpu_mode_layout *layout);

/* The display setter: optional level-2 print, a 20-byte 0xFF fill when
 * switching off, then the table's +16 worker with the display command. */
void psx_libgpu_set_display(psx_cpu *c, uint32_t pc, const psx_libgpu_display_layout *layout);

/* libgpu's CLUT identifier for the position (a0, a1): y high, x in
 * 16-word steps low, as a halfword. */
void psx_libgpu_clut_id(psx_cpu *c, uint32_t pc);

/* libgte's matrix getter (matrix): GTE control registers 0..7 copied to
 * the structure (the rotation matrix's packed words, then the translation). */
void psx_libgte_get_matrix(psx_cpu *c, uint32_t pc);

/* libgte's apply-matrix entry with the matrix given (matrix, vector, out):
 * installs the matrix as the rotation matrix, multiplies the packed short
 * vector by it with no translation (MVMVA, 12-bit fraction shift), stores
 * the saturated results as halfwords at out, and answers out. */
void psx_libgte_apply_matrix_short(psx_cpu *c, uint32_t pc);

/* The two coefficient setters libgte's depth-range setup installs through. */
typedef struct psx_libgte_depth_range_layout {
    uint32_t set_depth_a;  /* DQA setter */
    uint32_t set_depth_b;  /* DQB setter */
} psx_libgte_depth_range_layout;

/* libgte's depth-range setup (first, second, third): when second - first is
 * at least 100 (signed) it derives the depth-queue coefficients from the
 * three scalars by guarded truncating divisions and installs them through
 * the layout's setters (DQA clamped to -32768..32767); under 100 it does
 * nothing. */
void psx_libgte_set_depth_range(psx_cpu *c, uint32_t pc, const psx_libgte_depth_range_layout *layout);

/* libgte's depth-queue coefficient setters (value): the argument into GTE
 * control register 27 (DQA) or 28 (DQB). */
void psx_libgte_set_depth_a(psx_cpu *c, uint32_t pc);
void psx_libgte_set_depth_b(psx_cpu *c, uint32_t pc);

/* libgte's depth FIFO reader (sz0, sz1, sz2, sz3): the four SZ registers
 * stored to the four pointers. */
void psx_libgte_store_depths(psx_cpu *c, uint32_t pc);

/* libgte's apply-matrix entry, long form (vector, out, flag): the packed
 * short vector is multiplied by the rotation matrix with the translation
 * added (MVMVA, 12-bit fraction shift); the three MAC results land as words
 * at out, the GTE flags at flag, and the flags are the answer. */
void psx_libgte_apply_rot_trans(psx_cpu *c, uint32_t pc);

/* RAM: 2 MB mirrored through the first 8 MB of KUSEG, KSEG0 and KSEG1. The kernel's first 64 KB,
 * misaligned accesses and everything outside RAM take the slow path. */
static inline uint32_t psx_ram_offset(uint32_t address, uint32_t align_mask) {
    uint32_t physical = address & 0x1FFFFFFFu;
    if (physical >= 0x00800000u || (address & align_mask)) return UINT32_MAX;
    uint32_t offset = physical & (PSX_RAM_SIZE - 1);
    return offset >= PSX_KERNEL_END ? offset : UINT32_MAX;
}

static inline uint32_t psx_lw(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 3);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 4, pc);
    uint32_t v; memcpy(&v, psx_ram + o, 4); return v;
}
static inline uint32_t psx_lhu(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 1);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 2, pc) & 0xFFFFu;
    uint16_t v; memcpy(&v, psx_ram + o, 2); return v;
}
static inline uint32_t psx_lh(psx_cpu *c, uint32_t a, uint32_t pc) { return (uint32_t)(int32_t)(int16_t)psx_lhu(c, a, pc); }
static inline uint32_t psx_lbu(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 0);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 1, pc) & 0xFFu;
    return psx_ram[o];
}
static inline uint32_t psx_lb(psx_cpu *c, uint32_t a, uint32_t pc) { return (uint32_t)(int32_t)(int8_t)psx_lbu(c, a, pc); }

static inline void psx_sw(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 3);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v, 4, pc); return; }
    memcpy(psx_ram + o, &v, 4);
}
static inline void psx_sh(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 1);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v & 0xFFFFu, 2, pc); return; }
    uint16_t h = (uint16_t)v; memcpy(psx_ram + o, &h, 2);
}
static inline void psx_sb(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 0);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v & 0xFFu, 1, pc); return; }
    psx_ram[o] = (uint8_t)v;
}

/* LWL/LWR/SWL/SWR, little-endian (psx-spx, "CPU Load/Store Opcodes"). */
static inline uint32_t psx_lwl(psx_cpu *c, uint32_t a, uint32_t old, uint32_t pc) {
    uint32_t w = psx_lw(c, a & ~3u, pc), shift = (a & 3) * 8;
    uint32_t keep = 0x00FFFFFFu >> shift;
    return (old & keep) | (w << (24 - shift));
}
static inline uint32_t psx_lwr(psx_cpu *c, uint32_t a, uint32_t old, uint32_t pc) {
    uint32_t w = psx_lw(c, a & ~3u, pc), shift = (a & 3) * 8;
    uint32_t keep = shift ? 0xFFFFFFFFu << (32 - shift) : 0;
    return (old & keep) | (w >> shift);
}
static inline void psx_swl(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t aligned = a & ~3u, shift = (a & 3) * 8;
    uint32_t keep = shift == 24 ? 0 : 0xFFFFFF00u << shift;
    uint32_t w = psx_lw(c, aligned, pc);
    psx_sw(c, aligned, (w & keep) | (v >> (24 - shift)), pc);
}
static inline void psx_swr(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t aligned = a & ~3u, shift = (a & 3) * 8;
    uint32_t keep = shift ? 0xFFFFFFFFu >> (32 - shift) : 0;
    uint32_t w = psx_lw(c, aligned, pc);
    psx_sw(c, aligned, (w & keep) | (v << shift), pc);
}

/* DIV/DIVU, including what the R3000A gives for division by zero and for INT_MIN / -1
 * (psx-spx, "CPU Arithmetic Opcodes"). */
static inline void psx_div(psx_cpu *c, uint32_t n, uint32_t d) {
    int32_t sn = (int32_t)n, sd = (int32_t)d;
    if (sd == 0) { c->lo = sn < 0 ? 1u : 0xFFFFFFFFu; c->hi = n; return; }
    if (n == 0x80000000u && sd == -1) { c->lo = 0x80000000u; c->hi = 0; return; }
    c->lo = (uint32_t)(sn / sd); c->hi = (uint32_t)(sn % sd);
}
static inline void psx_divu(psx_cpu *c, uint32_t n, uint32_t d) {
    if (d == 0) { c->lo = 0xFFFFFFFFu; c->hi = n; return; }
    c->lo = n / d; c->hi = n % d;
}

/* ---- native libpad replacement (runtime/libpad.c; bypasses SIO0 hardware) ---------------------- */
void psx_libpad_init_direct(psx_cpu *c, uint32_t pc);
void psx_libpad_start_com(psx_cpu *c, uint32_t pc);
void psx_libpad_stop_com(psx_cpu *c, uint32_t pc);
void psx_libpad_get_state(psx_cpu *c, uint32_t pc);
void psx_libpad_vblank_flag(psx_cpu *c, uint32_t pc);
void psx_libpad_set_act(psx_cpu *c, uint32_t pc);
void psx_libpad_set_act_align(psx_cpu *c, uint32_t pc);
void psx_libpad_set_main_mode(psx_cpu *c, uint32_t pc);
void psx_libpad_info_mode(psx_cpu *c, uint32_t pc);

/* ---- native direct-disc libcd replacement (runtime/libcd_direct.c; bypasses CD-ROM & DMA3) ---- */
void psx_libcd_direct_init(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_int_to_pos(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_pos_to_int(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_mix(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_sync_callback(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_data_callback(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_control(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_control_f(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_control_b(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_sync(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_ready(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_get_sector(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_data_sync(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_search_file(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_read_file(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_read_sync(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_set_ring(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_set_stream(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_stream_start(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_stream_stop(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_get_next(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_free_ring(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_cd_interrupt(psx_cpu *c, uint32_t pc);

/* ---- native libmcrd replacement (runtime/libmcrd.c; direct over card.c) ------------------------ */
void psx_libmcrd_init(psx_cpu *c, uint32_t pc);
void psx_libmcrd_end(psx_cpu *c, uint32_t pc);
void psx_libmcrd_start(psx_cpu *c, uint32_t pc);
void psx_libmcrd_stop(psx_cpu *c, uint32_t pc);
void psx_libmcrd_exist(psx_cpu *c, uint32_t pc);
void psx_libmcrd_accept(psx_cpu *c, uint32_t pc);
void psx_libmcrd_read_file(psx_cpu *c, uint32_t pc);
void psx_libmcrd_write_file(psx_cpu *c, uint32_t pc);
void psx_libmcrd_sync(psx_cpu *c, uint32_t pc);
void psx_libmcrd_create_file(psx_cpu *c, uint32_t pc);
void psx_libmcrd_format(psx_cpu *c, uint32_t pc);
void psx_libmcrd_delete_file(psx_cpu *c, uint32_t pc);

/* ---- native direct libgpu replacement (runtime/libgpu_direct.c; bypasses GPU/DMA2/DMA6) ------- */
void psx_libgpu_direct_reset_graph(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr);
void psx_libgpu_direct_init_guest_env(uint32_t env_addr);
void psx_libgpu_direct_set_debug(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_draw_sync_cb(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_set_disp_mask(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_draw_sync(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_clear_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_load_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_store_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_move_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_clear_otag_r(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_draw_prim(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_draw_otag(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_put_draw_env(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_put_disp_env(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_get_draw_env(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_get_disp_env(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_set_video_mode(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_get_video_mode(psx_cpu *c, uint32_t pc);

/* ---- native direct libpress replacement (runtime/libpress.c; bypasses MDEC/DMA0/DMA1) --------- */
void psx_libpress_dec_dct_reset(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_set_iq(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_in(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_out(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_in_sync(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_out_sync(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_in_callback(psx_cpu *c, uint32_t pc);
void psx_libpress_dec_dct_out_callback(psx_cpu *c, uint32_t pc);

/* ---- native direct libspu replacement (runtime/libspu.c; bypasses SPU MMIO & DMA4) ------------ */
void psx_libspu_init(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr);
void psx_libspu_set_transfer_mode(psx_cpu *c, uint32_t pc);
void psx_libspu_set_transfer_start_addr(psx_cpu *c, uint32_t pc);
void psx_libspu_write(psx_cpu *c, uint32_t pc);
void psx_libspu_read(psx_cpu *c, uint32_t pc);
void psx_libspu_is_transfer_completed(psx_cpu *c, uint32_t pc);
void psx_libspu_set_transfer_callback(psx_cpu *c, uint32_t pc);
void psx_libspu_set_reverb(psx_cpu *c, uint32_t pc);
void psx_libspu_set_reverb_mode_param(psx_cpu *c, uint32_t pc);
void psx_libspu_set_reverb_depth(psx_cpu *c, uint32_t pc);
void psx_libspu_clear_reverb_work_area(psx_cpu *c, uint32_t pc);
void psx_libspu_set_reverb_voice(psx_cpu *c, uint32_t pc);
void psx_libspu_set_noise_voice(psx_cpu *c, uint32_t pc);
void psx_libspu_set_pitch_mod_voice(psx_cpu *c, uint32_t pc);
void psx_libspu_set_key(psx_cpu *c, uint32_t pc);
void psx_libspu_set_key_on_with_attr(psx_cpu *c, uint32_t pc);
void psx_libspu_get_all_keys_status(psx_cpu *c, uint32_t pc);
void psx_libspu_set_voice_attr(psx_cpu *c, uint32_t pc);
void psx_libspu_set_common_attr(psx_cpu *c, uint32_t pc);

/* At every backward branch: run what is due (device events, interrupts, the wait detectors). */
#define PSX_LOOP(c, pc) do { if (PSX_UNLIKELY((c)->cycles >= psx_next_event)) psx_events((c), (pc)); } while (0)

#ifdef __cplusplus
}
#endif
#endif
