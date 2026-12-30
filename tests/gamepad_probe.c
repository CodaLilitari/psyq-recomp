/* Exercise play.c through SDL's real gamepad API, without desktop input. Read
 * the packets the guest gets from native libpad after the previous vblank. */
#include <SDL3/SDL.h>
#include <stdlib.h>
#include "devices.h"

enum { BUF1 = 0x110000, BUF2 = 0x110040 };
static SDL_Joystick *first, *second;

static void check(bool ok) {
    if (!ok) {
        fprintf(stderr, "virtual gamepad: %s\n", SDL_GetError());
        exit(1);
    }
}

static bool SDLCALL motors(void *unused, Uint16 low, Uint16 high) {
    (void)unused;
    if (getenv("TEST_MOTORS")) printf("motors %04x %04x\n", low, high);
    return true;
}

static SDL_Joystick *attach(void) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = 0xfafa;
    d.product_id = 0x1111;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.Rumble = motors;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    check(id && SDL_IsJoystickVirtual(id) && SDL_IsGamepad(id));
    SDL_Joystick *j = SDL_OpenJoystick(id);
    check(j != NULL);
    /* Initialise the trigger range before pressing. SDL's virtual joystick
     * expects the full signed range, including -32768 for a resting trigger. */
    check(SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768));
    check(SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768));
    SDL_UpdateJoysticks();
    return j;
}

static void detach(SDL_Joystick *j) {
    SDL_JoystickID id = SDL_GetJoystickID(j);
    SDL_CloseJoystick(j);
    check(SDL_DetachVirtualJoystick(id));
}

static void print_packet(uint32_t address) {
    uint8_t p[8];
    psx_guest_read(address, p, sizeof p);
    if (p[0] == 0xff) { printf(" disconnected"); return; }
    printf(" %02x:%04x", p[1], 0xffff ^ (p[2] | (p[3] << 8)));
    if (p[1] == 0x73) printf(":%02x%02x%02x%02x", p[4], p[5], p[6], p[7]);
}

/* The game writes how its motors turn: the small one on, the large one halfway, and both off again. */
static void turn(psx_cpu *c, uint64_t frame) {
    static const uint8_t align[6] = {1, 0, 255, 255, 255, 255}, on[2] = {0x80, 1}, off[2] = {0, 0};
    enum { ALIGN = 0x110080, BYTES = 0x110090 };
    if (frame == 2) {
        psx_guest_write(ALIGN, align, sizeof align);
        c->r[4] = 0; c->r[5] = BYTES; c->r[6] = 2;
        psx_libpad_set_act(c, 0);
        c->r[4] = 0; c->r[5] = ALIGN;
        psx_libpad_set_act_align(c, 0);
    }
    if (frame == 6) psx_guest_write(BYTES, on, sizeof on);
    if (frame == 24) psx_guest_write(BYTES, off, sizeof off);
}

static void sample(psx_cpu *c, uint64_t frame) {
    if (frame == 2) {
        check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767));
        if (second) check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 32767));
    }
    if (frame % 6) return;
    printf("pads");
    print_packet(BUF1);
    print_packet(BUF2);
    printf("\n");
    switch (frame) {
    case 6:
        for (int port = 0; port <= 0x10; port += 0x10) {
            c->r[4] = port; c->r[5] = 1; c->r[6] = 0;
            psx_libpad_set_main_mode(c, 0);
        }
        break;
    case 12:
        if (second) check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768));
        detach(first);
        break;
    case 18:
        first = attach();
        check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_WEST, true));
        check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_NORTH, true));
        check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_DPAD_UP, true));
        check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, true));
        /* Physical directions override the opposite stick direction on each axis. */
        check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTX, -32768));
        check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTY, 32767));
        /* Far enough from the middle, though neither axis is by itself. */
        check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTX, 6000));
        check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTY, -6000));
        break;
    case 24:
        detach(first);
        if (second) detach(second);
        break;
    }
}

void gamepad_probe(psx_cpu *c) {
    c->r[4] = BUF1; c->r[5] = BUF2;
    psx_libpad_init_direct(c, 0);
    psx_libpad_start_com(c, 0);
    psx_game_frame_hook = getenv("TEST_MOTORS") ? turn : sample;
    first = attach();
    check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, true));
    check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_LEFT_STICK, true));
    check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_BACK, true));
    check(SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true));
    check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTX, -16384));
    check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTY, 16384));
    check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTX, 32767));
    check(SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTY, -32768));
    if (getenv("TEST_GAMEPADS")[0] == '1') {
        SDL_Event e;
        SDL_zero(e);
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.scancode = SDL_SCANCODE_X;
        e.key.down = true;
        check(SDL_PushEvent(&e)); /* player one holds Circle on the keyboard */
        return;
    }
    second = attach();
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, true));
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true));
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_START, true));
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true));
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_DPAD_DOWN, true));
    check(SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true));
    check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTX, 32767));
    check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTY, -32768));
    check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTX, -4096));
    check(SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTY, 8192));
}
