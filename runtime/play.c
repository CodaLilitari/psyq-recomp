/* psyq-recomp runtime: play a recompiled PS-X EXE in a window (SDL3).
 *
 *     play GAME.EXE [--disc GAME.BIN] [--input FILE] [--trace FILE] [--trace-reads] [--report FILE]
 *                   [--frame FILE.ppm] [--stack ADDR] [--waits N] [--frames N] [--budget CYCLES]
 *                   [--scale N] [--mute] [--unthrottled] [--card FILE.mcd] [--card2 FILE.mcd]
 *
 * The guest runs on its own thread (the same load and start as headless.c); the SDL thread owns the
 * window and the pad. Each vblank the guest thread snapshots the display area for the window, takes
 * the pad state, and paces itself to the model's frame length, so a run stays deterministic in
 * virtual time just as headless runs are: --frames with --frame (and SDL's dummy drivers) gives a
 * frame byte-identical to headless's. The SPU mix goes to an SDL audio stream through
 * psx_spu_sink unless --mute. Closing the window ends the process, guest thread and all.
 *
 * Keyboard: arrows are the D-pad; Z Cross, X Circle, A Square, S Triangle, Q/E L1/R1, 1/3 L2/R2,
 * C/V L3/R3, right Shift Select, Enter Start. F11 fullscreen, Escape releases the mouse then quits.
 * --p2 adds a second keyboard layout and controller. --gamepad-port 2 puts the first pad on P2.
 * --stick-dpad also drives digital directions with the left stick. --input and --input2 replace
 * the corresponding port with a script in headless.c's format. Online, the local user always
 * plays with their primary controls and the session assigns the remote port.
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
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "devices.h"
#include "gpu_hw.h"
#include "net.h"
#include "runner.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];      /* recomp_overlays.c, written by psxrecomp.py */
extern const unsigned recomp_overlay_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

/* ---- --input / --input2: pad buttons by frame (as headless.c) ---------------------------------- */
typedef struct held { uint64_t first, frames; uint16_t buttons; } held;
static held script[1024], script2[1024];
static unsigned script_count, script2_count;

static const struct { const char *name; uint16_t bit; } button_names[] = {
    {"select", PSX_PAD_SELECT}, {"l3", PSX_PAD_L3}, {"r3", PSX_PAD_R3}, {"start", PSX_PAD_START},
    {"up", PSX_PAD_UP}, {"right", PSX_PAD_RIGHT}, {"down", PSX_PAD_DOWN}, {"left", PSX_PAD_LEFT},
    {"l2", PSX_PAD_L2}, {"r2", PSX_PAD_R2}, {"l1", PSX_PAD_L1}, {"r1", PSX_PAD_R1},
    {"triangle", PSX_PAD_TRIANGLE}, {"circle", PSX_PAD_CIRCLE}, {"cross", PSX_PAD_CROSS},
    {"square", PSX_PAD_SQUARE},
};

static int button_bit(const char *word, size_t length) {
    for (size_t i = 0; i < sizeof button_names / sizeof button_names[0]; i++) {
        const char *name = button_names[i].name;
        if (strlen(name) != length) continue;
        size_t k = 0;
        while (k < length && (word[k] | 0x20) == name[k]) k++;
        if (k == length) return button_names[i].bit;
    }
    return -1;
}

static int load_input_list(const char *path, held *dst, unsigned *count, unsigned cap) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[256];
    unsigned number_of_line = 0;
    while (fgets(line, sizeof line, f)) {
        number_of_line++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char first[32] = "", buttons[160] = "", frames[32] = "";
        int got = sscanf(line, "%31s %159s %31s", first, buttons, frames);
        if (got <= 0) continue;
        if (got < 2 || *count == cap) {
            fprintf(stderr, "%s:%u: expected FRAME BUTTON[+BUTTON...] [FRAMES]\n", path, number_of_line);
            fclose(f);
            return 1;
        }
        held *h = &dst[(*count)++];
        h->first = strtoull(first, NULL, 0);
        h->frames = got >= 3 ? strtoull(frames, NULL, 0) : 6;
        h->buttons = 0;
        for (const char *p = buttons; *p;) {
            size_t length = strcspn(p, "+");
            int bit = button_bit(p, length);
            if (bit < 0) {
                fprintf(stderr, "%s:%u: unknown button '%.*s'\n", path, number_of_line, (int)length, p);
                fclose(f);
                return 1;
            }
            h->buttons |= (uint16_t)bit;
            p += length + (p[length] == '+');
        }
    }
    fclose(f);
    return 0;
}

static uint16_t script_buttons_at(const held *list, unsigned count, uint64_t frame) {
    uint16_t buttons = 0;
    for (unsigned i = 0; i < count; i++)
        if (frame >= list[i].first && frame < list[i].first + list[i].frames) buttons |= list[i].buttons;
    return buttons;
}

static void apply_script(uint64_t frame) {
    uint16_t buttons = script_buttons_at(script, script_count, frame);
    if (buttons != psx_pad_buttons[0])
        psx_trace_event(0, "pad: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[0] = buttons;
}

static void apply_script2(uint64_t frame) {
    uint16_t buttons = script_buttons_at(script2, script2_count, frame);
    if (buttons != psx_pad_buttons[1])
        psx_trace_event(0, "pad2: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[1] = buttons;
}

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
static int fb_new;
static float mouse_raw_dx, mouse_raw_dy, mouse_raw_wheel;
static uint32_t mouse_raw_buttons;
static int mouse_captured;
static int kb_wasd;
/* Publish both ports together. A vblank must not mix buttons and axes from different polls. */
static psx_net_pad live_pads[2];
static uint16_t pending_keys[2];
static int stick_dpad, first_pad_slot, local_p2;
static SDL_AtomicInt guest_done;
static SDL_AtomicInt want_quit;
static SDL_AudioStream *audio;
static psx_gpu_hw_ctx *gpu_hw;
static psx_cpu guest_cpu;
static psx_stop_kind guest_stop = PSX_STOP_NONE;
static int scripted, scripted2, muted, unthrottled, p2_connect;
static uint64_t pace_epoch;                      /* SDL ticks (ns) at frame 0 */
static const char *arg_exe, *arg_disc, *arg_input, *arg_input2, *arg_mscript, *arg_trace, *arg_vram_in, *arg_vram_out;
static const char *arg_cards[2];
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

static void on_frame(uint64_t frame) {
    psx_net_pad input[2];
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
            local.buttons = script_buttons_at(script, script_count, frame + psx_net_delay(net_session));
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
        if (scripted) apply_script(frame);
        else {
            psx_pad_buttons[0] = input[0].buttons;
            memcpy(psx_pad_sticks, input[0].sticks, 4);
        }
        if (scripted2) apply_script2(frame);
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
    if (gpu_hw) {
        psx_gpu_hw_submit_frame(gpu_hw);
    } else {
        uint32_t w, h;
        psx_gpu_read_display(scratch, &w, &h);
        SDL_LockMutex(lock);
        memcpy(framebuf, scratch, (size_t)w * h * 4);
        fb_w = w;
        fb_h = h;
        fb_new = 1;
        SDL_UnlockMutex(lock);
    }

    if (unthrottled) return;                    /* verification runs: as fast as the host goes */
    const uint64_t frame_ns = (uint64_t)PSX_CYCLES_PER_FRAME * 1000000000ull / 33868800u;
    uint64_t now = SDL_GetTicksNS();
    if (!pace_epoch) pace_epoch = now;
    if (net_session && psx_net_ahead(net_session, frame) > 0.5) pace_epoch += 2500000ull; /* gentle time-sync */
    uint64_t target = pace_epoch + (frame + 1) * frame_ns;
    if (target > now) SDL_DelayPrecise(target - now);
    else if (now - target > 250000000u) pace_epoch = now - frame * frame_ns;   /* too far behind: resync */
}

/* ---- --agent: offline control from the parent process, on the guest thread only ---------------- */
static FILE *agent_output;
static int agent_result = -1, agent_json, agent_pending;

static PSX_NORETURN void agent_stop(int code) {
    agent_result = code;
    if (code == PSX_RUN_USAGE && !agent_json) fprintf(stderr, "expected STEP 1..7200 0..65535 0..65535, SHOT or STOP\n");
    psx_stop(PSX_STOP_EXIT, guest_cpu.pc, "agent stopped");
}

static FILE *agent_pipe(void) {
#ifdef _WIN32
    int fd = _dup(_fileno(stdout));
    if (fd < 0) return NULL;
    if (_dup2(_fileno(stderr), _fileno(stdout)) == 0) {
        FILE *out = _fdopen(fd, "w");
        if (out) return out;
    }
    _close(fd);
#else
    int fd = dup(STDOUT_FILENO);
    if (fd < 0) return NULL;
    if (dup2(STDERR_FILENO, STDOUT_FILENO) >= 0) {
        FILE *out = fdopen(fd, "w");
        if (out) return out;
    }
    close(fd);
#endif
    return NULL;
}

static void agent_reply(const char *error) {
    if (error) fprintf(agent_output, "{\"error\":\"%s\"}\n", error);  /* fixed literals only */
    else fprintf(agent_output, "{\"frame\":%llu,\"cycles\":%llu,\"buttons\":%u}\n",
                 (unsigned long long)psx_frames, (unsigned long long)guest_cpu.cycles,
                 (unsigned)psx_pad_buttons[0]);
    if (fflush(agent_output) != 0 || ferror(agent_output))
        psx_stop(PSX_STOP_ERROR, guest_cpu.pc, "could not write agent reply");
}

/* Consume the entire command even if it contains a NUL or is too long. Never interpret a
 * suffix of a bad line as another command. */
static int agent_read(char *line, size_t cap) {
    size_t n = 0;
    int ch, bad = 0;
    while ((ch = getchar()) != '\n') {
        if (ch == EOF) return (n || bad) ? -1 : 0;
        if (n + 1 >= cap || !ch) bad = 1;
        else line[n++] = (char)ch;
    }
    if (n && line[n - 1] == '\r') n--;
    line[bad ? 0 : n] = 0;
    return 1;
}

/* Both protocols use unsigned decimal fields. Check the bound before the next multiply. */
static int agent_field(const char **cursor, unsigned limit, char delimiter, unsigned *out) {
    const char *p = *cursor;
    unsigned value = 0;
    if (*p < '0' || *p > '9') return 0;
    do {
        value = value * 10 + (unsigned)(*p++ - '0');
        if (value > limit) return 0;
    } while (*p >= '0' && *p <= '9');
    if (*p != delimiter) return 0;
    *out = value;
    *cursor = p + 1;
    return 1;
}

/* Keep the two-pad READY protocol unchanged. Single-pad JSON is request driven
 * and reports recoverable errors without advancing the current frame. */
static void agent_frame(uint64_t frame) {
    static unsigned remaining;
    static uint16_t buttons[2];
    if (!remaining) {
        if (!agent_json)
            fprintf(agent_output, "READY %llu %llu\n", (unsigned long long)frame, (unsigned long long)guest_cpu.cycles);
        else if (agent_pending) {
            agent_pending = 0;
            agent_reply(NULL);
        }
        while (!remaining) {
            if (fflush(agent_output) || ferror(agent_output)) agent_stop(PSX_RUN_ERROR);
            char line[64];
            int input = agent_read(line, sizeof line);
            if (ferror(stdin)) agent_stop(PSX_RUN_ERROR);
            if (input < 0) agent_stop(PSX_RUN_USAGE);
            if (!input || !strcmp(line, agent_json ? "quit" : "STOP")) agent_stop(0);
            if (agent_json && !strcmp(line, "state")) {
                agent_reply(NULL);
                continue;
            }
            if (!strcmp(line, agent_json ? "shot" : "SHOT")) {
                FILE *out = fopen("agent.ppm", agent_json ? "wbx" : "wb");
                if (!out) {
                    if (agent_json) { agent_reply("could not create agent.ppm"); continue; }
                    perror("agent.ppm");
                    agent_stop(PSX_RUN_ERROR);
                }
                psx_gpu_write_frame(out);
                int error = finish_output(out, "agent.ppm");
                if (agent_json) agent_reply(error ? "could not write agent.ppm" : NULL);
                else if (error) agent_stop(PSX_RUN_ERROR);
                else fputs("SHOT\n", agent_output);
                continue;
            }
            const char *p = line + 5;
            unsigned count, p1, p2 = 0;
            if (strncmp(line, agent_json ? "step " : "STEP ", 5) ||
                !agent_field(&p, 7200, ' ', &count) || !count ||
                !agent_field(&p, UINT16_MAX, agent_json ? 0 : ' ', &p1) ||
                (!agent_json && !agent_field(&p, UINT16_MAX, 0, &p2))) {
                if (!agent_json) agent_stop(PSX_RUN_USAGE);
                agent_reply("expected state, step FRAMES(1..7200) MASK(0..65535), shot or quit");
                continue;
            }
            remaining = count;
            buttons[0] = (uint16_t)p1;
            buttons[1] = (uint16_t)p2;
            agent_pending = agent_json;
        }
    }
    psx_pad_buttons[0] = buttons[0];
    psx_pad_buttons[1] = buttons[1];
    remaining--;
}

static int run_guest(void) {
    FILE *f = fopen(arg_exe, "rb");
    if (!f) { perror(arg_exe); return PSX_RUN_ERROR; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE\n", arg_exe);
        fclose(f);
        return PSX_RUN_ERROR;
    }
    uint32_t h[10];
    memcpy(h, header + 0x10, sizeof h);
    uint32_t pc0 = h[0], gp0 = h[1], t_addr = h[2], t_size = h[3], b_addr = h[6], b_size = h[7];
    uint32_t s_addr = h[8], s_size = h[9];

    psx_memory_reset();
    uint32_t text = t_addr & (PSX_RAM_SIZE - 1);
    if (text + t_size > PSX_RAM_SIZE || fread(psx_ram + text, 1, t_size, f) != t_size) {
        fprintf(stderr, "%s: text does not fit or is short\n", arg_exe);
        fclose(f);
        return PSX_RUN_ERROR;
    }
    fclose(f);
    if (b_addr && b_size) memset(psx_ram + (b_addr & (PSX_RAM_SIZE - 1)), 0, b_size);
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
            if (arg_cards[slot] && psx_card_open(slot, arg_cards[slot])) {
                perror(arg_cards[slot]);
                return PSX_RUN_ERROR;
            }
    }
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
    psx_game_init(c);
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

static uint8_t axis_byte(int16_t v) {
    if (v > -8000 && v < 8000) return 0x80;                 /* deadzone */
    return (uint8_t)((v + 32768) >> 8);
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
        pad.sticks[0] = axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX));
        pad.sticks[1] = axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
        pad.sticks[2] = axis_byte(x);
        pad.sticks[3] = axis_byte(y);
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

static void update_gpu_title(SDL_Window *window) {
    if (!window) return;
    char net_badge[160] = "";
    if (lock) {
        SDL_LockMutex(lock);
        snprintf(net_badge, sizeof net_badge, "%s", net_status_copy);
        SDL_UnlockMutex(lock);
    }
    char title[384];
    if (gpu_hw) {
        static const char *const aspects[] = {"4:3", "16:9-wide", "16:9", "native"};
        snprintf(title, sizeof title, "psyq-recomp play [%s %dx %s %s %s%s%s]%s%s",
                 psx_gpu_hw_driver_name(gpu_hw),
                 psx_gpu_hw_res_scale(gpu_hw),
                 aspects[psx_gpu_hw_aspect_mode(gpu_hw) & 3],
                 psx_gpu_hw_filter(gpu_hw) ? "linear" : "nearest",
                 psx_gpu_hw_dither(gpu_hw) ? "15-bit" : "24-bit",
                 psx_gpu_hw_texture_pack_enabled(gpu_hw) ? " HD-tex" : "",
                 psx_mouse_is_enabled() ? (mouse_captured ? " mouse:locked" : " mouse:free") : "",
                 net_badge[0] ? " — " : "", net_badge);
    } else {
        snprintf(title, sizeof title, "psyq-recomp play%s%s", net_badge[0] ? " — " : "", net_badge);
    }
    SDL_SetWindowTitle(window, title);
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
    fprintf(stderr, "usage: play GAME.EXE [--disc GAME.BIN] [--input FILE] [--input2 FILE] [--p2] [--gamepad-port 1|2] [--stick-dpad] [--mouse-script FILE] "
                    "[--trace FILE] [--trace-reads] [--report FILE] [--frame FILE.ppm] [--stack ADDR] "
                    "[--waits N] [--frames N] [--budget CYCLES] [--scale N] [--mute] [--unthrottled] "
                    "[--card FILE.mcd] [--card2 FILE.mcd] [--disable-device NAMES] [--instant-cd] "
                    "[--host [ADDR:]PORT] [--join HOST[:PORT]] [--relay HOST[:PORT] --room CODE [--relay-host]] "
                    "[--input-delay N] [--net-log FILE] "
                    "[--renderer auto|gpu|cpu] [--res-scale N] [--aspect 4:3|16:9-wide|16:9|native] "
                    "[--widescreen] [--texture-filter nearest|linear] [--dither|--true-color] "
                    "[--gpu-driver NAME] [--dump-textures DIR] [--texture-pack DIR] "
                    "[--mouse] [--mouse-sens FLOAT] [--mouse-invert-y] [--kb-layout classic|wasd]\n"
                    "       play GAME.EXE (--agent | --agent-stdio) [--disc FILE] [--stack ADDR] [--disable-device NAMES]\n");
    return PSX_RUN_USAGE;
}

/* Keep the allowlist independent of interactive switches, including any added in the future. */
static int run_agent(int argc, char **argv, int json_mode) {
    agent_json = json_mode;
    int requested = 0, disabled = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, agent_json ? "--agent-stdio" : "--agent") && !requested) requested = 1;
        else if (agent_json && (!strcmp(arg, "--mute") || !strcmp(arg, "--unthrottled"))) continue;
        else if (agent_json && !strcmp(arg, "--renderer") && i + 1 < argc && !strcmp(argv[i + 1], "cpu")) i++;
        else if (!strcmp(arg, "--disc") && !arg_disc && i + 1 < argc) {
            arg_disc = argv[++i];
            if (!*arg_disc || *arg_disc == '-') return usage();
        } else if (!strcmp(arg, "--stack") && !arg_stack && i + 1 < argc) {
            const char *value = argv[++i];
            char *end;
            unsigned long long stack = strtoull(value, &end, 0);
            if (*value < '0' || *value > '9' || *end || !stack || stack > UINT32_MAX) return usage();
            arg_stack = (uint32_t)stack;
        } else if (!strcmp(arg, "--disable-device") && !disabled && i + 1 < argc) {
            uint32_t mask = 0;
            if (psx_device_parse_mask(argv[++i], &mask)) return usage();
            psx_device_disable(mask);
            disabled = 1;
        } else if (*arg && *arg != '-' && !arg_exe) arg_exe = arg;
        else return usage();
    }
    if (!requested || !arg_exe) return usage();

    /* The BIOS and game code may print arbitrary text. Reserve the original pipe for replies. */
    if (agent_json) {
        agent_output = agent_pipe();
        if (!agent_output) return PSX_RUN_ERROR;
    } else {
#ifdef _WIN32
        int fd = _dup(_fileno(stdout));
        if (fd < 0 || !(agent_output = _fdopen(fd, "w")) || !freopen("NUL", "w", stdout)) return PSX_RUN_ERROR;
#else
        int fd = dup(fileno(stdout));
        if (fd < 0 || !(agent_output = fdopen(fd, "w")) || !freopen("/dev/null", "w", stdout)) return PSX_RUN_ERROR;
#endif
    }
    SDL_SetMainReady();
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    /* No SDL_Init, input polling, audio sink, GPU backend or presentation thread. */
    muted = 1;
    p2_connect = !agent_json;
    int result = run_guest();
    if (!result) result = agent_result >= 0 ? agent_result : (int)guest_stop;
    if (agent_pending) fputs("{\"error\":\"guest stopped during step\"}\n", agent_output);
    if (!agent_json && guest_stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
        fprintf(agent_output, "exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
                psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    if (finish_output(agent_output, "agent output")) return PSX_RUN_ERROR;
    return result;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--agent")) return run_agent(argc, argv, 0);
        if (!strcmp(argv[i], "--agent-stdio")) return run_agent(argc, argv, 1);
    }
    const char *report = NULL, *frame = NULL, *gpu_driver = NULL;
    const char *dump_tex_dir = NULL, *tex_pack_dir = NULL;
    int scale = 3;
    int req_renderer = 0;            /* 0 = auto, 1 = gpu, 2 = cpu */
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
        else if (!strcmp(argv[i], "--vram-in") && i + 1 < argc) arg_vram_in = argv[++i];
        else if (!strcmp(argv[i], "--vram-out") && i + 1 < argc) arg_vram_out = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = (int)number(argv[++i]);
        else if (!strcmp(argv[i], "--mute")) muted = 1;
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
            if (req_renderer == 0 && res_scale > 1) req_renderer = 1;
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
            if (req_renderer == 0) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--dump-textures") && i + 1 < argc) {
            dump_tex_dir = argv[++i];
            if (req_renderer == 0) req_renderer = 1;
        }
        else if (!strcmp(argv[i], "--texture-pack") && i + 1 < argc) {
            tex_pack_dir = argv[++i];
            if (req_renderer == 0) req_renderer = 1;
        }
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
    if (!arg_exe || scale < 1) return usage();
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
        if (load_input_list(arg_input, script, &script_count, sizeof script / sizeof script[0])) return PSX_RUN_ERROR;
        scripted = 1;
    }
    if (arg_input2) {
        if (load_input_list(arg_input2, script2, &script2_count, sizeof script2 / sizeof script2[0])) return PSX_RUN_ERROR;
        scripted2 = 1;
    }
    if (arg_mscript && load_mouse_script(arg_mscript)) return PSX_RUN_ERROR;
    kb_wasd = (kb_layout_opt >= 0) ? kb_layout_opt : use_mouse;
    if (use_mouse) psx_mouse_set_config(1, mouse_sens, mouse_inv_y);
    if (aspect == PSX_ASPECT_16_9_WIDE) psx_gte_set_widescreen(3, 4);

    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return PSX_RUN_ERROR;
    }
    const char *vdrv = SDL_GetCurrentVideoDriver();
    int is_dummy_video = vdrv && (!strcmp(vdrv, "dummy") || !strcmp(vdrv, "offscreen"));
    int try_gpu = (req_renderer == 1) || (req_renderer == 0 && !is_dummy_video);

    int win_w = ((aspect == PSX_ASPECT_16_9 || aspect == PSX_ASPECT_16_9_WIDE) ? 426 : 320) * scale;
    int win_h = 240 * scale;
    SDL_Window *window = SDL_CreateWindow("psyq-recomp play", win_w, win_h, SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "SDL window: %s\n", SDL_GetError());
        return PSX_RUN_ERROR;
    }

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
        gpu_hw = psx_gpu_hw_create(is_dummy_video ? NULL : window, &cfg);
        if (!gpu_hw && req_renderer == 1) {
            fprintf(stderr, "SDL GPU backend failed: %s\n", SDL_GetError());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return PSX_RUN_ERROR;
        }
        if (gpu_hw) {
            psx_gpu_hw_attach(gpu_hw);
            update_gpu_title(window);
        }
    }
    if (!gpu_hw) {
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
        if (audio) SDL_ResumeAudioStreamDevice(audio);
        else fprintf(stderr, "no audio device: %s (continuing muted)\n", SDL_GetError());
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
                SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
            else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F1) {
                int s = psx_gpu_hw_res_scale(gpu_hw);
                psx_gpu_hw_set_res_scale(gpu_hw, s < 2 ? 2 : s < 4 ? 4 : s < 6 ? 6 : 1);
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
        if (!scripted || (local_p2 && !scripted2)) poll_pad();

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
                if (fb_w != tex_w || fb_h != tex_h) {
                    if (texture) SDL_DestroyTexture(texture);
                    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                                (int)fb_w, (int)fb_h);
                    if (texture) SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
                    tex_w = fb_w;
                    tex_h = fb_h;
                    SDL_SetRenderLogicalPresentation(renderer, (int)fb_w, (int)fb_h,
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
            if (guest_stop == PSX_STOP_NONE || psx_frame_budget || psx_loop_budget || guest_stop == PSX_STOP_EXEC)
                break;
            if (!announced) {
                announced = 1;
                char title[640];
                snprintf(title, sizeof title, "psyq-recomp play — stopped: %s at %08x: %s",
                         psx_stop_name(guest_stop), psx_last_run.stop_pc, psx_last_run.message);
                SDL_SetWindowTitle(window, title);
                fprintf(stderr, "stop: %s at %08x: %s\n", psx_stop_name(guest_stop),
                        psx_last_run.stop_pc, psx_last_run.message);
            }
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
            if (psx_gpu_hw_write_ppm(gpu_hw, ppm)) {
                fprintf(stderr, "%s: GPU readback failed: %s\n", frame, SDL_GetError());
                result = PSX_RUN_ERROR;
            }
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
        psx_bios_report(out);
        psx_gpu_report(out);
        psx_cdrom_report(out);
        psx_mdec_report(out);
        psx_spu_report(out);
        psx_card_report(out);
        psx_sio0_report(out);
        psx_libpad_report(out);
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
    if (psx_trace && finish_output(psx_trace, arg_trace)) result = PSX_RUN_ERROR;
    return result;
}


