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
 * C/V L3/R3, right Shift Select, Enter Start, F11 fullscreen, Escape quits. A gamepad, if one is
 * plugged in, drives the same pad including both sticks. --input scripts the pad by frame instead,
 * in headless.c's format, for repeatable runs.
 */
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>          /* SDL_SetMainReady, with our own main() kept */
#include <stdlib.h>
#include <string.h>

#include "devices.h"
#include "gpu_hw.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];      /* recomp_overlays.c, written by psxrecomp.py */
extern const unsigned recomp_overlay_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

/* ---- --input: the pad's buttons, by frame (as headless.c) --------------------------------------- */
typedef struct held { uint64_t first, frames; uint16_t buttons; } held;
static held script[1024];
static unsigned script_count;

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

static int load_input(const char *path) {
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
        if (got < 2 || script_count == sizeof script / sizeof script[0]) {
            fprintf(stderr, "%s:%u: expected FRAME BUTTON[+BUTTON...] [FRAMES]\n", path, number_of_line);
            fclose(f);
            return 1;
        }
        held *h = &script[script_count++];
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

static void apply_script(uint64_t frame) {
    uint16_t buttons = 0;
    for (unsigned i = 0; i < script_count; i++)
        if (frame >= script[i].first && frame < script[i].first + script[i].frames) buttons |= script[i].buttons;
    if (buttons != psx_pad_buttons[0])
        psx_trace_event(0, "pad: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[0] = buttons;
}

/* ---- shared between the guest thread and the SDL thread ------------------------------------------------ */
static SDL_Mutex *lock;
static uint32_t framebuf[1024 * 512], scratch[1024 * 512];
static uint32_t fb_w, fb_h;
static int fb_new;
static SDL_AtomicInt in_buttons;                 /* PSX_PAD_* bits, written by the SDL thread */
static SDL_AtomicInt in_sticks;                  /* RX | RY<<8 | LX<<16 | LY<<24 */
static SDL_AtomicInt guest_done;
static SDL_AudioStream *audio;
static psx_gpu_hw_ctx *gpu_hw;
static psx_cpu guest_cpu;
static psx_stop_kind guest_stop = PSX_STOP_NONE;
static int scripted, muted, unthrottled;
static uint64_t pace_epoch;                      /* SDL ticks (ns) at frame 0 */
static const char *arg_exe, *arg_disc, *arg_input, *arg_trace, *arg_vram_in, *arg_vram_out;
static const char *arg_cards[2];
static uint32_t arg_stack;

static void on_audio(const int16_t *stereo, unsigned pairs) {
    if (!audio) return;
    if (SDL_GetAudioStreamQueued(audio) > 44100 / 2 * 4) SDL_ClearAudioStream(audio);   /* a stall, not a queue */
    SDL_PutAudioStreamData(audio, stereo, (int)(pairs * 4));
}

static void on_frame(uint64_t frame) {
    if (scripted) {
        apply_script(frame);
    } else {
        psx_pad_buttons[0] = (uint16_t)SDL_GetAtomicInt(&in_buttons);
        int sticks = SDL_GetAtomicInt(&in_sticks);
        for (int i = 0; i < 4; i++) psx_pad_sticks[i] = (uint8_t)(sticks >> (8 * i));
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
    uint64_t target = pace_epoch + (frame + 1) * frame_ns;
    if (target > now) SDL_DelayPrecise(target - now);
    else if (now - target > 250000000u) pace_epoch = now - frame * frame_ns;   /* too far behind: resync */
}

static int SDLCALL guest_thread(void *unused) {
    (void)unused;
    FILE *f = fopen(arg_exe, "rb");
    if (!f) { perror(arg_exe); SDL_SetAtomicInt(&guest_done, 1); return 1; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE\n", arg_exe);
        fclose(f);
        SDL_SetAtomicInt(&guest_done, 1);
        return 1;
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
        SDL_SetAtomicInt(&guest_done, 1);
        return 1;
    }
    fclose(f);
    if (b_addr && b_size) memset(psx_ram + (b_addr & (PSX_RAM_SIZE - 1)), 0, b_size);
    psx_devices_reset();
    if (arg_vram_in) {
        FILE *vf = fopen(arg_vram_in, "rb");
        if (vf) {
            static uint16_t vram_buf[1024 * 512];
            if (fread(vram_buf, 1, sizeof vram_buf, vf) == sizeof vram_buf) psx_gpu_load_vram(vram_buf);
            fclose(vf);
        }
    }
    if (arg_disc && psx_cdrom_open(arg_disc)) {
        perror(arg_disc);
        SDL_SetAtomicInt(&guest_done, 1);
        return 1;
    }
    for (unsigned slot = 0; slot < 2; slot++)
        if (arg_cards[slot] && psx_card_open(slot, arg_cards[slot])) {
            perror(arg_cards[slot]);
            SDL_SetAtomicInt(&guest_done, 1);
            return 1;
        }
    if (arg_trace) {
        psx_trace = fopen(arg_trace, "w");
        if (!psx_trace) { perror(arg_trace); SDL_SetAtomicInt(&guest_done, 1); return 1; }
    }
    psx_frame_hook = on_frame;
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
    SDL_SetAtomicInt(&guest_done, 1);
    return 0;
}

/* ---- the SDL thread: window, pad, present ---------------------------------------------------------------- */
static SDL_Gamepad *gamepad;

static uint8_t axis_byte(int16_t v) {
    if (v > -8000 && v < 8000) return 0x80;                 /* deadzone */
    return (uint8_t)((v + 32768) >> 8);
}

static void poll_pad(void) {
    const bool *keys = SDL_GetKeyboardState(NULL);
    uint16_t b = 0;
    if (keys[SDL_SCANCODE_UP]) b |= PSX_PAD_UP;
    if (keys[SDL_SCANCODE_DOWN]) b |= PSX_PAD_DOWN;
    if (keys[SDL_SCANCODE_LEFT]) b |= PSX_PAD_LEFT;
    if (keys[SDL_SCANCODE_RIGHT]) b |= PSX_PAD_RIGHT;
    if (keys[SDL_SCANCODE_Z]) b |= PSX_PAD_CROSS;
    if (keys[SDL_SCANCODE_X]) b |= PSX_PAD_CIRCLE;
    if (keys[SDL_SCANCODE_A]) b |= PSX_PAD_SQUARE;
    if (keys[SDL_SCANCODE_S]) b |= PSX_PAD_TRIANGLE;
    if (keys[SDL_SCANCODE_Q]) b |= PSX_PAD_L1;
    if (keys[SDL_SCANCODE_E]) b |= PSX_PAD_R1;
    if (keys[SDL_SCANCODE_1]) b |= PSX_PAD_L2;
    if (keys[SDL_SCANCODE_3]) b |= PSX_PAD_R2;
    if (keys[SDL_SCANCODE_C]) b |= PSX_PAD_L3;
    if (keys[SDL_SCANCODE_V]) b |= PSX_PAD_R3;
    if (keys[SDL_SCANCODE_RSHIFT]) b |= PSX_PAD_SELECT;
    if (keys[SDL_SCANCODE_RETURN]) b |= PSX_PAD_START;
    int sticks = 0x80808080;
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
        sticks = axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX)) |
                 axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY)) << 8 |
                 axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX)) << 16 |
                 axis_byte(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY)) << 24;
    }
    SDL_SetAtomicInt(&in_buttons, b);
    SDL_SetAtomicInt(&in_sticks, sticks);
}

static void update_gpu_title(SDL_Window *window) {
    if (!window || !gpu_hw) return;
    static const char *const aspects[] = {"4:3", "16:9", "native"};
    char title[160];
    snprintf(title, sizeof title, "psyq-recomp play [%s %dx %s %s %s]",
             psx_gpu_hw_driver_name(gpu_hw),
             psx_gpu_hw_res_scale(gpu_hw),
             aspects[psx_gpu_hw_aspect_mode(gpu_hw)],
             psx_gpu_hw_filter(gpu_hw) ? "linear" : "nearest",
             psx_gpu_hw_dither(gpu_hw) ? "15-bit" : "24-bit");
    SDL_SetWindowTitle(window, title);
}

static int usage(void) {
    fprintf(stderr, "usage: play GAME.EXE [--disc GAME.BIN] [--input FILE] [--trace FILE] [--trace-reads] "
                    "[--report FILE] [--frame FILE.ppm] [--stack ADDR] [--waits N] [--frames N] "
                    "[--budget CYCLES] [--scale N] [--mute] [--unthrottled] [--card FILE.mcd] [--card2 FILE.mcd] "
                    "[--disable-device NAMES] [--instant-cd] [--renderer auto|gpu|cpu] [--res-scale N] "
                    "[--aspect 4:3|16:9|native] [--texture-filter nearest|linear] [--dither|--true-color] "
                    "[--gpu-driver NAME]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *report = NULL, *frame = NULL, *gpu_driver = NULL;
    int scale = 3;
    int req_renderer = 0;            /* 0 = auto, 1 = gpu, 2 = cpu */
    int res_scale = 0;               /* 0 = default (4 in gpu mode, 1 in cpu mode) */
    int filter_linear = 0;
    int dither_opt = -1;             /* -1 = auto (on at 1x, off at HD), 0 = off, 1 = on */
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
                return 2;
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
            else if (!strcmp(a, "16:9")) aspect = PSX_ASPECT_16_9;
            else if (!strcmp(a, "native")) aspect = PSX_ASPECT_NATIVE;
            else return usage();
        }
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
        else if (!strcmp(argv[i], "--trace-reads")) psx_trace_reads = 1;
        else if (argv[i][0] == '-') return usage();
        else arg_exe = argv[i];
    }
    if (!arg_exe || scale < 1) return usage();
    if (arg_input) {
        if (load_input(arg_input)) return 1;
        scripted = 1;
    }

    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    const char *vdrv = SDL_GetCurrentVideoDriver();
    int is_dummy_video = vdrv && (!strcmp(vdrv, "dummy") || !strcmp(vdrv, "offscreen"));
    int try_gpu = (req_renderer == 1) || (req_renderer == 0 && !is_dummy_video);

    int win_w = (aspect == PSX_ASPECT_16_9 ? 426 : 320) * scale;
    int win_h = 240 * scale;
    SDL_Window *window = SDL_CreateWindow("psyq-recomp play", win_w, win_h, SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "SDL window: %s\n", SDL_GetError());
        return 1;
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
        gpu_hw = psx_gpu_hw_create(is_dummy_video ? NULL : window, &cfg);
        if (!gpu_hw && req_renderer == 1) {
            fprintf(stderr, "SDL GPU backend failed: %s\n", SDL_GetError());
            SDL_DestroyWindow(window);
            SDL_Quit();
            return 1;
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
            return 1;
        }
    }
    if (!muted) {
        SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
        audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (audio) SDL_ResumeAudioStreamDevice(audio);
        else fprintf(stderr, "no audio device: %s (continuing muted)\n", SDL_GetError());
    }
    lock = SDL_CreateMutex();
    SDL_Thread *guest = SDL_CreateThread(guest_thread, "guest", NULL);
    if (!guest) {
        fprintf(stderr, "SDL_CreateThread: %s\n", SDL_GetError());
        if (gpu_hw) psx_gpu_hw_destroy(gpu_hw);
        return 1;
    }

    SDL_Texture *texture = NULL;
    uint32_t tex_w = 0, tex_h = 0;
    uint64_t last_present_ns = 0;
    int running = 1, announced = 0;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) running = 0;
            else if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_ESCAPE) running = 0;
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
                psx_gpu_hw_aspect a = psx_gpu_hw_aspect_mode(gpu_hw);
                psx_gpu_hw_set_aspect(gpu_hw, (psx_gpu_hw_aspect)((a + 1) % 3));
                update_gpu_title(window);
            } else if (gpu_hw && event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F4) {
                psx_gpu_hw_set_dither(gpu_hw, !psx_gpu_hw_dither(gpu_hw));
                update_gpu_title(window);
            }
            else if (event.type == SDL_EVENT_GAMEPAD_ADDED && !gamepad)
                gamepad = SDL_OpenGamepad(event.gdevice.which);
            else if (event.type == SDL_EVENT_GAMEPAD_REMOVED && gamepad &&
                     event.gdevice.which == SDL_GetGamepadID(gamepad)) {
                SDL_CloseGamepad(gamepad);
                gamepad = NULL;
            }
        }
        if (!scripted) poll_pad();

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
            if (psx_frame_budget || guest_stop == PSX_STOP_EXEC) break; /* bounded run or exec handoff */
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

    if (gpu_hw) psx_gpu_hw_shutdown(gpu_hw);
    if (SDL_GetAtomicInt(&guest_done)) SDL_WaitThread(guest, NULL);
    /* else the guest is still running and the process is ending anyway (the window was closed). */
    if (SDL_GetAtomicInt(&guest_done) && arg_vram_out) {
        FILE *vf = fopen(arg_vram_out, "wb");
        if (vf) {
            static uint16_t vram_buf[1024 * 512];
            psx_gpu_save_vram(vram_buf);
            fwrite(vram_buf, 1, sizeof vram_buf, vf);
            fclose(vf);
        }
    }
    if (SDL_GetAtomicInt(&guest_done) && guest_stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
        printf("exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
               psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    if (SDL_GetAtomicInt(&guest_done) && frame) {
        FILE *ppm = fopen(frame, "wb");
        if (!ppm) { perror(frame); return 1; }
        if (gpu_hw) psx_gpu_hw_write_ppm(gpu_hw, ppm);
        else psx_gpu_write_frame(ppm);
        fclose(ppm);
    }
    if (SDL_GetAtomicInt(&guest_done) && report) {
        FILE *out = fopen(report, "w");
        if (!out) out = stdout;
        psx_cpu *c = &guest_cpu;
        fprintf(out, "stop: %s at %08x (function %08x)\n  %s\n", psx_stop_name(guest_stop), psx_last_run.stop_pc,
                psx_function_owner(psx_last_run.stop_pc), psx_last_run.message);
        if (psx_last_run.chain[0]) fprintf(out, "  called from: %s\n", psx_last_run.chain);
        fprintf(out, "virtual time: %llu cycles, %llu frames\n", (unsigned long long)c->cycles,
                (unsigned long long)psx_frames);
        if (gpu_hw) {
            fprintf(out, "renderer: SDL3 GPU (%s, %dx internal scale, %s, %s)\n",
                    psx_gpu_hw_driver_name(gpu_hw), psx_gpu_hw_res_scale(gpu_hw),
                    psx_gpu_hw_filter(gpu_hw) ? "linear" : "nearest",
                    psx_gpu_hw_dither(gpu_hw) ? "15-bit dither" : "24-bit true color");
        }
        psx_bios_report(out);
        psx_gpu_report(out);
        psx_cdrom_report(out);
        psx_mdec_report(out);
        psx_spu_report(out);
        psx_card_report(out);
        psx_sio0_report(out);
        psx_libpad_report(out);
        psx_memory_report(out);
        if (out != stdout) fclose(out);
    }
    if (gpu_hw) {
        psx_gpu_hw_destroy(gpu_hw);
        gpu_hw = NULL;
    }
    if (psx_trace) fclose(psx_trace);
    return (int)guest_stop;
}


