/* Queue key transitions inside our SDL process. Observe the active-low BIOS
 * button word on the guest thread, after play.c has applied input at vblank. */
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"

static const char *mode;
static int step;
static const SDL_Scancode *primary;
/* Order in this test is movement, face, shoulders, triggers, clicks, system. */
static const SDL_Scancode classic[] = {
    SDL_SCANCODE_UP, SDL_SCANCODE_LEFT, SDL_SCANCODE_DOWN, SDL_SCANCODE_RIGHT,
    SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_A, SDL_SCANCODE_S,
    SDL_SCANCODE_Q, SDL_SCANCODE_E, SDL_SCANCODE_1, SDL_SCANCODE_3,
    SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RETURN
};
static const SDL_Scancode wasd[] = {
    SDL_SCANCODE_W, SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D,
    SDL_SCANCODE_SPACE, SDL_SCANCODE_F, SDL_SCANCODE_V, SDL_SCANCODE_C,
    SDL_SCANCODE_LCTRL, SDL_SCANCODE_R, SDL_SCANCODE_Q, SDL_SCANCODE_LSHIFT,
    SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_TAB, SDL_SCANCODE_RETURN
};
static const SDL_Scancode other[] = {
    SDL_SCANCODE_I, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L,
    SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_U, SDL_SCANCODE_O,
    SDL_SCANCODE_Y, SDL_SCANCODE_P, SDL_SCANCODE_7, SDL_SCANCODE_9,
    SDL_SCANCODE_B, SDL_SCANCODE_H, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_RCTRL
};
static const unsigned bits[] = {
    0x10, 0x80, 0x40, 0x20, 0x4000, 0x2000, 0x8000, 0x1000,
    0x400, 0x800, 0x100, 0x200, 2, 4, 1, 8
};

static void send_event(Uint32 type, SDL_Scancode sc) {
    SDL_Event e;
    SDL_zero(e);                     /* not {0}: that clears a union's first member, and GCC 15 leaves the rest as it was */
    e.type = type;
    if (type == SDL_EVENT_KEY_DOWN || type == SDL_EVENT_KEY_UP) {
        e.key.scancode = sc;
        e.key.down = type == SDL_EVENT_KEY_DOWN;
    }
    if (!SDL_PushEvent(&e)) abort();
}

static void keys_for_step(Uint32 type) {
    send_event(type, primary[step]);
    send_event(type, other[(step + 5) % 16]);
}

static void observe(psx_cpu *c, uint64_t frame) {
    psx_cpu reader = *c;
    psx_bios_call(&reader, 'B', 0x16, 0x80010000);
    uint32_t pressed = ~reader.r[2];
    printf("keys %llu %08x\n", (unsigned long long)frame, (unsigned)pressed);
    if (!primary || step > 18) return;
    if (step < 16) {
        if (pressed != (bits[step] | (bits[(step + 5) % 16] << 16))) return;
        keys_for_step(SDL_EVENT_KEY_UP);
        if (++step < 16) keys_for_step(SDL_EVENT_KEY_DOWN);
        else send_event(SDL_EVENT_KEY_DOWN, SDL_SCANCODE_RETURN);
    } else if (step == 16 && pressed == 8) {
        send_event(SDL_EVENT_WINDOW_FOCUS_LOST, SDL_SCANCODE_UNKNOWN);
        step++;
    } else if (step == 17 && pressed == 0) {
        send_event(SDL_EVENT_KEY_DOWN, SDL_SCANCODE_RCTRL);
        send_event(SDL_EVENT_KEY_UP, SDL_SCANCODE_RCTRL);
        step++;
    } else if (step == 18 && pressed == 0x00080000u) {
        puts("controls complete");
        step++;
    }
}

void keyboard_probe(psx_cpu *c) {
    (void)c;
    mode = getenv("TEST_KEYBOARD");
    psx_game_frame_hook = observe;
    if (!strcmp(mode, "host") || !strcmp(mode, "join")) {
        send_event(SDL_EVENT_KEY_DOWN, !strcmp(mode, "host") ? SDL_SCANCODE_Z : SDL_SCANCODE_X);
        send_event(SDL_EVENT_KEY_DOWN, SDL_SCANCODE_I); /* local P2 must never leak */
    } else {
        primary = !strcmp(mode, "wasd") ? wasd : classic;
        keys_for_step(SDL_EVENT_KEY_DOWN);
    }
}
