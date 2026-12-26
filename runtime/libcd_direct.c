/* psyq-recomp runtime: clean-room direct-disc libcd replacement (Phase 4).
 *
 * Replaces the game-called CD-ROM library boundary directly over the host disc image
 * (psx_disc_read_sector / psx_disc_decode_xa_sector), with zero CD-ROM controller MMIO
 * (1F801800..1F801803) and zero DMA3 (1F8010B0..1F8010BF). Once a game routes its libcd
 * boundary here, the CD-ROM hardware model and DMA3 can be switched off
 * (--disable-device cdrom).
 *
 * Timing:
 * - By default, sector reads and STR movie streams pace at 1x/2x drive speed (75 or 150
 *   sectors/sec) through PSX_EVENT_LIBCD, keeping XA-ADPCM movie audio locked to the
 *   44.1 kHz SPU clock.
 * - With psx_libcd_direct_set_instant(1) (--instant-cd), non-streaming sector and file
 *   reads complete immediately without waiting for drive latency, while STR/XA streams
 *   still pace at drive speed so movies play at normal speed.
 */
#include <ctype.h>
#include <string.h>

#include "audio_pack.h"
#include "cdda.h"

/* ---- BCD / MSF helpers (psx-spx "CDROM Sector Addressing") ------------------------------------- */
static uint8_t to_bcd(unsigned v) { return (uint8_t)(((v / 10u) << 4) | (v % 10u)); }
static unsigned from_bcd(uint8_t v) { return (v >> 4) * 10u + (v & 15u); }

static uint32_t loc_to_lba(const uint8_t loc[3]) {
    unsigned m = from_bcd(loc[0]), s = from_bcd(loc[1]), f = from_bcd(loc[2]);
    return (m * 60u + s) * 75u + f - 150u;
}

static void lba_to_loc(uint32_t lba, uint8_t out[4]) {
    uint32_t total = lba + 150u;
    out[0] = to_bcd(total / 4500u);
    out[1] = to_bcd((total / 75u) % 60u);
    out[2] = to_bcd(total % 75u);
    out[3] = 0u;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- direct-disc drive and streaming ring state ------------------------------------------------ */
enum {
    STAT_MOTOR   = 0x02,
    STAT_READING = 0x20,
    STAT_PLAYING = 0x80,
};

static int instant_reads;
static uint8_t cd_mode;           /* bit 7: 2x, bit 6: XA-ADPCM, bit 5: whole 2340B, bit 3: filter, bit 2: report, bit 1: auto-pause */
static uint8_t filter_file, filter_chan;
static uint8_t cd_mix[4];
static uint32_t setloc_lba, cur_lba, xa_start_lba;
static int setloc_pending;
static int reading;               /* 0 idle, 1 ReadN, 2 ReadS */
static int playing;               /* 1 during Red Book CD-DA playback */
static unsigned cdda_report_tick;
static int xa_muted;
static int xa_using_pack;

/* Cached ISO 9660 file LBA ranges for resolving enclosing .XA file start LBA. */
enum { ISO_RANGE_CAP = 128 };
static struct { uint32_t lba, end_lba; } iso_ranges[ISO_RANGE_CAP];
static unsigned iso_range_count;
static int iso_root_indexed;
static uint8_t last_sector[2352];
static unsigned sector_pos;
static int sector_ready;
static uint8_t last_result[8];
static unsigned last_result_len;
static uint32_t sync_cb, data_cb;

/* Async CdRead / CdReadFile sector pump (paced by PSX_EVENT_LIBCD unless instant_reads is on). */
static uint32_t file_read_lba;
static uint32_t file_read_dst;
static uint32_t file_read_rem;
static uint32_t file_read_off = 24u;
static uint32_t file_read_stride = 2048u;

/* The STR movie ring, in RAM the game gives: a header for each slot, then the slots' data. A header is the
 * sector's own, except that the first halfword says what the slot holds, and that the last word has the sector's
 * place on the disc when the game reads whole sectors. The game can read both. */
enum {
    SLOT_FREE,
    SLOT_SKIPPED,                 /* no room for a frame here: the next one is at slot 0 */
    SLOT_FRAME,                   /* the first slot of a complete frame */
    SLOT_PART,
    SLOT_TAKEN,                   /* the first slot of the frame the game has */
    SLOT_HEADER = 32,
    SLOT_POSITION = 28,
    SLOT_DATA = 2016,
};
static uint32_t ring_base, ring_slots;
static uint32_t ring_write, ring_read;        /* where the next frame goes, and where the game takes one */
static uint32_t frame_number, frame_stored;   /* the frame now arriving, and how many of its sectors are in */
static int frame_refused;                     /* the last sector was a frame's first, and there was no room */
static int stream_active;
static int stream_waiting;                    /* for the start frame */
static int stream_full;                       /* with no end frame, the ring is filled once */
static uint32_t stream_start, stream_end;     /* frame numbers; 0 for none */
static uint32_t frame_cb, end_cb;
static uint64_t next_sector_at = UINT64_MAX;

static uint32_t sector_cycles(void) {
    return (cd_mode & 0x80u) ? (33868800u / 150u) : (33868800u / 75u);
}

static uint8_t drive_status(void) {
    return (uint8_t)(STAT_MOTOR | (reading ? STAT_READING : 0) | (playing ? STAT_PLAYING : 0));
}

void psx_libcd_direct_set_instant(int on) { instant_reads = on ? 1 : 0; }

static uint32_t slot_header(uint32_t slot) { return ring_base + slot * SLOT_HEADER; }
static uint32_t slot_data(uint32_t slot) { return ring_base + ring_slots * SLOT_HEADER + slot * SLOT_DATA; }

static int slot_holds(uint32_t slot, uint16_t what) {
    uint16_t state;
    if (slot >= ring_slots) return 0;
    psx_guest_read(slot_header(slot), &state, sizeof state);
    return state == what;
}

static void mark_slots(uint32_t slot, uint32_t count, uint16_t what) {
    for (; count > 0 && slot < ring_slots; slot++, count--) psx_guest_write(slot_header(slot), &what, sizeof what);
}

static void ring_clear(void) {
    mark_slots(0, ring_slots, SLOT_FREE);
    ring_write = ring_read = 0;
    frame_stored = 0;
    frame_refused = 0;
}

void psx_libcd_direct_reset(void) {
    cd_mode = 0x20u;
    filter_file = filter_chan = 0;
    memset(cd_mix, 0x80, sizeof cd_mix);
    setloc_lba = cur_lba = xa_start_lba = 0;
    setloc_pending = 0;
    reading = 0;
    playing = 0;
    cdda_report_tick = 0;
    xa_muted = 0;
    xa_using_pack = 0;
    iso_range_count = 0;
    iso_root_indexed = 0;
    psx_audio_pack_xa_reset();
    memset(last_sector, 0, sizeof last_sector);
    sector_pos = 0;
    sector_ready = 0;
    memset(last_result, 0, sizeof last_result);
    last_result[0] = STAT_MOTOR;
    last_result_len = 1u;
    sync_cb = data_cb = 0;
    file_read_lba = file_read_dst = file_read_rem = 0;
    file_read_off = 24u;
    file_read_stride = 2048u;
    ring_base = ring_slots = 0;
    ring_clear();
    stream_active = stream_waiting = stream_full = 0;
    stream_start = stream_end = 0;
    frame_cb = end_cb = 0;
    next_sector_at = UINT64_MAX;
    psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
}

/* There is no room for a sector: it is lost. With no end frame set, that is the end of the stream. */
static void ring_full(psx_cpu *c, uint32_t pc) {
    if (stream_end || stream_full) return;
    stream_full = 1;
    psx_libetc_deliver(c, pc, IRQ_CDROM, end_cb, 0, NULL);
}

/* One data sector of a stream (psx-spx, "CDROM File Video STR Streaming"). What is kept and when the game is
 * told is what the original does with made-up streams: it waits for the start frame, keeps whole frames up to
 * the end frame, which it does not keep, and then waits for the start frame again. */
static void stream_sector(psx_cpu *c, uint32_t pc, const uint8_t raw[2352]) {
    const uint8_t *header = raw + 24;
    uint32_t sector = le16(header + 4), sectors = le16(header + 6), number = le32(header + 8);
    uint32_t slot = ring_write + frame_stored;
    uint16_t part = SLOT_PART;
    if (!ring_slots || stream_full || le16(header) != 0x0160u) return;
    if (!slot_holds(slot, SLOT_FREE)) { ring_full(c, pc); return; }
    if (stream_waiting && stream_start && number != stream_start) return;
    stream_waiting = 0;
    if (frame_refused || sector != frame_stored || (sector && number != frame_number)) {
        mark_slots(ring_write, frame_stored, SLOT_FREE);                     /* the frame is lost, and this sector */
        frame_stored = 0;
        frame_refused = 0;
        return;
    }
    if (sector == 0) {
        if (stream_end && number >= stream_end) {
            stream_waiting = 1;
            psx_libetc_deliver(c, pc, IRQ_CDROM, end_cb, 0, NULL);
            return;
        }
        if (slot + sectors >= ring_slots) {                 /* frames do not wrap, and the last slot stays free */
            frame_refused = slot == 0 || !slot_holds(0, SLOT_FREE);
            if (!stream_end || !frame_refused) mark_slots(slot, 1, SLOT_SKIPPED);
            if (!stream_end || frame_refused) { ring_full(c, pc); return; }
            slot = ring_write = 0;
        }
        frame_number = number;
    }
    psx_guest_write(slot_header(slot), header, SLOT_HEADER);
    psx_guest_write(slot_header(slot), &part, sizeof part);
    if (cd_mode & 0x20u) psx_guest_write(slot_header(slot) + SLOT_POSITION, raw + 12, 4u);
    psx_guest_write(slot_data(slot), header + SLOT_HEADER, SLOT_DATA);
    if (++frame_stored < sectors) return;
    mark_slots(ring_write, 1, SLOT_FRAME);
    ring_write += frame_stored;
    frame_stored = 0;
    psx_libetc_deliver(c, pc, IRQ_CDROM, frame_cb, 0, NULL);
}

/* Until the game sets callbacks of its own, CdInit's deliver the BIOS event of class F0000003h: 20h for a
 * finished command, 40h for data. They are addresses in the kernel area, so a game can put them back. */
enum { DEFAULT_SYNC = 0x80008D00u, DEFAULT_READY = 0x80008D04u, CD_EVENTS = 0xF0000003u };

static void default_callback(psx_cpu *c, uint32_t address, uint32_t pc) {
    c->r[4] = CD_EVENTS;
    c->r[5] = ((address ^ DEFAULT_SYNC) & 0xFFFFu) == 0 ? 0x20u : 0x40u;
    psx_bios_call(c, 'B', 0x07, pc);                   /* DeliverEvent(class, spec) */
}

/* Is the game waiting to be told, by a callback of its own or by events? */
static int listening(uint32_t function) {
    if (function == DEFAULT_SYNC || function == DEFAULT_READY) return psx_bios_event_open(CD_EVENTS);
    return function != 0;
}

/* Tell it of a finished command (code 2) or of a sector or report (1), from the CD interrupt. */
static void notify(psx_cpu *c, uint32_t pc, uint32_t function, uint32_t code, const uint8_t result[8]) {
    if (listening(function)) psx_libetc_deliver(c, pc, IRQ_CDROM, function, code, result);
}

static void record_iso_range(uint32_t lba, uint32_t size) {
    uint32_t nsec = (size + 2047u) / 2048u;
    if (!nsec) return;
    uint32_t end = lba + nsec;
    for (unsigned i = 0; i < iso_range_count; i++) {
        if (iso_ranges[i].lba == lba && iso_ranges[i].end_lba == end) return;
    }
    if (iso_range_count < ISO_RANGE_CAP) {
        iso_ranges[iso_range_count].lba = lba;
        iso_ranges[iso_range_count].end_lba = end;
        iso_range_count++;
    }
}

static void index_iso_root_once(void) {
    if (iso_root_indexed) return;
    iso_root_indexed = 1;
    uint8_t pvd[2352];
    if (!psx_disc_read_sector(16u, pvd)) return;
    if (pvd[24] != 1u || memcmp(pvd + 25, "CD001", 5) != 0) return;
    const uint8_t *root = pvd + 24 + 156;
    uint32_t dir_lba = le32(root + 2);
    uint32_t dir_size = le32(root + 10);
    uint32_t nsec = (dir_size + 2047u) / 2048u;
    uint8_t raw[2352];
    for (uint32_t s = 0; s < nsec && s < 16u; s++) {
        if (!psx_disc_read_sector(dir_lba + s, raw)) break;
        const uint8_t *blk = raw + 24;
        uint32_t off = 0;
        while (off < 2048u) {
            uint8_t rlen = blk[off];
            if (rlen == 0u || off + rlen > 2048u || rlen < 34u) break;
            if (!(blk[off + 25] & 0x02u)) record_iso_range(le32(blk + off + 2), le32(blk + off + 10));
            off += rlen;
        }
    }
}

static uint32_t resolve_xa_file_lba(uint32_t lba) {
    index_iso_root_once();
    for (unsigned i = 0; i < iso_range_count; i++) {
        if (lba >= iso_ranges[i].lba && lba < iso_ranges[i].end_lba) return iso_ranges[i].lba;
    }
    return 0u;
}

/* Pull one sector from the disc image: XA audio goes straight to the SPU; video and data go
 * to the STR ring or last_sector, and data_cb is told. */
static void step_sector(psx_cpu *c, uint32_t pc, int fire_cb) {
    uint8_t raw[2352];
    uint32_t sec_lba = cur_lba;
    psx_disc_read_sector(cur_lba, raw);
    cur_lba++;

    uint8_t submode = raw[18];
    int xa_audio = (cd_mode & 0x40u) && (submode & 0x04u) && (submode & 0x20u) &&
                   (!(cd_mode & 0x08u) || (raw[16] == filter_file && raw[17] == filter_chan));
    if (xa_audio) {
        if (!xa_muted) {
            if (psx_audio_pack_xa_count() > 0u) {
                static int16_t pack_pcm[9408 * 2];
                uint8_t coding = raw[19];
                int stereo = coding & 1, eight_bit = (coding >> 4) & 1;
                unsigned xa_rate = ((coding >> 2) & 1) ? 18900u : 37800u;
                unsigned xa_pairs = eight_bit ? (stereo ? 1008u : 2016u) : (stereo ? 2016u : 4032u);
                unsigned out_pairs = (unsigned)((uint64_t)xa_pairs * 44100u / xa_rate);
                uint32_t file_lba = resolve_xa_file_lba(sec_lba);
                if (out_pairs <= 9408u &&
                    psx_audio_pack_xa_sector(xa_start_lba, file_lba, raw[16], raw[17], pack_pcm, out_pairs)) {
                    psx_spu_cd_samples(pack_pcm, out_pairs, 44100u);
                    psx_disc_note_xa_sector();
                    xa_using_pack = 1;
                    return;
                }
            }
            if (xa_using_pack) {
                psx_disc_reset_xa();
                xa_using_pack = 0;
            }
            psx_disc_decode_xa_sector(raw);
        }
        return;
    }
    if (stream_active) {
        stream_sector(c, pc, raw);
        return;
    }
    memcpy(last_sector, raw, sizeof last_sector);
    sector_pos = 0;
    sector_ready = 1;
    if (fire_cb) {
        uint8_t st[8] = {drive_status(), 0, 0, 0, 0, 0, 0, 0};
        notify(c, pc, data_cb, 1u, st);   /* CdlDataReady */
    }
}

void psx_libcd_direct_event(psx_cpu *c, uint64_t when) {
    if (file_read_rem > 0) {
        uint8_t raw[2352];
        psx_disc_read_sector(file_read_lba++, raw);
        psx_guest_write(file_read_dst, raw + file_read_off, file_read_stride);
        file_read_dst += file_read_stride;
        file_read_rem--;
        if (file_read_rem > 0 || reading || playing) {
            next_sector_at += sector_cycles();
            if (next_sector_at <= when) next_sector_at = when + sector_cycles();
            psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
        } else {
            next_sector_at = UINT64_MAX;
            psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        }
        return;
    }
    if (playing) {
        unsigned tr_before = 1u, tr_after = 1u;
        psx_disc_track_at(cur_lba, &tr_before, NULL);
        int mix_silent = (cd_mix[0] | cd_mix[1] | cd_mix[2] | cd_mix[3]) == 0;
        psx_disc_play_cdda_sector(cur_lba, xa_muted || mix_silent, 1);
        uint32_t played_lba = cur_lba;
        cur_lba++;
        psx_disc_track_at(cur_lba, &tr_after, NULL);
        if ((cd_mode & 0x02u) && (cur_lba >= psx_disc_track_start(0) || tr_after != tr_before)) {
            playing = 0;
            next_sector_at = UINT64_MAX;
            psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
            uint8_t st[8] = {drive_status(), 0, 0, 0, 0, 0, 0, 0};
            notify(c, c->pc, data_cb, 4u, st);   /* CdlDataEnd */
            return;
        }
        if ((cd_mode & 0x04u) && ((cdda_report_tick++ & 15u) == 0u) && psx_disc_track_count() > 1u) {
            uint32_t abs_sec = played_lba + 150u;
            uint8_t rep[8] = {drive_status(), to_bcd(tr_before), 1u,
                              to_bcd(abs_sec / 4500u), to_bcd((abs_sec / 75u) % 60u), to_bcd(abs_sec % 75u), 0u, 0u};
            notify(c, c->pc, data_cb, 1u, rep);  /* CdlDataReady report */
        }
        if (playing) {
            next_sector_at += 33868800u / 75u;
            if (next_sector_at <= when) next_sector_at = when + 33868800u / 75u;
            psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
        } else {
            next_sector_at = UINT64_MAX;
            psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        }
        return;
    }
    if (!reading) {
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        return;
    }
    step_sector(c, c->pc, 1);
    if (reading) {
        next_sector_at += sector_cycles();
        if (next_sector_at <= when) next_sector_at = when + sector_cycles();
        psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
    } else {
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
    }
}

/* ---- ISO 9660 directory lookup straight from the host disc image ------------------------------- */
static int iso_name_eq(const char *iso_name, size_t iso_len, const char *want, size_t want_len) {
    /* Compare case-insensitively; if `want` omits ";1", allow matching an ISO name ending with ";1". */
    int want_has_ver = 0;
    for (size_t i = 0; i < want_len; i++) if (want[i] == ';') { want_has_ver = 1; break; }
    if (!want_has_ver) {
        for (size_t i = 0; i < iso_len; i++) {
            if (iso_name[i] == ';') { iso_len = i; break; }
        }
    }
    if (iso_len != want_len) return 0;
    for (size_t i = 0; i < iso_len; i++) {
        if (toupper((unsigned char)iso_name[i]) != toupper((unsigned char)want[i])) return 0;
    }
    return 1;
}

typedef struct iso_entry {
    uint32_t lba;
    uint32_t size;
    uint8_t flags;
    char name[16];
} iso_entry;

static int iso_find_in_dir(uint32_t dir_lba, uint32_t dir_size, const char *comp, size_t comp_len, iso_entry *out) {
    uint32_t nsec = (dir_size + 2047u) / 2048u;
    uint8_t raw[2352];
    for (uint32_t s = 0; s < nsec; s++) {
        if (!psx_disc_read_sector(dir_lba + s, raw)) return 0;
        const uint8_t *blk = raw + 24;
        uint32_t off = 0;
        while (off < 2048u) {
            uint8_t rlen = blk[off];
            if (rlen == 0) break;
            if (off + rlen > 2048u || rlen < 34u) break;
            uint8_t nlen = blk[off + 32];
            const char *name = (const char *)(blk + off + 33);
            if (iso_name_eq(name, nlen, comp, comp_len)) {
                out->lba = le32(blk + off + 2);
                out->size = le32(blk + off + 10);
                out->flags = blk[off + 25];
                memset(out->name, 0, sizeof out->name);
                size_t copy = nlen < sizeof out->name - 1 ? nlen : sizeof out->name - 1;
                for (size_t i = 0; i < copy; i++) out->name[i] = (char)toupper((unsigned char)name[i]);
                return 1;
            }
            off += rlen;
        }
    }
    return 0;
}

static int iso_lookup(const char *path, iso_entry *out) {
    uint8_t pvd[2352];
    if (!psx_disc_read_sector(16u, pvd)) return 0;
    if (pvd[24] != 1u || memcmp(pvd + 25, "CD001", 5) != 0) return 0;
    const uint8_t *root = pvd + 24 + 156;
    uint32_t dir_lba = le32(root + 2);
    uint32_t dir_size = le32(root + 10);

    const char *p = path;
    while (*p == '\\' || *p == '/') p++;
    if (!*p) return 0;

    iso_entry cur;
    memset(&cur, 0, sizeof cur);
    while (*p) {
        size_t len = 0;
        while (p[len] && p[len] != '\\' && p[len] != '/') len++;
        if (!iso_find_in_dir(dir_lba, dir_size, p, len, &cur)) return 0;
        p += len;
        while (*p == '\\' || *p == '/') p++;
        if (*p) {
            if (!(cur.flags & 0x02u)) return 0;
            dir_lba = cur.lba;
            dir_size = cur.size;
        }
    }
    *out = cur;
    if (!(cur.flags & 0x02u)) record_iso_range(cur.lba, cur.size);
    return 1;
}

/* ---- public native libcd entry points ---------------------------------------------------------- */
/* CdInit() sets callbacks up first, like every library's init, and lets the CD interrupt through. */
void psx_libcd_direct_init(psx_cpu *c, uint32_t pc, uint32_t reset_cb_addr) {
    if (reset_cb_addr) psx_call(c, reset_cb_addr, pc);
    psx_libcd_direct_reset();
    psx_disc_reset_xa();
    psx_spu_enable_cd_audio();
    psx_register_native(DEFAULT_SYNC, default_callback);
    psx_register_native(DEFAULT_READY, default_callback);
    sync_cb = DEFAULT_SYNC;
    data_cb = DEFAULT_READY;
    psx_irq_set_mask(psx_i_mask | (1u << IRQ_CDROM));
    c->r[2] = 1u;
}

void psx_libcd_direct_int_to_pos(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t loc[4];
    lba_to_loc(c->r[4], loc);
    psx_guest_write(c->r[5], loc, 3u);
    c->r[2] = c->r[5];
}

void psx_libcd_direct_pos_to_int(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t loc[3];
    psx_guest_read(c->r[4], loc, 3u);
    c->r[2] = loc_to_lba(loc);
}

void psx_libcd_direct_mix(psx_cpu *c, uint32_t pc) {
    (void)pc;
    if (c->r[4]) psx_guest_read(c->r[4], cd_mix, sizeof cd_mix);
    c->r[2] = 1u;
}

void psx_libcd_direct_sync_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = sync_cb;
    sync_cb = c->r[4];
    c->r[2] = old;
}

void psx_libcd_direct_data_callback(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t old = data_cb;
    data_cb = c->r[4];
    c->r[2] = old;
}

/* The last command's result, always 8 bytes. */
static void write_result(uint32_t address, uint8_t all[8]) {
    memset(all, 0, 8);
    memcpy(all, last_result, last_result_len < 8u ? last_result_len : 8u);
    if (address) psx_guest_write(address, all, 8u);
}

static void run_control(psx_cpu *c, uint32_t pc, int wants_result) {
    uint8_t com = (uint8_t)(c->r[4] & 0xFFu);
    uint32_t param = c->r[5];
    uint32_t result = wants_result ? c->r[6] : 0u;

    /* Commands that take an optional CdlLOC parameter (Setloc-first, matching PSY-Q CdControl). */
    if (param && (com == 0x03u || com == 0x06u || com == 0x15u || com == 0x16u || com == 0x1Bu)) {
        uint8_t loc[3];
        psx_guest_read(param, loc, 3u);
        setloc_lba = loc_to_lba(loc);
        setloc_pending = 1;
    }

    int custom_result = 0;
    switch (com) {
    case 0x02u: /* CdlSetloc */
        if (param) {
            uint8_t loc[3];
            psx_guest_read(param, loc, 3u);
            setloc_lba = loc_to_lba(loc);
            setloc_pending = 1;
        }
        break;
    case 0x03u: /* CdlPlay (Red Book CD-DA) */
        if (setloc_pending) { cur_lba = setloc_lba; setloc_pending = 0; }
        file_read_rem = 0;
        reading = 0;
        stream_active = 0;
        sector_ready = 0;
        playing = 1;
        cdda_report_tick = 0;
        next_sector_at = c->cycles + 33868800u / 75u;
        psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
        break;
    case 0x06u: /* CdlReadN */
    case 0x1Bu: /* CdlReadS */
        if (setloc_pending) { cur_lba = setloc_lba; setloc_pending = 0; }
        psx_audio_pack_xa_reset();
        xa_start_lba = cur_lba;
        file_read_rem = 0;
        playing = 0;
        reading = (com == 0x1Bu) ? 2 : 1;
        sector_ready = 0;
        if (instant_reads && !stream_active && !listening(data_cb) && !(cd_mode & 0x40u)) {
            next_sector_at = UINT64_MAX;
        } else {
            next_sector_at = c->cycles + sector_cycles();
        }
        psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
        break;
    case 0x08u: /* CdlStop */
    case 0x09u: /* CdlPause */
    case 0x1Cu: /* CdlReset */
        psx_audio_pack_xa_reset();
        file_read_rem = 0;
        reading = 0;
        playing = 0;
        stream_active = 0;
        sector_ready = 0;
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        break;
    case 0x0Au: /* CdlInit */
        cd_mode = 0x20u;
        file_read_rem = 0;
        reading = 0;
        playing = 0;
        stream_active = 0;
        sector_ready = 0;
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        break;
    case 0x0Bu: xa_muted = 1; break;
    case 0x0Cu: xa_muted = 0; break;
    case 0x0Du: /* CdlSetfilter */
        if (param) {
            filter_file = (uint8_t)psx_lbu(c, param, pc);
            filter_chan = (uint8_t)psx_lbu(c, param + 1u, pc);
        }
        break;
    case 0x0Eu: /* CdlSetmode */
        if (param) cd_mode = (uint8_t)psx_lbu(c, param, pc);
        break;
    case 0x10u: /* CdlGetlocL */
        memcpy(last_result, last_sector + 12, 8u);
        last_result_len = 8u;
        custom_result = 1;
        break;
    case 0x11u: /* CdlGetlocP */ {
        unsigned tr = 1u;
        uint32_t relative = cur_lba, absolute = cur_lba + 150u;
        psx_disc_track_at(cur_lba, &tr, &relative);
        last_result[0] = to_bcd(tr);
        last_result[1] = 1u;
        last_result[2] = to_bcd(relative / 4500u);
        last_result[3] = to_bcd((relative / 75u) % 60u);
        last_result[4] = to_bcd(relative % 75u);
        last_result[5] = to_bcd(absolute / 4500u);
        last_result[6] = to_bcd((absolute / 75u) % 60u);
        last_result[7] = to_bcd(absolute % 75u);
        last_result_len = 8u;
        custom_result = 1;
        break;
    }
    case 0x13u: /* CdlGetTN */
        last_result[0] = drive_status();
        last_result[1] = 1u;
        last_result[2] = to_bcd(psx_disc_track_count());
        last_result_len = 3u;
        custom_result = 1;
        break;
    case 0x14u: /* CdlGetTD */ {
        unsigned track = param ? from_bcd((uint8_t)psx_lbu(c, param, pc)) : 0u;
        uint32_t at = psx_disc_track_start(track) + 150u;
        last_result[0] = drive_status();
        last_result[1] = to_bcd(at / 4500u);
        last_result[2] = to_bcd((at / 75u) % 60u);
        last_result_len = 3u;
        custom_result = 1;
        break;
    }
    case 0x15u: /* CdlSeekL */
    case 0x16u: /* CdlSeekP */
        if (setloc_pending) { cur_lba = setloc_lba; setloc_pending = 0; }
        file_read_rem = 0;
        reading = 0;
        playing = 0;
        stream_active = 0;
        sector_ready = 0;
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
        break;
    case 0x1Au: /* CdlGetID */ {
        static const uint8_t id[8] = {STAT_MOTOR, 0x00, 0x20, 0x00, 'S', 'C', 'E', 'A'};
        memcpy(last_result, id, 8u);
        last_result_len = 8u;
        custom_result = 1;
        break;
    }
    default:
        break;
    }

    if (!custom_result) {
        last_result[0] = drive_status();
        last_result_len = 1u;
    }
    uint8_t all[8];
    write_result(result, all);
    notify(c, pc, sync_cb, 2u, all);     /* CdlComplete */
    c->r[2] = 1u;
}

void psx_libcd_direct_control(psx_cpu *c, uint32_t pc)   { run_control(c, pc, 1); }
void psx_libcd_direct_control_f(psx_cpu *c, uint32_t pc) { run_control(c, pc, 0); }
void psx_libcd_direct_control_b(psx_cpu *c, uint32_t pc) { run_control(c, pc, 1); }

void psx_libcd_direct_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint8_t all[8];
    write_result(c->r[5], all);
    c->r[2] = 2u;   /* CdlComplete */
}

void psx_libcd_direct_ready(psx_cpu *c, uint32_t pc) {
    uint32_t mode = c->r[4], result = c->r[5];
    if (!sector_ready && mode == 0u && reading) {
        if (instant_reads && !stream_active && !listening(data_cb) && !(cd_mode & 0x40u)) {
            /* Pull sectors directly until a non-XA data sector lands. */
            for (unsigned guard = 0; guard < 1024u && reading && !sector_ready; guard++)
                step_sector(c, pc, 0);
        } else {
            while (reading && !sector_ready) psx_wait_event(c, pc);
        }
    }
    if (result) {
        uint8_t all[8] = {drive_status()};
        psx_guest_write(result, all, sizeof all);
    }
    c->r[2] = sector_ready ? 1u : 0u;   /* CdlDataReady or CdlNoIntr */
}

void psx_libcd_direct_get_sector(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t madr = c->r[4];
    uint32_t words = c->r[5];
    unsigned base_off = (cd_mode & 0x20u) ? 12u : 24u;
    unsigned off = base_off + sector_pos;
    unsigned avail = off < 2352u ? 2352u - off : 0u;
    uint32_t bytes = words * 4u;
    if (bytes > avail) bytes = avail;
    if (madr && bytes) psx_guest_write(madr, last_sector + off, bytes);
    sector_pos += bytes;
    sector_ready = 0;
    c->r[2] = 1u;
}

void psx_libcd_direct_data_sync(psx_cpu *c, uint32_t pc) {
    (void)pc;
    c->r[2] = 0u;   /* transfer already finished synchronously */
}

void psx_libcd_direct_search_file(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t fp = c->r[4], name_addr = c->r[5];
    char name[128];
    psx_guest_string(name_addr, name, sizeof name);
    iso_entry e;
    if (!iso_lookup(name, &e)) {
        c->r[2] = 0u;
        return;
    }
    uint8_t rec[24];
    memset(rec, 0, sizeof rec);
    lba_to_loc(e.lba, rec);
    rec[4] = (uint8_t)(e.size & 0xFFu);
    rec[5] = (uint8_t)((e.size >> 8) & 0xFFu);
    rec[6] = (uint8_t)((e.size >> 16) & 0xFFu);
    rec[7] = (uint8_t)((e.size >> 24) & 0xFFu);
    memcpy(rec + 8, e.name, 16u);
    psx_guest_write(fp, rec, sizeof rec);
    c->r[2] = fp;
}

void psx_libcd_direct_read_file(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t name_addr = c->r[4], dst = c->r[5], nbyte = c->r[6];
    char name[128];
    psx_guest_string(name_addr, name, sizeof name);
    iso_entry e;
    if (!iso_lookup(name, &e)) {
        c->r[2] = 0u;
        return;
    }
    uint32_t to_read = nbyte ? nbyte : e.size;
    uint32_t nsec = (to_read + 2047u) / 2048u;
    /* PSY-Q CdReadFile enables whole-sector mode (bit 5) to check sector headers and leaves it set. */
    cd_mode |= 0x20u;
    reading = 0;
    playing = 0;
    stream_active = 0;
    sector_ready = 0;
    file_read_off = 24u;
    file_read_stride = 2048u;
    if (instant_reads || nsec == 0) {
        uint8_t raw[2352];
        for (uint32_t s = 0; s < nsec; s++) {
            psx_disc_read_sector(e.lba + s, raw);
            psx_guest_write(dst + s * 2048u, raw + 24, 2048u);
        }
        file_read_rem = 0;
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
    } else {
        file_read_lba = e.lba;
        file_read_dst = dst;
        file_read_rem = nsec;
        next_sector_at = c->cycles + sector_cycles();
        psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
    }
    c->r[2] = to_read;
}

/* CdRead(sectors, address, mode) starts at the position last set, also when it has read from there before. */
void psx_libcd_direct_read(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t sectors = c->r[4], dst = c->r[5], mode = c->r[6];
    cur_lba = setloc_lba;
    setloc_pending = 0;
    uint32_t size_bits = mode & 0x30u;
    if (size_bits == 0x00u) {
        file_read_off = 24u;
        file_read_stride = 2048u;
    } else if (size_bits == 0x20u) {
        file_read_off = 12u;
        file_read_stride = 2340u;
    } else {
        file_read_off = 24u;
        file_read_stride = 2328u;
    }
    cd_mode = (uint8_t)((mode & 0xFFu) | 0x20u);
    reading = 0;
    playing = 0;
    stream_active = 0;
    sector_ready = 0;
    if (instant_reads || sectors == 0) {
        uint8_t raw[2352];
        for (uint32_t s = 0; s < sectors; s++) {
            psx_disc_read_sector(cur_lba++, raw);
            psx_guest_write(dst + s * file_read_stride, raw + file_read_off, file_read_stride);
        }
        file_read_rem = 0;
        next_sector_at = UINT64_MAX;
        psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
    } else {
        file_read_lba = cur_lba;
        file_read_dst = dst;
        file_read_rem = sectors;
        cur_lba += sectors;
        next_sector_at = c->cycles + sector_cycles();
        psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
    }
    c->r[2] = 1u;
}

void psx_libcd_direct_read_sync(psx_cpu *c, uint32_t pc) {
    uint32_t mode = c->r[4], res_addr = c->r[5];
    if (mode == 0u) {
        while (file_read_rem > 0) psx_wait_event(c, pc);
    }
    if (res_addr) {
        uint8_t res = file_read_rem == 0 ? 2u : 1u;   /* CdlComplete or CdlDataReady */
        psx_guest_write(res_addr, &res, 1u);
    }
    c->r[2] = file_read_rem;
}

/* ---- STR movie streaming (StSetRing, StSetStream, CdRead2, StGetNext, StFreeRing) -------------- */
void psx_libcd_direct_st_set_ring(psx_cpu *c, uint32_t pc) {
    (void)pc;
    ring_base = c->r[4];
    ring_slots = c->r[5];
    ring_clear();
    c->r[2] = 0u;
}

/* StSetStream(mode, start, end, function, function): the first function hears of each complete frame, the
 * second of the end frame. (The mode is the picture's depth, for the library's own handling of the MDEC's
 * DMA.) A frame that is half in is dropped; the original leaves it in the ring, which then never moves on. */
void psx_libcd_direct_st_set_stream(psx_cpu *c, uint32_t pc) {
    stream_start = c->r[5];
    stream_end = c->r[6];
    frame_cb = c->r[7];
    end_cb = psx_lw(c, c->r[29] + 16u, pc);
    stream_waiting = 1;
    stream_full = 0;
    mark_slots(ring_write, frame_stored, SLOT_FREE);
    frame_stored = 0;
    c->r[2] = 0u;
}

void psx_libcd_direct_stream_start(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t mode = c->r[4];
    cd_mode = (uint8_t)(mode & 0xFFu);
    stream_active = (mode & 0x100u) ? 1 : 0;
    if (setloc_pending) { cur_lba = setloc_lba; setloc_pending = 0; }
    file_read_rem = 0;
    playing = 0;
    reading = 2;
    sector_ready = 0;
    next_sector_at = c->cycles + sector_cycles();
    psx_schedule(PSX_EVENT_LIBCD, next_sector_at);
    c->r[2] = 1u;
}

void psx_libcd_direct_stream_stop(psx_cpu *c, uint32_t pc) {
    (void)pc;
    stream_active = 0;
    reading = 0;
    playing = 0;
    sector_ready = 0;
    next_sector_at = UINT64_MAX;
    psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
    ring_clear();
    c->r[2] = 0u;
}

void psx_libcd_direct_st_clear_ring(psx_cpu *c, uint32_t pc) {
    (void)pc;
    ring_clear();
    c->r[2] = 0u;
}

/* StSetMask(waiting, start, end): new limits, and whether to wait for the start frame. */
void psx_libcd_direct_st_set_mask(psx_cpu *c, uint32_t pc) {
    (void)pc;
    stream_waiting = c->r[4] != 0;
    stream_start = c->r[5];
    stream_end = c->r[6];
    c->r[2] = 0u;
}

/* StGetNext(where to put the data's address, and the header's) answers 0 with the next frame, or 1. A game has
 * one frame at a time: there is no next one until it has freed the last. */
void psx_libcd_direct_st_get_next(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t data_out = c->r[4], header_out = c->r[5];
    if (stream_end && slot_holds(ring_read, SLOT_SKIPPED)) {
        mark_slots(ring_read, 1, SLOT_FREE);
        ring_read = 0;
    }
    c->r[2] = !slot_holds(ring_read, SLOT_FRAME);
    if (c->r[2]) return;
    uint32_t data = slot_data(ring_read), header = slot_header(ring_read);
    mark_slots(ring_read, 1, SLOT_TAKEN);
    if (data_out) psx_guest_write(data_out, &data, 4u);
    if (header_out) psx_guest_write(header_out, &header, 4u);
}

/* StFreeRing(the data's address) answers 0, or 1 when that is not the frame the game has. */
void psx_libcd_direct_st_free_ring(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t offset = c->r[4] - slot_data(0), slot = offset / SLOT_DATA;
    uint16_t sectors;
    c->r[2] = offset % SLOT_DATA != 0 || !slot_holds(slot, SLOT_TAKEN);
    if (c->r[2]) return;
    psx_guest_read(slot_header(slot) + 6u, &sectors, sizeof sectors);
    mark_slots(slot, sectors, SLOT_FREE);
    ring_read = slot + sectors;
}

void psx_libcd_direct_st_cd_interrupt(psx_cpu *c, uint32_t pc) {
    if (sector_ready) {
        stream_sector(c, pc, last_sector);
        sector_ready = 0;
    }
    c->r[2] = 0u;
}
