/* psyq-recomp runtime: run a recompiled PS-X EXE with no window.
 *
 *     headless GAME.EXE [--disc GAME.BIN] [--input FILE] [--trace FILE] [--trace-reads] [--report FILE]
 *                       [--frame FILE.ppm] [--sound FILE.wav] [--stack ADDR] [--waits N] [--frames N]
 *                       [--budget CYCLES]
 *
 * --frame writes the display area as a binary PPM when the run ends, for looking at it.
 * --sound writes the SPU mix as a 44.1 kHz WAV while the run goes, for listening to it.
 * --card/--card2 put a memory card image (128 KB, created formatted if missing) in slot 1/2.
 *
 * Loads the executable's text into RAM as the BIOS's Exec would (psx-spx, "Executable Files"),
 * sets the registers, and calls the entry point's recompiled function, over the baseline's device
 * models (devices.h). The run stops at the first wait on something not modelled (or after --waits
 * more), at a BIOS function or GTE command not written yet, at an error, after --frames frames, or
 * when the program ends; the report says which, and where.
 *
 * --input FILE scripts the pad in slot 1 by frame, so runs that need buttons stay repeatable. Each line
 * is FRAME BUTTON[+BUTTON...] [FRAMES]: the buttons are held from that vblank for FRAMES frames (6 if
 * not given); '#' starts a comment. Buttons: select l3 r3 start up right down left l2 r2 l1 r1
 * triangle circle cross square. A window build will feed psx_pad_buttons from the keyboard instead.
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];      /* recomp_overlays.c, written by psxrecomp.py */
extern const unsigned recomp_overlay_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

/* ---- --input: the pad's buttons, by frame ----------------------------------------------------- */
typedef struct held { uint64_t first, frames; uint16_t buttons; } held;
static held script[1024];
static unsigned script_count;

static const struct { const char *name; uint16_t bit; } button_names[] = {
    {"select", PSX_PAD_SELECT}, {"l3", PSX_PAD_L3}, {"r3", PSX_PAD_R3}, {"start", PSX_PAD_START},
    {"up", PSX_PAD_UP}, {"right", PSX_PAD_RIGHT}, {"down", PSX_PAD_DOWN}, {"left", PSX_PAD_LEFT},
    {"l2", PSX_PAD_L2}, {"r2", PSX_PAD_R2}, {"l1", PSX_PAD_L1}, {"r1", PSX_PAD_R1},
    {"triangle", PSX_PAD_TRIANGLE}, {"circle", PSX_PAD_CIRCLE}, {"cross", PSX_PAD_CROSS},
    {"square", PSX_PAD_SQUARE},
};

static int button_bit(const char *word, size_t length) {
    for (size_t i = 0; i < sizeof button_names / sizeof button_names[0]; i++) {
        const char *name = button_names[i].name;
        if (strlen(name) != length) continue;
        size_t k = 0;
        while (k < length && (word[k] | 0x20) == name[k]) k++;
        if (k == length) return button_names[i].bit;
    }
    return -1;
}

static int load_input(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[256];
    unsigned number_of_line = 0;
    while (fgets(line, sizeof line, f)) {
        number_of_line++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char first[32] = "", buttons[160] = "", frames[32] = "";
        int got = sscanf(line, "%31s %159s %31s", first, buttons, frames);
        if (got <= 0) continue;
        if (got < 2 || script_count == sizeof script / sizeof script[0]) {
            fprintf(stderr, "%s:%u: expected FRAME BUTTON[+BUTTON...] [FRAMES]\n", path, number_of_line);
            fclose(f);
            return 1;
        }
        held *h = &script[script_count++];
        h->first = strtoull(first, NULL, 0);
        h->frames = got >= 3 ? strtoull(frames, NULL, 0) : 6;
        h->buttons = 0;
        for (const char *p = buttons; *p;) {
            size_t length = strcspn(p, "+");
            int bit = button_bit(p, length);
            if (bit < 0) {
                fprintf(stderr, "%s:%u: unknown button '%.*s'\n", path, number_of_line, (int)length, p);
                fclose(f);
                return 1;
            }
            h->buttons |= (uint16_t)bit;
            p += length + (p[length] == '+');
        }
    }
    fclose(f);
    return 0;
}

static void apply_input(uint64_t frame) {
    uint16_t buttons = 0;
    for (unsigned i = 0; i < script_count; i++)
        if (frame >= script[i].first && frame < script[i].first + script[i].frames) buttons |= script[i].buttons;
    if (buttons != psx_pad_buttons[0])
        psx_trace_event(0, "pad: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[0] = buttons;
}

/* ---- --watch FILE:ADDR[,ADDR...]: RAM words logged per frame ------------------------------------
 * For finding what a game keeps where (a player position above all): one line per frame,
 * the frame number then each word in hex. RAM addresses only. */
static FILE *watch_file;
static uint32_t watch_addr[8];
static unsigned watch_count;
static int watch_input;

static void on_frame(uint64_t frame) {
    if (watch_input) apply_input(frame);
    if (watch_file) {
        fprintf(watch_file, "%llu", (unsigned long long)frame);
        for (unsigned i = 0; i < watch_count; i++) {
            uint32_t word;
            memcpy(&word, psx_ram + ((watch_addr[i] & 0x1FFFFFFFu) & (PSX_RAM_SIZE - 1)), 4);
            fprintf(watch_file, " %08x", word);
        }
        fputc('\n', watch_file);
    }
}

/* ---- --sound: the SPU mix as a WAV, written while the run goes ---------------------------------- */
static FILE *sound_file;
static uint64_t sound_pairs;
static void sound_write(const int16_t *stereo, unsigned pairs) {
    if (sound_file) { fwrite(stereo, sizeof(int16_t) * 2, pairs, sound_file); sound_pairs += pairs; }
}
static void put_u16(FILE *f, uint32_t v) { fputc((int)v, f); fputc((int)(v >> 8), f); }
static void put_u32(FILE *f, uint32_t v) { put_u16(f, v); put_u16(f, v >> 16); }
static void sound_finish(void) {                 /* RIFF header, filled in once the length is known */
    if (!sound_file) return;
    uint32_t data = (uint32_t)(sound_pairs * 4);
    fseek(sound_file, 0, SEEK_SET);
    fputs("RIFF", sound_file); put_u32(sound_file, 36 + data); fputs("WAVEfmt ", sound_file);
    put_u32(sound_file, 16); put_u16(sound_file, 1); put_u16(sound_file, 2); put_u32(sound_file, 44100);
    put_u32(sound_file, 44100 * 4); put_u16(sound_file, 4); put_u16(sound_file, 16);
    fputs("data", sound_file); put_u32(sound_file, data);
    fclose(sound_file);
    sound_file = NULL;
}

static int usage(void) {
    fprintf(stderr, "usage: headless GAME.EXE [--disc GAME.BIN] [--input FILE] [--trace FILE] [--trace-reads] "
                    "[--report FILE] [--frame FILE.ppm] [--sound FILE.wav] [--ram FILE.bin] [--watch FILE:ADDR[,ADDR...]] [--card FILE.mcd] [--card2 FILE.mcd] "
                    "[--disable-device NAMES] [--instant-cd] [--stack ADDR] [--waits N] [--frames N] [--budget CYCLES]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *exe = NULL, *trace = NULL, *report = NULL, *disc = NULL, *input = NULL, *frame = NULL, *sound = NULL;
    const char *ram_dump = NULL, *watch = NULL, *vram_in = NULL, *vram_out = NULL;
    const char *cards[2] = {NULL, NULL};
    uint32_t stack = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--trace") && i + 1 < argc) trace = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
        else if (!strcmp(argv[i], "--stack") && i + 1 < argc) stack = number(argv[++i]);
        else if (!strcmp(argv[i], "--waits") && i + 1 < argc) psx_waits_allowed = number(argv[++i]);
        else if (!strcmp(argv[i], "--budget") && i + 1 < argc) psx_loop_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) psx_frame_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input = argv[++i];
        else if (!strcmp(argv[i], "--frame") && i + 1 < argc) frame = argv[++i];
        else if (!strcmp(argv[i], "--sound") && i + 1 < argc) sound = argv[++i];
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) ram_dump = argv[++i];
        else if (!strcmp(argv[i], "--vram-in") && i + 1 < argc) vram_in = argv[++i];
        else if (!strcmp(argv[i], "--vram-out") && i + 1 < argc) vram_out = argv[++i];
        else if (!strcmp(argv[i], "--watch") && i + 1 < argc) watch = argv[++i];
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) cards[0] = argv[++i];
        else if (!strcmp(argv[i], "--card2") && i + 1 < argc) cards[1] = argv[++i];
        else if (!strcmp(argv[i], "--disable-device") && i + 1 < argc) {
            uint32_t mask = 0;
            if (psx_device_parse_mask(argv[++i], &mask)) {
                fprintf(stderr, "unknown device in --disable-device: %s\n", argv[i]);
                return 2;
            }
            psx_device_disable(mask);
        }
        else if (!strcmp(argv[i], "--instant-cd")) psx_libcd_direct_set_instant(1);
        else if (!strcmp(argv[i], "--trace-reads")) psx_trace_reads = 1;
        else if (argv[i][0] == '-') return usage();
        else exe = argv[i];
    }
    if (!exe) return usage();

    FILE *f = fopen(exe, "rb");
    if (!f) { perror(exe); return 1; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE\n", exe);
        return 1;
    }
    uint32_t h[10];
    memcpy(h, header + 0x10, sizeof h);
    uint32_t pc0 = h[0], gp0 = h[1], t_addr = h[2], t_size = h[3], b_addr = h[6], b_size = h[7];
    uint32_t s_addr = h[8], s_size = h[9];

    psx_memory_reset();
    uint32_t text = t_addr & (PSX_RAM_SIZE - 1);
    if (text + t_size > PSX_RAM_SIZE || fread(psx_ram + text, 1, t_size, f) != t_size) {
        fprintf(stderr, "%s: text does not fit or is short\n", exe);
        return 1;
    }
    fclose(f);
    if (b_addr && b_size) memset(psx_ram + (b_addr & (PSX_RAM_SIZE - 1)), 0, b_size);
    psx_devices_reset();
    if (vram_in) {
        FILE *vf = fopen(vram_in, "rb");
        if (!vf) { perror(vram_in); return 1; }
        static uint16_t vram_buf[1024 * 512];
        if (fread(vram_buf, 1, sizeof vram_buf, vf) == sizeof vram_buf) psx_gpu_load_vram(vram_buf);
        fclose(vf);
    }
    if (disc && psx_cdrom_open(disc)) { perror(disc); return 1; }
    for (unsigned slot = 0; slot < 2; slot++)
        if (cards[slot] && psx_card_open(slot, cards[slot])) { perror(cards[slot]); return 1; }
    if (input) {
        if (load_input(input)) return 1;
        watch_input = 1;
    }
    if (watch) {
        const char *colon = strrchr(watch, ':');   /* last: a Windows path has its own */
        if (!colon) { fprintf(stderr, "--watch needs FILE:ADDR[,ADDR...]\n"); return 1; }
        char path[1024];
        size_t length = (size_t)(colon - watch);
        if (length >= sizeof path) { fprintf(stderr, "--watch path too long\n"); return 1; }
        memcpy(path, watch, length);
        path[length] = 0;
        for (const char *p = colon + 1; *p && watch_count < 8;) {
            char *end;
            watch_addr[watch_count++] = (uint32_t)strtoul(p, &end, 0);
            p = *end == ',' ? end + 1 : end;
        }
        watch_file = fopen(path, "w");
        if (!watch_file) { perror(path); return 1; }
    }
    if (watch_input || watch_file) psx_frame_hook = on_frame;

    if (trace) {
        psx_trace = fopen(trace, "w");
        if (!psx_trace) { perror(trace); return 1; }
    }

    static psx_cpu cpu;
    psx_cpu *c = &cpu;
    memset(c, 0, sizeof *c);
    if (!stack) stack = s_addr ? s_addr + s_size : 0x801FFF00u;
    c->r[29] = stack;
    c->r[30] = stack;
    c->r[28] = gp0;
    c->cop0[COP0_SR] = 0x00000401u;    /* interrupts enabled, hardware interrupt line unmasked */
    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_bios_init(c);
    psx_game_init(c);
    psx_trace_event(0, "start: %s entry %08x, text %08x+%x, gp %08x, sp %08x, SR %08x, %u functions, disc %s", exe,
                    pc0, t_addr, t_size, gp0, stack, c->cop0[COP0_SR], recomp_function_count, disc ? disc : "none");

    if (sound) {
        sound_file = fopen(sound, "wb");
        if (!sound_file) { perror(sound); return 1; }
        fseek(sound_file, 44, SEEK_SET);             /* header filled in by sound_finish */
        psx_spu_sink = sound_write;
    }
    psx_stop_kind stop = psx_run_from(c, pc0);
    sound_finish();
    if (watch_file) fclose(watch_file);
    if (frame) {
        FILE *ppm = fopen(frame, "wb");
        if (!ppm) { perror(frame); return 1; }
        psx_gpu_write_frame(ppm);
        fclose(ppm);
    }
    if (vram_out) {
        FILE *vf = fopen(vram_out, "wb");
        if (!vf) { perror(vram_out); return 1; }
        static uint16_t vram_buf[1024 * 512];
        psx_gpu_save_vram(vram_buf);
        fwrite(vram_buf, 1, sizeof vram_buf, vf);
        fclose(vf);
    }
    if (ram_dump) {
        /* The 2 MB of RAM as the run left it: diff two runs to find what a game keeps where. */
        FILE *bin = fopen(ram_dump, "wb");
        if (!bin) { perror(ram_dump); return 1; }
        fwrite(psx_ram, 1, PSX_RAM_SIZE, bin);
        fclose(bin);
    }

    FILE *out = report ? fopen(report, "w") : stdout;
    if (!out) out = stdout;
    fprintf(out, "stop: %s at %08x (function %08x)\n  %s\n", psx_stop_name(stop), psx_last_run.stop_pc,
            psx_function_owner(psx_last_run.stop_pc), psx_last_run.message);
    if (psx_last_run.chain[0]) fprintf(out, "  called from: %s\n", psx_last_run.chain);
    if (stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
        fprintf(out, "exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
                psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    fprintf(out, "virtual time: %llu cycles, %llu frames\n", (unsigned long long)c->cycles,
            (unsigned long long)psx_frames);
    fprintf(out, "registers:");
    for (int i = 0; i < 32; i++) fprintf(out, "%s r%-2d=%08x", i % 8 ? "" : "\n ", i, c->r[i]);
    fprintf(out, "\n  hi=%08x lo=%08x SR=%08x\n", c->hi, c->lo, c->cop0[COP0_SR]);
    psx_bios_report(out);
    psx_gpu_report(out);
    psx_cdrom_report(out);
    psx_mdec_report(out);
    psx_spu_report(out);
    psx_card_report(out);
    psx_sio0_report(out);
    psx_libpad_report(out);
    psx_memory_report(out);
    if (out != stdout) {
        fclose(out);
        printf("stop: %s at %08x: %s\n", psx_stop_name(stop), psx_last_run.stop_pc, psx_last_run.message);
        if (psx_last_run.chain[0]) printf("  called from: %s\n", psx_last_run.chain);
        if (stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
            printf("exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
                   psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    }
    if (psx_trace) fclose(psx_trace);
    return (int)stop;
}
