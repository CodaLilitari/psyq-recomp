/* psyq-recomp runtime: play a recompiled PS-X EXE in a window (SDL3).
 *
 *     play GAME.EXE [--disc GAME.BIN] [--input FILE] [--trace FILE] [--trace-reads] [--report FILE]
 *                   [--frame FILE.ppm] [--frame-window WxH] [--stack ADDR] [--waits N] [--frames N] [--budget CYCLES]
 *                   [--scale N] [--fullscreen] [--no-focus] [--title TEXT] [--mute] [--volume PERCENT] [--unthrottled]
 *                   [--card FILE.mcd] [--card2 FILE.mcd]
 *
 * The guest runs on its own thread (the same load and start as headless.c); the SDL thread owns the
 * window and the pad. Each vblank the guest thread snapshots the display area for the window, takes
 * the pad state, and paces itself to the model's frame length, so a run stays deterministic in
 * virtual time just as headless runs are: --frames with --frame (and SDL's dummy drivers) gives a
 * frame byte-identical to headless's. With --frame-window it is the picture a window of that size shows,
 * bars included (hardware renderer). The SPU mix goes to an SDL audio stream through
 * psx_spu_sink unless --mute, which leaves the sound device alone; --volume 0 opens it and stays silent.
 * The report names the graphics card and the sound device, and says how long the frames took on this computer.
 * Closing the window ends the process, guest thread and all.
 *
 * Keyboard: arrows are the D-pad; Z Cross, X Circle, A Square, S Triangle, Q/E L1/R1, 1/3 L2/R2,
 * C/V L3/R3, right Shift Select, Enter Start. F11 fullscreen, Escape releases the mouse then quits.
 * --p2 adds a second keyboard layout and controller. --gamepad-port 2 puts the first pad on P2.
 * --stick-dpad also drives digital directions with the left stick. --input and --input2 replace
 * the corresponding port with a script in headless.c's format. Online, the local user always
 * plays with their primary controls and the session assigns the remote port.
 * --poke FRAME:ADDRESS=VALUE writes a word of main RAM at that frame, as a script's poke line does.
 * --option NAME=VALUE is for the game's own native code; what there is depends on the game. Online, only options
 * that change nothing but the picture are allowed.
 * The window takes up to three quarters of the screen in whole steps of 320x240, and at least three
 * of them; --scale N sets the step. --fullscreen starts without a window. --title names it.
 * --no-focus shows a window that never takes the keyboard, for a scripted run beside other work.
 * --agent and --agent-stdio control a paused offline player. See docs/agent.md for wire formats.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>          /* SDL_SetMainReady, with our own main() kept */
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "audio_pack.h"
#include "devices.h"
#include "gpu_hw.h"
#include "net.h"
#include "runner.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];      /* recomp_overlays.c, written by psxrecomp.py */
extern const unsigned recomp_overlay_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

/* ---- --input / --input2: what the run is given, by frame (runner.h) ------------------------------- */
static input_script script, script2;

/* ---- --mouse-script: scripted mouse deltas by frame (for deterministic aiming tests) ----------- */
typedef struct mouse_step { uint64_t first, frames; float dx, dy, wheel; } mouse_step;
static mouse_step mscript[256];
static unsigned mscript_count;

static int load_mouse_script(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[256];
    unsigned line_no = 0;
    while (fgets(line, sizeof line, f)) {
        line_no++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        unsigned long long first = 0, frames = 1;
        float dx = 0.0f, dy = 0.0f, wheel = 0.0f;
        int got = sscanf(line, "%llu %f %f %f %llu", &first, &dx, &dy, &wheel, &frames);
        if (got <= 0) continue;
        if (got < 3 || mscript_count == sizeof mscript / sizeof mscript[0]) {
            fprintf(stderr, "%s:%u: expected FRAME DX DY [WHEEL [FRAMES]]\n", path, line_no);
            fclose(f);
            return 1;
        }
        mouse_step *s = &mscript[mscript_count++];
        s->first = first;
        s->frames = got >= 5 ? frames : 1u;
        s->dx = dx;
        s->dy = dy;
        s->wheel = got >= 4 ? wheel : 0.0f;
    }
    fclose(f);
    return 0;
}

static void apply_mouse_script(uint64_t frame) {
    float dx = 0.0f, dy = 0.0f, wh = 0.0f;
    for (unsigned i = 0; i < mscript_count; i++) {
        if (frame >= mscript[i].first && frame < mscript[i].first + mscript[i].frames) {
            dx += mscript[i].dx;
            dy += mscript[i].dy;
            wh += mscript[i].wheel;
        }
    }
    psx_mouse_push(dx, dy, wh, 0u, 1);
}

/* ---- shared between the guest thread and the SDL thread ------------------------------------------------ */
static SDL_Mutex *lock;
static uint32_t framebuf[1024 * 512], scratch[1024 * 512];
static uint32_t fb_w, fb_h;
static float fb_shape;                /* width / height on a television */
static int fb_new;
static float mouse_raw_dx, mouse_raw_dy, mouse_raw_wheel;
static uint32_t mouse_raw_buttons;
static int mouse_captured;
static int kb_wasd;
/* Publish both ports together. A vblank must not mix buttons and axes from different polls. */
static psx_net_pad live_pads[2];
static uint16_t pending_keys[2];
static int stick_dpad, first_pad_slot, local_p2;
static uint8_t live_motors[2][2];                       /* of each port, as psx_libpad_motors has them */
static SDL_AtomicInt guest_done;
static SDL_AtomicInt want_quit;
static SDL_AudioStream *audio;
static char audio_error[160];                    /* why there is none */
static psx_gpu_hw_ctx *gpu_hw;
static psx_cpu guest_cpu;
static psx_stop_kind guest_stop = PSX_STOP_NONE;
static int scripted, scripted2, muted, unthrottled, p2_connect;
static const uint64_t frame_ns = (uint64_t)PSX_CYCLES_PER_FRAME * 1000000000ull / 33868800u;
static uint64_t pace_epoch;                      /* SDL ticks (ns) at frame 0 */
/* What the frames took on this computer, for the report. Guest thread only. */
static struct { uint64_t start, end, frames, from, longest, longest_at, late; } wall;
static const char *arg_exe, *arg_disc, *arg_input, *arg_input2, *arg_mscript, *arg_trace, *arg_vram_in, *arg_vram_out;
static const char *arg_cards[2];
static const char *arg_title = "psyq-recomp play";
static const char *arg_net_host, *arg_net_join, *arg_net_relay, *arg_net_log;
static uint32_t arg_net_room = 1999;
static int arg_net_relay_host;
static unsigned arg_net_delay = 2;
static uint32_t arg_stack;
static psx_net *net_session;
static FILE *net_log_file;
static char net_status_copy[160];

static void copy_net_status(const char *s) {
    if (!lock) return;
    SDL_LockMutex(lock);
    snprintf(net_status_copy, sizeof net_status_copy, "%s", s ? s : "");
    SDL_UnlockMutex(lock);
}

static int parse_host_arg(const char *spec, char *addr_out, size_t addr_cap, unsigned short *port_out) {
    const char *colon = strrchr(spec, ':');
    const char *port_s = colon ? colon + 1 : spec;
    char *end = NULL;
    unsigned long p = strtoul(port_s, &end, 10);
    if (!*port_s || *end || p > 65535) return 0;
    *port_out = (unsigned short)p;
    if (colon) {
        size_t len = (size_t)(colon - spec);
        if (!len || len >= addr_cap) return 0;
        memcpy(addr_out, spec, len);
        addr_out[len] = 0;
    } else {
        addr_out[0] = 0;
    }
    return 1;
}

static void on_audio(const int16_t *stereo, unsigned pairs) {
    if (!audio) return;
    if (SDL_GetAudioStreamQueued(audio) > 44100 / 2 * 4) SDL_ClearAudioStream(audio);   /* a stall, not a queue */
    SDL_PutAudioStreamData(audio, stereo, (int)(pairs * 4));
}

/* A frame has gone to the renderer. What it took leaves out the wait for its turn. */
static void time_frame(uint64_t frame) {
    wall.end = SDL_GetTicksNS();
    if (!wall.from) {
        wall.start = wall.end;
        return;
    }
    uint64_t took = wall.end - wall.from;
    wall.frames++;
    if (took > frame_ns) wall.late++;
    if (took > wall.longest) {
        wall.longest = took;
        wall.longest_at = frame;
    }
}

static void wait_for_turn(uint64_t frame) {
    uint64_t now = SDL_GetTicksNS();
    if (!pace_epoch) pace_epoch = now;
    if (net_session && psx_net_ahead(net_session, frame) > 0.5) pace_epoch += 2500000ull; /* gentle time-sync */
    uint64_t target = pace_epoch + (frame + 1) * frame_ns;
    if (target > now) SDL_DelayPrecise(target - now);
    else if (now - target > 250000000u) pace_epoch = now - frame * frame_ns;   /* too far behind: resync */
}

static void on_frame(uint64_t frame) {
    psx_net_pad input[2];
    script_pokes(&script, frame);
    script_pokes(&script2, frame);
    SDL_LockMutex(lock);
    for (int port = 0; port < 2; port++) {
        input[port] = live_pads[port];
        input[port].buttons |= pending_keys[port];
        pending_keys[port] = 0;
    }
    SDL_UnlockMutex(lock);
    if (net_session) {
        if (frame % PSX_NET_CHECK_INTERVAL == 0) {
            uint64_t fp = psx_net_state_hash(&guest_cpu);
            psx_net_fingerprint(net_session, frame, fp);
            if (net_log_file) {
                fprintf(net_log_file, "%llu %016llx\n", (unsigned long long)frame, (unsigned long long)fp);
                fflush(net_log_file);
            }
            copy_net_status(psx_net_status(net_session));
        }
        psx_net_pad local = {0, {0x80, 0x80, 0x80, 0x80}};
        if (scripted) {
            local = script_pad(&script, frame + psx_net_delay(net_session), NULL);
        } else {
            local = input[0];
        }
        psx_net_local(net_session, frame + psx_net_delay(net_session), &local);
        psx_net_poll(net_session, 0);
        psx_net_pad pads[PSX_NET_PORTS];
        int stalled = 0;
        while (!psx_net_frame(net_session, frame, pads)) {
            if (!stalled) { psx_net_note_stall(net_session); stalled = 1; }
            if (SDL_GetAtomicInt(&want_quit) || !psx_net_poll(net_session, 2)) {
                copy_net_status(psx_net_status(net_session));
                psx_stop(PSX_STOP_EXIT, 0, "online session ended: %s", psx_net_status(net_session));
            }
        }
        psx_pad_buttons[0] = pads[0].buttons;
        memcpy(psx_pad_sticks, pads[0].sticks, 4);
        psx_pad_buttons[1] = pads[1].buttons;
        memcpy(psx_pad_sticks_p2, pads[1].sticks, 4);
    } else {
        if (scripted) script_port(&script, frame, 0);
        else {
            psx_pad_buttons[0] = input[0].buttons;
            memcpy(psx_pad_sticks, input[0].sticks, 4);
        }
        if (scripted2) script_port(&script2, frame, 1);
        else if (local_p2) {
            psx_pad_buttons[1] = input[1].buttons;
            memcpy(psx_pad_sticks_p2, input[1].sticks, 4);
        }
    }
    if (!net_session && mscript_count > 0) {
        apply_mouse_script(frame);
    } else if (!net_session && psx_mouse_is_enabled()) {
        SDL_LockMutex(lock);
        float dx = mouse_raw_dx, dy = mouse_raw_dy, wh = mouse_raw_wheel;
        uint32_t btns = mouse_raw_buttons;
        int cap = mouse_captured;
        mouse_raw_dx = mouse_raw_dy = mouse_raw_wheel = 0.0f;
        SDL_UnlockMutex(lock);
        psx_mouse_push(dx, dy, wh, btns, cap);
        /* Generic fallback for PSY-Q games without a dedicated aiming hook: map mouse to Right Stick */
        if (!psx_mouse_game_handled && !scripted && cap && (dx != 0.0f || dy != 0.0f)) {
            float sens = psx_mouse_sensitivity() * 4.0f;
            float rx = 128.0f + dx * sens;
            float ry = 128.0f + (psx_mouse_invert_y() ? -dy : dy) * sens;
            if (rx < 0.0f) rx = 0.0f; else if (rx > 255.0f) rx = 255.0f;
            if (ry < 0.0f) ry = 0.0f; else if (ry > 255.0f) ry = 255.0f;
            psx_pad_sticks[0] = (uint8_t)rx;
            psx_pad_sticks[1] = (uint8_t)ry;
        }
    }
    uint8_t motors[2][2];
    psx_libpad_motors(net_session ? (int)psx_net_port(net_session) : 0, motors[0]);
    psx_libpad_motors(1, motors[1]);
    SDL_LockMutex(lock);
    memcpy(live_motors, motors, sizeof motors);
    SDL_UnlockMutex(lock);
    if (gpu_hw) {
        psx_gpu_hw_submit_frame(gpu_hw);
    } else {
        uint32_t w, h;
        psx_gpu_hw_display_info area;
        psx_gpu_read_display(scratch, &w, &h);
        psx_gpu_get_display_info(&area);
        /* A game switches the display off while video memory holds no picture, as behind a movie. */
        if (area.disabled)
            for (uint32_t i = 0; i < w * h; i++) scratch[i] = 0xFF000000u;
        SDL_LockMutex(lock);
        memcpy(framebuf, scratch, (size_t)w * h * 4);
        fb_w = w;
        fb_h = h;
        fb_shape = psx_gpu_display_shape(&area);
        fb_new = 1;
        SDL_UnlockMutex(lock);
    }

    time_frame(frame);
    if (!unthrottled) wait_for_turn(frame);     /* verification runs go as fast as the host does */
    wall.from = SDL_GetTicksNS();
}

static int run_guest(void) {
    uint32_t h[10];
    if (load_runner_image(arg_exe, h)) return PSX_RUN_ERROR;
    uint32_t pc0 = h[0], gp0 = h[1], t_addr = h[2], t_size = h[3];
    uint32_t s_addr = h[8], s_size = h[9];
    int online_modes = (arg_net_host != NULL) + (arg_net_join != NULL) + (arg_net_relay != NULL);
    if (online_modes || p2_connect) psx_pad_connected[1] = 1;
    psx_devices_reset();
    if (arg_vram_in && transfer_vram(arg_vram_in, 0)) return PSX_RUN_ERROR;
    if (arg_disc && psx_cdrom_open(arg_disc)) {
        perror(arg_disc);
        return PSX_RUN_ERROR;
    }
    if (!online_modes) {
        for (unsigned slot = 0; slot < 2; slot++)
            if (arg_cards[slot] && psx_card_open(slot, arg_cards[slot])) return PSX_RUN_ERROR;
    }
    if (arg_trace) {
        psx_trace = fopen(arg_trace, "w");
        if (!psx_trace) { perror(arg_trace); return PSX_RUN_ERROR; }
    }
    psx_frame_hook = agent_output ? agent_frame : on_frame;
    if (!muted) psx_spu_sink = on_audio;

    psx_cpu *c = &guest_cpu;
    memset(c, 0, sizeof *c);
    uint32_t stack = arg_stack ? arg_stack : (s_addr ? s_addr + s_size : 0x801FFF00u);
    c->r[29] = stack;
    c->r[30] = stack;
    c->r[28] = gp0;
    c->cop0[COP0_SR] = 0x00000401u;
    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_bios_init(c);
    if (psx_try_init(c, psx_game_init)) return PSX_RUN_ERROR;
    if (unknown_game_option()) return PSX_RUN_USAGE;
    if (online_modes && psx_game_option_in_game()) {
        fprintf(stderr, "the option %s could put online players out of step\n", psx_game_option_in_game());
        return PSX_RUN_USAGE;
    }
    /* Board adapters select memory sizes and identify their ROM set during init. */
    if (online_modes) {
        uint64_t identity = psx_net_identity(recomp_functions, recomp_function_count,
                                             recomp_overlays, recomp_overlay_count, pc0);
        char net_err[256] = "";
        if (arg_net_host) {
            char bind_addr[256] = "";
            unsigned short port = PSX_NET_DEFAULT_PORT;
            if (!parse_host_arg(arg_net_host, bind_addr, sizeof bind_addr, &port)) {
                fprintf(stderr, "invalid --host %s\n", arg_net_host);
                return PSX_RUN_USAGE;
            }
            net_session = psx_net_host(bind_addr[0] ? bind_addr : NULL, port, 2, arg_net_delay, identity,
                                       net_err, sizeof net_err);
        } else if (arg_net_join) {
            net_session = psx_net_join(arg_net_join, identity, net_err, sizeof net_err);
        } else {
            net_session = psx_net_relay(arg_net_relay, arg_net_room, arg_net_relay_host, 2, arg_net_delay,
                                        identity, net_err, sizeof net_err);
        }
        if (!net_session) {
            fprintf(stderr, "netplay: %s\n", net_err);
            copy_net_status(net_err);
            return PSX_RUN_ERROR;
        }
        if (arg_net_log) {
            net_log_file = fopen(arg_net_log, "w");
            if (!net_log_file) {
                perror(arg_net_log);
                psx_net_close(net_session);
                net_session = NULL;
                return PSX_RUN_ERROR;
            }
        }
        copy_net_status(psx_net_status(net_session));
        fprintf(stderr, "netplay: %s\n", psx_net_status(net_session));
        while (!psx_net_ready(net_session) && !SDL_GetAtomicInt(&want_quit)) {
            if (!psx_net_poll(net_session, 10)) break;
        }
        copy_net_status(psx_net_status(net_session));
        if (!psx_net_ready(net_session)) {
            fprintf(stderr, "netplay: %s\n", psx_net_status(net_session));
            if (net_log_file) { fclose(net_log_file); net_log_file = NULL; }
            psx_net_close(net_session);
            net_session = NULL;
            return SDL_GetAtomicInt(&want_quit) ? 0 : PSX_RUN_ERROR;
        }
        fprintf(stderr, "netplay: connected (%s)\n", psx_net_status(net_session));
    }
    psx_trace_event(0, "start: %s entry %08x, text %08x+%x, gp %08x, sp %08x, SR %08x, %u functions, disc %s",
                    arg_exe, pc0, t_addr, t_size, gp0, stack, c->cop0[COP0_SR], recomp_function_count,
                    arg_disc ? arg_disc : "none");
    guest_stop = psx_run_from(c, pc0);
    if (net_session) {
        psx_net_drain(net_session, 450);
        copy_net_status(psx_net_status(net_session));
    }
    return 0;
}

static int SDLCALL guest_thread(void *unused) {
    (void)unused;
    psx_watch_failures();                                   /* this thread has a stack of its own */
    int result = run_guest();
    if (net_log_file && finish_output(net_log_file, arg_net_log)) result = PSX_RUN_ERROR;
    SDL_SetAtomicInt(&guest_done, 1);
    return result;
}

/* ---- the SDL thread: window, pad, present ---------------------------------------------------------------- */
static SDL_Gamepad *gamepads[2];
static bool keys[SDL_SCANCODE_COUNT];
static bool taps[SDL_SCANCODE_COUNT];

/* An arrival takes an empty slot. Losing one controller must not reassign its opponent.
 * Enumerate on removal as well, to pick up a controller already waiting on the bench. */
static void refresh_gamepads(void) {
    int end = local_p2 ? 2 : 1;
    for (int i = first_pad_slot; i < end; i++) {
        if (gamepads[i] && !SDL_GamepadConnected(gamepads[i])) {
            SDL_CloseGamepad(gamepads[i]);
            gamepads[i] = NULL;
        }
    }
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int j = 0; ids && j < count; j++) {
        if ((gamepads[0] && SDL_GetGamepadID(gamepads[0]) == ids[j]) ||
            (gamepads[1] && SDL_GetGamepadID(gamepads[1]) == ids[j])) continue;
        int port = first_pad_slot;
        while (port < end && gamepads[port]) port++;
        if (port == end) break;
        gamepads[port] = SDL_OpenGamepad(ids[j]);
        if (!gamepads[port]) fprintf(stderr, "cannot open gamepad: %s\n", SDL_GetError());
    }
    SDL_free(ids);
}

/* A worn stick does not come to rest in the middle, so near it, it counts as let go. That goes by the distance and not by
 * each axis, which would pull every direction close to one of the four onto it. */
static void read_stick(SDL_Gamepad *gamepad, SDL_GamepadAxis across, SDL_GamepadAxis down, uint8_t stick[2]) {
    int64_t x = SDL_GetGamepadAxis(gamepad, across), y = SDL_GetGamepadAxis(gamepad, down);
    if (x * x + y * y < 8000 * 8000) return;
    stick[0] = (uint8_t)((x + 32768) >> 8);
    stick[1] = (uint8_t)((y + 32768) >> 8);
}

/* In PSX_PAD_* bit order. Bind physical positions independently of the OS text layout. */
static uint16_t keyboard_buttons(const bool *state, int port) {
    static const SDL_Scancode classic[16] = {
        SDL_SCANCODE_RSHIFT, SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT,
        SDL_SCANCODE_1, SDL_SCANCODE_3, SDL_SCANCODE_Q, SDL_SCANCODE_E,
        SDL_SCANCODE_S, SDL_SCANCODE_X, SDL_SCANCODE_Z, SDL_SCANCODE_A
    };
    static const SDL_Scancode wasd[16] = {
        SDL_SCANCODE_TAB, SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_W, SDL_SCANCODE_D, SDL_SCANCODE_S, SDL_SCANCODE_A,
        SDL_SCANCODE_Q, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_LCTRL, SDL_SCANCODE_R,
        SDL_SCANCODE_C, SDL_SCANCODE_F, SDL_SCANCODE_E, SDL_SCANCODE_V
    };
    static const SDL_Scancode second[16] = {
        SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_B, SDL_SCANCODE_H, SDL_SCANCODE_RCTRL,
        SDL_SCANCODE_I, SDL_SCANCODE_L, SDL_SCANCODE_K, SDL_SCANCODE_J,
        SDL_SCANCODE_7, SDL_SCANCODE_9, SDL_SCANCODE_Y, SDL_SCANCODE_P,
        SDL_SCANCODE_O, SDL_SCANCODE_M, SDL_SCANCODE_N, SDL_SCANCODE_U
    };
    const SDL_Scancode *map = port ? second : (kb_wasd ? wasd : classic);
    uint16_t b = 0;
    for (int i = 0; i < 16; i++) if (state[map[i]]) b |= (uint16_t)(1u << i);
    if (!port && kb_wasd) {
        if (state[SDL_SCANCODE_UP]) b |= PSX_PAD_UP;
        if (state[SDL_SCANCODE_DOWN]) b |= PSX_PAD_DOWN;
        if (state[SDL_SCANCODE_LEFT]) b |= PSX_PAD_LEFT;
        if (state[SDL_SCANCODE_RIGHT]) b |= PSX_PAD_RIGHT;
        if (state[SDL_SCANCODE_SPACE]) b |= PSX_PAD_CROSS;
        if (state[SDL_SCANCODE_RSHIFT]) b |= PSX_PAD_SELECT;
    }
    return b;
}

static psx_net_pad read_pad(int port) {
    SDL_Gamepad *gamepad = gamepads[port];
    psx_net_pad pad = {0, {128, 128, 128, 128}};
    uint16_t b = keyboard_buttons(keys, port);
    if (!port && psx_mouse_is_enabled()) {
        SDL_MouseButtonFlags mb = SDL_GetMouseState(NULL, NULL);
        uint32_t m = 0;
        if (mb & SDL_BUTTON_LMASK) { m |= PSX_MOUSE_LEFT; b |= PSX_PAD_SQUARE; }
        if (mb & SDL_BUTTON_RMASK) { m |= PSX_MOUSE_RIGHT; b |= PSX_PAD_L1; }
        if (mb & SDL_BUTTON_MMASK) { m |= PSX_MOUSE_MIDDLE; b |= PSX_PAD_L2; }
        SDL_LockMutex(lock);
        mouse_raw_buttons = m;
        SDL_UnlockMutex(lock);
    }
    if (gamepad) {
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_UP)) b |= PSX_PAD_UP;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) b |= PSX_PAD_DOWN;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) b |= PSX_PAD_LEFT;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) b |= PSX_PAD_RIGHT;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_SOUTH)) b |= PSX_PAD_CROSS;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_EAST)) b |= PSX_PAD_CIRCLE;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_WEST)) b |= PSX_PAD_SQUARE;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_NORTH)) b |= PSX_PAD_TRIANGLE;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) b |= PSX_PAD_L1;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) b |= PSX_PAD_R1;
        if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) b |= PSX_PAD_L2;
        if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) b |= PSX_PAD_R2;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_LEFT_STICK)) b |= PSX_PAD_L3;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) b |= PSX_PAD_R3;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_BACK)) b |= PSX_PAD_SELECT;
        if (SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_START)) b |= PSX_PAD_START;
        int16_t x = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX);
        int16_t y = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY);
        read_stick(gamepad, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY, pad.sticks);
        read_stick(gamepad, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, pad.sticks + 2);
        /* Digital games ignore the analog bytes. Physical directions win on each axis. */
        if (stick_dpad && !(b & (PSX_PAD_LEFT | PSX_PAD_RIGHT))) {
            if (x <= -16000) b |= PSX_PAD_LEFT;
            if (x >=  16000) b |= PSX_PAD_RIGHT;
        }
        if (stick_dpad && !(b & (PSX_PAD_UP | PSX_PAD_DOWN))) {
            if (y <= -16000) b |= PSX_PAD_UP;
            if (y >=  16000) b |= PSX_PAD_DOWN;
        }
    }
    pad.buttons = b;
    return pad;
}

static void poll_pad(void) {
    psx_net_pad pads[2] = {read_pad(0), {0, {128, 128, 128, 128}}};
    if (local_p2) pads[1] = read_pad(1);
    SDL_LockMutex(lock);
    memcpy(live_pads, pads, sizeof pads);
    /* Retain short button taps until the guest samples this port at vblank. */
    pending_keys[0] |= keyboard_buttons(taps, 0);
    if (local_p2) pending_keys[1] |= keyboard_buttons(taps, 1);
    SDL_UnlockMutex(lock);
    memset(taps, 0, sizeof taps);
}

/* A gamepad vibrates for a time. That is a little longer than until it is told again, so it stops when the game does. */
static void turn_motors(void) {
    static uint8_t turning[2][2];
    static uint64_t told[2];
    uint8_t wanted[2][2];
    uint64_t now = SDL_GetTicksNS();
    SDL_LockMutex(lock);
    memcpy(wanted, live_motors, sizeof wanted);
    SDL_UnlockMutex(lock);
    for (int port = first_pad_slot; port < (local_p2 ? 2 : 1); port++) {
        int large = wanted[port][1], small = wanted[port][0];
        if (!gamepads[port]) continue;
        if (!memcmp(wanted[port], turning[port], 2) && (!(large || small) || now - told[port] < 100000000u)) continue;
        SDL_RumbleGamepad(gamepads[port], (Uint16)(large * 257), small ? 65535 : 0, 250);
        memcpy(turning[port], wanted[port], 2);
        told[port] = now;
    }
}

static void update_gpu_title(SDL_Window *window) {
    if (!window) return;
    char net_badge[160] = "";
    if (lock) {
        SDL_LockMutex(lock);
        snprintf(net_badge, sizeof net_badge, "%s", net_status_copy);
        SDL_UnlockMutex(lock);
    }
    char title[384];
    const char *audio_badge = "";
    if (psx_audio_pack_loaded()) {
        if (psx_audio_pack_xa_count() > 0u)
            audio_badge = psx_audio_pack_bgm_enabled() ? " BGM:pack" : " BGM:PSX";
        else
            audio_badge = " SFX:pack";
    }
    if (gpu_hw) {
        static const char *const aspects[] = {"4:3", "16:9-wide", "16:9", "native"};
        snprintf(title, sizeof title, "%s [%s %dx %s %s %s%s%s%s]%s%s", arg_title,
                 psx_gpu_hw_driver_name(gpu_hw),
                 psx_gpu_hw_res_scale(gpu_hw),
                 aspects[psx_gpu_hw_aspect_mode(gpu_hw) & 3],
                 psx_gpu_hw_filter(gpu_hw) ? "linear" : "nearest",
                 psx_gpu_hw_dither(gpu_hw) ? "15-bit" : "24-bit",
                 psx_gpu_hw_texture_pack_enabled(gpu_hw) ? " HD-tex" : "",
                 audio_badge,
                 psx_mouse_is_enabled() ? (mouse_captured ? " mouse:locked" : " mouse:free") : "",
                 net_badge[0] ? " — " : "", net_badge);
    } else if (audio_badge[0]) {
        snprintf(title, sizeof title, "%s [%s]%s%s", arg_title, audio_badge + 1,
                 net_badge[0] ? " — " : "", net_badge);
    } else {
        snprintf(title, sizeof title, "%s%s%s", arg_title, net_badge[0] ? " — " : "", net_badge);
    }
    SDL_SetWindowTitle(window, title);
}

/* No arrow over the picture in full screen. */
static void set_fullscreen(SDL_Window *window, int on) {
    if (SDL_SetWindowFullscreen(window, on != 0)) (on ? SDL_HideCursor : SDL_ShowCursor)();
}

/* Publish the capture change to the guest under its input lock. Discard
 * queued movement so releasing and recapturing cannot cause a sudden turn. */
static void capture_mouse(SDL_Window *window, int enable) {
    if (!SDL_SetWindowRelativeMouseMode(window, enable != 0) && enable) return;
    SDL_LockMutex(lock);
    mouse_captured = enable;
    mouse_raw_dx = mouse_raw_dy = mouse_raw_wheel = 0.0f;
    SDL_UnlockMutex(lock);
    update_gpu_title(window);
}

static int usage(void) {
    fprintf(stderr, "usage: play GAME.EXE [--disc GAME.BIN] [--input FILE] [--input2 FILE] [--poke FRAME:ADDRESS=VALUE] [--option NAME=VALUE] [--p2] [--gamepad-port 1|2] [--stick-dpad] [--mouse-script FILE] "
                    "[--trace FILE] [--trace-reads] [--report FILE] [--frame FILE.ppm [--frame-window WxH]] [--stack ADDR] "
                    "[--waits N] [--frames N] [--budget CYCLES] [--scale N] [--fullscreen] [--no-focus] [--title TEXT] [--mute] [--volume PERCENT] [--unthrottled] "
                    "[--card FILE.mcd] [--card2 FILE.mcd] [--disable-device NAMES] [--instant-cd] "
                    "[--host [ADDR:]PORT] [--join HOST[:PORT]] [--relay HOST[:PORT] --room CODE [--relay-host]] "
                    "[--input-delay N] [--net-log FILE] "
                    "[--renderer auto|gpu|cpu] [--res-scale N] [--aspect 4:3|16:9-wide|16:9|native] "
                    "[--widescreen] [--texture-filter nearest|linear] [--dither|--true-color] "
                    "[--gpu-driver NAME] [--dump-textures DIR] [--texture-pack DIR] "
                    "[--target psx|system12] [--vram-2mb] [--ram-4mb] [--audio-pack DIR] [--dump-audio DIR] "
                    "[--mouse] [--mouse-sens FLOAT] [--mouse-invert-y] [--kb-layout classic|wasd]\n"
                    "       play GAME.EXE (--agent | --agent-stdio) [--target psx|system12] [--disc FILE] [--stack ADDR] [--disable-device NAMES] "
                    "[--vram-in FILE] [--option NAME=VALUE]\n");
    return PSX_RUN_USAGE;
}

static int run_agent(int argc, char **argv, int json_mode) {
    agent_cpu = &guest_cpu;
    agent_start start;
    int bad = agent_arguments(argc, argv, json_mode, &start);
    if (bad) return bad == PSX_RUN_USAGE ? usage() : bad;
    arg_exe = start.exe;
    arg_disc = start.disc;
    arg_vram_in = start.vram_in;
    arg_stack = start.stack;
    SDL_SetMainReady();
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    /* No SDL_Init, input polling, audio sink, GPU backend or presentation thread. */
    muted = 1;
    p2_connect = !agent_json;
    int setup_error = run_guest();
    return agent_end(setup_error, guest_stop);
}

/* What this computer brought to the run: its graphics card, its sound device and its speed. */
static void report_host(FILE *out) {
    char card[256];
    psx_gpu_hw_card(gpu_hw, card, sizeof card);
    if (card[0]) fprintf(out, "graphics card: %s\n", card);
    if (audio) {
        SDL_AudioDeviceID device = SDL_GetAudioStreamDevice(audio);
        const char *name = SDL_GetAudioDeviceName(device);
        SDL_AudioSpec spec = {0};
        SDL_GetAudioDeviceFormat(device, &spec, NULL);
        fprintf(out, "sound: %s, %s, %d Hz\n", SDL_GetCurrentAudioDriver(), name ? name : "a device without a name", spec.freq);
    } else {
        fprintf(out, "sound: none (%s)\n", muted ? "muted" : audio_error);
    }
    if (wall.frames && !net_session) {                  /* online, a frame also waits for the other player */
        double seconds = (double)(wall.end - wall.start) / 1e9;
        fprintf(out, "real time: %.2f s, %.1f frames a second; the slowest took %.1f ms (frame %llu), "
                     "%llu of %llu more than the console's %.1f ms\n",
                seconds, (double)wall.frames / seconds, (double)wall.longest / 1e6, (unsigned long long)wall.longest_at,
                (unsigned long long)wall.late, (unsigned long long)wall.frames, (double)frame_ns / 1e6);
    }
}

/* Three quarters of the screen in whole steps, but no less than three. */
static int comfortable_scale(int unit_w) {
    SDL_Rect area;
    if (!SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &area)) return 3;
    int across = area.w * 3 / 4 / unit_w, down = area.h * 3 / 4 / 240;
    int fits = across < down ? across : down;
    return fits > 3 ? fits : 3;
}

int main(int argc, char **argv) {
    psx_watch_failures();
    psx_quiet_allowed = 1;           /* a still picture is not a fault here: whoever plays decides */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--agent")) return run_agent(argc, argv, 0);
        if (!strcmp(argv[i], "--agent-stdio")) return run_agent(argc, argv, 1);
    }
    const char *report = NULL, *frame = NULL, *gpu_driver = NULL;
    unsigned frame_w = 0, frame_h = 0;    /* 0: as drawn */
    const char *dump_tex_dir = NULL, *tex_pack_dir = NULL;
    unsigned n_audio_dirs = 0;
    const char *audio_dirs[8], *dump_audio_dir = NULL;
    int scale = -1;                  /* -1 = as large as suits the screen */
    int req_renderer = -1;           /* -1 = not said, 0 = auto, 1 = gpu, 2 = cpu */
    int fullscreen = 0, no_focus = 0;
    unsigned volume = 100;
    int res_scale = 0;               /* 0 = default (4 in gpu mode, 1 in cpu mode) */
    int filter_linear = 0;
    int dither_opt = -1;             /* -1 = auto (on at 1x, off at HD), 0 = off, 1 = on */
    int use_mouse = 0, mouse_inv_y = 0, kb_layout_opt = -1;
    float mouse_sens = 1.0f;
    psx_gpu_hw_aspect aspect = PSX_ASPECT_4_3;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--trace") && i + 1 < argc) arg_trace = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
        else if (!strcmp(argv[i], "--stack") && i + 1 < argc) arg_stack = number(argv[++i]);
        else if (!strcmp(argv[i], "--waits") && i + 1 < argc) psx_waits_allowed = number(argv[++i]);
        else if (!strcmp(argv[i], "--budget") && i + 1 < argc) psx_loop_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) psx_frame_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) arg_disc = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) arg_input = argv[++i];
        else if (!strcmp(argv[i], "--input2") && i + 1 < argc) { arg_input2 = argv[++i]; p2_connect = 1; }
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc) { if (!parse_poke_option(&script, argv[++i])) return PSX_RUN_USAGE; }
        else if (!strcmp(argv[i], "--option") && i + 1 < argc) { if (!parse_game_option(argv[++i])) return PSX_RUN_USAGE; }
        else if (!strcmp(argv[i], "--p2")) p2_connect = 1;
        else if (!strcmp(argv[i], "--stick-dpad")) stick_dpad = 1;
        else if (!strcmp(argv[i], "--gamepad-port") && i + 1 < argc) {
            const char *port = argv[++i];
            if (strcmp(port, "1") && strcmp(port, "2")) return usage();
            first_pad_slot = port[0] - '1';
        }
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) arg_net_host = argv[++i];
        else if (!strcmp(argv[i], "--join") && i + 1 < argc) arg_net_join = argv[++i];
        else if (!strcmp(argv[i], "--relay") && i + 1 < argc) arg_net_relay = argv[++i];
        else if (!strcmp(argv[i], "--room") && i + 1 < argc) arg_net_room = number(argv[++i]);
        else if (!strcmp(argv[i], "--relay-host")) arg_net_relay_host = 1;
        else if (!strcmp(argv[i], "--input-delay") && i + 1 < argc) arg_net_delay = number(argv[++i]);
        else if (!strcmp(argv[i], "--net-log") && i + 1 < argc) arg_net_log = argv[++i];
        else if (!strcmp(argv[i], "--mouse-script") && i + 1 < argc) { arg_mscript = argv[++i]; use_mouse = 1; }
        else if (!strcmp(argv[i], "--frame") && i + 1 < argc) frame = argv[++i];
        else if (!strcmp(argv[i], "--frame-window") && i + 1 < argc) {
            if (sscanf(argv[++i], "%4ux%4u", &frame_w, &frame_h) != 2 || !frame_w || !frame_h) return usage();
        }
        else if (!strcmp(argv[i], "--vram-in") && i + 1 < argc) arg_vram_in = argv[++i];
        else if (!strcmp(argv[i], "--vram-out") && i + 1 < argc) arg_vram_out = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
            scale = (int)number(argv[++i]);
            if (scale < 1) return usage();
        }
        else if (!strcmp(argv[i], "--title") && i + 1 < argc) arg_title = argv[++i];
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = 1;
        else if (!strcmp(argv[i], "--no-focus")) no_focus = 1;
        else if (!strcmp(argv[i], "--mute")) muted = 1;
        else if (!strcmp(argv[i], "--volume") && i + 1 < argc) {
            volume = number(argv[++i]);
            if (volume > 100) return usage();
        }
        else if (!strcmp(argv[i], "--unthrottled")) unthrottled = 1;
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) arg_cards[0] = argv[++i];
        else if (!strcmp(argv[i], "--card2") && i + 1 < argc) arg_cards[1] = argv[++i];
        else if (!strcmp(argv[i], "--disable-device") && i + 1 < argc) {
            uint32_t mask = 0;
            if (psx_device_parse_mask(argv[++i], &mask)) {
                fprintf(stderr, "unknown device in --disable-device: %s\n", argv[i]);
                return PSX_RUN_USAGE;
            }
            psx_device_disable(mask);
        }
        else if (!strcmp(argv[i], "--instant-cd")) psx_libcd_direct_set_instant(1);
        else if (!strcmp(argv[i], "--renderer") && i + 1 < argc) {
            const char *r = argv[++i];
            if (!strcmp(r, "auto")) req_renderer = 0;
            else if (!strcmp(r, "gpu")) req_renderer = 1;
            else if (!strcmp(r, "cpu")) req_renderer = 2;
            else return usage();
        }
        else if (!strcmp(argv[i], "--res-scale") && i + 1 < argc) {
            res_scale = (int)number(argv[++i]);
            if (res_scale < 1 || res_scale > 8) return usage();
            if (req_renderer < 0 && res_scale > 1) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--aspect") && i + 1 < argc) {
            const char *a = argv[++i];
            if (!strcmp(a, "4:3")) aspect = PSX_ASPECT_4_3;
            else if (!strcmp(a, "16:9-wide") || !strcmp(a, "widescreen")) aspect = PSX_ASPECT_16_9_WIDE;
            else if (!strcmp(a, "16:9")) aspect = PSX_ASPECT_16_9;
            else if (!strcmp(a, "native")) aspect = PSX_ASPECT_NATIVE;
            else return usage();
        }
        else if (!strcmp(argv[i], "--widescreen")) aspect = PSX_ASPECT_16_9_WIDE;
        else if (!strcmp(argv[i], "--texture-filter") && i + 1 < argc) {
            const char *tf = argv[++i];
            if (!strcmp(tf, "nearest")) filter_linear = 0;
            else if (!strcmp(tf, "linear")) filter_linear = 1;
            else return usage();
        }
        else if (!strcmp(argv[i], "--dither")) dither_opt = 1;
        else if (!strcmp(argv[i], "--true-color")) dither_opt = 0;
        else if (!strcmp(argv[i], "--gpu-driver") && i + 1 < argc) {
            gpu_driver = argv[++i];
            if (req_renderer < 0) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--dump-textures") && i + 1 < argc) {
            dump_tex_dir = argv[++i];
            if (req_renderer < 0) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--texture-pack") && i + 1 < argc) {
            tex_pack_dir = argv[++i];
            if (req_renderer < 0) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--target") && i + 1 < argc) {
            if (!set_runner_target(argv[++i])) return usage();
        }
        else if (!strcmp(argv[i], "--vram-2mb")) psx_gpu_set_vram_2mb(1);
        else if (!strcmp(argv[i], "--ram-4mb")) psx_memory_set_ram_4mb(1);
        else if (!strcmp(argv[i], "--audio-pack") && i + 1 < argc && n_audio_dirs < 8u)
            audio_dirs[n_audio_dirs++] = argv[++i];
        else if (!strcmp(argv[i], "--dump-audio") && i + 1 < argc) dump_audio_dir = argv[++i];
        else if (!strcmp(argv[i], "--mouse")) use_mouse = 1;
        else if (!strcmp(argv[i], "--mouse-sens") && i + 1 < argc) {
            mouse_sens = strtof(argv[++i], NULL);
            if (mouse_sens <= 0.01f) mouse_sens = 1.0f;
            use_mouse = 1;
        }
        else if (!strcmp(argv[i], "--mouse-invert-y")) { mouse_inv_y = 1; use_mouse = 1; }
        else if (!strcmp(argv[i], "--kb-layout") && i + 1 < argc) {
            const char *kl = argv[++i];
            if (!strcmp(kl, "classic")) kb_layout_opt = 0;
            else if (!strcmp(kl, "wasd")) kb_layout_opt = 1;
            else return usage();
        }
        else if (!strcmp(argv[i], "--trace-reads")) psx_trace_reads = 1;
        else if (argv[i][0] == '-') return usage();
        else arg_exe = argv[i];
    }
    if (!arg_exe) return usage();
    if (!check_cli_pokes(&script)) return PSX_RUN_USAGE;
    int online_req = (arg_net_host != NULL) + (arg_net_join != NULL) + (arg_net_relay != NULL);
    if (online_req > 1) {
        fprintf(stderr, "choose at most one of --host, --join, or --relay\n");
        return PSX_RUN_USAGE;
    }
    if ((online_req && (arg_input2 || first_pad_slot)) || (arg_input2 && first_pad_slot)) {
        fprintf(stderr, "choose only one P2 source: network, --input2, or --gamepad-port 2\n");
        return PSX_RUN_USAGE;
    }
    if (first_pad_slot) p2_connect = 1;
    local_p2 = p2_connect && !online_req;
    if (arg_input) {
        if (load_input(arg_input, &script)) return PSX_RUN_ERROR;
        scripted = 1;
    }
    if (arg_input2) {
        if (load_input(arg_input2, &script2)) return PSX_RUN_ERROR;
        scripted2 = 1;
    }
    if (online_req && (script.poke_count || script2.poke_count)) {
        fprintf(stderr, "a poke could put online players out of step\n");
        return PSX_RUN_USAGE;
    }
    if (arg_mscript && load_mouse_script(arg_mscript)) return PSX_RUN_ERROR;
    if (dump_audio_dir) psx_audio_pack_set_dump_dir(dump_audio_dir);
    for (unsigned i = 0; i < n_audio_dirs; ++i) {
        if (psx_audio_pack_add(audio_dirs[i]) == 0) continue;
        fprintf(stderr, "%s: cannot open audio pack directory\n", audio_dirs[i]);
        return PSX_RUN_ERROR;
    }
    kb_wasd = (kb_layout_opt >= 0) ? kb_layout_opt : use_mouse;
    if (use_mouse) psx_mouse_set_config(1, mouse_sens, mouse_inv_y);

    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return PSX_RUN_ERROR;
    }
    const char *vdrv = SDL_GetCurrentVideoDriver();
    int is_dummy_video = vdrv && (!strcmp(vdrv, "dummy") || !strcmp(vdrv, "offscreen"));
    int try_gpu = (req_renderer == 1) || (req_renderer < 1 && !is_dummy_video);

    int unit_w = (aspect == PSX_ASPECT_16_9 || aspect == PSX_ASPECT_16_9_WIDE) ? 426 : 320;
    if (scale < 1) scale = comfortable_scale(unit_w);
    SDL_Window *window = SDL_CreateWindow(arg_title, unit_w * scale, 240 * scale,
                                          SDL_WINDOW_RESIZABLE | (fullscreen ? SDL_WINDOW_FULLSCREEN : 0) |
                                          (no_focus ? SDL_WINDOW_NOT_FOCUSABLE : 0));
    if (!window) {
        fprintf(stderr, "SDL window: %s\n", SDL_GetError());
        return PSX_RUN_ERROR;
    }
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    if (fullscreen) SDL_HideCursor();

    SDL_Renderer *renderer = NULL;
    if (try_gpu) {
        psx_gpu_hw_config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.res_scale = res_scale ? res_scale : 4;
        cfg.filter_linear = filter_linear;
        cfg.dither = (dither_opt >= 0) ? dither_opt : (cfg.res_scale == 1 ? 1 : 0);
        cfg.aspect = aspect;
        cfg.driver = gpu_driver;
        cfg.unthrottled = unthrottled;
        cfg.dump_textures_dir = dump_tex_dir;
        cfg.texture_pack_dir = tex_pack_dir;
        int wide = 0, high = 0;
        if (!frame_w) SDL_GetWindowSizeInPixels(window, &wide, &high);
        cfg.shown_w = frame_w ? frame_w : (uint32_t)(wide > 0 ? wide : 0);
        cfg.shown_h = frame_w ? frame_h : (uint32_t)(high > 0 ? high : 0);
        gpu_hw = psx_gpu_hw_create(is_dummy_video ? NULL : window, &cfg);
        if (!gpu_hw && req_renderer == 1) {
            fprintf(stderr, "SDL GPU backend failed: %s\n", SDL_GetError());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return PSX_RUN_ERROR;
        }
        if (gpu_hw) {                                  /* which has set the projection for its aspect */
            psx_gpu_hw_attach(gpu_hw);
            update_gpu_title(window);
        } else {
            fprintf(stderr, "no driver for the graphics card's renderer: %s (drawing with the processor)\n", SDL_GetError());
            if (aspect == PSX_ASPECT_16_9_WIDE) psx_gte_set_widescreen(1, 1);
        }
    }
    if (!gpu_hw) {
        if (aspect != PSX_ASPECT_4_3) fprintf(stderr, "no hardware renderer: the picture stays 4:3\n");
        renderer = SDL_CreateRenderer(window, NULL);
        if (!renderer) {
            fprintf(stderr, "SDL renderer: %s\n", SDL_GetError());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return PSX_RUN_ERROR;
        }
    }
    if (use_mouse && !is_dummy_video && !scripted && !arg_mscript) {
        if (SDL_SetWindowRelativeMouseMode(window, true)) {
            mouse_captured = 1;
            update_gpu_title(window);
        }
    }
    if (!muted) {
        SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
        audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (audio) {
            SDL_SetAudioStreamGain(audio, (float)volume / 100.0f);
            SDL_ResumeAudioStreamDevice(audio);
        } else {
            snprintf(audio_error, sizeof audio_error, "%s", SDL_GetError());
            fprintf(stderr, "no audio device: %s (continuing muted)\n", audio_error);
        }
    }
    lock = SDL_CreateMutex();
    if (!lock) {
        fprintf(stderr, "SDL_CreateMutex: %s\n", SDL_GetError());
        if (gpu_hw) psx_gpu_hw_destroy(gpu_hw);
        return PSX_RUN_ERROR;
    }
    refresh_gamepads();
    poll_pad();
    SDL_Thread *guest = SDL_CreateThread(guest_thread, "guest", NULL);
    if (!guest) {
        fprintf(stderr, "SDL_CreateThread: %s\n", SDL_GetError());
        if (gpu_hw) psx_gpu_hw_destroy(gpu_hw);
        return PSX_RUN_ERROR;
    }

    SDL_Texture *texture = NULL;
    uint32_t tex_w = 0, tex_h = 0;
    float tex_shape = 0;
    uint64_t last_present_ns = 0, last_title_ns = 0;
    int running = 1, announced = 0;
    while (running) {
        if (online_req) {
            uint64_t now_t = SDL_GetTicksNS();
            if (now_t - last_title_ns >= 250000000ull) {
                update_gpu_title(window);
                last_title_ns = now_t;
            }
        }
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
                memset(keys, 0, sizeof keys);
                memset(taps, 0, sizeof taps);
                SDL_LockMutex(lock);
                memset(pending_keys, 0, sizeof pending_keys);
                SDL_UnlockMutex(lock);
            } else if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
                       !event.key.repeat && (unsigned)event.key.scancode < SDL_SCANCODE_COUNT) {
                bool down = event.type == SDL_EVENT_KEY_DOWN;
                keys[event.key.scancode] = down;
                if (down) taps[event.key.scancode] = true;
            }
            if (event.type == SDL_EVENT_QUIT) running = 0;
            else if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_ESCAPE) {
                if (event.key.repeat) continue;
                if (mouse_captured) capture_mouse(window, 0);
                else running = 0;
            }
            else if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F11)
                set_fullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
            else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F1) {
                int s = psx_gpu_hw_res_scale(gpu_hw);
                psx_gpu_hw_set_res_scale(gpu_hw, s < 2 ? 2 : s < 4 ? 4 : s < 8 ? 8 : 1);        /* as the launchers offer */
                update_gpu_title(window);
            } else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F2) {
                psx_gpu_hw_set_filter(gpu_hw, !psx_gpu_hw_filter(gpu_hw));
                update_gpu_title(window);
            } else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F3) {
                /* F3 changes the GTE projection negotiated at connect time. */
                if (online_req) continue;
                psx_gpu_hw_aspect a = psx_gpu_hw_aspect_mode(gpu_hw);
                psx_gpu_hw_set_aspect(gpu_hw, (psx_gpu_hw_aspect)((a + 1) % 4));
                update_gpu_title(window);
            } else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F4) {
                psx_gpu_hw_set_dither(gpu_hw, !psx_gpu_hw_dither(gpu_hw));
                update_gpu_title(window);
            } else if (use_mouse && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F5) {
                if (!event.key.repeat) capture_mouse(window, !mouse_captured);
            } else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F6) {
                psx_gpu_hw_set_texture_pack_enabled(gpu_hw, !psx_gpu_hw_texture_pack_enabled(gpu_hw));
                update_gpu_title(window);
            } else if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F7) {
                if (!event.key.repeat && psx_audio_pack_loaded() && psx_audio_pack_xa_count() > 0u) {
                    psx_audio_pack_set_bgm_enabled(!psx_audio_pack_bgm_enabled());
                    update_gpu_title(window);
                }
            } else if (use_mouse && event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && !mouse_captured && !is_dummy_video) {
                capture_mouse(window, 1);
            } else if (use_mouse && mouse_captured && event.type == SDL_EVENT_MOUSE_MOTION) {
                SDL_LockMutex(lock);
                mouse_raw_dx += event.motion.xrel;
                mouse_raw_dy += event.motion.yrel;
                SDL_UnlockMutex(lock);
            } else if (use_mouse && event.type == SDL_EVENT_MOUSE_WHEEL) {
                SDL_LockMutex(lock);
                mouse_raw_wheel += event.wheel.y;
                SDL_UnlockMutex(lock);
            } else if (use_mouse && mouse_captured && event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
                capture_mouse(window, 0);
            }
            else if (event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED ||
                     event.type == SDL_EVENT_GAMEPAD_REMAPPED) refresh_gamepads();
        }
        if (!scripted || (local_p2 && !scripted2)) {
            poll_pad();
            turn_motors();
        }

        int active = 0;
        if (gpu_hw) {
            int present_now = 1;
            if (unthrottled) {
                uint64_t now = SDL_GetTicksNS();
                present_now = (now - last_present_ns >= 16666667ull);
                if (present_now) last_present_ns = now;
            }
            active = psx_gpu_hw_step(gpu_hw, present_now);
        } else {
            int fresh = 0;
            SDL_LockMutex(lock);
            if (fb_new) {
                if (fb_w != tex_w || fb_h != tex_h || fb_shape != tex_shape) {
                    if (texture) SDL_DestroyTexture(texture);
                    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                                (int)fb_w, (int)fb_h);
                    if (texture) SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
                    tex_w = fb_w;
                    tex_h = fb_h;
                    tex_shape = fb_shape;
                    SDL_SetRenderLogicalPresentation(renderer, (int)((float)fb_h * fb_shape + 0.5f), (int)fb_h,
                                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
                }
                if (texture) SDL_UpdateTexture(texture, NULL, framebuf, (int)(fb_w * 4));
                fb_new = 0;
                fresh = 1;
            }
            SDL_UnlockMutex(lock);
            if (fresh && texture) {
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                SDL_RenderClear(renderer);
                SDL_RenderTexture(renderer, texture, NULL, NULL);
                SDL_RenderPresent(renderer);
                active = 1;
            }
        }

        if (SDL_GetAtomicInt(&guest_done)) {
            if (gpu_hw) while (psx_gpu_hw_step(gpu_hw, 0)) {}
            /* A failed launch has no final frame to hold on screen. */
            if (guest_stop == PSX_STOP_NONE || guest_stop == PSX_STOP_BUDGET || guest_stop == PSX_STOP_EXEC) break;
            if (!announced) {
                announced = 1;
                char title[640];
                snprintf(title, sizeof title, "%s — stopped: %s at %08x: %s", arg_title,
                         psx_stop_name(guest_stop), psx_last_run.stop_pc, psx_last_run.message);
                SDL_SetWindowTitle(window, title);
                if (psx_last_run.chain[0]) fprintf(stderr, "called from: %s\n", psx_last_run.chain);
                fprintf(stderr, "stop: %s at %08x: %s\n", psx_stop_name(guest_stop),
                        psx_last_run.stop_pc, psx_last_run.message);
            }
            if (psx_frame_budget || psx_loop_budget) break;
        }
        if (!active) SDL_Delay(gpu_hw ? 1 : 2);
    }

    SDL_SetAtomicInt(&want_quit, 1);
    if (gpu_hw) psx_gpu_hw_shutdown(gpu_hw);
    /* An offline user close can interrupt a guest that never reaches vblank.
     * Let process exit reclaim its resources without destroying them under it. */
    if (!SDL_GetAtomicInt(&guest_done) && !online_req) return 0;
    int result = 0;
    SDL_WaitThread(guest, &result);
    if (result || guest_stop == PSX_STOP_NONE) goto cleanup;
    result = (int)guest_stop;
    if (arg_vram_out && transfer_vram(arg_vram_out, 1)) result = PSX_RUN_ERROR;
    if (guest_stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
        printf("exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
               psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    if (frame) {
        FILE *ppm = fopen(frame, "wb");
        if (!ppm) { perror(frame); result = PSX_RUN_ERROR; goto cleanup; }
        if (gpu_hw) {
            if (frame_w ? psx_gpu_hw_write_window(gpu_hw, ppm, frame_w, frame_h) : psx_gpu_hw_write_ppm(gpu_hw, ppm)) {
                fprintf(stderr, "%s: GPU readback failed: %s\n", frame, SDL_GetError());
                result = PSX_RUN_ERROR;
            }
        } else if (frame_w) {
            fprintf(stderr, "--frame-window needs the hardware renderer\n");
            result = PSX_RUN_ERROR;
        } else psx_gpu_write_frame(ppm);
        if (finish_output(ppm, frame)) result = PSX_RUN_ERROR;
    }
    if (report) {
        FILE *out = fopen(report, "w");
        if (!out) { perror(report); result = PSX_RUN_ERROR; goto cleanup; }
        psx_cpu *c = &guest_cpu;
        fprintf(out, "stop: %s at %08x (function %08x)\n  %s\n", psx_stop_name(guest_stop), psx_last_run.stop_pc,
                psx_function_owner(psx_last_run.stop_pc), psx_last_run.message);
        if (psx_last_run.chain[0]) fprintf(out, "  called from: %s\n", psx_last_run.chain);
        fprintf(out, "virtual time: %llu cycles, %llu frames\n", (unsigned long long)c->cycles,
                (unsigned long long)psx_frames);
        if (gpu_hw) {
            static const char *const aspects[] = {"4:3", "16:9-wide", "16:9", "native"};
            fprintf(out, "renderer: SDL3 GPU (%s, %dx internal scale, %s, %s, %s)\n",
                    psx_gpu_hw_driver_name(gpu_hw), psx_gpu_hw_res_scale(gpu_hw),
                    aspects[psx_gpu_hw_aspect_mode(gpu_hw) & 3],
                    psx_gpu_hw_filter(gpu_hw) ? "linear" : "nearest",
                    psx_gpu_hw_dither(gpu_hw) ? "15-bit dither" : "24-bit true color");
            if (dump_tex_dir)
                fprintf(out, "texture dump: %u unique PNGs written to %s\n",
                        psx_gpu_hw_dumped_count(gpu_hw), dump_tex_dir);
            if (tex_pack_dir)
                fprintf(out, "texture pack: %u PNGs indexed from %s (%u HD triangle hits)\n",
                        psx_gpu_hw_pack_count(gpu_hw), tex_pack_dir, psx_gpu_hw_pack_hits(gpu_hw));
        }
        report_host(out);
        report_target(out);
        psx_overflow_report(out);
        psx_bios_report(out);
        psx_gpu_report(out);
        psx_cdrom_report(out);
        psx_mdec_report(out);
        psx_spu_report(out);
        psx_audio_pack_report(out);
        psx_card_report(out);
        psx_sio0_report(out);
        psx_libpad_report(out);
        report_given(&script, &script2, out);
        if (net_session) psx_net_report(net_session, out);
        psx_memory_report(out);
        if (finish_output(out, report)) result = PSX_RUN_ERROR;
    }
cleanup:
    for (int i = 0; i < 2; i++) if (gamepads[i]) SDL_CloseGamepad(gamepads[i]);
    if (net_session) {
        psx_net_close(net_session);
        net_session = NULL;
    }
    if (gpu_hw) {
        psx_gpu_hw_destroy(gpu_hw);
        gpu_hw = NULL;
    }
    psx_audio_pack_unload();
    if (psx_trace && finish_output(psx_trace, arg_trace)) result = PSX_RUN_ERROR;
    return result;
}


