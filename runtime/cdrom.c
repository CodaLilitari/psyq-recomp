/* psyq-recomp runtime: the CD-ROM controller (psx-spx, "CDROM Controller").
 *
 * Four registers behind an index (1F801800): commands and parameters in, responses and
 * interrupts out, a data FIFO for sector data (read by the CPU or by DMA 3). Commands answer
 * with INT3 and, for the slow ones, INT2 later; reads deliver one sector per INT1 at 75 sectors a
 * second (150 at double speed). Sectors come from the user's raw .bin (2352-byte sectors, the
 * layout redump uses). Timings are approximate and deterministic. XA-ADPCM audio sectors the
 * game has asked to hear are decoded (psx-spx, "CDROM XA Audio ADPCM Compression") and handed to
 * the SPU as CD input; CD-DA (the Play command) is not played.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "cdda.h"

enum { STAT_ERROR = 0x01, STAT_MOTOR = 0x02, STAT_READING = 0x20, STAT_SEEKING = 0x40, STAT_PLAYING = 0x80 };
enum { ACT_NONE, ACT_START_READ, ACT_START_PLAY, ACT_STOP_READ, ACT_MOTOR_ON, ACT_MOTOR_OFF, ACT_SEEK_DONE, ACT_INIT };

typedef struct pending {
    uint8_t type, length, action, live_stat;   /* live_stat: the first byte is the status at delivery */
    uint8_t bytes[16];
    uint64_t when;
} pending;

typedef struct cd_track {
    char file_path[512];
    uint32_t index0_lba;          /* disc-absolute LBA of INDEX 00 (or INDEX 01 if no INDEX 00) */
    uint32_t start_lba;           /* disc-absolute LBA of INDEX 01 */
    uint32_t end_lba;             /* exclusive disc-absolute end LBA */
    uint32_t file_offset_sectors; /* sector offset inside file_path at index0_lba */
    int is_audio;
} cd_track;

static FILE *disc;
static uint32_t disc_sectors;
static cd_track disc_tracks[100]; /* 1-based track entries [1..disc_track_count] */
static unsigned disc_track_count;
static uint32_t disc_total_sectors;
static FILE *audio_fp;
static unsigned audio_fp_track;
static unsigned index_reg;
static uint8_t params[16], param_count;
static uint8_t response[16], response_length, response_pos;
static uint8_t int_enable, int_flags, request;
static uint8_t stat = STAT_MOTOR, mode, filter_file, filter_channel;
static uint32_t setloc, position;
static int setloc_pending, reading, playing, cdda_muted, busy, warned_no_disc;
static unsigned cdda_report_tick;
static uint8_t sector[2352];
static int sector_ready, have_sector;
static uint8_t fifo[2352];
static unsigned fifo_length, fifo_pos;
static pending queue[8];
static unsigned queued;
static uint64_t next_sector_at = UINT64_MAX;
static uint64_t commands_seen[32], sectors_read, xa_played, cdda_played;
static uint64_t direct_sectors_read, direct_xa_played, direct_cdda_played;
static int32_t xa_old[2], xa_older[2];   /* the XA predictor, per channel; mono uses channel 0 */

static const char *const command_names[0x20] = {
    "Sync", "Getstat", "Setloc", "Play", "Forward", "Backward", "ReadN", "MotorOn", "Stop", "Pause", "Init",
    "Mute", "Demute", "Setfilter", "Setmode", "Getparam", "GetlocL", "GetlocP", "SetSession", "GetTN", "GetTD",
    "SeekL", "SeekP", "?17", "?18", "Test", "GetID", "ReadS", "Reset", "GetQ", "ReadTOC", "VideoCD"};

static uint8_t bcd(unsigned v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static unsigned unbcd(uint8_t v) { return (v >> 4) * 10u + (v & 15u); }
static uint32_t sector_cycles(void) { return (mode & 0x80) ? 33868800u / 150u : 33868800u / 75u; }

static uint32_t file_sector_count(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    return sz > 0 ? (uint32_t)(sz / 2352L) : 0u;
}

static int has_cue_ext(const char *path) {
    size_t n = strlen(path);
    return n >= 4 &&
           tolower((unsigned char)path[n - 4]) == '.' &&
           tolower((unsigned char)path[n - 3]) == 'c' &&
           tolower((unsigned char)path[n - 2]) == 'u' &&
           tolower((unsigned char)path[n - 1]) == 'e';
}

static void join_dir(const char *cue_path, const char *rel, char *out, size_t out_sz) {
    if (rel[0] == '/' || rel[0] == '\\' || (rel[0] && rel[1] == ':')) {
        snprintf(out, out_sz, "%s", rel);
        return;
    }
    const char *slash = strrchr(cue_path, '/');
    const char *bslash = strrchr(cue_path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (!slash) {
        snprintf(out, out_sz, "%s", rel);
        return;
    }
    size_t dir_len = (size_t)(slash - cue_path + 1);
    if (dir_len >= out_sz) dir_len = out_sz - 1;
    memcpy(out, cue_path, dir_len);
    snprintf(out + dir_len, out_sz - dir_len, "%s", rel);
}

static void close_audio_fp(void) {
    if (audio_fp) { fclose(audio_fp); audio_fp = NULL; }
    audio_fp_track = 0;
}

static int open_cue(const char *cue_path) {
    FILE *f = fopen(cue_path, "r");
    if (!f) return -1;
    memset(disc_tracks, 0, sizeof disc_tracks);
    disc_track_count = 0;
    disc_total_sectors = 0;

    char line[1024], cur_file[512] = "";
    uint32_t cur_file_base_lba = 0, cur_file_sectors = 0;
    int cur_track = 0, have_index0 = 0;
    uint32_t cur_index0_rel = 0;

    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (strncmp(p, "FILE ", 5) == 0) {
            char fname[512] = "";
            p += 5;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '"') {
                p++;
                char *q = strchr(p, '"');
                if (q) {
                    size_t len = (size_t)(q - p);
                    if (len >= sizeof fname) len = sizeof fname - 1;
                    memcpy(fname, p, len);
                    fname[len] = 0;
                }
            } else {
                size_t len = 0;
                while (p[len] && !isspace((unsigned char)p[len]) && len + 1 < sizeof fname) {
                    fname[len] = p[len];
                    len++;
                }
                fname[len] = 0;
            }
            if (fname[0]) {
                if (cur_file[0]) cur_file_base_lba += cur_file_sectors;
                join_dir(cue_path, fname, cur_file, sizeof cur_file);
                cur_file_sectors = file_sector_count(cur_file);
                disc_total_sectors = cur_file_base_lba + cur_file_sectors;
            }
        } else if (strncmp(p, "TRACK ", 6) == 0) {
            unsigned num = 0;
            char kind[64] = "";
            if (sscanf(p + 6, "%u %63s", &num, kind) >= 2 && num >= 1 && num <= 99) {
                cur_track = (int)num;
                if (num > disc_track_count) disc_track_count = num;
                snprintf(disc_tracks[num].file_path, sizeof disc_tracks[num].file_path, "%s", cur_file);
                disc_tracks[num].is_audio = (strcmp(kind, "AUDIO") == 0);
                disc_tracks[num].index0_lba = cur_file_base_lba;
                disc_tracks[num].start_lba = cur_file_base_lba;
                disc_tracks[num].file_offset_sectors = 0;
                have_index0 = 0;
                cur_index0_rel = 0;
            }
        } else if (strncmp(p, "INDEX ", 6) == 0 && cur_track > 0) {
            unsigned idx = 0, mm = 0, ss = 0, ff = 0;
            if (sscanf(p + 6, "%u %u:%u:%u", &idx, &mm, &ss, &ff) == 4) {
                uint32_t rel = (mm * 60u + ss) * 75u + ff;
                if (idx == 0) {
                    have_index0 = 1;
                    cur_index0_rel = rel;
                    disc_tracks[cur_track].index0_lba = cur_file_base_lba + rel;
                    disc_tracks[cur_track].file_offset_sectors = rel;
                } else if (idx == 1) {
                    disc_tracks[cur_track].start_lba = cur_file_base_lba + rel;
                    if (!have_index0) {
                        disc_tracks[cur_track].index0_lba = cur_file_base_lba + rel;
                        disc_tracks[cur_track].file_offset_sectors = rel;
                    } else {
                        disc_tracks[cur_track].index0_lba = cur_file_base_lba + cur_index0_rel;
                        disc_tracks[cur_track].file_offset_sectors = cur_index0_rel;
                    }
                }
            }
        }
    }
    fclose(f);
    if (disc_track_count == 0 || !disc_tracks[1].file_path[0]) return -1;
    for (unsigned t = 1; t <= disc_track_count; t++) {
        disc_tracks[t].end_lba = (t < disc_track_count) ? disc_tracks[t + 1].index0_lba : disc_total_sectors;
    }
    disc = fopen(disc_tracks[1].file_path, "rb");
    if (!disc) return -1;
    disc_sectors = disc_tracks[1].end_lba;
    return 0;
}

int psx_cdrom_open(const char *path) {
    if (disc) { fclose(disc); disc = NULL; }
    close_audio_fp();
    memset(disc_tracks, 0, sizeof disc_tracks);
    disc_track_count = 0;
    disc_total_sectors = 0;
    if (has_cue_ext(path)) return open_cue(path);
    disc = fopen(path, "rb");
    if (!disc) return -1;
    fseek(disc, 0, SEEK_END);
    disc_sectors = (uint32_t)(ftell(disc) / 2352);
    fseek(disc, 0, SEEK_SET);
    disc_track_count = 1;
    disc_total_sectors = disc_sectors;
    snprintf(disc_tracks[1].file_path, sizeof disc_tracks[1].file_path, "%s", path);
    disc_tracks[1].index0_lba = 0;
    disc_tracks[1].start_lba = 0;
    disc_tracks[1].end_lba = disc_sectors;
    disc_tracks[1].file_offset_sectors = 0;
    disc_tracks[1].is_audio = 0;
    return 0;
}

unsigned psx_disc_track_count(void) { return disc_track_count ? disc_track_count : 1u; }

uint32_t psx_disc_track_start(unsigned track) {
    if (track == 0) return disc_total_sectors ? disc_total_sectors : disc_sectors;
    if (track <= disc_track_count) return disc_tracks[track].start_lba;
    return disc_total_sectors ? disc_total_sectors : disc_sectors;
}

uint32_t psx_disc_track_end(unsigned track) {
    if (track >= 1 && track <= disc_track_count) return disc_tracks[track].end_lba;
    return disc_total_sectors ? disc_total_sectors : disc_sectors;
}

int psx_disc_track_at(uint32_t lba, unsigned *track_out, uint32_t *rel_lba_out) {
    for (unsigned t = 1; t <= disc_track_count; t++) {
        if (lba >= disc_tracks[t].index0_lba && lba < disc_tracks[t].end_lba) {
            if (track_out) *track_out = t;
            if (rel_lba_out) *rel_lba_out = lba >= disc_tracks[t].start_lba ? lba - disc_tracks[t].start_lba : 0u;
            return 1;
        }
    }
    if (track_out) *track_out = 1u;
    if (rel_lba_out) *rel_lba_out = lba;
    return 0;
}

int psx_disc_is_audio_lba(uint32_t lba) {
    unsigned t = 0;
    if (!psx_disc_track_at(lba, &t, NULL)) return 0;
    return disc_tracks[t].is_audio;
}

int psx_disc_play_cdda_sector(uint32_t lba, int muted, int direct) {
    unsigned t = 0;
    if (!psx_disc_track_at(lba, &t, NULL) || !disc_tracks[t].is_audio) return 0;
    if (audio_fp_track != t) {
        close_audio_fp();
        audio_fp = fopen(disc_tracks[t].file_path, "rb");
        if (!audio_fp) return 0;
        audio_fp_track = t;
    }
    uint32_t file_sec = disc_tracks[t].file_offset_sectors + (lba - disc_tracks[t].index0_lba);
    uint8_t raw[2352];
    if (fseek(audio_fp, (long)file_sec * 2352L, SEEK_SET) != 0 || fread(raw, 1, sizeof raw, audio_fp) != sizeof raw) {
        return 0;
    }
    if (!muted) {
        int16_t samples[588 * 2];
        for (unsigned i = 0; i < 588 * 2; i++) {
            samples[i] = (int16_t)((uint16_t)raw[2 * i] | ((uint16_t)raw[2 * i + 1] << 8));
        }
        psx_spu_cd_samples(samples, 588, 44100);
    }
    if (direct) direct_cdda_played++; else cdda_played++;
    return 1;
}

static void reschedule(void) {
    uint64_t next = next_sector_at;
    if (queued && int_flags == 0 && queue[0].when < next) next = queue[0].when;
    psx_schedule(PSX_EVENT_CDROM, next);
}

void psx_cdrom_reset(void) {
    index_reg = 0;
    param_count = response_length = response_pos = 0;
    int_enable = 0x1F;          /* as the BIOS leaves it after booting from the disc */
    int_flags = request = 0;
    stat = STAT_MOTOR;
    mode = filter_file = filter_channel = 0;
    setloc = position = 0;
    setloc_pending = reading = playing = cdda_muted = busy = 0;
    cdda_report_tick = 0;
    sector_ready = have_sector = 0;
    fifo_length = fifo_pos = 0;
    queued = 0;
    next_sector_at = UINT64_MAX;
    memset(commands_seen, 0, sizeof commands_seen);
    sectors_read = xa_played = cdda_played = 0;
    direct_sectors_read = direct_xa_played = direct_cdda_played = 0;
    xa_old[0] = xa_old[1] = xa_older[0] = xa_older[1] = 0;
    psx_schedule(PSX_EVENT_CDROM, UINT64_MAX);
}

static int push(uint64_t when, uint8_t type, uint8_t action, const uint8_t *bytes, uint8_t length) {
    if (queued == sizeof queue / sizeof queue[0]) return 0;
    pending *p = &queue[queued++];
    p->when = when;
    p->type = type;
    p->action = action;
    p->length = length;
    p->live_stat = 0;
    memcpy(p->bytes, bytes, length);
    return 1;
}

static void push_stat(uint64_t when, uint8_t type, uint8_t action) {
    uint8_t s = stat;
    if (push(when, type, action, &s, 1)) queue[queued - 1].live_stat = 1;
}

static void error(uint64_t now, uint8_t code) {
    uint8_t bytes[2] = {(uint8_t)(stat | STAT_ERROR), code};
    push(now + 25000, 5, ACT_NONE, bytes, 2);
}

static void read_sector(uint32_t lba) {
    memset(sector, 0, sizeof sector);
    if (!disc) {
        if (!warned_no_disc) psx_trace_event(0, "CD-ROM: no disc image given (--disc); sectors read as zeros");
        warned_no_disc = 1;
    } else if (lba < disc_sectors) {
        fseek(disc, (long)lba * 2352L, SEEK_SET);
        if (fread(sector, 1, sizeof sector, disc) != sizeof sector) memset(sector, 0, sizeof sector);
    }
    have_sector = 1;
}

/* Host-side raw sector read for native direct-disc libcd (no CD-ROM hardware registers). */
int psx_disc_read_sector(uint32_t lba, uint8_t out[2352]) {
    memset(out, 0, 2352);
    direct_sectors_read++;
    psx_note_progress();
    if (!disc) {
        if (!warned_no_disc) psx_trace_event(0, "CD-ROM: no disc image given (--disc); sectors read as zeros");
        warned_no_disc = 1;
        return 0;
    }
    if (lba >= disc_sectors) return 0;
    fseek(disc, (long)lba * 2352L, SEEK_SET);
    if (fread(out, 1, 2352, disc) != 2352) {
        memset(out, 0, 2352);
        return 0;
    }
    return 1;
}

uint32_t psx_disc_sector_count(void) { return disc_sectors; }

void psx_disc_reset_xa(void) {
    xa_old[0] = xa_old[1] = xa_older[0] = xa_older[1] = 0;
}

/* One XA audio sector to the SPU: 18 sound groups of 128 bytes after the subheader, each a 16-byte
 * header (the blocks' shift/filter bytes at +4..+11) and 28 data words packing the blocks' samples
 * side by side. The predictor is the SPU's with four filters, its state kept per channel across
 * sectors. The emphasis bit is ignored, and the SPU resamples to 44.1 kHz. */
static void decode_xa_buf(const uint8_t raw[2352], uint64_t *counter) {
    static int16_t out[4032 * 2];                              /* mono 4-bit is the largest sector */
    static const int f0[4] = {0, 60, 115, 98}, f1[4] = {0, 0, -52, -55};
    const uint8_t *src = raw + 24;
    uint8_t coding = raw[19];
    int stereo = coding & 1, eight_bit = (coding >> 4) & 1;
    unsigned rate = (coding >> 2) & 1 ? 18900 : 37800;
    int units = eight_bit ? 4 : 8;
    unsigned pairs = 0;
    for (int group = 0; group < 18; group++, src += 128) {
        int16_t chan[2][224];
        unsigned length[2] = {0, 0};
        for (int u = 0; u < units; u++) {
            uint8_t header = src[4 + u];
            unsigned shift = header & 0xF;
            if (shift > 12) shift = 9;
            unsigned filter = (header >> 4) & 3;
            int ch = stereo ? (u & 1) : 0;
            for (int j = 0; j < 28; j++) {
                int v;
                if (eight_bit) {
                    v = (int8_t)src[16 + u + j * 4];
                    v = (v << 8) >> (int)shift;
                } else {
                    v = (src[16 + (u >> 1) + j * 4] >> (4 * (u & 1))) & 0xF;
                    if (v & 8) v -= 16;
                    v = (v << 12) >> (int)shift;
                }
                int s = v + ((xa_old[ch] * f0[filter] + xa_older[ch] * f1[filter] + 32) >> 6);
                s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
                chan[ch][length[ch]++] = (int16_t)s;
                xa_older[ch] = xa_old[ch];
                xa_old[ch] = s;
            }
        }
        for (unsigned k = 0; k < length[0]; k++) {
            out[2 * pairs] = chan[0][k];
            out[2 * pairs + 1] = stereo ? chan[1][k] : chan[0][k];
            pairs++;
        }
    }
    psx_spu_cd_samples(out, pairs, rate);
    (*counter)++;
}

static void decode_xa_sector(void) { decode_xa_buf(sector, &xa_played); }

void psx_disc_decode_xa_sector(const uint8_t raw[2352]) { decode_xa_buf(raw, &direct_xa_played); }

static void command(psx_cpu *c, uint8_t cmd) {
    uint64_t now = c->cycles;
    commands_seen[cmd & 0x1F]++;
    busy = 1;
    char args[64] = "";
    for (unsigned i = 0; i < param_count && i < 8; i++)
        snprintf(args + strlen(args), sizeof args - strlen(args), "%s%02x", i ? " " : "", params[i]);
    psx_trace_event(c->pc, "CD-ROM command %02x %s(%s)", cmd, cmd < 0x20 ? command_names[cmd] : "?", args);
    const uint64_t first = now + 25000;
    switch (cmd) {
    case 0x01: push_stat(first, 3, ACT_NONE); break;
    case 0x02:
        if (param_count < 3) { error(now, 0x20); break; }
        setloc = (unbcd(params[0]) * 60u + unbcd(params[1])) * 75u + unbcd(params[2]) - 150u;
        setloc_pending = 1;
        push_stat(first, 3, ACT_NONE);
        break;
    case 0x03:
        if (param_count >= 1 && params[0] != 0) {
            setloc = psx_disc_track_start(unbcd(params[0]));
            setloc_pending = 1;
        }
        stat = (uint8_t)((stat & ~STAT_READING) | STAT_PLAYING);
        push_stat(first, 3, ACT_START_PLAY);
        break;
    case 0x04: case 0x05: push_stat(first, 3, ACT_NONE); break;
    case 0x0B: cdda_muted = 1; push_stat(first, 3, ACT_NONE); break;
    case 0x0C: cdda_muted = 0; push_stat(first, 3, ACT_NONE); break;
    case 0x06: case 0x1B:
        stat |= STAT_READING;
        push_stat(first, 3, ACT_START_READ);
        break;
    case 0x07: push_stat(first, 3, ACT_NONE); push_stat(first + 500000, 2, ACT_MOTOR_ON); break;
    case 0x08: push_stat(first, 3, ACT_STOP_READ); push_stat(first + 200000, 2, ACT_MOTOR_OFF); break;
    case 0x09: {
        int was_reading = reading;
        push_stat(first, 3, ACT_STOP_READ);
        push_stat(first + (was_reading ? sector_cycles() : 25000), 2, ACT_NONE);
        break;
    }
    case 0x0A: push_stat(first + 55000, 3, ACT_INIT); push_stat(first + 55000 + 80000, 2, ACT_NONE); break;
    case 0x0D:
        if (param_count < 2) { error(now, 0x20); break; }
        filter_file = params[0];
        filter_channel = params[1];
        push_stat(first, 3, ACT_NONE);
        break;
    case 0x0E:
        if (param_count < 1) { error(now, 0x20); break; }
        mode = params[0];
        push_stat(first, 3, ACT_NONE);
        break;
    case 0x0F: {
        uint8_t bytes[5] = {stat, mode, 0, filter_file, filter_channel};
        push(first, 3, ACT_NONE, bytes, 5);
        break;
    }
    case 0x10: {
        uint8_t bytes[8];
        memcpy(bytes, sector + 12, 8);
        push(first, 3, ACT_NONE, bytes, 8);
        break;
    }
    case 0x11: {
        unsigned tr = 1;
        uint32_t rel = position, absolute = position + 150;
        psx_disc_track_at(position, &tr, &rel);
        uint8_t bytes[8] = {bcd(tr), 1, bcd(rel / 4500), bcd(rel / 75 % 60), bcd(rel % 75),
                            bcd(absolute / 4500), bcd(absolute / 75 % 60), bcd(absolute % 75)};
        push(first, 3, ACT_NONE, bytes, 8);
        break;
    }
    case 0x12: push_stat(first, 3, ACT_NONE); push_stat(first + 200000, 2, ACT_NONE); break;
    case 0x13: {
        uint8_t bytes[3] = {stat, 1, bcd(psx_disc_track_count())};
        push(first, 3, ACT_NONE, bytes, 3);
        break;
    }
    case 0x14: {
        if (param_count < 1) { error(now, 0x20); break; }
        uint32_t at = psx_disc_track_start(unbcd(params[0])) + 150u;
        uint8_t bytes[3] = {stat, bcd(at / 4500), bcd(at / 75 % 60)};
        push(first, 3, ACT_NONE, bytes, 3);
        break;
    }
    case 0x15: case 0x16:
        stat |= STAT_SEEKING;
        push_stat(first, 3, ACT_NONE);
        push_stat(first + 200000, 2, ACT_SEEK_DONE);
        break;
    case 0x19:
        if (param_count >= 1 && params[0] == 0x20) {
            uint8_t bytes[4] = {0x94, 0x09, 0x19, 0xC0};   /* psx-spx's PU-7 example: 19 Sep 1994, vC0 */
            push(first, 3, ACT_NONE, bytes, 4);
        } else {
            error(now, 0x10);
        }
        break;
    case 0x1A: {
        uint8_t id[8] = {STAT_MOTOR, 0x00, 0x20, 0x00, 'S', 'C', 'E', 'A'};   /* licensed, mode 2, America */
        push_stat(first, 3, ACT_NONE);
        push(first + 20000, 2, ACT_NONE, id, 8);
        break;
    }
    case 0x1E: push_stat(first, 3, ACT_NONE); push_stat(first + 1000000, 2, ACT_NONE); break;
    default: error(now, 0x40); break;
    }
    param_count = 0;
    reschedule();
}

static void act(uint64_t when, uint8_t action) {
    switch (action) {
    case ACT_START_READ:
        if (setloc_pending) { position = setloc; setloc_pending = 0; }
        reading = 1;
        playing = 0;
        next_sector_at = when + sector_cycles() + 20000;
        break;
    case ACT_START_PLAY:
        if (setloc_pending) { position = setloc; setloc_pending = 0; }
        reading = 0;
        playing = 1;
        cdda_report_tick = 0;
        next_sector_at = when + 33868800u / 75u;
        break;
    case ACT_STOP_READ:
        reading = 0;
        playing = 0;
        stat &= (uint8_t)~(STAT_READING | STAT_PLAYING);
        next_sector_at = UINT64_MAX;
        break;
    case ACT_MOTOR_ON: stat |= STAT_MOTOR; break;
    case ACT_MOTOR_OFF: stat = 0; reading = 0; playing = 0; next_sector_at = UINT64_MAX; break;
    case ACT_SEEK_DONE:
        if (setloc_pending) { position = setloc; setloc_pending = 0; }
        stat &= (uint8_t)~STAT_SEEKING;
        break;
    case ACT_INIT:
        mode = 0x20;
        reading = 0;
        playing = 0;
        next_sector_at = UINT64_MAX;
        stat = STAT_MOTOR;
        break;
    }
}

static void deliver(psx_cpu *c, pending *p) {
    act(p->when, p->action);
    if (p->live_stat) p->bytes[0] = stat;
    memcpy(response, p->bytes, p->length);
    response_length = p->length;
    response_pos = 0;
    int_flags = p->type;
    busy = 0;
    psx_trace_event(c->pc, "CD-ROM INT%u, response %u byte%s, first %02x", p->type, p->length, p->length == 1 ? "" : "s",
                    p->bytes[0]);
    if (int_flags & int_enable) psx_irq_raise(IRQ_CDROM);
}

void psx_cdrom_event(psx_cpu *c, uint64_t now) {
    if (next_sector_at <= now && reading) {
        read_sector(position);
        position++;
        sectors_read++;
        next_sector_at += sector_cycles();
        uint8_t submode = sector[18];
        int xa_audio = (mode & 0x40) && (submode & 0x04) && (submode & 0x20) &&
                       (!(mode & 0x08) || (sector[16] == filter_file && sector[17] == filter_channel));
        if (xa_audio) {
            decode_xa_sector();
        } else {
            sector_ready = 1;
            push_stat(now, 1, ACT_NONE);
        }
    } else if (next_sector_at <= now && playing) {
        unsigned tr_before = 1, tr_after = 1;
        psx_disc_track_at(position, &tr_before, NULL);
        psx_disc_play_cdda_sector(position, cdda_muted, 0);
        uint32_t cur = position;
        position++;
        next_sector_at += 33868800u / 75u;
        psx_disc_track_at(position, &tr_after, NULL);
        if ((mode & 0x02) && (position >= disc_total_sectors || tr_after != tr_before)) {
            playing = 0;
            stat &= (uint8_t)~STAT_PLAYING;
            next_sector_at = UINT64_MAX;
            push_stat(now, 4, ACT_NONE);
        } else if ((mode & 0x04) && ((cdda_report_tick++ & 15u) == 0u) && disc_track_count > 1) {
            uint32_t abs_sec = cur + 150u;
            uint8_t rep[8] = {stat, bcd(tr_before), 1,
                              bcd(abs_sec / 4500u), bcd((abs_sec / 75u) % 60u), bcd(abs_sec % 75u), 0, 0};
            push(now, 1, ACT_NONE, rep, 8);
        }
    }
    while (queued && int_flags == 0 && queue[0].when <= now) {
        pending p = queue[0];
        memmove(&queue[0], &queue[1], (queued - 1) * sizeof queue[0]);
        queued--;
        deliver(c, &p);
    }
    reschedule();
}

uint32_t psx_cdrom_dma_read(uint8_t *out, uint32_t bytes) {
    uint32_t n = 0;
    for (; n < bytes; n++) out[n] = fifo_pos < fifo_length ? fifo[fifo_pos++] : 0;
    return n;
}

static uint8_t read_byte(uint32_t physical) {
    switch (physical & 3) {
    case 0: {
        uint8_t s = (uint8_t)index_reg;
        if (param_count == 0) s |= 0x08;
        if (param_count < 16) s |= 0x10;
        if (response_pos < response_length) s |= 0x20;
        if (fifo_pos < fifo_length) s |= 0x40;
        if (busy) s |= 0x80;
        return s;
    }
    case 1: return response_pos < response_length ? response[response_pos++] : 0;
    case 2: return fifo_pos < fifo_length ? fifo[fifo_pos++] : 0;
    default: return (uint8_t)(0xE0 | ((index_reg & 1) ? int_flags : int_enable));
    }
}

uint32_t psx_cdrom_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c;
    uint32_t v = read_byte(physical);
    if (size >= 2 && (physical & 3) == 2) v |= (uint32_t)read_byte(physical) << 8;
    return v;
}

void psx_cdrom_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)size;
    uint8_t v = (uint8_t)value;
    switch (physical & 3) {
    case 0: index_reg = v & 3; break;
    case 1: if (index_reg == 0) command(c, v); break;
    case 2:
        if (index_reg == 0 && param_count < 16) params[param_count++] = v;
        else if (index_reg == 1) int_enable = v & 0x1F;
        break;
    case 3:
        if (index_reg == 0) {
            request = v;
            if (v & 0x80) {
                if (sector_ready) {
                    unsigned offset = (mode & 0x20) ? 12 : 24, length = (mode & 0x20) ? 2340 : 2048;
                    memcpy(fifo, sector + offset, length);
                    fifo_length = length;
                    fifo_pos = 0;
                    sector_ready = 0;
                }
            } else {
                fifo_length = fifo_pos = 0;
            }
        } else if (index_reg == 1) {
            int_flags &= (uint8_t)~(v & 0x1F);
            if (v & 0x40) param_count = 0;
            if (int_flags == 0 && queued && queue[0].when < c->cycles + 3000) queue[0].when = c->cycles + 3000;
            reschedule();
        }
        break;
    }
}

void psx_cdrom_report(FILE *out) {
    if (direct_sectors_read && !sectors_read) {
        fprintf(out, "CD-ROM: %llu sectors read, %llu XA audio sectors played (direct disc)",
                (unsigned long long)direct_sectors_read, (unsigned long long)direct_xa_played);
        if (direct_cdda_played)
            fprintf(out, ", %llu CD-DA sectors played", (unsigned long long)direct_cdda_played);
        fprintf(out, "\n");
        return;
    }
    fprintf(out, "CD-ROM: %llu sectors read, %llu XA audio sectors played", (unsigned long long)sectors_read,
            (unsigned long long)xa_played);
    if (cdda_played) fprintf(out, ", %llu CD-DA sectors played", (unsigned long long)cdda_played);
    fprintf(out, "; commands:");
    for (int i = 0; i < 32; i++)
        if (commands_seen[i]) fprintf(out, " %s %llu", command_names[i], (unsigned long long)commands_seen[i]);
    if (direct_sectors_read || direct_cdda_played)
        fprintf(out, " (+ %llu direct sectors, %llu direct XA, %llu direct CD-DA)",
                (unsigned long long)direct_sectors_read, (unsigned long long)direct_xa_played,
                (unsigned long long)direct_cdda_played);
    fprintf(out, "\n");
}
