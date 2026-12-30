/* Control a paused, offline run from the parent process, for `play --agent`, `play --agent-stdio` and
 * `headless --agent-stdio`. The wire formats are in docs/agent.md.
 *
 * The run stops in the frame hook, on the thread the guest runs on, and waits there for a command. Waiting and
 * looking cost no guest time.
 *
 * Snapshots (JSON protocol, not on Windows) are forked copies of the process that sleep until they are loaded.
 * A copy holds everything a run consists of: RAM, VRAM, sound, the host stacks of the game's own threads and
 * whatever the native replacements keep. Nothing has to know how to save itself. Loading hands the pipes to a
 * fresh copy of the sleeper, so a snapshot can be loaded any number of times. The process the caller started
 * stays behind and ends with the exit code of the last one, so the caller sees a single run. */
#ifndef PSX_AGENT_H
#define PSX_AGENT_H

#include "runner.h"

#ifdef _WIN32
#include <io.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static FILE *agent_output;
static psx_cpu *agent_cpu;
static int agent_result = -1, agent_json, agent_pending;
static input_script agent_history;              /* everything given so far, for `script` */

static PSX_NORETURN void agent_stop(int code) {
    agent_result = code;
    if (code == PSX_RUN_USAGE && !agent_json) fprintf(stderr, "expected STEP 1..7200 0..65535 0..65535, SHOT or STOP\n");
    psx_stop(PSX_STOP_EXIT, agent_cpu->pc, "agent stopped");
}

/* The BIOS and game code may print arbitrary text. Reserve the original pipe for replies. */
static FILE *agent_pipe(void) {
#ifdef _WIN32
    int fd = _dup(_fileno(stdout));
    if (fd < 0) return NULL;
    if (_dup2(_fileno(stderr), _fileno(stdout)) == 0) {
        FILE *out = _fdopen(fd, "w");
        if (out) return out;
    }
    _close(fd);
#else
    int fd = dup(STDOUT_FILENO);
    if (fd < 0) return NULL;
    if (dup2(STDERR_FILENO, STDOUT_FILENO) >= 0) {
        FILE *out = fdopen(fd, "w");
        if (out) return out;
    }
    close(fd);
#endif
    return NULL;
}

static void agent_flush(void) {
    if (fflush(agent_output) != 0 || ferror(agent_output))
        psx_stop(PSX_STOP_ERROR, agent_cpu->pc, "could not write agent reply");
}

/* One JSON object per command. `words`, from `peek`, is added to the state. */
static void agent_reply_words(const uint32_t *words, unsigned count) {
    fprintf(agent_output, "{\"frame\":%llu,\"cycles\":%llu,\"buttons\":%u", (unsigned long long)psx_frames,
            (unsigned long long)agent_cpu->cycles, (unsigned)psx_pad_buttons[0]);
    if (words) {
        for (unsigned i = 0; i < count; i++) fprintf(agent_output, "%s%u", i ? "," : ",\"words\":[", (unsigned)words[i]);
        fputc(']', agent_output);
    }
    fputs("}\n", agent_output);
    agent_flush();
}

static void agent_reply(const char *error) {
    if (!error) { agent_reply_words(NULL, 0); return; }
    fprintf(agent_output, "{\"error\":\"%s\"}\n", error);  /* fixed literals only */
    agent_flush();
}

/* Consume the entire command even if it contains a NUL or is too long. Never interpret a
 * suffix of a bad line as another command. */
static int agent_read(char *line, size_t cap) {
    size_t n = 0;
    int ch, bad = 0;
    while ((ch = getchar()) != '\n') {
        if (ch == EOF) return (n || bad) ? -1 : 0;
        if (n + 1 >= cap || !ch) bad = 1;
        else line[n++] = (char)ch;
    }
    if (n && line[n - 1] == '\r') n--;
    line[bad ? 0 : n] = 0;
    return 1;
}

/* Both protocols use unsigned decimal fields. Check the bound before the next multiply. */
static int agent_field(const char **cursor, unsigned limit, char delimiter, unsigned *out) {
    const char *p = *cursor;
    unsigned value = 0;
    if (*p < '0' || *p > '9') return 0;
    do {
        value = value * 10 + (unsigned)(*p++ - '0');
        if (value > limit) return 0;
    } while (*p >= '0' && *p <= '9');
    if (*p != delimiter) return 0;
    *out = value;
    *cursor = p + 1;
    return 1;
}

/* An address or a word: decimal, or hexadecimal after 0x. */
static int agent_word(const char **cursor, char delimiter, uint32_t *out) {
    const char *p = *cursor;
    char *end;
    if (*p < '0' || *p > '9') return 0;
    unsigned long long value = strtoull(p, &end, p[0] == '0' && (p[1] | 0x20) == 'x' ? 16 : 10);
    if (*end != delimiter || value > UINT32_MAX) return 0;
    *out = (uint32_t)value;
    *cursor = end + 1;
    return 1;
}

/* Create `path` in the working directory; an existing file is never overwritten. */
static FILE *agent_create(const char *path) { return fopen(path, "wbx"); }

static const char *agent_shot(void) {
    FILE *out = agent_create("agent.ppm");
    if (!out) return "could not create agent.ppm";
    psx_gpu_write_frame(out);
    return finish_output(out, "agent.ppm") ? "could not write agent.ppm" : NULL;
}

static const char *agent_ram(void) {
    FILE *out = agent_create("agent.ram");
    if (!out) return "could not create agent.ram";
    fwrite(psx_ram, 1, psx_ram_size(), out);
    return finish_output(out, "agent.ram") ? "could not write agent.ram" : NULL;
}

/* What was given so far, as an --input file: running it from the start comes to the same place. */
static const char *agent_script(void) {
    FILE *out = agent_create("agent.txt");
    if (!out) return "could not create agent.txt";
    unsigned next_poke = 0;
    for (unsigned i = 0; i <= agent_history.hold_count; i++) {
        const held *h = i < agent_history.hold_count ? &agent_history.holds[i] : NULL;
        for (; next_poke < agent_history.poke_count &&
               (!h || agent_history.pokes[next_poke].frame <= h->first); next_poke++) {
            const poked *p = &agent_history.pokes[next_poke];
            fprintf(out, "%llu poke 0x%08x=0x%08x\n", (unsigned long long)p->frame, p->address, p->value);
        }
        if (!h || !h->buttons) continue;
        fprintf(out, "%llu ", (unsigned long long)h->first);
        for (int bit = 0, first = 1; bit < 16; bit++)
            if (h->buttons >> bit & 1) { fprintf(out, "%s%s", first ? "" : "+", pad_names[bit]); first = 0; }
        fprintf(out, " %llu\n", (unsigned long long)h->frames);
    }
    fprintf(out, "# up to frame %llu\n", (unsigned long long)psx_frames);
    return finish_output(out, "agent.txt") ? "could not write agent.txt" : NULL;
}

/* ---- snapshots ---------------------------------------------------------------------------------- */
enum { AGENT_NAME = 32, AGENT_PATH = 512, AGENT_PATIENCE = 5000 /* milliseconds */ };

/* Letters, digits, '-' and '_': it becomes part of a file name. */
static int agent_name(const char *name) {
    size_t n = strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
    return n && n < AGENT_NAME && !name[n];
}

#ifdef _WIN32
static const char agent_no_snapshots[] = "snapshots need fork, which Windows does not have";
static const char *agent_snap(const char *name) { (void)name; return agent_no_snapshots; }
static const char *agent_load(const char *name) { (void)name; return agent_no_snapshots; }
static const char *agent_drop(const char *name) { (void)name; return agent_no_snapshots; }
static void agent_check(void) {}
static int agent_finish(int code) { return code; }
#else
static char agent_dir[200];             /* one named pipe per snapshot, and "alive" */
static int agent_lifeline[2] = {-1, -1};/* only the first process holds the write end: it closes when that is gone */
static int agent_alive = -1;            /* the running process's end of "alive", once it is not the first */
static int agent_first = 1;             /* the process the caller started */

static void agent_path(char out[AGENT_PATH], const char *kind, const char *name) {
    snprintf(out, AGENT_PATH, "%s/%s%s", agent_dir, kind, name);
}

/* Whoever ends last leaves nothing behind, also when the first process is killed. */
static void agent_clean(void) {
    DIR *dir = agent_dir[0] ? opendir(agent_dir) : NULL;
    for (struct dirent *entry; dir && (entry = readdir(dir));) {
        char path[AGENT_PATH];
        if (strcmp(entry->d_name, "alive") && strncmp(entry->d_name, "snap-", 5)) continue;
        agent_path(path, entry->d_name, "");
        unlink(path);
    }
    if (dir) closedir(dir);
    if (agent_dir[0]) rmdir(agent_dir);
}

/* Set up on the first `snap`: a private directory for the pipes. */
static int agent_prepare(void) {
    if (agent_dir[0]) return 1;
    const char *tmp = getenv("TMPDIR");
    if (snprintf(agent_dir, sizeof agent_dir, "%s/psx-agent-XXXXXX", tmp && *tmp ? tmp : "/tmp") >= (int)sizeof agent_dir ||
        !mkdtemp(agent_dir)) { agent_dir[0] = 0; return 0; }
    char alive[AGENT_PATH];
    agent_path(alive, "alive", "");
    if (pipe(agent_lifeline) || mkfifo(alive, 0600)) { rmdir(agent_dir); agent_dir[0] = 0; return 0; }
    signal(SIGCHLD, SIG_IGN);           /* copies that end are not waited for */
    signal(SIGPIPE, SIG_IGN);
    return 1;
}

static void agent_tell(char event, int code) {
    unsigned char message[2] = {(unsigned char)event, (unsigned char)code};
    if (agent_alive >= 0 && write(agent_alive, message, sizeof message) != sizeof message) _exit(PSX_RUN_ERROR);
}

/* Wake a sleeper with one letter: 'g' to go on from there, 'd' to end. It may still be on its way to sleep. */
static int agent_wake(const char *name, char letter) {
    char path[AGENT_PATH];
    agent_path(path, "snap-", name);
    for (int tries = 0; tries < AGENT_PATIENCE; tries++) {
        int fd = open(path, O_WRONLY | O_NONBLOCK);
        if (fd >= 0) {
            int sent = write(fd, &letter, 1) == 1;
            close(fd);
            return sent;
        }
        if (errno != ENXIO) return 0;
        poll(NULL, 0, 1);
    }
    return 0;
}

static const char *agent_drop(const char *name) {
    char path[AGENT_PATH];
    agent_path(path, "snap-", name);
    if (!agent_dir[0] || access(path, F_OK)) return "no such snapshot";
    agent_wake(name, 'd');
    unlink(path);
    return NULL;
}

/* The first process, after it handed over: wait for the last one, and end with its exit code. Every process
 * that runs keeps "alive" open and says when it starts ('s'), hands over ('h') or ends ('e' and its code).
 * This end stays open throughout: opened anew for each of them, it could close just as the next one writes. */
static PSX_NORETURN void agent_watch(void) {
    char alive[AGENT_PATH];
    int running = 0, code = -1;
    agent_path(alive, "alive", "");
    int fd = open(alive, O_RDONLY | O_NONBLOCK);
    for (int missing = 0; fd >= 0 && code < 0;) {
        struct pollfd wait = {fd, POLLIN, 0};
        unsigned char message[2];
        poll(&wait, 1, running ? -1 : 1);
        ssize_t got = read(fd, message, sizeof message);
        if (got == sizeof message) {
            running = message[0] == 's';
            if (message[0] == 'e') code = message[1];
            missing = 0;
        } else if (running ? got == 0 : ++missing > AGENT_PATIENCE) break;   /* it left without a word, or never came */
        else if (got == 0) poll(NULL, 0, 1);
    }
    if (code < 0) fprintf(stderr, "the loaded run ended without a result\n");
    agent_clean();
    _exit(code < 0 ? PSX_RUN_ERROR : code);
}

static const char *agent_load(const char *name) {
    char path[AGENT_PATH];
    agent_path(path, "snap-", name);
    if (!agent_dir[0] || access(path, F_OK)) return "no such snapshot";
    agent_tell('h', 0);                                          /* before the next one can say 's' */
    if (!agent_wake(name, 'g')) { agent_tell('s', 0); return "the snapshot is gone"; }
    if (agent_first) agent_watch();
    _exit(0);                                                    /* the copy answers */
}

/* The caller may end the process it started at any time. The one that runs must not outlive it. */
static void agent_check(void) {
    struct pollfd wait = {agent_lifeline[0], POLLIN, 0};
    if (agent_first || poll(&wait, 1, 0) <= 0) return;
    agent_clean();
    _exit(PSX_RUN_ERROR);
}

/* Returns twice: at once in the running process, and at every load in a new copy, which goes on from here. */
static const char *agent_snap(const char *name) {
    if (!agent_prepare()) return "could not make a place for snapshots";
    char path[AGENT_PATH];
    agent_path(path, "snap-", name);
    if (!access(path, F_OK)) agent_drop(name);
    if (mkfifo(path, 0600)) return "could not make the snapshot's pipe";
    pid_t copy = fork();
    if (copy < 0) { unlink(path); return "could not copy the process"; }
    if (copy) return NULL;

    if (agent_first) close(agent_lifeline[1]);
    agent_first = 0;
    if (agent_alive >= 0) close(agent_alive);
    agent_alive = -1;
    /* Both ends stay open as long as this sleeps: no letter gets lost, and the pipe never looks closed. */
    int letters = open(path, O_RDONLY | O_NONBLOCK), other_end = open(path, O_WRONLY | O_NONBLOCK);
    if (letters < 0 || other_end < 0) _exit(0);
    for (;;) {
        struct pollfd wait[2] = {{letters, POLLIN, 0}, {agent_lifeline[0], POLLIN, 0}};
        poll(wait, 2, -1);
        if (wait[1].revents) { agent_clean(); _exit(0); }
        char letter;
        if (read(letters, &letter, 1) != 1) continue;
        if (letter == 'd') _exit(0);
        copy = fork();
        if (copy < 0) unlink(path);                              /* then go on in its place */
        if (copy <= 0) break;
    }
    close(letters);
    close(other_end);
    char alive[AGENT_PATH];
    agent_path(alive, "alive", "");
    for (int tries = 0; (agent_alive = open(alive, O_WRONLY | O_NONBLOCK)) < 0; poll(NULL, 0, 1)) {
        agent_check();                                           /* the first process is about to open it */
        if (errno != ENXIO || ++tries > AGENT_PATIENCE) _exit(PSX_RUN_ERROR);
    }
    agent_tell('s', 0);
    if (psx_cdrom_reopen()) return "could not open the disc again";   /* copies share a file's position */
    return NULL;
}

/* The last thing a front end does with its exit code. */
static int agent_finish(int code) {
    if (!agent_first) agent_tell('e', code);
    else agent_clean();                                          /* the sleepers end when this process does */
    return code;
}
#endif

/* ---- the frame hook ------------------------------------------------------------------------------ */
static const char agent_usage[] =
    "expected state, step FRAMES(1..7200) MASK(0..65535), shot, ram, script, peek ADDRESS COUNT(1..1024), "
    "poke ADDRESS WORD, snap NAME, load NAME, drop NAME or quit";

/* A JSON command that does not advance the run. Returns 0 if `line` is something else. */
static int agent_look(const char *line, uint64_t frame) {
    const char *p;
    if (!strcmp(line, "state")) agent_reply(NULL);
    else if (!strcmp(line, "shot")) agent_reply(agent_shot());
    else if (!strcmp(line, "ram")) agent_reply(agent_ram());
    else if (!strcmp(line, "script")) agent_reply(agent_script());
    else if (!strncmp(line, "peek ", 5)) {
        static uint32_t words[1024];
        uint32_t address;
        unsigned count;
        p = line + 5;
        if (!agent_word(&p, ' ', &address) || !agent_field(&p, 1024, 0, &count) || !count || address & 3u ||
            (address & 0x1FFFFFFFu) + 4u * count > psx_ram_size()) agent_reply("peek needs an address in main RAM and 1 to 1024 words");
        else {
            memcpy(words, psx_ram + (address & psx_ram_mask), 4u * count);
            agent_reply_words(words, count);
        }
    } else if (!strncmp(line, "poke ", 5)) {
        uint32_t address, value;
        p = line + 5;
        if (!agent_word(&p, ' ', &address) || !agent_word(&p, 0, &value) ||
            !add_poke(&agent_history, frame, address, value, psx_ram_size()))
            agent_reply("poke needs an address in main RAM and a word");
        else { write_ram_word(address, value); agent_reply(NULL); }
    } else if (!strncmp(line, "snap ", 5) || !strncmp(line, "load ", 5) || !strncmp(line, "drop ", 5)) {
        const char *name = line + 5;
        if (!agent_name(name)) agent_reply("a snapshot's name has 1 to 31 letters, digits, - or _");
        else agent_reply(*line == 's' ? agent_snap(name) : *line == 'l' ? agent_load(name) : agent_drop(name));
    } else return 0;
    return 1;
}

/* Keep the two-pad READY protocol unchanged. Single-pad JSON is request driven
 * and reports recoverable errors without advancing the current frame. */
static void agent_frame(uint64_t frame) {
    static unsigned remaining;
    static uint16_t buttons[2];
    agent_check();
    if (!remaining) {
        if (!agent_json)
            fprintf(agent_output, "READY %llu %llu\n", (unsigned long long)frame, (unsigned long long)agent_cpu->cycles);
        else if (agent_pending) {
            agent_pending = 0;
            agent_reply(NULL);
        }
        while (!remaining) {
            if (fflush(agent_output) || ferror(agent_output)) agent_stop(PSX_RUN_ERROR);
            char line[64];
            int input = agent_read(line, sizeof line);
            if (ferror(stdin)) agent_stop(PSX_RUN_ERROR);
            if (input < 0) agent_stop(PSX_RUN_USAGE);
            if (!input || !strcmp(line, agent_json ? "quit" : "STOP")) agent_stop(0);
            if (agent_json && agent_look(line, frame)) continue;
            if (!agent_json && !strcmp(line, "SHOT")) {
                FILE *out = fopen("agent.ppm", "wb");
                if (!out) { perror("agent.ppm"); agent_stop(PSX_RUN_ERROR); }
                psx_gpu_write_frame(out);
                if (finish_output(out, "agent.ppm")) agent_stop(PSX_RUN_ERROR);
                fputs("SHOT\n", agent_output);
                continue;
            }
            const char *p = line + 5;
            unsigned count, p1, p2 = 0;
            if (strncmp(line, agent_json ? "step " : "STEP ", 5) ||
                !agent_field(&p, 7200, ' ', &count) || !count ||
                !agent_field(&p, UINT16_MAX, agent_json ? 0 : ' ', &p1) ||
                (!agent_json && !agent_field(&p, UINT16_MAX, 0, &p2))) {
                if (!agent_json) agent_stop(PSX_RUN_USAGE);
                agent_reply(agent_usage);
                continue;
            }
            remaining = count;
            buttons[0] = (uint16_t)p1;
            buttons[1] = (uint16_t)p2;
            agent_pending = agent_json;
            if (agent_json) {
                held *last = agent_history.hold_count ? &agent_history.holds[agent_history.hold_count - 1] : NULL;
                if (last && last->buttons == p1 && last->first + last->frames == frame) last->frames += count;
                else if (!add_hold(&agent_history, &(held){.first = frame, .frames = count, .buttons = buttons[0]})) agent_stop(PSX_RUN_ERROR);
            }
        }
    }
    psx_pad_buttons[0] = buttons[0];
    psx_pad_buttons[1] = buttons[1];
    remaining--;
}

/* ---- starting and ending ------------------------------------------------------------------------- */

typedef struct agent_start { const char *exe, *disc, *vram_in; uint32_t stack; } agent_start;

/* Keep the allowlist independent of interactive switches, including any added in the future. */
static int agent_arguments(int argc, char **argv, int json_mode, agent_start *start) {
    agent_json = json_mode;
    psx_quiet_allowed = 1;                          /* the caller decides how long to look at a still picture */
    int requested = 0, disabled = 0;
    memset(start, 0, sizeof *start);
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, agent_json ? "--agent-stdio" : "--agent") && !requested) requested = 1;
        else if (agent_json && (!strcmp(arg, "--mute") || !strcmp(arg, "--unthrottled"))) continue;
        else if (agent_json && !strcmp(arg, "--renderer") && i + 1 < argc && !strcmp(argv[i + 1], "cpu")) i++;
        else if (!strcmp(arg, "--disc") && !start->disc && i + 1 < argc) {
            start->disc = argv[++i];
            if (!*start->disc || *start->disc == '-') return PSX_RUN_USAGE;
        } else if (!strcmp(arg, "--vram-in") && !start->vram_in && i + 1 < argc) {
            start->vram_in = argv[++i];             /* what the program before this one left for it */
            if (!*start->vram_in || *start->vram_in == '-') return PSX_RUN_USAGE;
        } else if (!strcmp(arg, "--stack") && !start->stack && i + 1 < argc) {
            const char *value = argv[++i];
            char *end;
            unsigned long long address = strtoull(value, &end, 0);
            if (*value < '0' || *value > '9' || *end || !address || address > UINT32_MAX) return PSX_RUN_USAGE;
            start->stack = (uint32_t)address;
        } else if (!strcmp(arg, "--disable-device") && !disabled && i + 1 < argc) {
            uint32_t mask = 0;
            if (psx_device_parse_mask(argv[++i], &mask)) return PSX_RUN_USAGE;
            psx_device_disable(mask);
            disabled = 1;
        } else if (!strcmp(arg, "--option") && i + 1 < argc) {
            if (!parse_game_option(argv[++i])) return PSX_RUN_USAGE;
        } else if (!strcmp(arg, "--target") && i + 1 < argc) {
            if (!set_runner_target(argv[++i])) return PSX_RUN_USAGE;
        } else if (!strcmp(arg, "--vram-2mb")) {
            psx_gpu_set_vram_2mb(1);
        } else if (!strcmp(arg, "--ram-4mb")) {
            psx_memory_set_ram_4mb(1);
        } else if (*arg && *arg != '-' && !start->exe) start->exe = arg;
        else return PSX_RUN_USAGE;
    }
    if (!requested || !start->exe) return PSX_RUN_USAGE;
    if (agent_json) {
        agent_output = agent_pipe();
        setvbuf(stdin, NULL, _IONBF, 0);    /* a snapshot must not keep half of the next command */
    } else {
#ifdef _WIN32
        int fd = _dup(_fileno(stdout));
        if (fd < 0 || !(agent_output = _fdopen(fd, "w")) || !freopen("NUL", "w", stdout)) return PSX_RUN_ERROR;
#else
        int fd = dup(fileno(stdout));
        if (fd < 0 || !(agent_output = fdopen(fd, "w")) || !freopen("/dev/null", "w", stdout)) return PSX_RUN_ERROR;
#endif
    }
    return agent_output ? 0 : PSX_RUN_ERROR;
}

/* The exit code of a run that ended, by a command or by itself. */
static int agent_end(int setup_error, psx_stop_kind stop) {
    int result = setup_error ? setup_error : agent_result >= 0 ? agent_result : (int)stop;
    fflush(stdout);                                 /* what the game printed, before the last word */
    if (!setup_error && agent_result < 0) {         /* the guest's own doing: say what a report would */
        fprintf(stderr, "stop: %s at %08x: %s\n", psx_stop_name(stop), psx_last_run.stop_pc, psx_last_run.message);
        if (psx_last_run.chain[0]) fprintf(stderr, "  called from: %s\n", psx_last_run.chain);
    }
    if (agent_pending) fputs("{\"error\":\"guest stopped during step\"}\n", agent_output);
    if (!agent_json && stop == PSX_STOP_EXEC && psx_last_run.exec_path[0])
        fprintf(agent_output, "exec: %s (stack %08x+%x)\n", psx_last_run.exec_path,
                psx_last_run.exec_stack_base, psx_last_run.exec_stack_off);
    if (finish_output(agent_output, "agent output")) result = PSX_RUN_ERROR;
    return agent_finish(result);
}

#endif
