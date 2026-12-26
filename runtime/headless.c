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
 * --input FILE scripts the pad in slot 1 by frame, so runs that need buttons stay repeatable, and
 * --poke FRAME:ADDRESS=VALUE writes a word of main RAM at a frame. runner.h has the format.
 * --option NAME=VALUE is for the game's own native code; what there is depends on the game.
 *
 *     headless --agent-stdio GAME.EXE [--disc GAME.BIN] [--stack ADDR] [--disable-device NAMES]
 *
 * --agent-stdio pauses the run for commands on standard input instead (docs/agent.md).
 */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE               /* mkdtemp and mkfifo for agent.h, with -std=c11 */
#endif
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "audio_pack.h"
#include "devices.h"
#include "net.h"
#include "runner.h"

extern const psx_function recomp_functions[];
extern const unsigned recomp_function_count;
extern const psx_overlay *const recomp_overlays[];      /* recomp_overlays.c, written by psxrecomp.py */
extern const unsigned recomp_overlay_count;

static uint32_t number(const char *text) { return (uint32_t)strtoul(text, NULL, 0); }

/* ---- --input / --input2: what the run is given, by frame (runner.h) ------------------------------- */
static input_script script, script2;

static void apply_input(uint64_t frame) {
    uint16_t buttons = script_buttons(&script, frame);
    if (buttons != psx_pad_buttons[0])
        psx_trace_event(0, "pad: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[0] = buttons;
}

static void apply_input2(uint64_t frame) {
    uint16_t buttons = script_buttons(&script2, frame);
    if (buttons != psx_pad_buttons[1])
        psx_trace_event(0, "pad2: buttons %04x from frame %llu", buttons, (unsigned long long)frame);
    psx_pad_buttons[1] = buttons;
}

/* ---- --watch FILE:ADDR[,ADDR...]: RAM words logged per frame ------------------------------------
 * For finding what a game keeps where (a player position above all): one line per frame,
 * the frame number then each word in hex. RAM addresses only. */
static FILE *watch_file;
static uint32_t watch_addr[8];
static unsigned watch_count;
static int watch_input, watch_input2;
static psx_cpu headless_cpu;
static psx_net *net_session;
static FILE *net_log_file;

static void on_frame(uint64_t frame) {
    script_pokes(&script, frame);
    script_pokes(&script2, frame);
    if (net_session) {
        if (frame % PSX_NET_CHECK_INTERVAL == 0) {
            uint64_t fp = psx_net_state_hash(&headless_cpu);
            psx_net_fingerprint(net_session, frame, fp);
            if (net_log_file) {
                fprintf(net_log_file, "%llu %016llx\n", (unsigned long long)frame, (unsigned long long)fp);
                fflush(net_log_file);
            }
        }
        psx_net_pad local = {0, {0x80, 0x80, 0x80, 0x80}};
        if (watch_input)
            local.buttons = script_buttons(&script, frame + psx_net_delay(net_session));
        psx_net_local(net_session, frame + psx_net_delay(net_session), &local);
        psx_net_poll(net_session, 0);
        psx_net_pad pads[PSX_NET_PORTS];
        int stalled = 0;
        while (!psx_net_frame(net_session, frame, pads)) {
            if (!stalled) { psx_net_note_stall(net_session); stalled = 1; }
            if (!psx_net_poll(net_session, 2)) {
                psx_stop(PSX_STOP_EXIT, 0, "online session ended: %s", psx_net_status(net_session));
            }
        }
        psx_pad_buttons[0] = pads[0].buttons;
        memcpy(psx_pad_sticks, pads[0].sticks, 4);
        psx_pad_buttons[1] = pads[1].buttons;
        memcpy(psx_pad_sticks_p2, pads[1].sticks, 4);
    } else {
        if (watch_input) apply_input(frame);
        if (watch_input2) apply_input2(frame);
    }
    if (watch_file) {
        fprintf(watch_file, "%llu", (unsigned long long)frame);
        for (unsigned i = 0; i < watch_count; i++) {
            uint32_t word;
            memcpy(&word, psx_ram + ((watch_addr[i] & 0x1FFFFFFFu) & psx_ram_mask), 4);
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
static int sound_finish(const char *path) {                 /* RIFF header, filled in once the length is known */
    if (!sound_file) return 0;
    uint32_t data = (uint32_t)(sound_pairs * 4);
    if (fseek(sound_file, 0, SEEK_SET)) { perror(path); return PSX_RUN_ERROR; }
    fputs("RIFF", sound_file); put_u32(sound_file, 36 + data); fputs("WAVEfmt ", sound_file);
    put_u32(sound_file, 16); put_u16(sound_file, 1); put_u16(sound_file, 2); put_u32(sound_file, 44100);
    put_u32(sound_file, 44100 * 4); put_u16(sound_file, 4); put_u16(sound_file, 16);
    fputs("data", sound_file); put_u32(sound_file, data);
    return finish_output(sound_file, path);
}

static int usage(void) {
    fprintf(stderr, "usage: headless GAME.EXE [--disc GAME.BIN] [--input FILE] [--input2 FILE] "
                    "[--poke FRAME:ADDRESS=VALUE] [--option NAME=VALUE] [--p2] "
                    "[--trace FILE] [--trace-reads] [--report FILE] [--frame FILE.ppm] [--sound FILE.wav] "
                    "[--ram FILE.bin] [--watch FILE:ADDR[,ADDR...]] [--card FILE.mcd] [--card2 FILE.mcd] "
                    "[--disable-device NAMES] [--instant-cd] [--vram-2mb] [--ram-4mb] "
                    "[--audio-pack DIR] [--dump-audio DIR] [--host [ADDR:]PORT] [--join HOST[:PORT]] "
                    "[--relay HOST[:PORT] --room CODE [--relay-host]] [--input-delay N] [--net-log FILE] "
                    "[--stack ADDR] [--waits N] [--frames N] [--budget CYCLES]\n"
                    "       headless GAME.EXE --agent-stdio [--disc FILE] [--stack ADDR] [--disable-device NAMES] "
                    "[--vram-in FILE] [--option NAME=VALUE]\n");
    return PSX_RUN_USAGE;
}

static int parse_host_arg(const char *spec, char *addr_out, size_t addr_cap, unsigned short *port_out) {
    const char *colon = strrchr(spec, ':');
    const char *port_s = colon ? colon + 1 : spec;
    char *end = NULL;
    unsigned long p = strtoul(port_s, &end, 10);
    if (!*port_s || *end || p > 65535) return 0;
    *port_out = (unsigned short)p;
    if (colon) {
        size_t len = (size_t)(colon - spec);
        if (!len || len >= addr_cap) return 0;
        memcpy(addr_out, spec, len);
        addr_out[len] = 0;
    } else {
        addr_out[0] = 0;
    }
    return 1;
}

static int run(int argc, char **argv, int agent) {
    const char *exe = NULL, *trace = NULL, *report = NULL, *disc = NULL, *input = NULL, *input2 = NULL;
    const char *frame = NULL, *sound = NULL, *ram_dump = NULL, *watch = NULL, *vram_in = NULL, *vram_out = NULL;
    unsigned n_audio_dirs = 0;
    const char *audio_dirs[8], *dump_audio = NULL;
    const char *cards[2] = {NULL, NULL};
    const char *net_host_arg = NULL, *net_join_arg = NULL, *net_relay_arg = NULL, *net_log_path = NULL;
    uint32_t net_room = 1999;
    int net_relay_host = 0, p2_connect = 0, options = 0;
    unsigned net_delay = 2;
    uint32_t stack = 0;
    if (agent) {
        agent_start start;
        int bad = agent_arguments(argc, argv, 1, &start);
        if (bad) return bad == PSX_RUN_USAGE ? usage() : bad;
        exe = start.exe;
        disc = start.disc;
        vram_in = start.vram_in;
        stack = start.stack;
        argc = 0;
    }
    /* Apply machine capacity switches first so --poke and --vram-in work regardless of flag order. */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--vram-2mb")) psx_gpu_set_vram_2mb(1);
        else if (!strcmp(argv[i], "--ram-4mb")) psx_memory_set_ram_4mb(1);
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--trace") && i + 1 < argc) trace = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
        else if (!strcmp(argv[i], "--stack") && i + 1 < argc) stack = number(argv[++i]);
        else if (!strcmp(argv[i], "--waits") && i + 1 < argc) psx_waits_allowed = number(argv[++i]);
        else if (!strcmp(argv[i], "--budget") && i + 1 < argc) psx_loop_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) psx_frame_budget = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input = argv[++i];
        else if (!strcmp(argv[i], "--input2") && i + 1 < argc) { input2 = argv[++i]; p2_connect = 1; }
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc) { if (!parse_poke_option(&script, argv[++i])) return PSX_RUN_USAGE; }
        else if (!strcmp(argv[i], "--option") && i + 1 < argc) { if (!parse_game_option(argv[++i])) return PSX_RUN_USAGE; options = 1; }
        else if (!strcmp(argv[i], "--p2")) p2_connect = 1;
        else if (!strcmp(argv[i], "--frame") && i + 1 < argc) frame = argv[++i];
        else if (!strcmp(argv[i], "--sound") && i + 1 < argc) sound = argv[++i];
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) ram_dump = argv[++i];
        else if (!strcmp(argv[i], "--vram-in") && i + 1 < argc) vram_in = argv[++i];
        else if (!strcmp(argv[i], "--vram-out") && i + 1 < argc) vram_out = argv[++i];
        else if (!strcmp(argv[i], "--watch") && i + 1 < argc) watch = argv[++i];
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) cards[0] = argv[++i];
        else if (!strcmp(argv[i], "--card2") && i + 1 < argc) cards[1] = argv[++i];
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) net_host_arg = argv[++i];
        else if (!strcmp(argv[i], "--join") && i + 1 < argc) net_join_arg = argv[++i];
        else if (!strcmp(argv[i], "--relay") && i + 1 < argc) net_relay_arg = argv[++i];
        else if (!strcmp(argv[i], "--room") && i + 1 < argc) net_room = number(argv[++i]);
        else if (!strcmp(argv[i], "--relay-host")) net_relay_host = 1;
        else if (!strcmp(argv[i], "--input-delay") && i + 1 < argc) net_delay = number(argv[++i]);
        else if (!strcmp(argv[i], "--net-log") && i + 1 < argc) net_log_path = argv[++i];
        else if (!strcmp(argv[i], "--disable-device") && i + 1 < argc) {
            uint32_t mask = 0;
            if (psx_device_parse_mask(argv[++i], &mask)) {
                fprintf(stderr, "unknown device in --disable-device: %s\n", argv[i]);
                return PSX_RUN_USAGE;
            }
            psx_device_disable(mask);
        }
        else if (!strcmp(argv[i], "--instant-cd")) psx_libcd_direct_set_instant(1);
        else if (!strcmp(argv[i], "--vram-2mb")) psx_gpu_set_vram_2mb(1);
        else if (!strcmp(argv[i], "--ram-4mb")) psx_memory_set_ram_4mb(1);
        else if (!strcmp(argv[i], "--audio-pack") && i + 1 < argc && n_audio_dirs < 8u)
            audio_dirs[n_audio_dirs++] = argv[++i];
        else if (!strcmp(argv[i], "--dump-audio") && i + 1 < argc) dump_audio = argv[++i];
        else if (!strcmp(argv[i], "--trace-reads")) psx_trace_reads = 1;
        else if (argv[i][0] == '-') return usage();
        else exe = argv[i];
    }
    if (!exe) return usage();
    int online_modes = (net_host_arg != NULL) + (net_join_arg != NULL) + (net_relay_arg != NULL);
    if (online_modes > 1) {
        fprintf(stderr, "choose at most one of --host, --join, or --relay\n");
        return PSX_RUN_USAGE;
    }

    FILE *f = fopen(exe, "rb");
    if (!f) { perror(exe); return PSX_RUN_ERROR; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "PS-X EXE", 8)) {
        fprintf(stderr, "%s: not a PS-X EXE\n", exe);
        return PSX_RUN_ERROR;
    }
    uint32_t h[10];
    memcpy(h, header + 0x10, sizeof h);
    uint32_t pc0 = h[0], gp0 = h[1], t_addr = h[2], t_size = h[3], b_addr = h[6], b_size = h[7];
    uint32_t s_addr = h[8], s_size = h[9];

    psx_memory_reset();
    uint32_t text = t_addr & psx_ram_mask;
    if (text + t_size > psx_ram_size() || fread(psx_ram + text, 1, t_size, f) != t_size) {
        fprintf(stderr, "%s: text does not fit or is short\n", exe);
        return PSX_RUN_ERROR;
    }
    fclose(f);
    if (b_addr && b_size) memset(psx_ram + (b_addr & psx_ram_mask), 0, b_size);
    if (online_modes || p2_connect) psx_pad_connected[1] = 1;
    psx_devices_reset();
    if (dump_audio) psx_audio_pack_set_dump_dir(dump_audio);
    for (unsigned i = 0; i < n_audio_dirs; ++i) {
        if (psx_audio_pack_add(audio_dirs[i]) == 0) continue;
        fprintf(stderr, "%s: cannot open audio pack directory\n", audio_dirs[i]);
        return PSX_RUN_ERROR;
    }
    if (vram_in && transfer_vram(vram_in, 0)) return PSX_RUN_ERROR;
    if (disc && psx_cdrom_open(disc)) { perror(disc); return PSX_RUN_ERROR; }
    if (!online_modes) {
        for (unsigned slot = 0; slot < 2; slot++)
            if (cards[slot] && psx_card_open(slot, cards[slot])) return PSX_RUN_ERROR;
    }
    if (input) {
        if (load_input(input, &script)) return PSX_RUN_ERROR;
        watch_input = 1;
    }
    if (input2) {
        if (load_input(input2, &script2)) return PSX_RUN_ERROR;
        watch_input2 = 1;
    }
    unsigned pokes = script.poke_count + script2.poke_count;
    if (online_modes && (pokes || options)) {
        fprintf(stderr, "a poke or a game option could put online players out of step\n");
        return PSX_RUN_USAGE;
    }
    if (watch) {
        const char *colon = strrchr(watch, ':');   /* last: a Windows path has its own */
        if (!colon) { fprintf(stderr, "--watch needs FILE:ADDR[,ADDR...]\n"); return PSX_RUN_USAGE; }
        char path[1024];
        size_t length = (size_t)(colon - watch);
        if (length >= sizeof path) { fprintf(stderr, "--watch path too long\n"); return PSX_RUN_ERROR; }
        memcpy(path, watch, length);
        path[length] = 0;
        for (const char *p = colon + 1; *p && watch_count < 8;) {
            char *end;
            watch_addr[watch_count++] = (uint32_t)strtoul(p, &end, 0);
            p = *end == ',' ? end + 1 : end;
        }
        watch_file = fopen(path, "w");
        if (!watch_file) { perror(path); return PSX_RUN_ERROR; }
    }
    if (watch_input || watch_input2 || pokes || watch_file || online_modes) psx_frame_hook = on_frame;
    if (agent) psx_frame_hook = agent_frame;

    if (trace) {
        psx_trace = fopen(trace, "w");
        if (!psx_trace) { perror(trace); return PSX_RUN_ERROR; }
    }

    psx_cpu *c = &headless_cpu;
    memset(c, 0, sizeof *c);
    if (!stack) stack = s_addr ? s_addr + s_size : 0x801FFF00u;
    c->r[29] = stack;
    c->r[30] = stack;
    c->r[28] = gp0;
    c->cop0[COP0_SR] = 0x00000401u;    /* interrupts enabled, hardware interrupt line unmasked */
    psx_register_functions(recomp_functions, recomp_function_count);
    psx_register_overlays(recomp_overlays, recomp_overlay_count);
    psx_bios_init(c);
    if (psx_try_init(c, psx_game_init)) return PSX_RUN_ERROR;
    if (unknown_game_option()) return agent ? agent_end(PSX_RUN_USAGE, PSX_STOP_EXIT) : PSX_RUN_USAGE;
    /* Board adapters select memory sizes and identify their ROM set during init. */
    if (online_modes) {
        uint64_t identity = psx_net_identity(recomp_functions, recomp_function_count,
                                             recomp_overlays, recomp_overlay_count, pc0);
        char net_err[256] = "";
        if (net_host_arg) {
            char bind_addr[256] = "";
            unsigned short port = PSX_NET_DEFAULT_PORT;
            if (!parse_host_arg(net_host_arg, bind_addr, sizeof bind_addr, &port)) {
                fprintf(stderr, "invalid --host %s\n", net_host_arg);
                return PSX_RUN_USAGE;
            }
            net_session = psx_net_host(bind_addr[0] ? bind_addr : NULL, port, 2, net_delay, identity,
                                       net_err, sizeof net_err);
        } else if (net_join_arg) {
            net_session = psx_net_join(net_join_arg, identity, net_err, sizeof net_err);
        } else {
            net_session = psx_net_relay(net_relay_arg, net_room, net_relay_host, 2, net_delay, identity,
                                        net_err, sizeof net_err);
        }
        if (!net_session) {
            fprintf(stderr, "netplay: %s\n", net_err);
            return PSX_RUN_ERROR;
        }
        if (net_log_path) {
            net_log_file = fopen(net_log_path, "w");
            if (!net_log_file) { perror(net_log_path); psx_net_close(net_session); return PSX_RUN_ERROR; }
        }
        fprintf(stderr, "netplay: %s\n", psx_net_status(net_session));
        while (!psx_net_ready(net_session)) {
            if (!psx_net_poll(net_session, 10)) {
                fprintf(stderr, "netplay: %s\n", psx_net_status(net_session));
                if (net_log_file) fclose(net_log_file);
                psx_net_close(net_session);
                return PSX_RUN_ERROR;
            }
        }
        fprintf(stderr, "netplay: connected (%s)\n", psx_net_status(net_session));
    }
    psx_trace_event(0, "start: %s entry %08x, text %08x+%x, gp %08x, sp %08x, SR %08x, %u functions, disc %s", exe,
                    pc0, t_addr, t_size, gp0, stack, c->cop0[COP0_SR], recomp_function_count, disc ? disc : "none");

    if (sound) {
        sound_file = fopen(sound, "wb");
        if (!sound_file) { perror(sound); return PSX_RUN_ERROR; }
        if (fseek(sound_file, 44, SEEK_SET)) { perror(sound); return PSX_RUN_ERROR; }             /* header filled in by sound_finish */
        psx_spu_sink = sound_write;
    }
    psx_stop_kind stop = psx_run_from(c, pc0);
    if (agent) return agent_end(0, stop);
    if (net_session) psx_net_drain(net_session, 450);
    if (sound_finish(sound)) return PSX_RUN_ERROR;
    if (watch_file && finish_output(watch_file, watch)) return PSX_RUN_ERROR;
    if (net_log_file && finish_output(net_log_file, net_log_path)) return PSX_RUN_ERROR;
    if (frame) {
        FILE *ppm = fopen(frame, "wb");
        if (!ppm) { perror(frame); return PSX_RUN_ERROR; }
        psx_gpu_write_frame(ppm);
        if (finish_output(ppm, frame)) return PSX_RUN_ERROR;
    }
    if (vram_out && transfer_vram(vram_out, 1)) return PSX_RUN_ERROR;
    if (ram_dump) {
        /* Main RAM as the run left it (2 MB default, 4 MB with --ram-4mb). */
        FILE *bin = fopen(ram_dump, "wb");
        if (!bin) { perror(ram_dump); return PSX_RUN_ERROR; }
        fwrite(psx_ram, 1, psx_ram_size(), bin);
        if (finish_output(bin, ram_dump)) return PSX_RUN_ERROR;
    }

    FILE *out = report ? fopen(report, "w") : stdout;
    if (!out) { perror(report); return PSX_RUN_ERROR; }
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
    psx_overflow_report(out);
    psx_bios_report(out);
    psx_gpu_report(out);
    psx_cdrom_report(out);
    psx_mdec_report(out);
    psx_spu_report(out);
    psx_audio_pack_report(out);
    psx_card_report(out);
    psx_sio0_report(out);
    psx_libpad_report(out);
    if (net_session) psx_net_report(net_session, out);
    report_given(&script, &script2, out);
    psx_memory_report(out);
    if (out != stdout) {
        if (finish_output(out, report)) return PSX_RUN_ERROR;
        printf("stop: %s at %08x: %s\n", psx_stop_name(stop), psx_last_run.stop_pc, psx_last_run.message);
        if (net_session) psx_net_report(net_session, stdout);
        if (psx_last_run.chain[0]) printf("  called from: %s\n", psx_last_run.chain);
        if (stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
            printf("exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
                   psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    }
    if (net_session) { psx_net_close(net_session); net_session = NULL; }
    psx_audio_pack_unload();
    if (psx_trace && finish_output(psx_trace, trace)) return PSX_RUN_ERROR;
    return (int)stop;
}

int main(int argc, char **argv) {
    agent_cpu = &headless_cpu;
    int agent = 0;
    for (int i = 1; i < argc; i++) agent |= !strcmp(argv[i], "--agent-stdio");
    return run(argc, argv, agent);
}
