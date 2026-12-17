/* psyq-recomp runtime: the controller and memory card port, SIO0 (psx-spx, "Controllers and Memory
 * Cards": "Controller and Memory Card I/O Ports", "Controllers - Communication Sequence",
 * "Controllers - Standard Digital/Analog Controllers").
 *
 * Writing JOY_DATA starts a byte transfer once TXEN is set: eight bits at the rate JOY_BAUD and
 * JOY_MODE set (0088h with factor 1: 136 cycles a bit, about 250 kHz). At the end the byte the
 * selected device sent back goes into the RX FIFO, and if the device wants another byte it pulls
 * /ACK low a little later for a short while; with JOY_CTRL bit 12 set, that sets JOY_STAT bit 9
 * and raises IRQ7. Bit 9 is level-triggered: it cannot be acknowledged while /ACK is still low.
 *
 * What is plugged in: an analog pad in slot 1 (the SCPH-1200 form: digital until told otherwise,
 * ID 5A41h, or 5A73h in analog mode), whose buttons come from psx_pad_buttons and whose sticks
 * from psx_pad_sticks (centred until a front end moves them); nothing in slot 2, and no memory
 * cards. A byte nothing
 * answers reads FFh and gets no /ACK, as on hardware. The pad speaks the configuration protocol
 * (psx-spx, "Controllers - Configuration Commands" and "Vibration/Rumble Control"): 43h enters and
 * leaves config mode (ID 5AF3h, always nine bytes), 44h sets the analog LED, 45h to 48h and 4Ch
 * answer the type and actuator questions with the analog pad's constants, and 4Dh gets and sets the
 * rumble byte mapping, which is kept (there are no motors to drive). Entering config mode arms the
 * watchdog: about a second with no communication resets the pad to digital, motors unmapped.
 * Timings are approximate and deterministic.
 */
#include <string.h>

#include "devices.h"

uint16_t psx_pad_buttons[2];        /* 1 = pressed, in psx-spx's bit order (PSX_PAD_*) */
uint8_t psx_pad_sticks[4] = {0x80, 0x80, 0x80, 0x80};      /* slot 1: right X, right Y, left X, left Y */
uint8_t psx_pad_sticks_p2[4] = {0x80, 0x80, 0x80, 0x80};   /* slot 2: right X, right Y, left X, left Y */
int psx_pad_connected[2] = {1, 0};  /* slot 1 plugged in by default; slot 2 enabled for 2P / netplay */

enum { ACK_DELAY = 400, ACK_LENGTH = 100 };   /* cycles after the last bit; /ACK low for about 3 us */

enum { DEV_NONE, DEV_PAD, DEV_DONE };          /* who answers in the current selection */

static uint16_t ctrl, mode, baud = 0x0088;
static int irq_flag, ack_low;
static uint8_t rx[8];
static unsigned rx_count;
static int busy, tx_queued;
static uint8_t tx_byte, tx_next;
static uint64_t transfer_end = UINT64_MAX, ack_start = UINT64_MAX, ack_end = UINT64_MAX;

/* The device's side of the current selection (/JOYn low on one slot). */
static int device, step, last_slot = -1;
static uint8_t sent[16], received[16];
static unsigned exchanged, acks;
static uint64_t pad_reads[2], unanswered[2];
static uint64_t commands[256];        /* selections on slot 1, by the byte after the 01h address */

/* The analog pad in slot 1. Changes a command asks for (config mode, the LED, the rumble mapping)
 * are noted as pending and take hold when the selection ends, as the transfer that carries them
 * still answers in the old mode. */
static int pad_config, pad_analog;
static uint8_t pad_align[6];          /* 4Dh: which read bytes drive which motor; FFh = none */
static int pend_config = -1, pend_analog = -1, pend_align;
static uint8_t pend_align_bytes[6];
static uint8_t cur_cmd, cur_in[6];    /* this selection's command and the bytes after its 00h */
static int watchdog_armed;
static uint64_t last_pad_byte;

static unsigned slot(void) { return (ctrl >> 13) & 1u; }
static int selected(void) { return (ctrl & 0x0002u) != 0; }

static uint64_t bit_cycles(void) {
    static const unsigned factor[4] = {1, 1, 16, 64};
    uint64_t cycles = (uint64_t)baud * factor[mode & 3u];
    return cycles ? cycles : 1;
}

static void reschedule(void) {
    uint64_t next = transfer_end;
    if (ack_start < next) next = ack_start;
    if (ack_end < next) next = ack_end;
    psx_schedule(PSX_EVENT_SIO0, next);
}

/* A selection ended (/JOYn high, another slot, or a reset): note what was said, start afresh. */
static void end_selection(uint32_t pc) {
    if (exchanged) {
        char line[160];
        int n = snprintf(line, sizeof line, "SIO0 slot %u:", (unsigned)(last_slot < 0 ? 0 : last_slot) + 1);
        for (unsigned i = 0; i < exchanged && i < 8; i++)
            n += snprintf(line + n, sizeof line - (size_t)n, " %02x>%02x", sent[i], received[i]);
        snprintf(line + n, sizeof line - (size_t)n, "%s (%u ACK)", exchanged > 8 ? " ..." : "", acks);
        psx_trace_event(pc, "%s", line);
        if (device == DEV_DONE && sent[0] == 0x01) pad_reads[last_slot & 1]++;
        else unanswered[last_slot & 1]++;
        if (last_slot == 0 && exchanged >= 2 && sent[0] == 0x01) commands[sent[1]]++;
    }
    if (pend_config >= 0) {
        pad_config = pend_config;
        if (pad_config) watchdog_armed = 1;
        pend_config = -1;
    }
    if (pend_analog >= 0) { pad_analog = pend_analog; pend_analog = -1; }
    if (pend_align) { memcpy(pad_align, pend_align_bytes, sizeof pad_align); pend_align = 0; }
    device = DEV_NONE;
    step = 0;
    exchanged = acks = 0;
}

/* How long a normal-mode reply is: nine bytes in analog mode; in digital mode, five, or more when
 * the rumble mapping (4Dh) uses the later read bytes (the ID's low nibble grows with it). */
static unsigned pad_length(void) {
    if (pad_analog) return 9;
    if (pad_align[4] != 0xFF || pad_align[5] != 0xFF) return 9;
    if (pad_align[2] != 0xFF || pad_align[3] != 0xFF) return 7;
    return 5;
}

static uint8_t pad_id(void) {
    if (pad_config) return 0xF3;
    if (pad_analog) return 0x73;
    return (uint8_t)(0x40u + (pad_length() - 3) / 2);
}

/* One of the data bytes (transfer positions 3 on) of the current command's reply. */
static uint8_t data_byte(unsigned pos) {
    unsigned s = slot();
    if (cur_cmd == 0x42 || (cur_cmd == 0x43 && !pad_config)) {
        uint16_t pressed = psx_pad_buttons[s];
        if (!pad_analog && !pad_config) pressed &= (uint16_t)~(PSX_PAD_L3 | PSX_PAD_R3);
        uint16_t pad = (uint16_t)~pressed;      /* the pad sends 0 for a pressed button */
        if (pos == 3) return (uint8_t)pad;
        if (pos == 4) return (uint8_t)(pad >> 8);
        if (!(pad_analog || pad_config)) return 0x00;
        const uint8_t *sticks = s == 0 ? psx_pad_sticks : psx_pad_sticks_p2;
        return pos <= 8 ? sticks[pos - 5] : 0x80;   /* right X, right Y, left X, left Y */
    }
    switch (cur_cmd) {                          /* config mode from here */
    case 0x45:                                  /* type, modes, LED, actuators, combiner lists */
        switch (pos) {
        case 3: return 0x01;
        case 4: return 0x02;
        case 5: return pad_analog ? 0x01 : 0x00;
        case 6: return 0x02;
        case 7: return 0x01;
        default: return 0x00;
        }
    case 0x46: {                                /* one actuator's function, sub-type, size, power */
        static const uint8_t actuators[2][4] = {{0x01, 0x02, 0x00, 0x0A}, {0x01, 0x01, 0x01, 0x14}};
        if (pos < 5 || cur_in[0] > 1) return 0x00;
        return actuators[cur_in[0]][pos - 5];
    }
    case 0x47:                                  /* combiner list 0: the two actuators */
        if (cur_in[0] != 0) return 0x00;
        return pos == 5 ? 0x02 : pos == 7 ? 0x01 : 0x00;
    case 0x48:
        return pos == 7 && cur_in[0] <= 1 ? 0x01 : 0x00;
    case 0x4C:                                  /* one mode's extended ID nibble */
        return pos == 6 ? (cur_in[0] == 0 ? 0x04 : cur_in[0] == 1 ? 0x07 : 0x00) : 0x00;
    case 0x4D:                                  /* the old rumble mapping */
        return pad_align[pos - 3];
    default:                                    /* 43h in config mode, 44h, and the unused commands */
        return 0x00;
    }
}

/* What a data byte sent to the pad asks it to change, noted for the end of the selection. */
static void take_byte(unsigned pos, uint8_t byte) {
    cur_in[pos - 3] = byte;
    if (cur_cmd == 0x43 && pos == 3) {
        if (!pad_config && byte == 0x01) pend_config = 1;
        if (pad_config && byte == 0x00) pend_config = 0;
    }
    if (cur_cmd == 0x44 && pos == 3 && byte <= 0x01) pend_analog = byte;
    if (cur_cmd == 0x4D) { pend_align_bytes[pos - 3] = byte; pend_align = 1; }
}

/* The selected slot's answer to one byte: what it sends back, and whether it pulls /ACK. */
static uint8_t answer(uint8_t byte, int *ack) {
    *ack = 0;
    if (!psx_pad_connected[slot()]) return 0xFF;   /* nothing plugged in on this slot */
    unsigned pos = (unsigned)step++;
    if (pos == 0) {
        if (byte != 0x01) { device = DEV_NONE; step = 99; return 0xFF; }   /* 81h: a memory card's address */
        device = DEV_PAD;
        cur_cmd = 0;
        *ack = 1;
        return 0xFF;
    }
    if (device != DEV_PAD && device != DEV_DONE) return 0xFF;
    if (pos == 1) {
        cur_cmd = byte;
        if (!pad_config && byte != 0x42 && byte != 0x43) { step = 99; return 0xFF; }
        *ack = 1;
        return pad_id();
    }
    unsigned length = pad_config ? 9 : pad_length();
    if (pos >= length) { step = 99; return 0xFF; }
    if (pos >= 3) take_byte(pos, byte);
    if (pos + 1 < length) *ack = 1;                /* no /ACK after the last byte */
    else if (cur_cmd == 0x42 || (cur_cmd == 0x43 && !pad_config)) device = DEV_DONE;
    if (pos == 2) return 0x5A;                     /* ID high byte */
    return data_byte(pos);
}

static void start_transfer(psx_cpu *c, uint8_t byte) {
    busy = 1;
    tx_byte = byte;
    transfer_end = c->cycles + 8 * bit_cycles();
    reschedule();
}

void psx_sio0_reset(void) {
    ctrl = mode = 0;
    baud = 0x0088;
    irq_flag = ack_low = 0;
    rx_count = 0;
    busy = tx_queued = 0;
    transfer_end = ack_start = ack_end = UINT64_MAX;
    device = DEV_NONE;
    step = 0;
    exchanged = acks = 0;
    last_slot = -1;
    memset(pad_reads, 0, sizeof pad_reads);
    memset(unanswered, 0, sizeof unanswered);
    memset(commands, 0, sizeof commands);
    pad_config = pad_analog = 0;
    memset(pad_align, 0xFF, sizeof pad_align);
    pend_config = pend_analog = -1;
    pend_align = 0;
    watchdog_armed = 0;
    last_pad_byte = 0;
    psx_schedule(PSX_EVENT_SIO0, UINT64_MAX);
}

void psx_sio0_event(psx_cpu *c, uint64_t now) {
    if (watchdog_armed && last_pad_byte && now - last_pad_byte > 33868800u && (pad_config || pad_analog)) {
        pad_config = pad_analog = 0;            /* a second of silence resets the pad to digital */
        memset(pad_align, 0xFF, sizeof pad_align);
    }
    if (transfer_end <= now) {
        transfer_end = UINT64_MAX;
        busy = 0;
        int ack = 0;
        if (selected() && slot() == 0) last_pad_byte = now;
        uint8_t reply = selected() ? answer(tx_byte, &ack) : 0xFF;
        if (exchanged < sizeof sent) { sent[exchanged] = tx_byte; received[exchanged] = reply; }
        exchanged++;
        if (selected() || (ctrl & 0x0004u)) {      /* RX FIFO, if /JOYn or RXEN */
            if (rx_count < sizeof rx) rx[rx_count++] = reply;
            else rx[sizeof rx - 1] = reply;
            unsigned want = 1u << ((ctrl >> 8) & 3u);
            if ((ctrl & 0x0800u) && rx_count >= want) { irq_flag = 1; psx_irq_raise(IRQ_SIO0); }
        }
        if (ctrl & 0x0400u) { irq_flag = 1; psx_irq_raise(IRQ_SIO0); }   /* TX interrupt */
        if (ack) { acks++; ack_start = now + ACK_DELAY; }
        if (tx_queued && (ctrl & 1u)) { tx_queued = 0; start_transfer(c, tx_next); }
    }
    if (ack_start <= now) {
        ack_start = UINT64_MAX;
        ack_low = 1;
        ack_end = now + ACK_LENGTH;
        if (ctrl & 0x1000u) { irq_flag = 1; psx_irq_raise(IRQ_SIO0); }
    }
    if (ack_end <= now) {
        ack_end = UINT64_MAX;
        ack_low = 0;
    }
    reschedule();
}

uint32_t psx_sio0_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c;
    switch (physical & 0xEu) {
    case 0x0: {                                    /* JOY_DATA: the oldest byte; more bytes preview the FIFO */
        uint32_t v = 0;
        for (int i = 0; i < size; i++) {
            uint8_t b = (unsigned)i < rx_count ? rx[i] : (rx_count ? rx[rx_count - 1] : 0xFF);
            v |= (uint32_t)b << (8 * i);
        }
        if (rx_count) { memmove(rx, rx + 1, --rx_count); }
        return v;
    }
    case 0x4: {                                    /* JOY_STAT */
        uint32_t s = 0;
        if (!tx_queued) s |= 0x0001u;              /* TX ready 1: a byte written now is taken */
        if (rx_count) s |= 0x0002u;
        if (!busy && !tx_queued) s |= 0x0004u;     /* TX ready 2: everything sent */
        if (ack_low) s |= 0x0080u;
        if (irq_flag) s |= 0x0200u;
        return s;
    }
    case 0x8: return mode;
    case 0xA: return ctrl;
    case 0xE: return baud;
    default: return 0;
    }
}

void psx_sio0_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)size;
    switch (physical & 0xEu) {
    case 0x0:                                      /* JOY_DATA */
        if (busy) { tx_next = (uint8_t)value; tx_queued = 1; }
        else if (ctrl & 1u) start_transfer(c, (uint8_t)value);
        else { tx_next = (uint8_t)value; tx_queued = 1; }   /* sent as soon as TXEN is set */
        break;
    case 0x8: mode = (uint16_t)value; break;
    case 0xA: {                                    /* JOY_CTRL */
        uint16_t v = (uint16_t)value;
        if (v & 0x0040u) {                         /* reset: most registers to zero */
            end_selection(c->pc);
            ctrl = mode = 0;
            irq_flag = 0;
            rx_count = 0;
            busy = tx_queued = 0;
            transfer_end = ack_start = ack_end = UINT64_MAX;
            ack_low = 0;
            reschedule();
            return;
        }
        if (v & 0x0010u) irq_flag = ack_low && (ctrl & 0x1000u);   /* acknowledge: not while /ACK is low */
        uint16_t old = ctrl;
        ctrl = v & (uint16_t)~0x0050u;
        int was = (old & 0x0002u) != 0, now = (ctrl & 0x0002u) != 0;
        if ((was && !now) || (was && now && ((old ^ ctrl) & 0x2000u))) end_selection(c->pc);
        if (now) last_slot = (int)slot();
        if ((ctrl & 1u) && tx_queued && !busy) { tx_queued = 0; start_transfer(c, tx_next); }
        break;
    }
    case 0xE: baud = (uint16_t)value; break;
    default: break;
    }
}

void psx_sio0_report(FILE *out) {
    fprintf(out, "controller port: slot 1 (analog pad): %llu reads, %llu unanswered selections; "
                 "slot 2 (empty): %llu reads, %llu unanswered selections\n",
            (unsigned long long)pad_reads[0], (unsigned long long)unanswered[0],
            (unsigned long long)pad_reads[1], (unsigned long long)unanswered[1]);
    int any = 0;
    for (unsigned i = 0; i < 256; i++) any |= commands[i] != 0;
    if (any) {
        fprintf(out, "  slot 1 commands after the address:");
        for (unsigned i = 0; i < 256; i++)
            if (commands[i]) fprintf(out, " %02x=%llu", i, (unsigned long long)commands[i]);
        fprintf(out, "\n");
    }
}
