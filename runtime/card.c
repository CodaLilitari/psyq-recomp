/* psyq-recomp runtime: memory cards (psx-spx, "Memory Card Data Format" and "BIOS Memory Card
 * Functions"). A card is a raw 128 KB image: 16 blocks of 8 KB, each 64 frames of 128 bytes.
 * Block 0 is the directory: an "MC" header frame, fifteen directory frames, the broken sector
 * list with its replacement data, and a write-test copy of the header. Files chain whole blocks;
 * the BIOS file layer in bios.c works through here, as do the sector functions.
 *
 * Nothing is inserted until a front end opens an image (psx_card_open): a missing file is created
 * formatted, a 128 KB file is loaded as it stands, anything else is refused. Writes go back to
 * the file frame by frame as they happen.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "devices.h"

enum { CARD_BYTES = 0x20000, FRAME = 0x80, BLOCK = 0x2000, FRAMES = CARD_BYTES / FRAME };

typedef struct {
    FILE *file;
    uint8_t image[CARD_BYTES];
    int present;
} card_slot;

static card_slot cards[2];
static uint64_t stat_sector_reads, stat_sector_writes;

static uint8_t frame_checksum(const uint8_t *frame) {
    uint8_t sum = 0;
    for (int i = 0; i < FRAME - 1; i++) sum ^= frame[i];
    return sum;
}

static int flush_frame(unsigned slot, unsigned frame) {
    card_slot *card = &cards[slot & 1u];
    return card->file && fseek(card->file, (long)(frame * FRAME), SEEK_SET) == 0 &&
           fwrite(card->image + frame * FRAME, 1, FRAME, card->file) == FRAME &&
           fflush(card->file) == 0;
}

static uint8_t *frame_at(unsigned slot, unsigned frame) {
    return cards[slot & 1u].image + (frame & (FRAMES - 1)) * FRAME;
}

/* The broken sector list maps a frame to its replacement frame in block 0; the file layer and the
 * directory go through it, the BIOS's direct sector functions do not. */
static unsigned map_frame(unsigned slot, unsigned frame) {
    for (unsigned i = 0; i < 20; i++) {
        uint32_t broken;
        memcpy(&broken, frame_at(slot, 16 + i), 4);
        if (broken == frame) return 36 + i;
    }
    return frame;
}

static void format_image(uint8_t *image) {
    memset(image, 0, CARD_BYTES);
    uint8_t *header = image;
    header[0] = 'M';
    header[1] = 'C';
    header[FRAME - 1] = frame_checksum(header);                 /* 0Eh */
    for (unsigned i = 1; i < 16; i++) {
        uint8_t *dir = image + i * FRAME;
        uint32_t state = 0xA0;                                  /* free, freshly formatted */
        uint16_t next = 0xFFFF;
        memcpy(dir, &state, 4);
        memcpy(dir + 8, &next, 2);
        dir[FRAME - 1] = frame_checksum(dir);
    }
    for (unsigned i = 16; i < 36; i++) {
        uint8_t *entry = image + i * FRAME;
        memset(entry, 0xFF, 4);                                 /* no broken sector */
        entry[FRAME - 1] = frame_checksum(entry);
    }
    memset(image + 36 * FRAME, 0xFF, 27 * FRAME);              /* replacement data and unused frames */
    memcpy(image + 63 * FRAME, header, FRAME);                  /* the write test frame */
}

/* Whatever goes wrong is said here, as the front ends only pass the failure on. */
int psx_card_open(unsigned slot, const char *path) {
    card_slot *card = &cards[slot & 1u];
    FILE *f = fopen(path, "r+b");
    if (!f) {
        f = fopen(path, "w+b");
        if (!f) { perror(path); return 1; }
        format_image(card->image);
        if (fwrite(card->image, 1, CARD_BYTES, f) != CARD_BYTES || fflush(f) != 0) {
            perror(path);
            fclose(f);
            return 1;
        }
    } else {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        if (size != CARD_BYTES) {
            fprintf(stderr, "%s: a memory card image is %d bytes, this file is %ld\n", path, CARD_BYTES, size);
            fclose(f);
            return 1;
        }
        fseek(f, 0, SEEK_SET);
        if (fread(card->image, 1, CARD_BYTES, f) != CARD_BYTES) {
            perror(path);
            fclose(f);
            return 1;
        }
    }
    card->file = f;
    card->present = 1;
    return 0;
}

int psx_card_present(unsigned slot) { return cards[slot & 1u].present; }

int psx_card_formatted(unsigned slot) {
    if (!psx_card_present(slot)) return 0;
    const uint8_t *header = frame_at(slot, 0);
    return header[0] == 'M' && header[1] == 'C' && header[FRAME - 1] == frame_checksum(header);
}

void psx_card_format(unsigned slot) {
    if (!psx_card_present(slot)) return;
    format_image(cards[slot & 1u].image);
    FILE *f = cards[slot & 1u].file;
    if (f && fseek(f, 0, SEEK_SET) == 0) {
        fwrite(cards[slot & 1u].image, 1, CARD_BYTES, f);
        fflush(f);
    }
}

void psx_card_sector_read(unsigned slot, unsigned sector, uint8_t dst[128]) {
    memcpy(dst, frame_at(slot, sector & 0x3FFu), FRAME);
    stat_sector_reads++;
}

void psx_card_sector_write(unsigned slot, unsigned sector, const uint8_t src[128]) {
    memcpy(frame_at(slot, sector & 0x3FFu), src, FRAME);
    flush_frame(slot, sector & 0x3FFu);
    stat_sector_writes++;
}

/* ---- the directory and files --------------------------------------------------------------------- */
static uint32_t dir_state(unsigned slot, int index) {
    uint32_t state;
    memcpy(&state, frame_at(slot, map_frame(slot, (unsigned)index)), 4);
    return state;
}

static void dir_write(unsigned slot, int index, uint8_t *frame) {
    frame[FRAME - 1] = frame_checksum(frame);
    unsigned physical = map_frame(slot, (unsigned)index);
    memcpy(frame_at(slot, physical), frame, FRAME);
    flush_frame(slot, physical);
}

static int name_match(const char *pattern, const char *name) {
    for (;;) {
        char p = *pattern++;
        if (p == '*') return 1;                    /* ignore all following characters */
        if (p == '?') {
            if (*name) name++;
            else if (*pattern) continue;            /* "?" may match the terminating zero (a BIOS bug) */
            else return 1;
            continue;
        }
        if (p != *name) return 0;
        if (!p) return 1;
        name++;
    }
}

/* The next file from directory frame `start` on whose name fits. The BIOS looks at files that exist or, when
 * asked to (C(1Ah), and to undelete), at deleted ones, never at both. */
int psx_card_scan(unsigned slot, const char *pattern, int start, int deleted, psx_card_entry *out) {
    for (int i = start < 1 ? 1 : start; i < 16; i++) {
        if (dir_state(slot, i) != (deleted ? 0xA1u : 0x51u)) continue;      /* first-or-only block entries only */
        const uint8_t *dir = frame_at(slot, map_frame(slot, (unsigned)i));
        char name[21];
        memcpy(name, dir + 0x0A, 20);
        name[20] = 0;
        if (!name_match(pattern, name)) continue;
        out->index = i;
        out->deleted = deleted;
        memcpy(&out->size, dir + 4, 4);
        memcpy(out->name, name, sizeof out->name);
        out->count = 0;
        for (int block = i; block >= 1 && block < 16 && out->count < 15;) {
            out->blocks[out->count++] = block;
            const uint8_t *entry = frame_at(slot, map_frame(slot, (unsigned)block));
            uint16_t next;
            memcpy(&next, entry + 8, 2);
            if (next == 0xFFFF) break;
            block = next + 1;
        }
        return i + 1;
    }
    return 0;
}

int psx_card_lookup(unsigned slot, const char *name, psx_card_entry *out) {
    return psx_card_scan(slot, name, 1, 0, out) != 0;
}

int psx_card_create(unsigned slot, const char *name, unsigned blocks) {
    psx_card_entry existing;
    if (psx_card_lookup(slot, name, &existing)) return 0x11;    /* a deleted one is no obstacle */
    int chain[15];
    unsigned found = 0;
    for (int i = 1; i < 16 && found < blocks; i++) {
        uint32_t state = dir_state(slot, i);
        if (state == 0xA0 || state == 0xA1 || state == 0xA2 || state == 0xA3) chain[found++] = i;
    }
    if (found < blocks) return 0x1C;                            /* not enough free blocks */
    for (unsigned k = 0; k < blocks; k++) {
        uint8_t frame[FRAME];
        memset(frame, 0, sizeof frame);
        uint32_t state = blocks == 1 || k == 0 ? 0x51 : (k + 1 == blocks ? 0x53 : 0x52);
        uint16_t next = k + 1 < blocks ? (uint16_t)(chain[k + 1] - 1) : 0xFFFF;
        memcpy(frame, &state, 4);
        memcpy(frame + 8, &next, 2);
        if (k == 0) {
            uint32_t size = blocks * BLOCK;
            memcpy(frame + 4, &size, 4);
            size_t length = strlen(name);
            if (length > 20) length = 20;
            memcpy(frame + 0x0A, name, length);
        }
        dir_write(slot, chain[k], frame);
    }
    return 0;
}

static int set_states(unsigned slot, const psx_card_entry *file, int deleted) {
    for (int k = 0; k < file->count; k++) {
        uint8_t frame[FRAME];
        memcpy(frame, frame_at(slot, map_frame(slot, (unsigned)file->blocks[k])), FRAME);
        uint32_t state;
        memcpy(&state, frame, 4);
        state = deleted ? (state & 0x0F) | 0xA0 : (state & 0x0F) | 0x50;
        memcpy(frame, &state, 4);
        dir_write(slot, file->blocks[k], frame);
    }
    return 0;
}

int psx_card_delete(unsigned slot, const char *name) {
    psx_card_entry file;
    if (!psx_card_lookup(slot, name, &file)) return 0x02;
    return set_states(slot, &file, 1);
}

int psx_card_undelete(unsigned slot, const char *name) {
    psx_card_entry file, clash;
    if (!psx_card_scan(slot, name, 1, 1, &file)) return 0x02;
    if (psx_card_lookup(slot, name, &clash)) return 0x11;
    return set_states(slot, &file, 0);
}

int psx_card_rename(unsigned slot, const char *from, const char *to) {
    psx_card_entry file, clash;
    if (!psx_card_lookup(slot, from, &file)) return 0x02;
    if (psx_card_lookup(slot, to, &clash)) return 0x11;
    uint8_t frame[FRAME];
    memcpy(frame, frame_at(slot, map_frame(slot, (unsigned)file.blocks[0])), FRAME);
    memset(frame + 0x0A, 0, 20);
    size_t length = strlen(to);
    if (length > 20) length = 20;
    memcpy(frame + 0x0A, to, length);
    dir_write(slot, file.blocks[0], frame);
    return 0;
}

static unsigned file_frame(unsigned slot, const psx_card_entry *file, uint32_t offset) {
    unsigned block = (unsigned)file->blocks[offset / BLOCK];
    return map_frame(slot, block * 64 + (offset % BLOCK) / FRAME);
}

uint32_t psx_card_file_read(unsigned slot, const psx_card_entry *file, uint32_t pos, uint8_t *dst, uint32_t length) {
    if (pos >= file->size) return 0;
    if (length > file->size - pos) length = file->size - pos;
    uint32_t done = 0;
    while (done < length) {
        unsigned at = (pos + done) % FRAME;
        unsigned step = FRAME - at;
        if (step > length - done) step = length - done;
        memcpy(dst + done, frame_at(slot, file_frame(slot, file, pos + done)) + at, step);
        done += step;
    }
    return done;
}

uint32_t psx_card_file_write(unsigned slot, const psx_card_entry *file, uint32_t pos, const uint8_t *src, uint32_t length) {
    if (pos >= file->size) return 0;
    if (length > file->size - pos) length = file->size - pos;
    uint32_t done = 0;
    while (done < length) {
        unsigned at = (pos + done) % FRAME;
        unsigned step = FRAME - at;
        if (step > length - done) step = length - done;
        unsigned frame = file_frame(slot, file, pos + done);
        uint8_t *dest = frame_at(slot, frame) + at;
        uint8_t original[FRAME];
        memcpy(original, dest, step);
        memcpy(dest, src + done, step);
        if (!flush_frame(slot, frame)) {
            memcpy(dest, original, step);
            break;
        }
        done += step;
    }
    return done;
}

void psx_card_report(FILE *out) {
    for (unsigned slot = 0; slot < 2; slot++) {
        if (!psx_card_present(slot)) {
            fprintf(out, "memory card slot %u: empty\n", slot + 1);
            continue;
        }
        int files = 0;
        psx_card_entry entry;
        for (int at = psx_card_scan(slot, "*", 1, 0, &entry); at; at = psx_card_scan(slot, "*", at, 0, &entry)) files++;
        fprintf(out, "memory card slot %u: %s, %d files\n", slot + 1,
                psx_card_formatted(slot) ? "formatted" : "unformatted", files);
    }
    fprintf(out, "memory card sectors: %llu read, %llu written (direct)\n",
            (unsigned long long)stat_sector_reads, (unsigned long long)stat_sector_writes);
}
