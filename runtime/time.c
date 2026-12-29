/* psyq-recomp runtime: the virtual clock, the event scheduler and the wait detectors.
 *
 * Recompiled code adds each basic block's estimated cycles to c->cycles as it runs, and checks
 * psx_next_event at every backward branch and on every slow-path memory access. Device events
 * (vblank, timers, the CD controller) are scheduled in those cycles, so runs are deterministic.
 */
#include <string.h>

#include "devices.h"

uint64_t psx_next_event;
uint64_t psx_frames, psx_frame_budget, psx_loop_budget;
void (*psx_frame_hook)(uint64_t frame);
void (*psx_game_frame_hook)(psx_cpu *c, uint64_t frame);
static uint64_t at[PSX_EVENT_COUNT];

/* ---- --option NAME=VALUE: settings of the game's own ------------------------------------------- */
enum { NOT_ASKED, FOR_THE_GAME, FOR_THE_PICTURE };
static struct { const char *text; int asked; } options[16];

int psx_game_option_set(const char *text) {
    const char *equals = strchr(text, '=');
    if (!equals || equals == text) return 0;
    for (unsigned i = 0; i < sizeof options / sizeof options[0]; i++)
        if (!options[i].text) { options[i].text = text; return 1; }
    return 0;
}

static const char *option_value(const char *name, int asked) {
    size_t length = strlen(name);
    const char *value = NULL;                          /* the last one given counts */
    for (unsigned i = 0; i < sizeof options / sizeof options[0] && options[i].text; i++) {
        if (strncmp(options[i].text, name, length) || options[i].text[length] != '=') continue;
        options[i].asked = asked;
        value = options[i].text + length + 1;
    }
    return value;
}

const char *psx_game_option(const char *name) { return option_value(name, FOR_THE_GAME); }
const char *psx_picture_option(const char *name) { return option_value(name, FOR_THE_PICTURE); }
void psx_game_option_reject(const char *name) { option_value(name, NOT_ASKED); }

const char *psx_game_option_unknown(void) {
    for (unsigned i = 0; i < sizeof options / sizeof options[0] && options[i].text; i++)
        if (options[i].asked == NOT_ASKED) return options[i].text;
    return NULL;
}

const char *psx_game_option_in_game(void) {
    for (unsigned i = 0; i < sizeof options / sizeof options[0] && options[i].text; i++)
        if (options[i].asked != FOR_THE_PICTURE) return options[i].text;
    return NULL;
}

void psx_game_option_report(FILE *out) {
    for (unsigned i = 0; i < sizeof options / sizeof options[0] && options[i].text; i++)
        fprintf(out, "option: %s\n", options[i].text);
}

/* ---- host mouse state (fed on guest thread from play.c on_frame or tests) ---------------------- */
int psx_mouse_game_handled;
static int mouse_enabled;
static float mouse_sens = 1.0f;
static int mouse_invert_y;
static psx_mouse_delta mouse_accum;

void psx_mouse_set_config(int enabled, float sens, int invert_y) {
    mouse_enabled = enabled ? 1 : 0;
    mouse_sens = sens > 0.01f ? sens : 1.0f;
    mouse_invert_y = invert_y ? 1 : 0;
}

int psx_mouse_is_enabled(void) { return mouse_enabled; }
float psx_mouse_sensitivity(void) { return mouse_sens; }
int psx_mouse_invert_y(void) { return mouse_invert_y; }

void psx_mouse_push(float dx, float dy, float wheel_y, uint32_t buttons, int captured) {
    mouse_accum.dx += dx;
    mouse_accum.dy += dy;
    mouse_accum.wheel_y += wheel_y;
    mouse_accum.buttons = buttons;
    mouse_accum.captured = captured;
}

void psx_mouse_consume(psx_mouse_delta *out) {
    if (out) *out = mouse_accum;
    mouse_accum.dx = 0.0f;
    mouse_accum.dy = 0.0f;
    mouse_accum.wheel_y = 0.0f;
}

void psx_mouse_reset_deltas(void) {
    memset(&mouse_accum, 0, sizeof mouse_accum);
}

enum { CHECK_QUANTUM = 1 << 22 };   /* about 4.2 million cycles, an eighth of a second */

static void recompute(void) {
    uint64_t next = UINT64_MAX;
    for (int i = 0; i < PSX_EVENT_COUNT; i++)
        if (at[i] < next) next = at[i];
    psx_next_event = next;
}

void psx_schedule(psx_event_id id, uint64_t when) {
    at[id] = when;
    recompute();
}

uint64_t psx_scheduled(psx_event_id id) { return at[id]; }

void psx_events_reset(void) {
    for (int i = 0; i < PSX_EVENT_COUNT; i++) at[i] = UINT64_MAX;
    at[PSX_EVENT_CHECK] = CHECK_QUANTUM;
    psx_frames = 0;
    recompute();
}

/* ---- waits without I/O ----------------------------------------------------------------------- */
extern uint64_t psx_progress_generation(void);
static uint64_t checked_generation;
static unsigned quiet_checks;
int psx_quiet_allowed;

static void check(psx_cpu *c, uint32_t pc) {
    if (psx_loop_budget && c->cycles >= psx_loop_budget)
        psx_stop(PSX_STOP_BUDGET, pc, "%llu cycles run", (unsigned long long)c->cycles);
    uint64_t generation = psx_progress_generation();
    if (generation != checked_generation) {
        checked_generation = generation;
        quiet_checks = 0;
        return;
    }
    if (!psx_quiet_allowed && ++quiet_checks >= 8) {
        quiet_checks = 0;
        psx_stop(PSX_STOP_SPIN, pc, "about %u million cycles (%u frames) with nothing new: no new I/O access, BIOS "
                 "call, interrupt or COP0 change (last check in function %08x; a long computation, or a game "
                 "idling until input, would look the same)", 8u * CHECK_QUANTUM / 1000000u,
                 8u * CHECK_QUANTUM / PSX_CYCLES_PER_FRAME, psx_function_owner(pc));
    }
}

/* For native replacements: what recompiled code reaches by burning block cycles until an
 * event lands. Hop the clock to the next scheduled event (or one check quantum, when the
 * only thing scheduled is the check itself far ahead), then run what is due. */
void psx_wait_event(psx_cpu *c, uint32_t pc) {
    if (psx_next_event == UINT64_MAX)
        c->cycles += CHECK_QUANTUM;
    else if (psx_next_event > c->cycles)
        c->cycles = psx_next_event;
    psx_events(c, pc);
}

void psx_events(psx_cpu *c, uint32_t pc) {
    c->pc = pc;
    for (;;) {
        int due = -1;
        uint64_t when = UINT64_MAX;
        for (int i = 0; i < PSX_EVENT_COUNT; i++)
            if (at[i] <= c->cycles && at[i] < when) { due = i; when = at[i]; }
        if (due < 0) break;
        at[due] = UINT64_MAX;
        switch ((psx_event_id)due) {
        case PSX_EVENT_VBLANK:
            psx_gpu_vblank_event(c, when);
            psx_timers_vblank(c, when);
            if (psx_frame_hook) psx_frame_hook(psx_frames);
            if (psx_game_frame_hook) psx_game_frame_hook(c, psx_frames);
            psx_libpad_vblank();
            if (psx_frame_budget && psx_frames >= psx_frame_budget)
                psx_stop(PSX_STOP_BUDGET, pc, "%llu frames run", (unsigned long long)psx_frames);
            break;
        case PSX_EVENT_TIMER0: psx_timers_event(c, 0, when); break;
        case PSX_EVENT_TIMER1: psx_timers_event(c, 1, when); break;
        case PSX_EVENT_TIMER2: psx_timers_event(c, 2, when); break;
        case PSX_EVENT_CDROM: psx_cdrom_event(c, when); break;
        case PSX_EVENT_SIO0: psx_sio0_event(c, when); break;
        case PSX_EVENT_SPU: psx_spu_event(c, when); break;
        case PSX_EVENT_LIBCD: psx_libcd_direct_event(c, when); break;
        case PSX_EVENT_CHECK:
            at[PSX_EVENT_CHECK] = c->cycles + CHECK_QUANTUM;
            check(c, pc);
            break;
        case PSX_EVENT_COUNT: break;
        }
    }
    recompute();
    psx_irq_check(c, pc);
}
