/* What the two command-line front ends share: exit codes, output files, and --input scripts. */
#ifndef PSX_RUNNER_H
#define PSX_RUNNER_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "net.h"

/* Keep setup and output errors distinct from all guest stop codes in runtime.h. */
enum { PSX_RUN_USAGE = 64, PSX_RUN_ERROR = 70 };

/* Choose the board before loading a program or handing off VRAM. A port supplies its own devices. */
static const char *runner_target;

static int set_runner_target(const char *name) {
    if (runner_target || (strcmp(name, "psx") && strcmp(name, "system12"))) return 0;
    runner_target = name;
    if (!strcmp(name, "system12")) {
        psx_memory_set_ram_4mb(1);
        psx_gpu_set_vram_2mb(1);
    }
    return 1;
}

static void report_target(FILE *out) {
    if (runner_target)
        fprintf(out, "target: %s (%u KiB RAM, %zu KiB VRAM)\n",
                runner_target, (unsigned)(psx_ram_size() / 1024), psx_gpu_vram_bytes() / 1024);
}

/* PS-X EXE or a System 12 load image from the compiler. Mirror addresses as before, but
 * never allow a segment to cross the end of the selected memory, even on a short file. */
static int load_runner_image(const char *path, uint32_t h[10]) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return PSX_RUN_ERROR; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE load image\n", path);
        fclose(f);
        return PSX_RUN_ERROR;
    }
    memcpy(h, header + 0x10, 10 * sizeof *h);
    psx_memory_reset();
    uint32_t text = h[2] & psx_ram_mask, bss = h[6] & psx_ram_mask;
    if (h[3] > psx_ram_size() - text || fread(psx_ram + text, 1, h[3], f) != h[3]) {
        fprintf(stderr, "%s: text does not fit or is short\n", path);
        fclose(f);
        return PSX_RUN_ERROR;
    }
    fclose(f);
    if (h[6] && h[7]) {
        if (h[7] > psx_ram_size() - bss) {
            fprintf(stderr, "%s: BSS does not fit\n", path);
            return PSX_RUN_ERROR;
        }
        memset(psx_ram + bss, 0, h[7]);
    }
    return 0;
}

static int finish_output(FILE *stream, const char *path) {
    int failed = ferror(stream);
    if (fclose(stream) != 0 || failed) {
        fprintf(stderr, "could not finish writing %s\n", path);
        return PSX_RUN_ERROR;
    }
    return 0;
}

static int transfer_vram(const char *path, int writing) {
    static uint16_t words[1024 * 1024];
    size_t want = psx_gpu_vram_bytes();
    FILE *f = fopen(path, writing ? "wb" : "rb");
    if (!f) { perror(path); return PSX_RUN_ERROR; }
    if (writing) {
        psx_gpu_save_vram(words);
        fwrite(words, 1, want, f);
        return finish_output(f, path);
    }
    size_t n = fread(words, 1, want, f);
    fclose(f);
    if (n != want) {
        /* Allow handing a 1 MB PS1 VRAM snapshot (e.g. from TOP00) into a 2 MB VRAM target. */
        if (want == 2u * 1024u * 1024u && n == 1024u * 1024u) {
            memset((uint8_t *)words + n, 0, want - n);
        } else {
            fprintf(stderr, "%s: incomplete VRAM image\n", path);
            return PSX_RUN_ERROR;
        }
    }
    psx_gpu_load_vram(words);
    return 0;
}

/* --option NAME=VALUE, which the game's own code reads (runtime.h). */
static int parse_game_option(const char *text) {
    if (psx_game_option_set(text)) return 1;
    fprintf(stderr, "--option needs NAME=VALUE, at most 16 times\n");
    return 0;
}

/* After psx_game_init, which asks for the options it knows. */
static int unknown_game_option(void) {
    const char *text = psx_game_option_unknown();
    if (text) fprintf(stderr, "this game has no option %s\n", text);
    return text != NULL;
}

/* ---- --input: what a run is given, by frame ------------------------------------------------------
 *
 * One entry per line; '#' starts a comment.
 *
 *     FRAME PART[+PART...] [FRAMES]        held from that vblank for FRAMES frames (6 if not given)
 *     FRAME poke ADDRESS=VALUE             one word of main RAM is written at that vblank
 *
 * A part is a button: select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square. Or it is a
 * stick that is pushed, left-stick=X,Y or right-stick=X,Y, from -128 to 127 each, right and down above 0. Or
 * unplugged: then no controller is there. A poke starts a run from somewhere the buttons alone would take hours
 * to reach, such as a level of the game's own list. */
typedef struct held {
    uint64_t first, frames;
    uint16_t buttons;
    uint8_t unplugged, pushed[2], sticks[4];                /* pushed: the right stick, the left one */
} held;
typedef struct poked { uint64_t frame; uint32_t address, value; } poked;
typedef struct input_script {
    held *holds;
    poked *pokes;
    unsigned hold_count, poke_count, unplugs;
} input_script;

/* In PSX_PAD_* bit order (devices.h). */
static const char *const pad_names[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                          "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};

static int pad_bit(const char *word, size_t length) {
    for (int bit = 0; bit < 16; bit++) {
        const char *name = pad_names[bit];
        if (strlen(name) != length) continue;
        size_t k = 0;
        while (k < length && (word[k] | 0x20) == name[k]) k++;
        if (k == length) return 1 << bit;
    }
    return -1;
}

/* "right-stick=X,Y" or "left-stick=X,Y" */
static int parse_stick(held *h, const char *text, size_t length) {
    static const char *const names[2] = {"right-stick=", "left-stick="};
    char copy[32];
    if (length >= sizeof copy) return 0;
    memcpy(copy, text, length);
    copy[length] = 0;
    for (int stick = 0; stick < 2; stick++) {
        size_t name = strlen(names[stick]);
        int x, y, end = 0;
        if (strncmp(copy, names[stick], name)) continue;
        if (sscanf(copy + name, "%d,%d%n", &x, &y, &end) != 2 || copy[name + (size_t)end]) return 0;
        if (x < -128 || x > 127 || y < -128 || y > 127) return 0;
        h->pushed[stick] = 1;
        h->sticks[2 * stick] = (uint8_t)(x + 128);
        h->sticks[2 * stick + 1] = (uint8_t)(y + 128);
        return 1;
    }
    return 0;
}

static int parse_part(held *h, const char *text, size_t length) {
    int bit = pad_bit(text, length);
    if (bit >= 0) { h->buttons |= (uint16_t)bit; return 1; }
    if (length == 9 && !strncmp(text, "unplugged", length)) { h->unplugged = 1; return 1; }
    return parse_stick(h, text, length);
}

/* Room for one more entry in a list that grows by doubling. */
static int grow(void **list, unsigned count, size_t entry) {
    if (count & (count - 1)) return 1;                      /* not a power of two: there is room */
    void *more = realloc(*list, entry * (count ? 2u * count : 1u));
    if (more) *list = more;
    return more != NULL;
}

static int add_hold(input_script *script, const held *h) {
    if (!grow((void **)&script->holds, script->hold_count, sizeof *script->holds)) return 0;
    script->holds[script->hold_count++] = *h;
    script->unplugs += h->unplugged;
    return 1;
}

static int add_poke(input_script *script, uint64_t frame, uint32_t address, uint32_t value, uint32_t limit) {
    if ((address & 0x1FFFFFFFu) >= limit || address & 3u) return 0;
    if (!grow((void **)&script->pokes, script->poke_count, sizeof *script->pokes)) return 0;
    poked *p = &script->pokes[script->poke_count++];
    p->frame = frame;
    p->address = address;
    p->value = value;
    return 1;
}

/* "ADDRESS=VALUE" of a poke. */
static int parse_poke(input_script *script, uint64_t frame, const char *text, uint32_t limit) {
    char *end;
    unsigned long long address = strtoull(text, &end, 0), value;
    if (end == text || *end != '=' || address > UINT32_MAX) return 0;
    text = end + 1;
    value = strtoull(text, &end, 0);
    return end != text && !*end && value <= UINT32_MAX &&
           add_poke(script, frame, (uint32_t)address, (uint32_t)value, limit);
}

/* "FRAME:ADDRESS=VALUE" of the --poke option. */
static int parse_poke_option(input_script *script, const char *text) {
    char *end;
    uint64_t frame = strtoull(text, &end, 0);
    if (end != text && *end == ':' && parse_poke(script, frame, end + 1, PSX_RAM_MAX_SIZE)) return 1;
    fprintf(stderr, "--poke needs FRAME:ADDRESS=VALUE, a word of main RAM\n");
    return 0;
}

/* --target and --ram-4mb can follow --poke. Only the option parser knows which tokens are flags. */
static int check_cli_pokes(const input_script *script) {
    for (unsigned i = 0; i < script->poke_count; i++) {
        if ((script->pokes[i].address & 0x1FFFFFFFu) >= psx_ram_size()) {
            fprintf(stderr, "--poke address exceeds the selected RAM size\n");
            return 0;
        }
    }
    return 1;
}

static int load_input(const char *path, input_script *script) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return PSX_RUN_ERROR; }
    char line[256];
    unsigned number_of_line = 0;
    while (fgets(line, sizeof line, f)) {
        number_of_line++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char first[32] = "", what[160] = "", rest[64] = "";
        int got = sscanf(line, "%31s %159s %63s", first, what, rest);
        if (got <= 0) continue;
        uint64_t frame = strtoull(first, NULL, 0);
        if (got == 3 && !strcmp(what, "poke")) {
            if (parse_poke(script, frame, rest, psx_ram_size())) continue;
            fprintf(stderr, "%s:%u: expected FRAME poke ADDRESS=VALUE, a word of main RAM\n", path, number_of_line);
            fclose(f);
            return PSX_RUN_ERROR;
        }
        held h = {.first = frame, .frames = got >= 3 ? strtoull(rest, NULL, 0) : 6};
        for (const char *p = got < 2 ? "" : what; *p;) {
            size_t length = strcspn(p, "+");
            if (!parse_part(&h, p, length)) {
                fprintf(stderr, "%s:%u: unknown button '%.*s'\n", path, number_of_line, (int)length, p);
                fclose(f);
                return PSX_RUN_ERROR;
            }
            p += length + (p[length] == '+');
        }
        if (got < 2 || !add_hold(script, &h)) {
            fprintf(stderr, "%s:%u: expected FRAME BUTTON[+BUTTON...] [FRAMES]\n", path, number_of_line);
            fclose(f);
            return PSX_RUN_ERROR;
        }
    }
    fclose(f);
    return 0;
}

/* The controller at that frame. A stick that several lines push goes where the last of them says. */
static psx_net_pad script_pad(const input_script *script, uint64_t frame, int *unplugged) {
    psx_net_pad pad = {0, {0x80, 0x80, 0x80, 0x80}};
    if (unplugged) *unplugged = 0;
    for (unsigned i = 0; i < script->hold_count; i++) {
        const held *h = &script->holds[i];
        if (frame < h->first || frame - h->first >= h->frames) continue;
        pad.buttons |= h->buttons;
        for (int stick = 0; stick < 2; stick++)
            if (h->pushed[stick]) memcpy(pad.sticks + 2 * stick, h->sticks + 2 * stick, 2);
        if (unplugged && h->unplugged) *unplugged = 1;
    }
    return pad;
}

/* A port as its script has it at that frame. */
static void script_port(const input_script *script, uint64_t frame, int port) {
    int unplugged;
    psx_net_pad pad = script_pad(script, frame, &unplugged);
    if (pad.buttons != psx_pad_buttons[port])
        psx_trace_event(0, "%s: buttons %04x from frame %llu", port ? "pad2" : "pad", pad.buttons, (unsigned long long)frame);
    psx_pad_buttons[port] = pad.buttons;
    memcpy(port ? psx_pad_sticks_p2 : psx_pad_sticks, pad.sticks, sizeof pad.sticks);
    if (script->unplugs) psx_pad_connected[port] = !unplugged;
}

static void write_ram_word(uint32_t address, uint32_t value) {
    memcpy(psx_ram + (address & psx_ram_mask), &value, sizeof value);
}

static void script_pokes(const input_script *script, uint64_t frame) {
    for (unsigned i = 0; i < script->poke_count; i++) {
        const poked *p = &script->pokes[i];
        if (p->frame != frame) continue;
        write_ram_word(p->address, p->value);
        psx_trace_event(0, "poke: %08x = %08x at frame %llu", p->address, p->value, (unsigned long long)frame);
    }
}

/* What a run was given beside buttons, for its report. */
static void report_given(const input_script *one, const input_script *two, FILE *out) {
    unsigned pokes = one->poke_count + two->poke_count;
    psx_game_option_report(out);
    if (pokes) fprintf(out, "script: %u words of RAM to write, so this run does not come from the buttons alone\n", pokes);
}

#endif
