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
    RING_MAX     = 256,
    RING_FREE    = 0,
    RING_FILLING = 1,
    RING_READY   = 2,
    RING_INUSE   = 4,
};

static int instant_reads;
static uint8_t cd_mode;           /* bit 7: 2x, bit 6: XA-ADPCM, bit 5: whole 2340B, bit 3: filter, bit 2: report, bit 1: auto-pause */
static uint8_t filter_file, filter_chan;
static uint8_t cd_mix[4];
static uint32_t setloc_lba, cur_lba;
static int setloc_pending;
static int reading;               /* 0 idle, 1 ReadN, 2 ReadS */
static int playing;               /* 1 during Red Book CD-DA playback */
static unsigned cdda_report_tick;
static int xa_muted;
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

/* STR movie ring buffer in guest RAM: headers at ring_base[0..ring_sectors*32),
 * payload chunks at ring_base + ring_sectors*32 + slot*2016. */
static uint32_t ring_base;
static uint32_t ring_sectors;
static uint8_t ring_state[RING_MAX];
static uint16_t ring_nsectors[RING_MAX];
static uint32_t ring_write, ring_read;
static int stream_active;
static uint32_t stream_start_frame, stream_end_frame;
static uint32_t cur_frame_id;
static uint32_t cur_frame_base, cur_frame_expected, cur_frame_got;
static int cur_frame_open;
static uint64_t next_sector_at = UINT64_MAX;

static uint32_t sector_cycles(void) {
    return (cd_mode & 0x80u) ? (33868800u / 150u) : (33868800u / 75u);
}

static uint8_t drive_status(void) {
    return (uint8_t)(STAT_MOTOR | (reading ? STAT_READING : 0) | (playing ? STAT_PLAYING : 0));
}

void psx_libcd_direct_set_instant(int on) { instant_reads = on ? 1 : 0; }

static void ring_clear(void) {
    memset(ring_state, 0, sizeof ring_state);
    memset(ring_nsectors, 0, sizeof ring_nsectors);
    ring_write = 0;
    ring_read = 0;
    cur_frame_open = 0;
    cur_frame_id = 0;
    cur_frame_base = 0;
    cur_frame_expected = 0;
    cur_frame_got = 0;
}

void psx_libcd_direct_reset(void) {
    cd_mode = 0x20u;
    filter_file = filter_chan = 0;
    memset(cd_mix, 0x80, sizeof cd_mix);
    setloc_lba = cur_lba = 0;
    setloc_pending = 0;
    reading = 0;
    playing = 0;
    cdda_report_tick = 0;
    xa_muted = 0;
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
    ring_base = 0;
    ring_sectors = 0;
    stream_active = 0;
    stream_start_frame = 0;
    stream_end_frame = 0xFFFFFFFFu;
    ring_clear();
    next_sector_at = UINT64_MAX;
    psx_schedule(PSX_EVENT_LIBCD, UINT64_MAX);
}

/* Feed one Mode 2 Form 1 STR video sector into the guest ring buffer (psx-spx "CDROM Video/STR"). */
static void stream_ingest_sector(const uint8_t raw[2352]) {
    if (!ring_base || ring_sectors == 0 || ring_sectors > RING_MAX) return;
    const uint8_t *hdr = raw + 24;
    uint16_t id = le16(hdr + 0);
    uint16_t sec_count = le16(hdr + 4);
    uint16_t n_sectors = le16(hdr + 6);
    uint32_t frame_no = le32(hdr + 8);
    if (id != 0x0160u || n_sectors == 0 || n_sectors > ring_sectors || sec_count >= n_sectors) return;
    if (frame_no < stream_start_frame || (stream_end_frame != 0u && frame_no > stream_end_frame)) return;

    if (sec_count == 0) {
        /* Abandon any incomplete previous frame cleanly. */
        if (cur_frame_open) {
            for (uint32_t i = 0; i < cur_frame_expected && cur_frame_base + i < ring_sectors; i++)
                if (ring_state[cur_frame_base + i] == RING_FILLING) ring_state[cur_frame_base + i] = RING_FREE;
            cur_frame_open = 0;
        }
        uint32_t base = ring_write;
        if (base + n_sectors > ring_sectors) base = 0;
        for (uint32_t i = 0; i < n_sectors; i++) {
            if (ring_state[base + i] != RING_FREE) return;   /* ring full: drop frame rather than clobber */
        }
        for (uint32_t i = 0; i < n_sectors; i++) ring_state[base + i] = RING_FILLING;
        cur_frame_open = 1;
        cur_frame_id = frame_no;
        cur_frame_base = base;
        cur_frame_expected = n_sectors;
        cur_frame_got = 0;
        psx_guest_write(ring_base + base * 32u, hdr, 32u);
    }

    if (!cur_frame_open || frame_no != cur_frame_id || sec_count >= cur_frame_expected) return;
    uint32_t data_base = ring_base + ring_sectors * 32u;
    psx_guest_write(data_base + (cur_frame_base + sec_count) * 2016u, raw + 24 + 32, 2016u);
    cur_frame_got++;

    if (cur_frame_got == cur_frame_expected || sec_count + 1u == cur_frame_expected) {
        for (uint32_t i = 0; i < cur_frame_expected; i++) ring_state[cur_frame_base + i] = RING_READY;
        ring_nsectors[cur_frame_base] = (uint16_t)cur_frame_expected;
        ring_write = cur_frame_base + cur_frame_expected;
        if (ring_write >= ring_sectors) ring_write = 0;
        cur_frame_open = 0;
    }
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

/* Pull one sector from the disc image: XA audio goes straight to the SPU; video and data go
 * to the STR ring or last_sector, and data_cb is told. */
static void step_sector(psx_cpu *c, uint32_t pc, int fire_cb) {
    uint8_t raw[2352];
    psx_disc_read_sector(cur_lba, raw);
    cur_lba++;

    uint8_t submode = raw[18];
    int xa_audio = (cd_mode & 0x40u) && (submode & 0x04u) && (submode & 0x20u) &&
                   (!(cd_mode & 0x08u) || (raw[16] == filter_file && raw[17] == filter_chan));
    if (xa_audio) {
        if (!xa_muted) psx_disc_decode_xa_sector(raw);
        return;
    }
    if (stream_active) {
        stream_ingest_sector(raw);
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

/* ---- STR movie streaming ring (StSetRing / StSetStream / CdRead2 / StGetNext / StFreeRing) ----- */
void psx_libcd_direct_st_set_ring(psx_cpu *c, uint32_t pc) {
    (void)pc;
    ring_base = c->r[4];
    ring_sectors = c->r[5] > RING_MAX ? RING_MAX : c->r[5];
    ring_clear();
    c->r[2] = 0u;
}

void psx_libcd_direct_st_set_stream(psx_cpu *c, uint32_t pc) {
    (void)pc;
    /* a0 = mode, a1 = start_frame, a2 = end_frame, a3 = func1, sp+16 = func2 */
    stream_start_frame = c->r[5];
    stream_end_frame = c->r[6];
    ring_clear();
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

void psx_libcd_direct_st_set_mask(psx_cpu *c, uint32_t pc) {
    (void)pc;
    /* a0 = mask (1 = mask enabled), a1 = start_frame, a2 = end_frame */
    if (c->r[4]) {
        stream_start_frame = c->r[5];
        stream_end_frame = c->r[6];
    } else {
        stream_start_frame = 0u;
        stream_end_frame = 0xFFFFFFFFu;
    }
    c->r[2] = 0u;
}

void psx_libcd_direct_st_get_next(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr_out = c->r[4], hdr_out = c->r[5];
    if (!ring_base || ring_sectors == 0) {
        c->r[2] = 1u;
        return;
    }
    for (uint32_t step = 0; step < ring_sectors; step++) {
        uint32_t s = (ring_read + step) % ring_sectors;
        if (ring_state[s] == RING_READY && ring_nsectors[s] > 0) {
            uint32_t n = ring_nsectors[s];
            for (uint32_t i = 0; i < n && s + i < ring_sectors; i++) ring_state[s + i] = RING_INUSE;
            uint32_t data_ptr = ring_base + ring_sectors * 32u + s * 2016u;
            uint32_t hdr_ptr = ring_base + s * 32u;
            if (addr_out) psx_guest_write(addr_out, &data_ptr, 4u);
            if (hdr_out) psx_guest_write(hdr_out, &hdr_ptr, 4u);
            ring_read = (s + n) % ring_sectors;
            c->r[2] = 0u;
            return;
        }
    }
    c->r[2] = 1u;
}

void psx_libcd_direct_st_free_ring(psx_cpu *c, uint32_t pc) {
    (void)pc;
    uint32_t addr = c->r[4];
    uint32_t data_base = ring_base + ring_sectors * 32u;
    if (!ring_base || ring_sectors == 0 || addr < data_base) {
        c->r[2] = 1u;
        return;
    }
    uint32_t off = addr - data_base;
    if (off % 2016u != 0) {
        c->r[2] = 1u;
        return;
    }
    uint32_t s = off / 2016u;
    if (s >= ring_sectors || ring_state[s] != RING_INUSE) {
        c->r[2] = 1u;
        return;
    }
    uint32_t n = ring_nsectors[s];
    for (uint32_t i = 0; i < n && s + i < ring_sectors; i++) ring_state[s + i] = RING_FREE;
    ring_nsectors[s] = 0;
    c->r[2] = 0u;
}

void psx_libcd_direct_st_cd_interrupt(psx_cpu *c, uint32_t pc) {
    (void)pc;
    if (sector_ready) {
        stream_ingest_sector(last_sector);
        sector_ready = 0;
    }
    c->r[2] = 0u;
}
