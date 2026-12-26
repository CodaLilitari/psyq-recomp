/* psyq-recomp runtime: clean-room audio replacement pack loader & streaming hooks.
 *
 * Pure C11 with zero third-party dependencies (standard RIFF PCM 16-bit WAV loader, recursive
 * directory scanner using Win32 FindFirstFileA / POSIX dirent.h).
 */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <stdatomic.h>
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "audio_pack.h"

enum {
    SPU_RAM_BYTES   = 512 * 1024,
    SPU_WRITE_SLOTS = 256,
    DUMP_SET_INIT   = 256,
    WAV_MAX_BYTES   = 128 * 1024 * 1024,
};

typedef struct vag_entry {
    uint64_t hash;
    uint32_t nominal_rate;
    char *path;
    psx_wav_data wav;
    int loaded;       /* 0 = lazy, 1 = loaded, -1 = failed */
} vag_entry;

typedef struct xa_entry {
    int has_lba;
    uint32_t lba;
    uint8_t file;
    uint8_t chan;
    char *path;
    psx_wav_data wav;
    int loaded;       /* 0 = lazy, 1 = loaded, -1 = failed */
} xa_entry;

typedef struct spu_write_rec {
    uint32_t addr;
    uint32_t bytes;
    uint64_t hash;
    int valid;
} spu_write_rec;

static vag_entry *vag_entries;
static uint32_t vag_count, vag_cap;
static int *vag_htab;
static uint32_t vag_hcap;

static xa_entry *xa_entries;
static uint32_t xa_count, xa_cap;

static char *pack_dir_str;
static char *dump_dir_str;
static int pack_loaded;
/* The event thread changes the music choice, the guest owns the stream cursor. */
#ifdef _WIN32
static volatile LONG bgm_enabled = 1;
#else
static atomic_int bgm_enabled = 1;
#endif
static uint32_t stat_vag_hits, stat_xa_hits;

static spu_write_rec spu_writes[SPU_WRITE_SLOTS];
static uint32_t spu_write_cursor;

/* Active XA stream cursor (guest thread only). */
static int xa_cur_idx = -1;
static uint32_t xa_cur_start_lba;
static uint8_t xa_cur_file, xa_cur_chan;
static uint64_t xa_pos_fp;   /* 32.32 fixed-point frame cursor in xa_entries[xa_cur_idx].wav */

/* Already-dumped/logged VAG hashes (avoid spamming duplicates). */
static uint64_t *logged_hashes;
static uint32_t logged_cap, logged_count;

/* ---- helpers ----------------------------------------------------------------------------------- */
static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int grow_arr(void **ptr, uint32_t *cap, uint32_t need, size_t elem) {
    if (need <= *cap) return 1;
    uint32_t ncap = *cap ? *cap : 64u;
    while (ncap < need) {
        if (ncap > (1u << 26)) return 0;
        ncap *= 2u;
    }
    void *np = realloc(*ptr, (size_t)ncap * elem);
    if (!np) return 0;
    *ptr = np;
    *cap = ncap;
    return 1;
}

static int hash_set_insert(uint64_t **tab, uint32_t *cap, uint32_t *count, uint64_t h) {
    if (h == 0u) h = 1u;
    if (*count * 2u >= *cap) {
        uint32_t ncap = *cap ? *cap * 2u : DUMP_SET_INIT;
        uint64_t *nt = (uint64_t *)calloc(ncap, sizeof(uint64_t));
        if (!nt) return 1;
        uint32_t nmask = ncap - 1u;
        for (uint32_t i = 0; i < *cap; i++) {
            uint64_t v = (*tab)[i];
            if (!v) continue;
            uint32_t s = (uint32_t)(v ^ (v >> 32)) & nmask;
            while (nt[s]) s = (s + 1u) & nmask;
            nt[s] = v;
        }
        free(*tab);
        *tab = nt;
        *cap = ncap;
    }
    uint32_t mask = *cap - 1u;
    uint32_t s = (uint32_t)(h ^ (h >> 32)) & mask;
    while ((*tab)[s]) {
        if ((*tab)[s] == h) return 1;
        s = (s + 1u) & mask;
    }
    (*tab)[s] = h;
    (*count)++;
    return 0;
}

uint64_t psx_audio_fnv1a64(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static int has_wav_ext(const char *name) {
    size_t n = strlen(name);
    return n >= 4u &&
           name[n - 4] == '.' &&
           (name[n - 3] | 0x20) == 'w' &&
           (name[n - 2] | 0x20) == 'a' &&
           (name[n - 1] | 0x20) == 'v';
}

static void make_dir(const char *dir) {
    if (!dir || !*dir) return;
#ifdef _WIN32
    CreateDirectoryA(dir, NULL);
#else
    mkdir(dir, 0755);
#endif
}

/* ---- clean-room RIFF PCM 16-bit WAV loader ----------------------------------------------------- */
int psx_wav_load(const char *path, psx_wav_data *out) {
    if (!path || !out) return -1;
    memset(out, 0, sizeof *out);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long fsz = ftell(f);
    if (fsz < 44 || fsz > WAV_MAX_BYTES) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { free(buf); fclose(f); return -1; }
    fclose(f);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return -1;
    }

    int have_fmt = 0, have_data = 0;
    uint16_t channels = 0, bits = 0;
    uint32_t sample_rate = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_size = 0;

    size_t pos = 12u;
    size_t total = (size_t)fsz;
    while (pos + 8u <= total) {
        const uint8_t *hdr = buf + pos;
        uint32_t csz = rd_le32(hdr + 4);
        pos += 8u;
        if (csz > total - pos) csz = (uint32_t)(total - pos);
        if (memcmp(hdr, "fmt ", 4) == 0 && csz >= 16u) {
            uint16_t fmt = rd_le16(buf + pos + 0);
            channels = rd_le16(buf + pos + 2);
            sample_rate = rd_le32(buf + pos + 4);
            bits = rd_le16(buf + pos + 14);
            int pcm_ok = (fmt == 1u);
            if (fmt == 0xFFFEu && csz >= 40u) {
                /* WAVE_FORMAT_EXTENSIBLE: check KSDATAFORMAT_SUBTYPE_PCM GUID */
                static const uint8_t pcm_guid[16] = {
                    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
                };
                if (memcmp(buf + pos + 24, pcm_guid, 16) == 0) pcm_ok = 1;
            }
            if (pcm_ok && (channels == 1u || channels == 2u) && bits == 16u && sample_rate > 0u)
                have_fmt = 1;
        } else if (memcmp(hdr, "data", 4) == 0) {
            data_ptr = buf + pos;
            data_size = csz;
            have_data = 1;
        }
        pos += (size_t)csz + (csz & 1u);
    }

    if (!have_fmt || !have_data || data_size < (uint32_t)channels * 2u) {
        free(buf);
        return -1;
    }

    uint32_t frame_bytes = (uint32_t)channels * 2u;
    uint32_t frames = data_size / frame_bytes;
    size_t sample_count = (size_t)frames * channels;
    int16_t *pcm = (int16_t *)malloc(sample_count * sizeof(int16_t));
    if (!pcm) {
        free(buf);
        return -1;
    }
    for (size_t i = 0; i < sample_count; i++) {
        pcm[i] = (int16_t)rd_le16(data_ptr + i * 2u);
    }
    free(buf);

    out->samples = pcm;
    out->frames = frames;
    out->sample_rate = sample_rate;
    out->channels = channels;
    out->nominal_rate = 0u;
    return 0;
}

void psx_wav_free(psx_wav_data *wav) {
    if (!wav) return;
    free(wav->samples);
    memset(wav, 0, sizeof *wav);
}

/* ---- filename parsers & recursive directory scanner -------------------------------------------- */
static int parse_vag_filename(const char *name, uint64_t *out_hash, uint32_t *out_rate) {
    if (!has_wav_ext(name)) return 0;
    if ((name[0] | 0x20) != 'v' || (name[1] | 0x20) != 'a' || (name[2] | 0x20) != 'g' || name[3] != '_')
        return 0;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        char c = name[4 + i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return 0;
        h = (h << 4) | d;
    }
    const char *rest = name + 20;
    if (*rest != '.' && *rest != '_') return 0;
    uint32_t rate = 0;
    /* Optional _r<psx_rate> nominal rate tag (e.g. vag_<16-hex>_r12400.wav). */
    for (const char *p = rest; *p && *p != '.'; p++) {
        if (p[0] == '_' && (p[1] | 0x20) == 'r' && p[2] >= '0' && p[2] <= '9') {
            char *end = NULL;
            unsigned long r = strtoul(p + 2, &end, 10);
            if (end && (*end == '.' || *end == '_') && r >= 1000ul && r <= 192000ul) {
                rate = (uint32_t)r;
                break;
            }
        }
    }
    *out_hash = h;
    *out_rate = rate;
    return 1;
}

static int parse_xa_filename(const char *name, int *out_has_lba, uint32_t *out_lba,
                             uint8_t *out_file, uint8_t *out_chan) {
    if (!has_wav_ext(name)) return 0;
    if ((name[0] | 0x20) != 'x' || (name[1] | 0x20) != 'a' || name[2] != '_') return 0;
    const char *p = name + 3;
    int has_lba = 0;
    uint32_t lba = 0;
    if (*p >= '0' && *p <= '9') {
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (!end || *end != '_' || v > 0xFFFFFFFFul) return 0;
        has_lba = 1;
        lba = (uint32_t)v;
        p = end + 1;
    }
    if ((*p | 0x20) != 'f') return 0;
    p++;
    if (*p < '0' || *p > '9') return 0;
    char *end = NULL;
    unsigned long fnum = strtoul(p, &end, 10);
    if (!end || *end != '_' || fnum > 255ul) return 0;
    p = end + 1;
    if ((*p | 0x20) != 'c') return 0;
    p++;
    if (*p < '0' || *p > '9') return 0;
    unsigned long cnum = strtoul(p, &end, 10);
    if (!end || (*end != '.' && *end != '_') || cnum > 255ul) return 0;
    *out_has_lba = has_lba;
    *out_lba = lba;
    *out_file = (uint8_t)fnum;
    *out_chan = (uint8_t)cnum;
    return 1;
}

static void add_pack_file(const char *fname, const char *full_path) {
    uint64_t hash = 0;
    uint32_t rate = 0;
    if (parse_vag_filename(fname, &hash, &rate)) {
        if (grow_arr((void **)&vag_entries, &vag_cap, vag_count + 1u, sizeof(vag_entry))) {
            vag_entry *e = &vag_entries[vag_count++];
            memset(e, 0, sizeof *e);
            e->hash = hash;
            e->nominal_rate = rate;
            e->path = dup_str(full_path);
        }
        return;
    }
    int has_lba = 0;
    uint32_t lba = 0;
    uint8_t fnum = 0, cnum = 0;
    if (parse_xa_filename(fname, &has_lba, &lba, &fnum, &cnum)) {
        if (grow_arr((void **)&xa_entries, &xa_cap, xa_count + 1u, sizeof(xa_entry))) {
            xa_entry *e = &xa_entries[xa_count++];
            memset(e, 0, sizeof *e);
            e->has_lba = has_lba;
            e->lba = lba;
            e->file = fnum;
            e->chan = cnum;
            e->path = dup_str(full_path);
        }
    }
}

static void scan_dir_recursive(const char *dir) {
    size_t dlen = strlen(dir);
    int has_sep = (dlen > 0 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\'));
#ifdef _WIN32
    char *pattern = (char *)malloc(dlen + 4u);
    if (!pattern) return;
    snprintf(pattern, dlen + 4u, "%s%s*", dir, has_sep ? "" : "/");
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.') continue;
        size_t flen = strlen(fd.cFileName);
        char *full = (char *)malloc(dlen + 2u + flen);
        if (!full) continue;
        snprintf(full, dlen + 2u + flen, "%s%s%s", dir, has_sep ? "" : "/", fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) scan_dir_recursive(full);
        else add_pack_file(fd.cFileName, full);
        free(full);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        size_t flen = strlen(de->d_name);
        char *full = (char *)malloc(dlen + 2u + flen);
        if (!full) continue;
        snprintf(full, dlen + 2u + flen, "%s%s%s", dir, has_sep ? "" : "/", de->d_name);
        struct stat st;
        if (stat(full, &st) == 0) {
            if (S_ISDIR(st.st_mode)) scan_dir_recursive(full);
            else if (S_ISREG(st.st_mode)) add_pack_file(de->d_name, full);
        }
        free(full);
    }
    closedir(dp);
#endif
}

static void rebuild_vag_htab(void) {
    free(vag_htab);
    vag_htab = NULL;
    vag_hcap = 0;
    if (vag_count == 0) return;
    uint32_t cap = 64u;
    while (cap < vag_count * 2u) cap *= 2u;
    int *ht = (int *)malloc((size_t)cap * sizeof(int));
    if (!ht) return;
    for (uint32_t i = 0; i < cap; i++) ht[i] = -1;
    uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < vag_count; i++) {
        uint64_t h = vag_entries[i].hash;
        uint32_t s = (uint32_t)(h ^ (h >> 32)) & mask;
        while (ht[s] >= 0) s = (s + 1u) & mask;
        ht[s] = (int)i;
    }
    vag_htab = ht;
    vag_hcap = cap;
}

static int find_vag_index(uint64_t hash) {
    if (!vag_htab || !vag_hcap) return -1;
    uint32_t mask = vag_hcap - 1u;
    uint32_t s = (uint32_t)(hash ^ (hash >> 32)) & mask;
    while (vag_htab[s] >= 0) {
        int idx = vag_htab[s];
        if (vag_entries[idx].hash == hash) return idx;
        s = (s + 1u) & mask;
    }
    return -1;
}

static int find_xa_index(uint32_t start_lba, uint32_t file_lba, uint8_t file, uint8_t chan) {
    if (xa_count == 0) return -1;
    /* Priority 1: exact start_lba (CdlSetloc) + file + chan */
    for (uint32_t i = 0; i < xa_count; i++) {
        if (xa_entries[i].has_lba && xa_entries[i].lba == start_lba &&
            xa_entries[i].file == file && xa_entries[i].chan == chan)
            return (int)i;
    }
    /* Priority 2: enclosing ISO file_lba + file + chan */
    if (file_lba != 0u && file_lba != start_lba) {
        for (uint32_t i = 0; i < xa_count; i++) {
            if (xa_entries[i].has_lba && xa_entries[i].lba == file_lba &&
                xa_entries[i].file == file && xa_entries[i].chan == chan)
                return (int)i;
        }
    }
    /* Priority 3: LBA-independent fallback xa_f<file>_c<chan>.wav */
    for (uint32_t i = 0; i < xa_count; i++) {
        if (!xa_entries[i].has_lba && xa_entries[i].file == file && xa_entries[i].chan == chan)
            return (int)i;
    }
    return -1;
}

/* ---- public lifecycle -------------------------------------------------------------------------- */
void psx_audio_pack_unload(void) {
    for (uint32_t i = 0; i < vag_count; i++) {
        psx_wav_free(&vag_entries[i].wav);
        free(vag_entries[i].path);
    }
    free(vag_entries); vag_entries = NULL; vag_count = vag_cap = 0;
    free(vag_htab); vag_htab = NULL; vag_hcap = 0;

    for (uint32_t i = 0; i < xa_count; i++) {
        psx_wav_free(&xa_entries[i].wav);
        free(xa_entries[i].path);
    }
    free(xa_entries); xa_entries = NULL; xa_count = xa_cap = 0;

    free(pack_dir_str); pack_dir_str = NULL;
    free(logged_hashes); logged_hashes = NULL; logged_cap = logged_count = 0;
    pack_loaded = 0;
    psx_audio_pack_set_bgm_enabled(1);
    stat_vag_hits = stat_xa_hits = 0;
    psx_audio_pack_spu_reset();
    psx_audio_pack_xa_reset();
}

int psx_audio_pack_load(const char *dir) {
    psx_audio_pack_unload();
    return psx_audio_pack_add(dir);
}

/* Called only during startup, before the SDL and guest threads share the catalog. */
int psx_audio_pack_add(const char *dir) {
    if (!dir || !*dir) return -1;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(dir);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return -1;
#else
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
#endif
    if (!pack_dir_str) pack_dir_str = dup_str(dir);
    scan_dir_recursive(dir);
    rebuild_vag_htab();
    pack_loaded = (vag_count > 0u || xa_count > 0u);
    psx_audio_pack_set_bgm_enabled(1);
    return 0;
}

int psx_audio_pack_loaded(void) { return pack_loaded; }

void psx_audio_pack_set_bgm_enabled(int enabled) {
#ifdef _WIN32
    InterlockedExchange(&bgm_enabled, !!enabled);
#else
    atomic_store_explicit(&bgm_enabled, !!enabled, memory_order_relaxed);
#endif
}

int psx_audio_pack_bgm_enabled(void) {
#ifdef _WIN32
    return pack_loaded && InterlockedCompareExchange(&bgm_enabled, 0, 0);
#else
    return pack_loaded && atomic_load_explicit(&bgm_enabled, memory_order_relaxed);
#endif
}

void psx_audio_pack_set_dump_dir(const char *dir) {
    free(dump_dir_str);
    dump_dir_str = (dir && *dir) ? dup_str(dir) : NULL;
    if (dump_dir_str) make_dir(dump_dir_str);
}

static int want_vag_log(void) {
    const char *env = getenv("PSX_DUMP_VAG_HASHES");
    return (env && env[0] && env[0] != '0');
}

/* ---- SPU VAG scanning, hashing & lookup -------------------------------------------------------- */
void psx_audio_pack_spu_reset(void) {
    memset(spu_writes, 0, sizeof spu_writes);
    spu_write_cursor = 0;
}

void psx_audio_pack_note_spu_write(uint32_t spu_addr, const uint8_t *data, uint32_t bytes) {
    if (!data || bytes == 0u) return;
    if (!pack_loaded && !dump_dir_str && !want_vag_log()) return;
    uint32_t aligned = spu_addr & 0x7FFF8u;
    uint64_t h = psx_audio_fnv1a64(data, bytes);
    /* Update existing slot for same start address, or allocate next ring slot. */
    int slot = -1;
    for (int i = 0; i < SPU_WRITE_SLOTS; i++) {
        if (spu_writes[i].valid && spu_writes[i].addr == aligned) { slot = i; break; }
    }
    if (slot < 0) {
        slot = (int)(spu_write_cursor++ % SPU_WRITE_SLOTS);
    }
    spu_writes[slot].addr = aligned;
    spu_writes[slot].bytes = bytes;
    spu_writes[slot].hash = h;
    spu_writes[slot].valid = 1;
    if (want_vag_log()) {
        fprintf(stderr, "audio-pack: SpuWrite addr=0x%05x bytes=%u hash=%016llx\n",
                aligned, bytes, (unsigned long long)h);
    }
}

uint32_t psx_audio_vag_scan(const uint8_t sound_ram[512 * 1024], uint32_t start_addr, int *out_looped) {
    uint32_t base = start_addr & 0x7FFF0u;
    uint32_t off = 0u;
    if (out_looped) *out_looped = 0;
    while (off + 16u <= SPU_RAM_BYTES) {
        uint8_t flags = sound_ram[(base + off + 1u) & 0x7FFFFu];
        off += 16u;
        if (flags & 1u) {
            if (out_looped) *out_looped = (flags & 2u) ? 1 : 0;
            return off;
        }
    }
    return 0u;
}

static uint64_t hash_sound_ram_range(const uint8_t sound_ram[512 * 1024], uint32_t base, uint32_t len) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < len; i++) {
        h ^= sound_ram[(base + i) & 0x7FFFFu];
        h *= 0x100000001B3ull;
    }
    return h;
}

static void maybe_dump_vag(const uint8_t sound_ram[512 * 1024], uint32_t start_addr,
                           uint32_t len, uint64_t hash, int matched) {
    int do_log = want_vag_log();
    if (!dump_dir_str && !do_log) return;
    if (hash_set_insert(&logged_hashes, &logged_cap, &logged_count, hash)) return;
    if (do_log) {
        fprintf(stderr, "audio-pack: key_on vag_%016llx addr=0x%05x bytes=%u %s\n",
                (unsigned long long)hash, start_addr & 0x7FFF0u, len, matched ? "[HIT]" : "[miss]");
    }
    if (dump_dir_str && len > 0u) {
        size_t dlen = strlen(dump_dir_str);
        char *outp = (char *)malloc(dlen + 64u);
        if (outp) {
            snprintf(outp, dlen + 64u, "%s/vag_%016llx.vag", dump_dir_str, (unsigned long long)hash);
            FILE *f = fopen(outp, "wb");
            if (f) {
                uint32_t base = start_addr & 0x7FFF0u;
                for (uint32_t i = 0; i < len; i++) fputc(sound_ram[(base + i) & 0x7FFFFu], f);
                fclose(f);
            }
            free(outp);
        }
    }
}

static const psx_wav_data *ensure_vag_loaded(int idx) {
    if (idx < 0 || (uint32_t)idx >= vag_count) return NULL;
    vag_entry *e = &vag_entries[idx];
    if (e->loaded == 0) {
        if (psx_wav_load(e->path, &e->wav) == 0) {
            e->wav.nominal_rate = e->nominal_rate;
            e->loaded = 1;
        } else {
            e->loaded = -1;
        }
    }
    return e->loaded == 1 ? &e->wav : NULL;
}

const psx_wav_data *psx_audio_pack_lookup_vag(const uint8_t sound_ram[512 * 1024],
                                              uint32_t start_addr, uint64_t *out_hash, int *out_looped) {
    if (!pack_loaded && !dump_dir_str && !want_vag_log()) return NULL;
    uint32_t base = start_addr & 0x7FFF0u;
    int looped = 0;
    uint32_t len = psx_audio_vag_scan(sound_ram, base, &looped);
    if (out_looped) *out_looped = looped;

    uint64_t hash = 0;
    int idx = -1;
    if (len > 0u) {
        hash = hash_sound_ram_range(sound_ram, base, len);
        idx = find_vag_index(hash);
    }
    /* Fallback: check exact SpuWrite buffer hash registered at this start address. */
    if (idx < 0) {
        uint32_t aligned = start_addr & 0x7FFF8u;
        for (int i = 0; i < SPU_WRITE_SLOTS; i++) {
            if (spu_writes[i].valid && spu_writes[i].addr == aligned) {
                int widx = find_vag_index(spu_writes[i].hash);
                if (widx >= 0) {
                    idx = widx;
                    hash = spu_writes[i].hash;
                    if (len == 0u) len = spu_writes[i].bytes;
                    break;
                }
            }
        }
    }
    if (out_hash) *out_hash = hash;
    const psx_wav_data *wav = (idx >= 0) ? ensure_vag_loaded(idx) : NULL;
    if (wav) stat_vag_hits++;
    if (hash != 0u) maybe_dump_vag(sound_ram, base, len, hash, wav != NULL);
    return wav;
}

/* ---- XA BGM streaming -------------------------------------------------------------------------- */
void psx_audio_pack_xa_reset(void) {
    xa_cur_idx = -1;
    xa_cur_start_lba = 0u;
    xa_cur_file = xa_cur_chan = 0u;
    xa_pos_fp = 0u;
}

static const psx_wav_data *ensure_xa_loaded(int idx) {
    if (idx < 0 || (uint32_t)idx >= xa_count) return NULL;
    xa_entry *e = &xa_entries[idx];
    if (e->loaded == 0) {
        if (psx_wav_load(e->path, &e->wav) == 0 && e->wav.frames > 0u) e->loaded = 1;
        else e->loaded = -1;
    }
    return e->loaded == 1 ? &e->wav : NULL;
}

int psx_audio_pack_xa_sector(uint32_t start_lba, uint32_t file_lba, uint8_t file, uint8_t chan,
                             int16_t *out_stereo, unsigned out_pairs) {
    if (want_vag_log()) {
        static uint32_t last_log_start = 0xFFFFFFFFu;
        static uint8_t last_log_f = 0xFFu, last_log_c = 0xFFu;
        if (start_lba != last_log_start || file != last_log_f || chan != last_log_c) {
            last_log_start = start_lba;
            last_log_f = file;
            last_log_c = chan;
            fprintf(stderr, "audio-pack: XA stream start_lba=%u file_lba=%u f=%u c=%u\n",
                    start_lba, file_lba, (unsigned)file, (unsigned)chan);
        }
    }
    if (!pack_loaded || xa_count == 0u || !out_stereo || out_pairs == 0u) return 0;

    int idx = find_xa_index(start_lba, file_lba, file, chan);
    if (idx < 0) return 0;

    const psx_wav_data *wav = ensure_xa_loaded(idx);
    if (!wav || wav->frames == 0u) return 0;

    if (idx != xa_cur_idx || start_lba != xa_cur_start_lba ||
        file != xa_cur_file || chan != xa_cur_chan) {
        xa_cur_idx = idx;
        xa_cur_start_lba = start_lba;
        xa_cur_file = file;
        xa_cur_chan = chan;
        xa_pos_fp = 0u;
    }

    uint32_t nframes = wav->frames;
    uint64_t limit_fp = (uint64_t)nframes << 32;
    uint64_t step_fp = ((uint64_t)wav->sample_rate << 32) / 44100ull;

    /* Keep position even when playing the disc. A later F7 should switch at
     * the current sector, without resuming an earlier point in the song. */
    if (!psx_audio_pack_bgm_enabled()) {
        xa_pos_fp = (xa_pos_fp + step_fp * out_pairs) % limit_fp;
        return 0;
    }
    if (wav->sample_rate == 44100u && wav->channels == 2u) {
        uint32_t pos = (uint32_t)(xa_pos_fp >> 32) % nframes;
        for (unsigned i = 0; i < out_pairs; i++) {
            out_stereo[2u * i]     = wav->samples[2u * pos];
            out_stereo[2u * i + 1] = wav->samples[2u * pos + 1];
            if (++pos >= nframes) pos = 0u;
        }
        xa_pos_fp = (uint64_t)pos << 32;
    } else {
        uint64_t pos_fp = xa_pos_fp % limit_fp;
        for (unsigned i = 0; i < out_pairs; i++) {
            uint32_t i0 = (uint32_t)(pos_fp >> 32);
            uint32_t i1 = (i0 + 1u < nframes) ? (i0 + 1u) : 0u;
            int32_t frac = (int32_t)((pos_fp >> 16) & 0xFFFFu);
            if (wav->channels == 2u) {
                int32_t l0 = wav->samples[2u * i0], l1 = wav->samples[2u * i1];
                int32_t r0 = wav->samples[2u * i0 + 1], r1 = wav->samples[2u * i1 + 1];
                out_stereo[2u * i]     = (int16_t)(l0 + (((int64_t)(l1 - l0) * frac) >> 16));
                out_stereo[2u * i + 1] = (int16_t)(r0 + (((int64_t)(r1 - r0) * frac) >> 16));
            } else {
                int32_t m0 = wav->samples[i0], m1 = wav->samples[i1];
                int16_t s = (int16_t)(m0 + (((int64_t)(m1 - m0) * frac) >> 16));
                out_stereo[2u * i]     = s;
                out_stereo[2u * i + 1] = s;
            }
            pos_fp += step_fp;
            if (pos_fp >= limit_fp) pos_fp %= limit_fp;
        }
        xa_pos_fp = pos_fp;
    }

    stat_xa_hits++;
    return 1;
}

uint32_t psx_audio_pack_vag_count(void) { return vag_count; }
uint32_t psx_audio_pack_xa_count(void)  { return xa_count; }
uint32_t psx_audio_pack_vag_hits(void)  { return stat_vag_hits; }
uint32_t psx_audio_pack_xa_hits(void)   { return stat_xa_hits; }

void psx_audio_pack_report(FILE *out) {
    if (!pack_loaded || !out) return;
    fprintf(out, "audio pack: %u VAGs (%u hits), %u XA tracks (%u sector hits, BGM %s) from %s\n",
            vag_count, stat_vag_hits, xa_count, stat_xa_hits,
            psx_audio_pack_bgm_enabled() ? "pack" : "original-PSX", pack_dir_str ? pack_dir_str : "?");
}
