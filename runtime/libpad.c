/* psyq-recomp runtime: native libpad replacement (Phase 4).
 *
 * Replaces the game-called controller library boundary directly from host input
 * (psx_pad_buttons and psx_pad_sticks), with zero SIO0 hardware register traffic.
 * Once a game routes its PadInitDirect / PadStartCom / PadStopCom / PadGetState /
 * PadSetAct / PadSetActAlign / PadSetMainMode / PadInfoMode / vblank-flag calls here,
 * the SIO0 controller-port device model can be switched off (--disable-device sio0).
 *
 * Buffer layout follows psx-spx ("Controllers - Standard Digital/Analog Controllers"):
 *   byte 0: status (0x00 ok, 0xFF disconnected / not polled)
 *   byte 1: controller type & halfword count (0x41 digital, 0x73 analog DualShock)
 *   bytes 2..3: active-low 16-bit button state (0 = pressed)
 *   bytes 4..7: analog sticks (RX, RY, LX, LY, 0x80 centred) when in analog mode
 */
#include <string.h>

#include "devices.h"

typedef struct pad_port {
    uint32_t buf;         /* guest receive buffer (34 bytes) from PadInitDirect */
    uint32_t act_buf;     /* guest actuator (rumble) buffer from PadSetAct */
    uint32_t act_len;
    uint8_t act_align[6];
    int connected;        /* slot 0 has a pad, slot 1 is empty (matches sio0.c) */
    int analog;           /* 0 = digital (0x41), 1 = DualShock analog (0x73) */
    int mode_lock;
} pad_port;

static pad_port ports[2];
static int pad_started;
static int pad_polled;
static int pad_vblank_flag;
static uint64_t pad_refreshes;
static int pad_begins_analog;

static int port_to_slot(uint32_t port) {
    if (port == 0x00u) return 0;
    if (port == 0x10u) return 1;
    return -1;
}

static void write_disconnected(uint32_t buf) {
    if (!buf) return;
    uint8_t header[2] = {0xFFu, 0x00u};
    psx_guest_write(buf, header, sizeof header);
}

void psx_libpad_reset(void) {
    memset(ports, 0, sizeof ports);
    for (int i = 0; i < 2; i++) memset(ports[i].act_align, 0xFF, sizeof ports[i].act_align);
    ports[0].connected = psx_pad_connected[0];
    ports[1].connected = psx_pad_connected[1];
    ports[0].analog = ports[1].analog = pad_begins_analog;
    pad_started = 0;
    pad_polled = 0;
    pad_vblank_flag = 0;
    pad_refreshes = 0;
}

void psx_libpad_begin_analog(int analog) {
    pad_begins_analog = analog;
    ports[0].analog = ports[1].analog = analog;
}

void psx_libpad_vblank(void) {
    if (!pad_started) return;
    for (int slot = 0; slot < 2; slot++) {
        ports[slot].connected = psx_pad_connected[slot];
        uint32_t buf = ports[slot].buf;
        if (!buf) continue;
        if (!ports[slot].connected) {
            write_disconnected(buf);
            continue;
        }
        uint16_t pressed = psx_pad_buttons[slot];
        if (!ports[slot].analog) pressed &= (uint16_t)~(PSX_PAD_L3 | PSX_PAD_R3);
        uint16_t buttons = (uint16_t)~pressed;
        uint8_t pkt[8];
        pkt[0] = 0x00u;
        pkt[1] = ports[slot].analog ? 0x73u : 0x41u;
        pkt[2] = (uint8_t)(buttons & 0xFFu);
        pkt[3] = (uint8_t)(buttons >> 8);
        if (ports[slot].analog) {
            memcpy(pkt + 4, slot == 0 ? psx_pad_sticks : psx_pad_sticks_p2, 4);
            psx_guest_write(buf, pkt, 8);
        } else {
            psx_guest_write(buf, pkt, 4);
        }
    }
    pad_polled = 1;
    pad_vblank_flag = 1;
    pad_refreshes++;
}

void psx_libpad_report(FILE *out) {
    if (pad_refreshes)
        fprintf(out, "native libpad: %llu vblank refreshes\n", (unsigned long long)pad_refreshes);
}

/* PadInitDirect(uint8_t *buf0, uint8_t *buf1) -> 1 */
void psx_libpad_init_direct(psx_cpu *c, uint32_t pc) {
    (void)pc;
    psx_libpad_reset();
    ports[0].buf = c->r[4];
    ports[1].buf = c->r[5];
    write_disconnected(ports[0].buf);
    write_disconnected(ports[1].buf);
    c->r[2] = 1u;
}

/* PadStartCom(void) -> 1 */
void psx_libpad_start_com(psx_cpu *c, uint32_t pc) {
    (void)pc;
    pad_started = 1;
    psx_libpad_vblank();
    c->r[2] = 1u;
}

/* PadStopCom(void) -> 1 */
void psx_libpad_stop_com(psx_cpu *c, uint32_t pc) {
    (void)pc;
    pad_started = 0;
    c->r[2] = 1u;
}

/* PadGetState(int port): 0 = Discon, 6 = Stable. */
void psx_libpad_get_state(psx_cpu *c, uint32_t pc) {
    (void)pc;
    int slot = port_to_slot(c->r[4]);
    if (slot < 0 || !pad_started || !pad_polled || !ports[slot].connected) {
        c->r[2] = 0u;
        return;
    }
    c->r[2] = 6u;
}

/* Returns 1 once per vblank after a pad refresh, clearing the flag. */
void psx_libpad_vblank_flag(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = (uint32_t)pad_vblank_flag;
    pad_vblank_flag = 0;
}

/* PadSetAct(int port, uint8_t *data, int len) */
void psx_libpad_set_act(psx_cpu *c, uint32_t pc) {
    (void)pc;
    int slot = port_to_slot(c->r[4]);
    if (slot >= 0) {
        ports[slot].act_buf = c->r[5];
        ports[slot].act_len = c->r[6];
    }
    c->r[2] = 0u;
}

/* The library sends the game's bytes to the pad with every vblank, each to the motor that the table of
 * PadSetActAlign says: 0 for the small one, which only knows on and off, and 1 for the large one. */
void psx_libpad_motors(int slot, uint8_t motors[2]) {
    const pad_port *p = &ports[slot];
    motors[0] = motors[1] = 0;
    if (!pad_started || !p->connected || !p->act_buf) return;
    for (uint32_t i = 0; i < p->act_len && i < sizeof p->act_align; i++)
        if (p->act_align[i] < 2) psx_guest_read(p->act_buf + i, &motors[p->act_align[i]], 1);
}

/* PadSetActAlign(int port, const uint8_t *align) -> 1 if accepted, else 0. */
void psx_libpad_set_act_align(psx_cpu *c, uint32_t pc) {
    (void)pc;
    int slot = port_to_slot(c->r[4]);
    if (slot < 0 || !ports[slot].connected) {
        c->r[2] = 0u;
        return;
    }
    if (c->r[5]) psx_guest_read(c->r[5], ports[slot].act_align, sizeof ports[slot].act_align);
    c->r[2] = 1u;
}

/* PadSetMainMode(int port, int offs, int lock) -> 1 if accepted, else 0. */
void psx_libpad_set_main_mode(psx_cpu *c, uint32_t pc) {
    (void)pc;
    int slot = port_to_slot(c->r[4]);
    if (slot < 0 || !ports[slot].connected) {
        c->r[2] = 0u;
        return;
    }
    ports[slot].analog = (c->r[5] != 0u) ? 1 : 0;
    ports[slot].mode_lock = (int)(c->r[6] & 0xFFu);
    if (pad_started) psx_libpad_vblank();
    c->r[2] = 1u;
}

/* PadInfoMode(int port, int term, int offs) */
void psx_libpad_info_mode(psx_cpu *c, uint32_t pc) {
    (void)pc;
    int slot = port_to_slot(c->r[4]);
    if (slot < 0 || !ports[slot].connected) {
        c->r[2] = 0u;
        return;
    }
    uint32_t term = c->r[5], offs = c->r[6];
    switch (term) {
    case 1: c->r[2] = ports[slot].analog ? 7u : 4u; break;
    case 2: c->r[2] = ports[slot].analog ? 7u : 4u; break;
    case 3: c->r[2] = ports[slot].analog ? 1u : 0u; break;
    case 4: c->r[2] = 2u; break;
    case 5: c->r[2] = (offs == 0u) ? 4u : (offs == 1u ? 7u : 0u); break;
    default: c->r[2] = 0u; break;
    }
}
