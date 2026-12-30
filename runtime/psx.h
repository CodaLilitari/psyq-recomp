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

enum { PSX_RAM_SIZE = 0x200000, PSX_RAM_MAX_SIZE = 0x400000, PSX_SCRATCH_SIZE = 0x400, PSX_KERNEL_END = 0x10000 };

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

/* Which function begins at or below a place in the program itself: `name` is NULL for a recompiled one. A port's port_glue.c
 * makes those known that are in C. */
typedef struct psx_code { const void *start; uint32_t address; const char *name; } psx_code;
psx_code psx_code_at(const void *place);
void psx_code_known(const psx_code *known, unsigned count);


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

extern uint8_t psx_ram[PSX_RAM_MAX_SIZE];
extern uint8_t psx_scratchpad[PSX_SCRATCH_SIZE];   /* the data cache as memory, at 1F800000h */
extern uint32_t psx_ram_mask;       /* 0x1FFFFFu default (2 MB mirror); 0x3FFFFFu in 4 MB mode */
extern int psx_cache_isolated;      /* SR.IsC: stores go to the cache, not to memory */
extern uint64_t psx_next_event;     /* virtual time of the next device event or runtime check */
void psx_memory_set_ram_4mb(int enabled);
int psx_memory_ram_4mb(void);
static inline uint32_t psx_ram_size(void) { return psx_ram_mask + 1u; }

/* Slow paths and services (runtime). */
uint32_t psx_read_slow(psx_cpu *c, uint32_t address, int size, uint32_t pc);
void psx_write_slow(psx_cpu *c, uint32_t address, uint32_t value, int size, uint32_t pc);
void psx_call(psx_cpu *c, uint32_t target, uint32_t pc);           /* jalr, jr to a register, external */
void psx_syscall(psx_cpu *c, uint32_t pc);
PSX_NORETURN void psx_break(psx_cpu *c, uint32_t pc, uint32_t code);
void psx_overflow(psx_cpu *c, uint32_t pc);   /* returns, for the sum to wrap, only if psx_overflow_wraps */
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

/* A build that watches the program (tools/port/spy.h) hears of every access to RAM before it happens, and of every basic
 * block. In all others these are nothing. */
#ifdef PSX_SPY
extern int psx_spying;
extern uint8_t psx_blocks_seen[];
void psx_spy_read(uint32_t address, uint32_t offset, int size, uint32_t pc);
void psx_spy_write(psx_cpu *c, uint32_t address, uint32_t offset, int size);
void psx_spy_block(uint32_t address);
#define PSX_SAW_READ(address, offset, size, pc) \
    do { if (PSX_UNLIKELY(psx_spying)) psx_spy_read((address), (offset), (size), (pc)); } while (0)
#define PSX_SAW_WRITE(c, address, offset, size) do { if (PSX_UNLIKELY(psx_spying)) psx_spy_write((c), (address), (offset), (size)); } while (0)
#define PSX_BLOCK(address) do { if (PSX_UNLIKELY(psx_spying)) psx_spy_block(address); } while (0)
#else
#define PSX_SAW_READ(address, offset, size, pc) ((void)0)
#define PSX_SAW_WRITE(c, address, offset, size) ((void)0)
#define PSX_BLOCK(address) ((void)0)
#endif

/* RAM: 2 MB (or 4 MB when --ram-4mb is active) mirrored through the first 8 MB of KUSEG, KSEG0 and KSEG1.
 * The kernel's first 64 KB, misaligned accesses and everything outside RAM take the slow path. */
static inline uint32_t psx_ram_offset(uint32_t address, uint32_t align_mask) {
    uint32_t physical = address & 0x1FFFFFFFu;
    if (physical >= 0x00800000u || (address & align_mask)) return UINT32_MAX;
    uint32_t offset = physical & psx_ram_mask;
    return offset >= PSX_KERNEL_END ? offset : UINT32_MAX;
}

static inline uint32_t psx_lw(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 3);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 4, pc);
    PSX_SAW_READ(a, o, 4, pc);
    uint32_t v; memcpy(&v, psx_ram + o, 4); return v;
}
static inline uint32_t psx_lhu(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 1);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 2, pc) & 0xFFFFu;
    PSX_SAW_READ(a, o, 2, pc);
    uint16_t v; memcpy(&v, psx_ram + o, 2); return v;
}
static inline uint32_t psx_lh(psx_cpu *c, uint32_t a, uint32_t pc) { return (uint32_t)(int32_t)(int16_t)psx_lhu(c, a, pc); }
static inline uint32_t psx_lbu(psx_cpu *c, uint32_t a, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 0);
    if (PSX_UNLIKELY(o == UINT32_MAX)) return psx_read_slow(c, a, 1, pc) & 0xFFu;
    PSX_SAW_READ(a, o, 1, pc);
    return psx_ram[o];
}
static inline uint32_t psx_lb(psx_cpu *c, uint32_t a, uint32_t pc) { return (uint32_t)(int32_t)(int8_t)psx_lbu(c, a, pc); }

static inline void psx_sw(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 3);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v, 4, pc); return; }
    PSX_SAW_WRITE(c, a, o, 4);
    memcpy(psx_ram + o, &v, 4);
}
static inline void psx_sh(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 1);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v & 0xFFFFu, 2, pc); return; }
    PSX_SAW_WRITE(c, a, o, 2);
    uint16_t h = (uint16_t)v; memcpy(psx_ram + o, &h, 2);
}
static inline void psx_sb(psx_cpu *c, uint32_t a, uint32_t v, uint32_t pc) {
    uint32_t o = psx_ram_offset(a, 0);
    if (PSX_UNLIKELY(o == UINT32_MAX || psx_cache_isolated)) { psx_write_slow(c, a, v & 0xFFu, 1, pc); return; }
    PSX_SAW_WRITE(c, a, o, 1);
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

/* ---- native library replacements ---------------------------------------------------------------
 * Each takes its arguments as the game passed them (a0..a3 and the stack), works on guest addresses
 * and leaves its answer in v0. A game's project overrides its library entry points with these. The
 * libraries' state is kept in the runtime, not in the game's memory. AGENTS.md has the rules for how
 * a replacement is written. */

/* ---- libetc: callbacks and VSync (runtime/libetc.c; no interrupt, DMA, timer or GPU registers) ---- */
void psx_libetc_reset_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_stop_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_restart_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_check_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_interrupt_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_dma_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_vsync_callback(psx_cpu *c, uint32_t pc);
void psx_libetc_vsync_callbacks(psx_cpu *c, uint32_t pc);
void psx_libetc_get_intr_mask(psx_cpu *c, uint32_t pc);
void psx_libetc_set_intr_mask(psx_cpu *c, uint32_t pc);
void psx_libetc_vsync(psx_cpu *c, uint32_t pc);

/* ---- libapi: the root counters (runtime/libapi.c; no timer or interrupt registers) ------------- */
void psx_libapi_set_rcnt(psx_cpu *c, uint32_t pc);
void psx_libapi_get_rcnt(psx_cpu *c, uint32_t pc);
void psx_libapi_start_rcnt(psx_cpu *c, uint32_t pc);
void psx_libapi_stop_rcnt(psx_cpu *c, uint32_t pc);
void psx_libapi_reset_rcnt(psx_cpu *c, uint32_t pc);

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
void psx_libcd_direct_init(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr);   /* ResetCallback, or 0 */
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
void psx_libgpu_direct_clear_image2(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_load_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_store_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_move_image(psx_cpu *c, uint32_t pc);
void psx_libgpu_direct_clear_otag(psx_cpu *c, uint32_t pc);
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

/* At every backward branch: run what is due (device events, interrupts, the wait detectors). In a build whose code costs no
 * time (psxrecomp.py --free) only native functions let time go by, so that it goes by the same way with a port's C in
 * place. A loop that waits there for an interrupt without calling one shows by going on and on. */
#ifdef PSX_FREE
enum { PSX_IDLE_LOOPS = 2000000 };
extern uint32_t psx_idle_loops;                                 /* since the last native function */
void psx_idle(psx_cpu *c, uint32_t pc);                         /* lets time go on to the next event */
#define PSX_LOOP(c, pc) do { if (PSX_UNLIKELY(++psx_idle_loops >= PSX_IDLE_LOOPS)) psx_idle((c), (pc)); } while (0)
#else
#define PSX_LOOP(c, pc) do { if (PSX_UNLIKELY((c)->cycles >= psx_next_event)) psx_events((c), (pc)); } while (0)
#endif

#ifdef __cplusplus
}
#endif
#endif
