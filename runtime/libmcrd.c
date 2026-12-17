/* psyq-recomp runtime: clean-room native libmcrd replacement (Phase 4).
 *
 * Implements the PSY-Q memory card high-level library boundary (MemCardInit/End/Start/Stop,
 * MemCardExist, MemCardAccept, MemCardReadFile, MemCardWriteFile, MemCardSync,
 * MemCardCreateFile, MemCardFormat, MemCardDeleteFile) directly over host memory card images
 * via runtime/card.c (psx_card_*), bypassing BIOS card events and SIO0 card traffic completely.
 */
#include <string.h>

#include "devices.h"

enum {
    MC_FUNC_EXIST      = 1,
    MC_FUNC_ACCEPT     = 2,
    MC_FUNC_READ_FILE  = 4,
    MC_FUNC_WRITE_FILE = 5,
};

enum {
    MC_ERR_NONE           = 0,
    MC_ERR_CARD_NOT_EXIST = 1,
    MC_ERR_CARD_INVALID   = 2,
    MC_ERR_NEW_CARD       = 3,
    MC_ERR_NOT_FORMAT     = 4,
    MC_ERR_FILE_NOT_EXIST = 5,
    MC_ERR_ALREADY_EXIST  = 6,
    MC_ERR_BLOCK_FULL     = 7,
};

static int started;
static int has_pending;
static uint32_t last_cmd;
static uint32_t last_rslt;
static int slot_accepted[2];

void psx_libmcrd_reset(void) {
    started = 0;
    has_pending = 0;
    last_cmd = 0;
    last_rslt = MC_ERR_NONE;
    slot_accepted[0] = 0;
    slot_accepted[1] = 0;
}

static int chan_to_slot(uint32_t chan, unsigned *out_slot) {
    /* Standard PS1 channels: 0x00 = port 1 (slot 0), 0x10 = port 2 (slot 1). */
    if ((chan & 0x0Fu) != 0u) return 0;
    unsigned s = chan >> 4;
    if (s > 1u) return 0;
    *out_slot = s;
    return 1;
}

static const char *strip_bu_prefix(const char *raw) {
    if ((raw[0] == 'b' || raw[0] == 'B') && (raw[1] == 'u' || raw[1] == 'U') &&
        raw[2] >= '0' && raw[2] <= '1' && raw[3] >= '0' && raw[3] <= '3' && raw[4] == ':')
        return raw + 5;
    return raw;
}

void psx_libmcrd_init(psx_cpu *c, uint32_t pc) {
    (void)pc;
    psx_libmcrd_reset();
    c->r[2] = 0u;
}

void psx_libmcrd_end(psx_cpu *c, uint32_t pc) {
    (void)pc;
    started = 0;
    has_pending = 0;
    c->r[2] = 0u;
}

void psx_libmcrd_start(psx_cpu *c, uint32_t pc) {
    (void)pc;
    started = 1;
    has_pending = 0;
    c->r[2] = 0u;
}

void psx_libmcrd_stop(psx_cpu *c, uint32_t pc) {
    (void)pc;
    started = 0;
    has_pending = 0;
    c->r[2] = 0u;
}

void psx_libmcrd_exist(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned slot = 0;
    uint32_t rslt = MC_ERR_CARD_NOT_EXIST;
    if (chan_to_slot(c->r[4], &slot) && psx_card_present(slot)) {
        rslt = slot_accepted[slot] ? MC_ERR_NONE : MC_ERR_NEW_CARD;
    }
    has_pending = 1;
    last_cmd = MC_FUNC_EXIST;
    last_rslt = rslt;
    c->r[2] = 1u;
}

void psx_libmcrd_accept(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned slot = 0;
    uint32_t rslt = MC_ERR_CARD_NOT_EXIST;
    if (chan_to_slot(c->r[4], &slot) && psx_card_present(slot)) {
        if (!psx_card_formatted(slot)) {
            rslt = MC_ERR_NOT_FORMAT;
        } else {
            slot_accepted[slot] = 1;
            rslt = MC_ERR_NONE;
        }
    }
    has_pending = 1;
    last_cmd = MC_FUNC_ACCEPT;
    last_rslt = rslt;
    c->r[2] = 1u;
}

void psx_libmcrd_read_file(psx_cpu *c, uint32_t pc) {
    unsigned slot = 0;
    uint32_t chan = c->r[4], fnam_addr = c->r[5], dst = c->r[6], ofs = c->r[7];
    uint32_t size = psx_lw(c, c->r[29] + 16u, pc);
    uint32_t rslt = MC_ERR_CARD_NOT_EXIST;
    if (chan_to_slot(chan, &slot) && psx_card_present(slot)) {
        if (!psx_card_formatted(slot)) {
            rslt = MC_ERR_NOT_FORMAT;
        } else {
            char raw[64];
            psx_guest_string(fnam_addr, raw, sizeof raw);
            psx_card_entry entry;
            if (!psx_card_lookup(slot, strip_bu_prefix(raw), &entry) || entry.deleted) {
                rslt = MC_ERR_FILE_NOT_EXIST;
            } else {
                uint8_t chunk[256];
                uint32_t done = 0;
                while (done < size) {
                    uint32_t step = size - done;
                    if (step > sizeof chunk) step = (uint32_t)sizeof chunk;
                    uint32_t got = psx_card_file_read(slot, &entry, ofs + done, chunk, step);
                    if (got == 0) break;
                    psx_guest_write(dst + done, chunk, got);
                    done += got;
                }
                psx_note_progress();
                rslt = MC_ERR_NONE;
            }
        }
    }
    has_pending = 1;
    last_cmd = MC_FUNC_READ_FILE;
    last_rslt = rslt;
    c->r[2] = 1u;
}

void psx_libmcrd_write_file(psx_cpu *c, uint32_t pc) {
    unsigned slot = 0;
    uint32_t chan = c->r[4], fnam_addr = c->r[5], src = c->r[6], ofs = c->r[7];
    uint32_t size = psx_lw(c, c->r[29] + 16u, pc);
    uint32_t rslt = MC_ERR_CARD_NOT_EXIST;
    if (chan_to_slot(chan, &slot) && psx_card_present(slot)) {
        if (!psx_card_formatted(slot)) {
            rslt = MC_ERR_NOT_FORMAT;
        } else {
            char raw[64];
            psx_guest_string(fnam_addr, raw, sizeof raw);
            psx_card_entry entry;
            if (!psx_card_lookup(slot, strip_bu_prefix(raw), &entry) || entry.deleted) {
                rslt = MC_ERR_FILE_NOT_EXIST;
            } else {
                uint8_t chunk[256];
                uint32_t done = 0;
                while (done < size) {
                    uint32_t step = size - done;
                    if (step > sizeof chunk) step = (uint32_t)sizeof chunk;
                    psx_guest_read(src + done, chunk, step);
                    uint32_t put = psx_card_file_write(slot, &entry, ofs + done, chunk, step);
                    if (put == 0) break;
                    done += put;
                }
                psx_note_progress();
                rslt = MC_ERR_NONE;
            }
        }
    }
    has_pending = 1;
    last_cmd = MC_FUNC_WRITE_FILE;
    last_rslt = rslt;
    c->r[2] = 1u;
}

void psx_libmcrd_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t cmds_addr = c->r[5], rslt_addr = c->r[6];
    if (!has_pending) {
        c->r[2] = 0xFFFFFFFFu;   /* no pending / finished async command */
        return;
    }
    if (cmds_addr) psx_guest_write(cmds_addr, &last_cmd, 4u);
    if (rslt_addr) psx_guest_write(rslt_addr, &last_rslt, 4u);
    has_pending = 0;
    c->r[2] = 1u;                /* completed */
}

void psx_libmcrd_create_file(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned slot = 0;
    uint32_t chan = c->r[4], fnam_addr = c->r[5], blocks = c->r[6];
    if (!chan_to_slot(chan, &slot) || !psx_card_present(slot)) {
        c->r[2] = MC_ERR_CARD_NOT_EXIST;
        return;
    }
    if (!psx_card_formatted(slot)) {
        c->r[2] = MC_ERR_NOT_FORMAT;
        return;
    }
    char raw[64];
    psx_guest_string(fnam_addr, raw, sizeof raw);
    const char *name = strip_bu_prefix(raw);
    int err = psx_card_create(slot, name, blocks ? blocks : 1u);
    if (err == 0) c->r[2] = MC_ERR_NONE;
    else if (err == 0x11) c->r[2] = MC_ERR_ALREADY_EXIST;
    else if (err == 0x1C) c->r[2] = MC_ERR_BLOCK_FULL;
    else c->r[2] = MC_ERR_CARD_INVALID;
}

void psx_libmcrd_format(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned slot = 0;
    if (!chan_to_slot(c->r[4], &slot) || !psx_card_present(slot)) {
        c->r[2] = MC_ERR_CARD_NOT_EXIST;
        return;
    }
    psx_card_format(slot);
    psx_note_progress();
    slot_accepted[slot] = 1;
    c->r[2] = MC_ERR_NONE;
}

void psx_libmcrd_delete_file(psx_cpu *c, uint32_t pc) {
    (void)pc;
    unsigned slot = 0;
    if (!chan_to_slot(c->r[4], &slot) || !psx_card_present(slot)) {
        c->r[2] = MC_ERR_CARD_NOT_EXIST;
        return;
    }
    if (!psx_card_formatted(slot)) {
        c->r[2] = MC_ERR_NOT_FORMAT;
        return;
    }
    char raw[64];
    psx_guest_string(c->r[5], raw, sizeof raw);
    c->r[2] = psx_card_delete(slot, strip_bu_prefix(raw)) == 0 ? MC_ERR_NONE : MC_ERR_FILE_NOT_EXIST;
}
