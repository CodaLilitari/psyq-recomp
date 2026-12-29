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
 * HARNESS_OVERFLOW_WRAPS sets psx_overflow_wraps, as a game's psx_game_init can.
 */
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "presentation.h"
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

/* ---- native libetc and libapi test wrappers ------------------------------------------------------ */
void harness_etc_reset_callback(psx_cpu *c) { psx_libetc_reset_callback(c, 0); }
void harness_etc_stop_callback(psx_cpu *c) { psx_libetc_stop_callback(c, 0); }
void harness_etc_restart_callback(psx_cpu *c) { psx_libetc_restart_callback(c, 0); }
void harness_etc_check_callback(psx_cpu *c) { psx_libetc_check_callback(c, 0); }
void harness_etc_interrupt_callback(psx_cpu *c) { psx_libetc_interrupt_callback(c, 0); }
void harness_etc_dma_callback(psx_cpu *c) { psx_libetc_dma_callback(c, 0); }
void harness_etc_vsync_callback(psx_cpu *c) { psx_libetc_vsync_callback(c, 0); }
void harness_etc_vsync_callbacks(psx_cpu *c) { psx_libetc_vsync_callbacks(c, 0); }
void harness_etc_get_intr_mask(psx_cpu *c) { psx_libetc_get_intr_mask(c, 0); }
void harness_etc_set_intr_mask(psx_cpu *c) { psx_libetc_set_intr_mask(c, 0); }
void harness_etc_vsync(psx_cpu *c) { psx_libetc_vsync(c, 0); }
void harness_api_set_rcnt(psx_cpu *c) { psx_libapi_set_rcnt(c, 0); }
void harness_api_get_rcnt(psx_cpu *c) { psx_libapi_get_rcnt(c, 0); }
void harness_api_start_rcnt(psx_cpu *c) { psx_libapi_start_rcnt(c, 0); }
void harness_api_stop_rcnt(psx_cpu *c) { psx_libapi_stop_rcnt(c, 0); }
void harness_api_reset_rcnt(psx_cpu *c) { psx_libapi_reset_rcnt(c, 0); }
void harness_start_otc(psx_cpu *c) {      /* DMA6 clears an ordering table: (last entry, count) */
    psx_dma_write(c, 0x1F8010F0u, psx_dma_read(c, 0x1F8010F0u, 4) | 0x08000000u, 4);
    psx_dma_write(c, 0x1F8010E0u, c->r[4] & 0x1FFFFFu, 4);
    psx_dma_write(c, 0x1F8010E4u, c->r[5], 4);
    psx_dma_write(c, 0x1F8010E8u, 0x11000002u, 4);
}
void harness_frames(psx_cpu *c) { c->r[2] = (uint32_t)psx_frames; }
/* A hook: count at a0 + 4 how often the function was entered. */
void harness_hook(psx_cpu *c) { psx_sw(c, c->r[4] + 4, psx_lw(c, c->r[4] + 4, 0) + 1, 0); }
void harness_timer_mode(psx_cpu *c) { c->r[2] = psx_timers_read(c, 0x1F801104u + 0x10u * c->r[4], 4) & 0x3FFu; }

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
void harness_cd_direct_init(psx_cpu *c) { psx_libcd_direct_init(c, 0, 0); }
void harness_cd_direct_int_to_pos(psx_cpu *c) { psx_libcd_direct_int_to_pos(c, 0); }
void harness_cd_direct_pos_to_int(psx_cpu *c) { psx_libcd_direct_pos_to_int(c, 0); }
void harness_cd_direct_mix(psx_cpu *c) { psx_libcd_direct_mix(c, 0); }
void harness_cd_direct_sync_cb(psx_cpu *c) { psx_libcd_direct_sync_callback(c, 0); }
void harness_cd_direct_data_cb(psx_cpu *c) { psx_libcd_direct_data_callback(c, 0); }
void harness_cd_direct_control(psx_cpu *c) { psx_libcd_direct_control(c, 0); }
void harness_cd_direct_control_f(psx_cpu *c) { psx_libcd_direct_control_f(c, 0); }
void harness_cd_direct_sync_callback(psx_cpu *c) { psx_libcd_direct_sync_callback(c, 0); }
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
void harness_cd_direct_st_clear_ring(psx_cpu *c) { psx_libcd_direct_st_clear_ring(c, 0); }
void harness_cd_direct_st_set_mask(psx_cpu *c) { psx_libcd_direct_st_set_mask(c, 0); }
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
void harness_gpu_direct_draw_sync_cb(psx_cpu *c) { psx_libgpu_direct_draw_sync_cb(c, 0); }
void harness_gpu_direct_clear_image2(psx_cpu *c) { psx_libgpu_direct_clear_image2(c, 0); }
void harness_gpu_direct_get_disp_env(psx_cpu *c) { psx_libgpu_direct_get_disp_env(c, 0); }
void harness_gpu_display_control(psx_cpu *c) { c->r[2] = psx_gpu_display_control(c->r[4]); }
void harness_gpu_peek(psx_cpu *c) { c->r[2] = psx_gpu_peek_vram(c->r[4], c->r[5]); }
void harness_gpu_draw_mode(psx_cpu *c) { c->r[2] = psx_gpu_stat(c->cycles) & 0x1FFFu; }
void harness_spu_register(psx_cpu *c) { c->r[2] = psx_spu_direct_read_reg(c->r[4]); }
void harness_gpu_direct_load_image(psx_cpu *c) { psx_libgpu_direct_load_image(c, 0); }
void harness_gpu_direct_store_image(psx_cpu *c) { psx_libgpu_direct_store_image(c, 0); }
void harness_gpu_direct_move_image(psx_cpu *c) { psx_libgpu_direct_move_image(c, 0); }
void harness_gpu_direct_clear_otag(psx_cpu *c) { psx_libgpu_direct_clear_otag(c, 0); }
void harness_gpu_direct_clear_otag_r(psx_cpu *c) { psx_libgpu_direct_clear_otag_r(c, 0); }
void harness_gpu_direct_draw_otag(psx_cpu *c) { psx_libgpu_direct_draw_otag(c, 0); }
void harness_gpu_direct_put_draw_env(psx_cpu *c) { psx_libgpu_direct_put_draw_env(c, 0); }
void harness_gpu_direct_put_disp_env(psx_cpu *c) { psx_libgpu_direct_put_disp_env(c, 0); }

/* ---- sounds of the port's own: samples in guest memory, a0 address, a1 frames, a2 channels, a3 rate -- */
static int own_handles[4], own_made;
void harness_own_sound(psx_cpu *c) {
    static int16_t kept[4][4096];
    int16_t *to = kept[own_made & 3];
    psx_guest_read(c->r[4], to, c->r[5] * c->r[6] * 2u);
    own_handles[own_made & 3] = psx_sound_play(to, c->r[5], c->r[6], c->r[7], 0x3FFF, 0x2000, psx_lw(c, c->r[29] + 16, 0) != 0);
    c->r[2] = (uint32_t)(own_handles[own_made & 3] != 0);
    own_made++;
}
void harness_own_sound_playing(psx_cpu *c) { c->r[2] = (uint32_t)psx_sound_playing(own_handles[c->r[4] & 3]); }
void harness_own_sound_stop(psx_cpu *c) { psx_sound_stop(own_handles[c->r[4] & 3]); c->r[2] = 0; }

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
void harness_projection_unwidened(psx_cpu *c) { psx_projection_unwidened = (int)c->r[4]; }
void harness_gte_rtps_count(psx_cpu *c) {
    c->r[2] = (uint32_t)psx_gte_rtps_count();
}
static psx_projection observed;
static unsigned observed_count;
static void observe_projection(const psx_projection *p) {
    observed = *p;
    ++observed_count;
}
void harness_projection(psx_cpu *c) {
    uint32_t dst = c->r[4];
    if (!dst) {
        observed_count = 0;
        psx_projection_hook = observe_projection;
        return;
    }
    psx_projection_hook = NULL;
    psx_sw(c, dst, observed_count, 0);
    psx_sw(c, dst + 4, (uint32_t)observed.local[0], 0);
    psx_sw(c, dst + 8, (uint32_t)observed.camera[2], 0);
    psx_sw(c, dst + 12, (uint32_t)observed.screen_x, 0);
    psx_sw(c, dst + 16, (uint32_t)observed.lens_x, 0);
    psx_sw(c, dst + 20, (uint32_t)observed.lens_y, 0);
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
static void fail_setup(psx_cpu *c) {
    (void)c;
    psx_stop(PSX_STOP_ERROR, 0, "test board is missing");
}

static void ready_setup(psx_cpu *c) {
    c->r[4] = 40;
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
    if (getenv("HARNESS_OVERFLOW_WRAPS")) psx_overflow_wraps = 1;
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
        if (getenv("HARNESS_TRY_INIT")) {
            if (psx_try_init(c, fail_setup) == 0 || psx_try_init(c, ready_setup) != 0) return 3;
        }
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
    if (getenv("HARNESS_VERBOSE")) psx_overflow_report(stderr);
    return 0;
}
