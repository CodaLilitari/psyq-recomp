/* The setup window and launcher of a port's Linux package. C23 (for #embed), SDL3 and glibc.
 *
 * It has the pages, options and files of the Windows launcher, a game's launcher/Launcher.cs by Coda: choose the
 * disc once, let app/setup_game.py build the player, then play. What differs from game to game is in that game's
 * launcher/linux: launcher.h, banner.png and icon.png. The window is drawn here in software, so it needs nothing
 * from the graphics driver.
 *
 * Copyright 2026 Andrei Kiralv. See LICENSE, LICENSE-ADDENDUM.md and NOTICE. Built by tools/psxpackage_linux.py.
 */
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "launcher.h"                 /* the game's names, texts and colours */

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"
#pragma clang diagnostic pop

static const unsigned char regular_ttf[] = {
#embed "Inter-Regular.ttf"
};
static const unsigned char bold_ttf[] = {
#embed "Inter-Bold.ttf"
};
static const unsigned char banner_png[] = {
#embed "banner.png"
};
static const unsigned char icon_png[] = {
#embed "icon.png"
};

enum { USAGE = 64, FAILED = 70, NEEDS_DISC = 10, PATH = 4096 };
extern char **environ;

/* ---- the command line, also what the window's choices turn into --------------------------------------- */
typedef struct options {
    bool check, smoke, verify, prepare, setup, play, relay_host, help;
    const char *disc, *mode, *layout, *host, *join, *relay, *room, *delay, *preview, *state;
#ifdef GAME_EDITIONS
    const char *edition, *music, *archive, *variant;
    bool disabled[3];
#ifdef GAME_OPT_IN_1
    bool enabled[2];
#endif
#endif
    float scale;
} options;

static const char *const modes[] = {"solo", "two", "mixed"};

static int mode_number(const char *name) {
    for (int i = 0; name && i < 3; i++) if (!strcmp(name, modes[i])) return i;
    return -1;
}

static bool number(const char *text, long most) {
    size_t digits = strspn(text, "0123456789");
    return digits && digits < 8 && !text[digits] && atol(text) >= 1 && atol(text) <= most;
}

/* What is wrong with the options, or NULL. */
static const char *problem(const options *o) {
    static const char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    if (!!o->host + !!o->join + !!o->relay > 1) return "Choose a single host, guest or relay connection.";
    if (!o->relay && (o->relay_host || o->room)) return "Room settings require a relay.";
    if (o->mode && mode_number(o->mode) < 0) return "Choose --mode solo, two or mixed.";
    if (o->layout && strcmp(o->layout, "classic") && strcmp(o->layout, "wasd")) return "Choose --kb-layout classic or wasd.";
    const char *address = o->host ? o->host : o->join ? o->join : o->relay;
    if (address) {
        if (o->mode && strcmp(o->mode, "solo")) return "Use one local player for online play.";
        if (o->host && !number(o->host, 65535)) return "Port must be between 1 and 65535.";
        char allowed[80];
        snprintf(allowed, sizeof allowed, "%s._-", letters);
        size_t name = strspn(address, allowed);
        if (!o->host && (!strchr(letters, address[0]) || !name || (address[name] && address[name] != ':')))
            return "Enter a host name or IPv4 address and an optional port.";
        if (!o->host && address[name] && !number(address + name + 1, 65535)) return "Port must be between 1 and 65535.";
    }
    if (o->room && !number(o->room, 999999)) return "Room code must be between 1 and 999999.";
    if (o->delay && !o->host && !o->relay_host) return "Only hosts set input delay.";
    if (o->delay && !number(o->delay, 30)) return "Input delay must be between 1 and 30.";
    return NULL;
}

static const char *parse(int argc, char **argv, options *o) {
    static char text[160];
    *o = (options){.state = "setup", .scale = 1};
    const struct { const char *name; bool *value; } flags[] = {
#ifdef GAME_EDITIONS
        {GAME_TOGGLE_1, &o->disabled[0]}, {GAME_TOGGLE_2, &o->disabled[1]}, {GAME_TOGGLE_3, &o->disabled[2]},
#ifdef GAME_OPT_IN_1
        {GAME_OPT_IN_1, &o->enabled[0]}, {GAME_OPT_IN_2, &o->enabled[1]},
#endif
#endif
        {"--setup", &o->setup}, {"--setup-only", &o->prepare}, {"--check-updates", &o->check}, {"--help", &o->help},
        {"--verify-reference", &o->verify}, {"--smoke-test", &o->smoke}, {"--play", &o->play}, {"--relay-host", &o->relay_host}};
    const char *scale = NULL;
    const struct { const char *name; const char **value; } values[] = {
#ifdef GAME_EDITIONS
        {"--edition", &o->edition}, {"--music", &o->music}, {GAME_ARCHIVE, &o->archive}, {GAME_VARIANT, &o->variant},
#endif
        {"--disc", &o->disc}, {"--mode", &o->mode}, {"--kb-layout", &o->layout}, {"--host", &o->host}, {"--join", &o->join},
        {"--relay", &o->relay}, {"--room", &o->room}, {"--input-delay", &o->delay}, {"--preview", &o->preview},
        {"--preview-state", &o->state}, {"--preview-scale", &scale}};
    for (int i = 1; i < argc; i++) {
        size_t k = 0;
        while (k < SDL_arraysize(flags) && strcmp(argv[i], flags[k].name)) k++;
        if (k < SDL_arraysize(flags)) { *flags[k].value = true; continue; }
        for (k = 0; k < SDL_arraysize(values) && strcmp(argv[i], values[k].name); k++) {}
        if (k == SDL_arraysize(values) || i + 1 == argc || !argv[i + 1][0] || !strncmp(argv[i + 1], "--", 2)) {
            snprintf(text, sizeof text, "%s %.80s", k == SDL_arraysize(values) ? "Unknown launcher option" : "Missing value for", argv[i]);
            return text;
        }
        *values[k].value = argv[++i];
    }
    if (scale) o->scale = strtof(scale, NULL);
    if (!(o->scale >= 0.75f && o->scale <= 3)) return "Invalid preview scale.";
    if (o->check && argc != 2) return "Run --check-updates by itself.";
    bool checks = o->prepare || o->smoke || o->verify;
    if (o->play && checks) return "Choose play or setup checks.";
    if (o->host || o->join || o->relay) {
        if (checks) return "Setup checks cannot start an online match.";
        o->play = true;
    }
#ifdef GAME_EDITIONS
    if (o->edition && !game_edition(o->edition)) return "Unknown edition. See --help.";
    if (o->music && !game_music(o->music)) return "Unknown music selection. See --help.";
#ifdef GAME_MEDIA_OPTIONS
    const char *error = game_media_options(&o->edition, o->disc, o->archive, o->variant);
    if (error) return error;
#endif
#endif
    return problem(o);
}

/* ---- where things are -------------------------------------------------------------------------------------- */
static char base[PATH];               /* this program's folder */
static char home[PATH];               /* the installed game, its saves and settings */

static const char *in(const char *folder, const char *name) {
    static char paths[4][PATH + 256];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, sizeof paths[0], "%s/%s", folder, name);
    return path;
}

static bool exists(const char *path) { return !access(path, F_OK); }

static bool make_folders(char *path) {
    for (char *p = path + 1; ; p++) {
        if (*p && *p != '/') continue;
        char end = *p;
        *p = 0;
        bool made = !mkdir(path, 0755) || errno == EEXIST;
        *p = end;
        if (!made || !end) return made;
    }
}

/* What is wrong with the place this runs from, or NULL. */
static const char *find_places(void) {
    ssize_t got = readlink("/proc/self/exe", base, sizeof base - 1);
    if (got <= 0 || !strrchr(base, '/')) return "Could not find the launcher's own folder.";
    *strrchr(base, '/') = 0;
    const char *data = getenv("XDG_DATA_HOME"), *user = getenv("HOME");
    if (data && data[0] == '/') snprintf(home, sizeof home, "%.3900s/" GAME_NAME "/us", data);
    else if (user && user[0] == '/') snprintf(home, sizeof home, "%.3900s/.local/share/" GAME_NAME "/us", user);
    else return "Could not find your home folder.";
    char edition[64] = "";
    FILE *f = fopen(in(base, "app/edition.txt"), "r");
    if (f) {
        if (!fgets(edition, sizeof edition, f)) edition[0] = 0;
        fclose(f);
    }
    edition[strcspn(edition, "\r\n")] = 0;
    if (!edition[0] || access(in(base, "app/python/bin/python3"), X_OK) || !exists(in(base, "app/setup_game.py")))
        return "Extract the complete archive. Keep the app folder next to " GAME_NAME ".";
    if (strcmp(edition, GAME_NAME)) return "This app folder belongs to another game. Extract each archive into its own folder.";
    return NULL;
}

/* ---- running the Python tools in app/ ------------------------------------------------------------------------ */
enum { SETUP_JOB, CHECK_JOB, INSTALL_JOB };
typedef struct job {
    int kind;
    pid_t pid;
    int out[2];                       /* its standard output and errors */
    FILE *log;
    void (*line)(const struct job *j, const char *text, bool error);
} job;

static const char *arguments[64];
static int argument_count;

static void add(const char *text) {
    if (argument_count + 1 < (int)SDL_arraysize(arguments)) arguments[argument_count++] = text;
    arguments[argument_count] = NULL;
}

static void add_value(const char *option, const char *value) {
    if (value) { add(option); add(value); }
}

static void python(const char *script) {
    static char interpreter[PATH + 256], file[PATH + 256];
    snprintf(interpreter, sizeof interpreter, "%s/app/python/bin/python3", base);
    snprintf(file, sizeof file, "%s/app/%s", base, script);
    argument_count = 0;
    add(interpreter); add("-I"); add("-B"); add("-X"); add("utf8"); add("-u"); add(file);
}

static void add_player_options(const options *o) {
#ifdef GAME_EDITIONS
    add_value("--edition", o->edition);
    add_value("--music", o->music);
    if (o->disabled[0]) add(GAME_TOGGLE_1);
    if (o->disabled[1]) add(GAME_TOGGLE_2);
    if (o->disabled[2]) add(GAME_TOGGLE_3);
#ifdef GAME_OPT_IN_1
    if (o->enabled[0]) add(GAME_OPT_IN_1);
    if (o->enabled[1]) add(GAME_OPT_IN_2);
#endif
#endif
    add_value("--mode", o->mode);
    add_value("--kb-layout", o->layout);
    add_value("--host", o->host);
    add_value("--join", o->join);
    add_value("--relay", o->relay);
    if (o->relay_host) add("--relay-host");
    add_value("--room", o->room);
    add_value("--input-delay", o->delay);
}

static int start_job(job *j) {
    int out[2], err[2];
    if (pipe2(out, O_CLOEXEC)) return errno;
    if (pipe2(err, O_CLOEXEC)) { int e = errno; close(out[0]); close(out[1]); return e; }
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, out[1], 1);
    posix_spawn_file_actions_adddup2(&files, err[1], 2);
    posix_spawn_file_actions_addchdir_np(&files, in(base, "app"));
    int failed = posix_spawn(&j->pid, arguments[0], &files, NULL, (char *const *)arguments, environ);
    posix_spawn_file_actions_destroy(&files);
    close(out[1]);
    close(err[1]);
    if (failed) { close(out[0]); close(err[0]); return failed; }
    j->out[0] = out[0];
    j->out[1] = err[0];
    return 0;
}

static void tell(job *j, const char *text, bool error) {
    if (j->log) { fprintf(j->log, "%s\n", text); fflush(j->log); }
    j->line(j, text, error);
}

/* Pass its output on line by line until it ends. Returns its exit code. */
static int finish_job(job *j) {
    char lines[2][8192];
    size_t used[2] = {0, 0};
    struct pollfd ends[2] = {{j->out[0], POLLIN, 0}, {j->out[1], POLLIN, 0}};
    while (ends[0].fd >= 0 || ends[1].fd >= 0) {
        if (poll(ends, 2, -1) < 0) { if (errno == EINTR) continue; break; }
        for (int k = 0; k < 2; k++) {
            if (ends[k].fd < 0 || !ends[k].revents) continue;
            ssize_t got = read(ends[k].fd, lines[k] + used[k], sizeof lines[k] - 1 - used[k]);
            if (got < 0 && errno == EINTR) continue;
            bool ended = got <= 0;
            if (!ended) used[k] += (size_t)got;
            for (;;) {
                char *end = memchr(lines[k], '\n', used[k]);
                size_t length = end ? (size_t)(end - lines[k]) : used[k];
                if (!end && !(length && (ended || length == sizeof lines[k] - 1))) break;
                lines[k][length] = 0;
                if (length && lines[k][length - 1] == '\r') lines[k][length - 1] = 0;
                if (lines[k][0]) tell(j, lines[k], k == 1);
                size_t taken = length + (end ? 1 : 0);
                memmove(lines[k], lines[k] + taken, used[k] -= taken);
            }
            if (ended) { close(ends[k].fd); ends[k].fd = -1; }
        }
    }
    int status = 0;
    while (waitpid(j->pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    char text[80];
    snprintf(text, sizeof text, "Setup was stopped by signal %d.", WTERMSIG(status));
    tell(j, text, true);
    return FAILED;
}

/* Start what `arguments` says. If that fails, say why. */
static bool launch(job *j) {
    int failed = start_job(j);
    if (!failed) return true;
    char text[160];
    snprintf(text, sizeof text, "Could not start the setup tools: %s.", strerror(failed));
    tell(j, text, true);
    return false;
}

static FILE *open_log(void) {
    make_folders(home);
    return fopen(in(home, "setup.log"), "we");
}

static void setup_arguments(const options *o) {
    python("setup_game.py");
    add_player_options(o);
    add_value("--disc", o->disc);
#ifdef GAME_EDITIONS
    add_value(GAME_ARCHIVE, o->archive);
    add_value(GAME_VARIANT, o->variant);
#endif
    if (o->prepare) add("--setup-only");
    if (o->verify) add("--verify-reference");
    if (o->smoke) add("--smoke-test");
}

static void print_line(const job *j, const char *text, bool error) {
    (void)j;
    fprintf(error ? stderr : stdout, "%s\n", text);
    fflush(error ? stderr : stdout);
}

/* One launcher per game: two of them could rebuild the same files. */
static int lock_file = -1;
static bool lock_game(void) {
    make_folders(home);
    lock_file = open(in(home, "launcher.lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    return lock_file < 0 || !flock(lock_file, LOCK_EX | LOCK_NB);
}

/* ---- drawing, in the units of the 848 by 594 layout ------------------------------------------------------------ */
enum { WIDTH = 848, HEIGHT = 594, BANNER = 216 };
enum { LEFT, CENTER, RIGHT };
static SDL_Surface *canvas, *banner, *banner_scaled;
static float scale = 1;
static stbtt_fontinfo fonts[2];
static bool drawing;

static int px(float v) { return (int)lroundf(v * scale); }

static uint32_t mix(uint32_t a, uint32_t b, float amount) {
    uint32_t result = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        float x = (float)((a >> shift) & 255), y = (float)((b >> shift) & 255);
        result |= (uint32_t)lroundf(x + (y - x) * amount) << shift;
    }
    return result;
}

static void fill(float x, float y, float w, float h, uint32_t rgb) {
    if (!drawing) return;
    SDL_Rect r = {px(x), px(y), px(x + w) - px(x), px(y + h) - px(y)};
    SDL_FillSurfaceRect(canvas, &r, rgb | 0xff000000u);
}

static void outline(float x, float y, float w, float h, uint32_t rgb) {
    if (!drawing) return;
    int line = SDL_max(1, (int)scale), l = px(x), t = px(y), r = px(x + w), b = px(y + h);
    SDL_Rect sides[] = {{l, t, r - l, line}, {l, b - line, r - l, line}, {l, t, line, b - t}, {r - line, t, line, b - t}};
    SDL_FillSurfaceRects(canvas, sides, 4, rgb | 0xff000000u);
}

static void blend(int x, int y, uint32_t rgb, float amount) {
    if (x < 0 || y < 0 || x >= canvas->w || y >= canvas->h || amount <= 0) return;
    uint32_t *p = (uint32_t *)((char *)canvas->pixels + y * canvas->pitch) + x;
    *p = mix(*p & 0xffffffu, rgb, SDL_min(amount, 1)) | 0xff000000u;
}

/* A line with round ends. */
static void stroke(float x0, float y0, float x1, float y1, float width, uint32_t rgb) {
    if (!drawing) return;
    x0 *= scale; y0 *= scale; x1 *= scale; y1 *= scale;
    float r = width * scale / 2, dx = x1 - x0, dy = y1 - y0, length = dx * dx + dy * dy;
    for (int y = (int)(fminf(y0, y1) - r - 1); y <= (int)(fmaxf(y0, y1) + r + 1); y++)
        for (int x = (int)(fminf(x0, x1) - r - 1); x <= (int)(fmaxf(x0, x1) + r + 1); x++) {
            float cx = (float)x + 0.5f - x0, cy = (float)y + 0.5f - y0;
            float t = length > 0 ? SDL_clamp((cx * dx + cy * dy) / length, 0, 1) : 0;
            blend(x, y, rgb, r + 0.5f - hypotf(cx - t * dx, cy - t * dy));
        }
}

typedef struct glyph { uint32_t key; unsigned char *pixels; int x, y, w, h; } glyph;
static glyph glyphs[4096];
static int glyph_count;

static void forget_glyphs(void) {
    for (int i = 0; i < 4096; i++) stbtt_FreeBitmap(glyphs[i].pixels, NULL);
    memset(glyphs, 0, sizeof glyphs);
    glyph_count = 0;
}

static const glyph *find_glyph(int bold, float size, uint32_t code, int part) {
    if (glyph_count > 3000) forget_glyphs();
    uint32_t key = 1u + code + ((uint32_t)part << 16) + ((uint32_t)bold << 18) + ((uint32_t)lroundf(size * 8) << 19);
    uint32_t at = key * 2654435761u >> 20;
    while (glyphs[at].key && glyphs[at].key != key) at = (at + 1) & 4095;
    glyph *g = &glyphs[at];
    if (!g->key) {
        float s = stbtt_ScaleForMappingEmToPixels(&fonts[bold], size);
        g->pixels = stbtt_GetCodepointBitmapSubpixel(&fonts[bold], s, s, (float)part / 4, 0, (int)code, &g->w, &g->h, &g->x, &g->y);
        g->key = key;
        glyph_count++;
    }
    return g;
}

static uint32_t next_character(const char **text) {
    uint32_t code = SDL_StepUTF8(text, NULL);
    return code < 0x10000 && (code < 128 || stbtt_FindGlyphIndex(&fonts[0], (int)code)) ? code : 0x25a1;
}

/* How far a character moves the pen, in units of the font. */
static int advance_of(int bold, uint32_t code) {
    static short known[2][0x2600];    /* plus one */
    int advance;
    if (code < 0x2600 && known[bold][code]) return known[bold][code] - 1;
    stbtt_GetCodepointHMetrics(&fonts[bold], (int)code, &advance, NULL);
    if (code < 0x2600) known[bold][code] = (short)(advance + 1);
    return advance;
}

/* The width of a text's first `length` bytes. */
static float measure(const char *text, size_t length, int size, int bold) {
    int total = 0;
    for (const char *p = text; p < text + length && *p;) total += advance_of(bold, next_character(&p));
    return (float)total * stbtt_ScaleForMappingEmToPixels(&fonts[bold], (float)size);
}

/* One line of text, its capitals centred on `middle`. What does not fit ends in an ellipsis. */
static void write_line(const char *text, size_t length, float x, float middle, float w, int size, int bold, int align, uint32_t rgb) {
    if (!drawing || !length) return;
    float width = measure(text, length, size, bold), dots = 0;
    if (w > 0 && width > w) {
        dots = measure("\u2026", 3, size, bold);
        const char *end = text;
        width = dots;
        for (const char *p = text; p < text + length && *p; end = p) {
            uint32_t code = next_character(&p);
            float more = (float)advance_of(bold, code) * stbtt_ScaleForMappingEmToPixels(&fonts[bold], (float)size);
            if (width + more > w) break;
            width += more;
        }
        length = (size_t)(end - text);
    }
    x += align == CENTER ? (w - width) / 2 : align == RIGHT ? w - width : 0;
    float s = (float)size * scale, unit = stbtt_ScaleForMappingEmToPixels(&fonts[bold], s), at = x * scale;
    int line = (int)lroundf(middle * scale + 0.364f * s);          /* Inter's capitals are 0.727 em high */
    for (const char *p = text; ;) {
        uint32_t code;
        if (p < text + length && *p) code = next_character(&p);
        else if (dots > 0) { code = 0x2026; dots = 0; }
        else break;
        int whole = (int)floorf(at), part = (int)((at - (float)whole) * 4);
        const glyph *g = find_glyph(bold, s, code, part);
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++)
                blend(whole + g->x + i, line + g->y + j, rgb, (float)g->pixels[j * g->w + i] / 255);
        at += (float)advance_of(bold, code) * unit;
    }
}

static void write_text(const char *text, float x, float middle, float w, int size, int bold, uint32_t rgb) {
    write_line(text, strlen(text), x, middle, w, size, bold, LEFT, rgb);
}

/* The length of the first line of `text` that fits `w`, broken at a space where there is one. */
static size_t line_length(const char *text, float w, int size, int bold) {
    size_t space = 0;
    float width = 0, unit = stbtt_ScaleForMappingEmToPixels(&fonts[bold], (float)size);
    for (const char *p = text; ;) {
        size_t here = (size_t)(p - text);
        if (!*p || *p == '\n') return here;
        if (*p == ' ') space = here;
        width += (float)advance_of(bold, next_character(&p)) * unit;
        if (width > w && here) return space ? space : here;
    }
}

static float write_paragraph(const char *text, float x, float middle, float w, float spacing, int size, uint32_t rgb) {
    while (*text) {
        size_t length = line_length(text, w, size, 0);
        write_line(text, length, x, middle, 0, size, 0, LEFT, rgb);
        middle += spacing;
        text += length;
        if (*text == ' ' || *text == '\n') text++;
    }
    return middle;
}

/* ---- widgets ------------------------------------------------------------------------------------------------ */
/* A page is one function, run once for each input and once to draw. Its widgets are numbered in order. */
enum { NOTHING, PRESS, RELEASE, ACTIVATE, KEY, TYPE };
enum { PRIMARY = 1, SELECTED = 2, DISABLED = 4 };
static struct {
    int pass, count, focus, held;
    float x, y;                       /* the mouse */
    bool marked;                      /* the keyboard or a gamepad was used last: show what has the focus */
    bool typing;                      /* a text field has the focus */
    SDL_Keycode key;
    SDL_Keymod mod;
    const char *text;
    SDL_FRect at[48];
    bool on[48];
} ui;

static SDL_Window *window;

static bool widget(float x, float y, float w, float h, bool on, bool *hot, bool *focused) {
    int id = ui.count < 47 ? ui.count++ : 47;
    ui.at[id] = (SDL_FRect){x, y, w, h};
    ui.on[id] = on;
    *hot = on && ui.x >= x && ui.y >= y && ui.x < x + w && ui.y < y + h;
    if (ui.pass == PRESS && *hot) ui.focus = ui.held = id;
    *focused = on && ui.focus == id;
    bool chosen = (ui.pass == RELEASE && *hot && ui.held == id) || (ui.pass == ACTIVATE && *focused);
    if (chosen) ui.pass = NOTHING;
    return chosen;
}

static bool button(const char *label, float x, float y, float w, float h, int flags) {
    bool hot, focused, on = !(flags & DISABLED), primary = flags & PRIMARY, selected = flags & SELECTED;
    bool chosen = widget(x, y, w, h, on, &hot, &focused);
    if (!drawing) return chosen;
    bool down = hot && ui.held == ui.count - 1;
    uint32_t face = primary && on ? GAME_GOLD : selected ? mix(GAME_SURFACE, 0xffffff, .06f) : GAME_SURFACE;
    if (down) face = mix(face, 0, .12f);
    else if (hot) face = mix(face, 0xffffff, primary ? .25f : .07f);
    bool active = on && (selected || hot);
    fill(x, y, w, h, face);
    outline(x, y, w, h, primary && on ? GAME_GOLD : active ? GAME_ACCENT : GAME_EDGE);
    if (selected && on) fill(x, y + h - 4, w, 4, GAME_ACCENT);
    if (focused && ui.marked) outline(x + 4, y + 4, w - 8, h - 8, primary ? GAME_FIELD : GAME_TEXT);
    write_line(label, strlen(label), x + 4, y + h / 2, w - 8, primary ? 18 : 14, 1, CENTER,
               !on ? GAME_SOFT : primary ? GAME_FIELD : active ? GAME_ACCENT : GAME_TEXT);
    return chosen;
}

static bool check_box(const char *label, float x, float y, float w, float h, bool checked, bool on) {
    bool hot, focused, chosen = widget(x, y, w, h, on, &hot, &focused);
    float side = h / 2, top = y + (h - side) / 2;
    outline(x, top, side, side, checked ? GAME_ACCENT : GAME_SOFT);
    if (checked) {
        stroke(x + side * .24f, top + side * .52f, x + side * .43f, top + side * .72f, 2, GAME_ACCENT);
        stroke(x + side * .43f, top + side * .72f, x + side * .78f, top + side * .28f, 2, GAME_ACCENT);
    }
    write_text(label, x + side + 10, y + h / 2, 0, 13, 0, hot ? GAME_TEXT : GAME_SOFT);
    if (focused && ui.marked) outline(x + side + 5, y + 3, w - side - 5, h - 6, GAME_TEXT);
    return chosen;
}

typedef struct field { char text[1024]; size_t caret; bool all; } field;      /* all: the whole text is selected */

static void set_field(field *f, const char *text) {
    snprintf(f->text, sizeof f->text, "%s", text);
    f->caret = strlen(f->text);
    f->all = false;
}

static void insert(field *f, const char *text) {
    if (f->all) set_field(f, "");
    size_t length = strcspn(text, "\r\n"), used = strlen(f->text);
    if (used + length >= sizeof f->text) return;
    memmove(f->text + f->caret + length, f->text + f->caret, used - f->caret + 1);
    memcpy(f->text + f->caret, text, length);
    f->caret += length;
}

static size_t step(const field *f, int direction) {
    size_t at = f->caret, end = strlen(f->text);
    if (direction < 0 && at) do at--; while (at && (f->text[at] & 0xc0) == 0x80);
    if (direction > 0 && at < end) do at++; while (at < end && (f->text[at] & 0xc0) == 0x80);
    return at;
}

static void edit(field *f) {
    size_t from = f->caret, to = f->caret;
    if (ui.mod & SDL_KMOD_CTRL) {
        if (ui.key == SDLK_A) f->all = f->text[0] != 0;
        else if (ui.key == SDLK_C || ui.key == SDLK_X) {
            SDL_SetClipboardText(f->text);
            if (ui.key == SDLK_X) set_field(f, "");
        } else if (ui.key == SDLK_V) {
            char *text = SDL_GetClipboardText();
            if (text) insert(f, text);
            SDL_free(text);
        } else return;
    } else if (ui.key == SDLK_BACKSPACE || ui.key == SDLK_DELETE) {
        if (f->all) set_field(f, "");
        else if (ui.key == SDLK_BACKSPACE) from = step(f, -1);
        else to = step(f, 1);
        if (!f->all && from != to) {
            memmove(f->text + from, f->text + to, strlen(f->text + to) + 1);
            f->caret = from;
        }
    } else if (ui.key == SDLK_LEFT || ui.key == SDLK_RIGHT || ui.key == SDLK_HOME || ui.key == SDLK_END) {
        f->caret = ui.key == SDLK_LEFT ? step(f, -1) : ui.key == SDLK_RIGHT ? step(f, 1) : ui.key == SDLK_HOME ? 0 : strlen(f->text);
        f->all = false;
    } else return;
    ui.pass = NOTHING;
}

static void text_field(field *f, const char *hint, float x, float y, float w, bool on) {
    bool hot, focused;
    widget(x, y, w, 46, on, &hot, &focused);
    if (focused) ui.typing = true;
    if (focused && ui.pass == TYPE) { insert(f, ui.text); ui.pass = NOTHING; }
    if (focused && ui.pass == KEY) edit(f);
    float room = w - 26, shift = 0;
    if (ui.pass == PRESS && hot) {
        f->all = false;
        f->caret = 0;
        while (f->text[f->caret] && x + 13 + measure(f->text, step(f, 1), 15, 0) < ui.x + 3) f->caret = step(f, 1);
    }
    if (!drawing) return;
    fill(x, y, w, 46, GAME_FIELD);
    outline(x, y, w, 46, focused ? GAME_ACCENT : GAME_EDGE);
    if (!f->text[0]) {
        write_text(hint, x + (focused ? 18 : 13), y + 23, room - 5, 15, 0, mix(GAME_FIELD, GAME_SOFT, .75f));
    } else {
        /* A long path shows its end, where the file name is, or the part around the caret. */
        float full = measure(f->text, strlen(f->text), 15, 0), caret = measure(f->text, f->caret, 15, 0);
        if (full > room) shift = focused ? SDL_clamp(caret - room * .8f, 0, full - room) : full - room;
        if (f->all && focused) fill(x + 12, y + 12, SDL_min(full, room) + 2, 22, mix(GAME_FIELD, GAME_ACCENT, .35f));
        const char *from = f->text;
        while (*from && measure(f->text, (size_t)(from - f->text), 15, 0) < shift) next_character(&from);
        float start = x + 13 + measure(f->text, (size_t)(from - f->text), 15, 0) - shift;
        write_line(from, strlen(from), start, y + 23, x + 13 + room - start + 1, 15, 0, LEFT, on ? GAME_TEXT : GAME_SOFT);
    }
    if (focused && !f->all) fill(x + 13 + measure(f->text, f->caret, 15, 0) - shift, y + 13, 1.5f, 20, GAME_ACCENT);
}

/* ---- the pages ---------------------------------------------------------------------------------------------- */
typedef enum page { MAIN, NETWORK, LOG, CONTROLS, UPDATES, MEDIA } page;
enum { LINE_EVENT, EXIT_EVENT, FILE_EVENT };
static Uint32 our_event;

static page shown;
static bool quit, busy, playing, choosing, installed, automatic, wasd, checking, installing, online, previewing;
static bool check_was_manual;
static int mode, role, result;
static char status[1024], check_status[200], offer[32], network_error[160], update_text[1200], setup_label[24];
static char errors[3][1024];          /* the last error of each kind of job */
static bool status_is_error;
static int progress_done, progress_total;
static field disc, address, room_code, delay;
static char destinations[4][256] = {"7845", "", "", ""};
static struct { char address[256], room[16], delay[16]; int role; } connection;
static char *session;                 /* the log page's text */
static size_t session_length;
static float log_scroll;
static const char *next_program[SDL_arraysize(arguments)];  /* the new release's launcher, to start after this one */
static char next_path[PATH + 256];

static const char *const roles[] = {"Direct host", "Direct join", "Relay host", "Relay join"};

static void show(page p) {
    shown = p;
#ifdef GAME_EDITIONS
    ui.focus = p == MEDIA ? 2 : -1;
#else
    ui.focus = p == MAIN && choosing ? 4 : -1;        /* the disc's path */
#endif
    ui.held = -1;
    log_scroll = 0;
}

static void say_status(const char *text, bool error) {
    snprintf(status, sizeof status, "%s", text);
    status_is_error = error;
}

#ifdef GAME_EDITIONS
/* Optional game-owned edition and media pages. Games with one disc keep the original flow. */
static void rows(const char *const *, int, float, int, bool, void (*)(int));
static void browse_for(int slot);
static void begin_play(void);
static bool save_settings(void);
static void usual_status(void);
#include "editions.h"
#endif

static void usual_status(void) {
    if (busy) return;
#ifdef GAME_EDITIONS
    if (edition_status()) return;
#endif
    say_status(online ? "Use matching builds. Network play is experimental." : mode ? GAME_JOIN :
               choosing ? "The first build may take a few minutes." :
               wasd ? "WASD for movement. Press Enter or Start to begin." : "Arrow keys for movement. Press Enter or Start to begin.", false);
}

#ifndef GAME_EDITIONS
static void choose_disc(bool setup) {
    choosing = setup;
    snprintf(setup_label, sizeof setup_label, "%s", setup ? "Set up and play" : "Play");
    usual_status();
    show(MAIN);
}
#endif

static void keep_log(const char *text) {
    size_t length = strlen(text);
    if (session_length + length + 2 > 65536) session_length = 0;
    if (!session) session = calloc(1, 65536);
    if (!session || length > 60000) return;
    memcpy(session + session_length, text, length);
    session[session_length += length] = '\n';
    session[++session_length] = 0;
}

static void read_log(void) {
    FILE *f = session ? NULL : fopen(in(home, "setup.log"), "re");
    char line[2048];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) keep_log(line);
    }
    if (f) fclose(f);
}

static bool save_settings(void) {
    if (previewing) return true;
    make_folders(home);
    FILE *f = fopen(in(home, "launcher.ini"), "we");
    if (!f) return false;
    fprintf(f, "%s\n%s\n%s\n", modes[mode], wasd ? "wasd" : "classic", automatic ? "check-updates" : "offline");
#ifdef GAME_EDITIONS
    save_edition(f);
#endif
    return !fclose(f);
}

static void load_settings(options *o) {
    char lines[10][40] = {{0}};
    FILE *f = fopen(in(home, "launcher.ini"), "re");
    for (int i = 0; f && i < 10 && fgets(lines[i], sizeof lines[i], f); i++) lines[i][strcspn(lines[i], "\r\n")] = 0;
    if (f) fclose(f);
    automatic = !strcmp(lines[2], "check-updates");
#ifdef GAME_EDITIONS
    load_edition(o, lines);
#endif
    if (!o->mode && mode_number(lines[0]) >= 0) o->mode = modes[mode_number(lines[0])];
    if (!o->layout && !strcmp(lines[1], "wasd")) o->layout = "wasd";
}

static options selected(void) {
    options o = {.mode = online ? "solo" : modes[mode], .layout = wasd ? "wasd" : "classic"};
#ifdef GAME_EDITIONS
    selected_edition(&o);
#endif
    if (online) {
        if (connection.role == 0) o.host = connection.address;
        else if (connection.role == 1) o.join = connection.address;
        else { o.relay = connection.address; o.room = connection.room; o.relay_host = connection.role == 2; }
        if (connection.role % 2 == 0) o.delay = connection.delay;
    }
    return o;
}

/* ---- work in the background --------------------------------------------------------------------------------- */
static void push(int code, int kind, const char *text, intptr_t value) {
    SDL_Event e = {.user = {.type = our_event, .windowID = (SDL_WindowID)kind, .code = code,
                            .data1 = text ? SDL_strdup(text) : NULL, .data2 = (void *)value}};
    SDL_PushEvent(&e);
}

static void push_line(const job *j, const char *text, bool error) { push(LINE_EVENT, j->kind, text, error); }

static int SDLCALL follow(void *data) {
    job *j = data;
    int code = finish_job(j);
    if (j->log) fclose(j->log);
    push(EXIT_EVENT, j->kind, NULL, code);
    return 0;
}

static void begin(int kind) {
    static job jobs[3];               /* an update check may still run when the game starts */
    job *j = &jobs[kind];
    *j = (job){.kind = kind, .line = push_line, .log = kind == SETUP_JOB ? open_log() : NULL};
    SDL_Thread *thread = launch(j) ? SDL_CreateThread(follow, "setup", j) : NULL;
    if (thread) SDL_DetachThread(thread);
    else push(EXIT_EVENT, kind, NULL, FAILED);
}

static void SDLCALL on_file(void *data, const char *const *files, int filter) {
    (void)filter;
    int slot = (int)(intptr_t)data;
    if (!files) push(FILE_EVENT, slot, NULL, 1);
    else if (files[0]) push(FILE_EVENT, slot, files[0], 0);
}

static void browse_for(int slot) {
    static const SDL_DialogFileFilter filters[] = {{GAME_FILTER_NAME, GAME_FILTER}, {"All files", "*"}};
#ifdef GAME_EDITIONS
    static const SDL_DialogFileFilter other[] = {{GAME_ARCHIVE_LABEL, GAME_ARCHIVE_FILTER}, {"All files", "*"}};
    if (slot) {
        SDL_ShowOpenFileDialog(on_file, (void *)(intptr_t)slot, window, other, 2, NULL, false);
        return;
    }
#else
    (void)slot;
#endif
    SDL_ShowOpenFileDialog(on_file, NULL, window, filters, 2, NULL, false);
}

static void begin_play(void) {
    if (busy || previewing || installing) return;
    static options o;
    o = selected();
#ifdef GAME_EDITIONS
    if (!prepare_media(&o)) return;
    show(MAIN);
#else
    static char path[1024];
    snprintf(path, sizeof path, "%s", disc.text + strspn(disc.text, " \"'"));
    for (size_t n = strlen(path); n && strchr(" \"'", path[n - 1]);) path[--n] = 0;
    if (choosing && !path[0]) { browse_for(0); return; }
    o.disc = choosing ? path : NULL;
#endif
    save_settings();
    busy = true;
    progress_total = 0;
    errors[SETUP_JOB][0] = 0;
    session_length = 0;
    if (session) session[0] = 0;
    say_status("Checking local files\u2026", false);
    snprintf(setup_label, sizeof setup_label, "%s", choosing ? "Setting up\u2026" : "Starting\u2026");
    setup_arguments(&o);
    begin(SETUP_JOB);
}

static void show_offer(void) {
    snprintf(update_text, sizeof update_text, "Install the new release in a separate folder next to this one?\n\n"
             "This downloads the Linux package and checks it before opening the new launcher. Your current version stays "
             "in its folder. Both versions use the same local game files and saves.%s",
             choosing ? "\n\nSelect your files in the new launcher to finish setup." : "");
    show(UPDATES);
}

static void check_updates(bool manual) {
    if (previewing || checking || busy || installing || (!manual && !automatic)) return;
    checking = true;
    check_was_manual = manual;
    if (manual) snprintf(check_status, sizeof check_status, "Checking for updates\u2026");
    errors[CHECK_JOB][0] = 0;
    python("psxupdate.py");
    add(manual ? "--check-now" : "--check");
    begin(CHECK_JOB);
}

static void install_update(void) {
    if (previewing || !offer[0] || installing || busy) return;
    installing = true;
    errors[INSTALL_JOB][0] = next_path[0] = 0;
    snprintf(update_text, sizeof update_text, "Downloading and checking %s\u2026\n\nThis may take a few minutes.", offer);
    python("psxupdate.py");
    add("--install");
    add(offer);
    begin(INSTALL_JOB);
}

/* ---- */
static void rows(const char *const *labels, int count, float y, int active, bool on, void (*choose)(int)) {
    float cell = 776 / (float)count;
    for (int i = 0; i < count; i++)
        if (button(labels[i], 40 + (float)i * cell, y, cell - 8, 44, (i == active ? SELECTED : 0) | (on ? 0 : DISABLED))) choose(i);
}

static void set_role(int index) {
    snprintf(destinations[role], sizeof destinations[role], "%.255s", address.text);
    role = index;
    set_field(&address, destinations[index]);
    network_error[0] = 0;
}

static void set_mode(int index) {
    if (index == 3) {
        if (online) {
            set_role(connection.role);
            set_field(&address, connection.address);
            if (connection.room[0]) set_field(&room_code, connection.room);
            if (connection.delay[0]) set_field(&delay, connection.delay);
        }
        network_error[0] = 0;
        show(NETWORK);
        ui.focus = 6;                 /* the address */
        return;
    }
    mode = index;
    online = false;
    usual_status();
}

static void main_page(void) {
    static const char *const names[] = {"Solo", "Two players", "Keyboard + pad", "Online\u2026"};
    const float top = BANNER;
    int still = busy ? DISABLED : 0;
    write_text(choosing ? installed ? "Change your files" : "One-time setup" : "Ready to play", 40, top + 19, 440, 24, 1, GAME_TEXT);
    if (check_box("Auto update checks", 516, top + 2, 160, 32, automatic, !busy)) {
        automatic = !automatic;
        if (save_settings()) snprintf(check_status, sizeof check_status, "%s", automatic ? "Daily checks enabled at startup." : "Automatic checks off.");
        else {
            automatic = !automatic;
            snprintf(check_status, sizeof check_status, "Could not save preferences. Check folder permissions.");
        }
    }
    if (button(offer[0] ? "Review" : "Check now", 684, top, 124, 36, still | (checking ? DISABLED : 0))) {
        if (offer[0]) show_offer(); else check_updates(true);
        return;
    }
#ifdef GAME_EDITIONS
    if (edition_panel(top, still)) return;
    const float players = top + 196;
#else
    write_text(choosing ? GAME_NEED : "Your disc is installed on this PC. Choose your players, then press Play.",
               40, top + 53, 768, 14, 0, GAME_SOFT);
    if (choosing) {
        text_field(&disc, GAME_DROP, 40, top + 78, installed ? 450 : 601, !busy);
        if (button("Browse\u2026", installed ? 500 : 653, top + 78, installed ? 141 : 155, 46, still)) browse_for(0);
        if (installed && button("Use installed", 653, top + 78, 155, 46, still)) { choose_disc(false); return; }
    } else {
        stroke(46, top + 101, 46, top + 101, 8, GAME_ACCENT);
        write_text("Local installation     /     " GAME_SERIAL "     /     US retail", 64, top + 101, 560, 15, 1, GAME_ACCENT);
        if (button("Change disc", 653, top + 78, 155, 46, still)) { choose_disc(true); return; }
    }
    const float players = top + 176;
#endif
    write_text("PLAYERS", 40, players - 16, 220, 12, 1, GAME_ACCENT);
    write_line(check_status, strlen(check_status), 262, players - 16, 546, 13, 0, RIGHT, GAME_SOFT);
    rows(names, 4, players, online ? 3 : mode, !busy, set_mode);
    if (shown != MAIN) return;
    char hint[400];
    if (online && connection.role == 0) snprintf(hint, sizeof hint, "Direct host   /   Port %s   /   One local player", connection.address);
    else if (online && connection.role == 1) snprintf(hint, sizeof hint, "Direct join   /   %s   /   One local player", connection.address);
    else if (online) snprintf(hint, sizeof hint, "%s   /   %s   /   Room %s   /   One local player", roles[connection.role], connection.address, connection.room);
    else snprintf(hint, sizeof hint, "%s", mode == 0 ? "Use the keyboard or a gamepad. Move with the D-pad or left stick." :
                  mode == 1 ? "Share one keyboard or connect two gamepads. The first gamepad controls P1." :
                  "P1 uses the keyboard. The first connected gamepad controls P2.");
    write_text(hint, 40, players + 60, 768, 14, 0, GAME_SOFT);
    write_text(status, 40, top + 276, 768, 14, 0, status_is_error ? GAME_GOLD : busy ? GAME_ACCENT : GAME_TEXT);
    if (busy) {
        fill(40, top + 287, 768, 6, GAME_SURFACE);
        if (progress_total > 0) fill(40, top + 287, 768 * (float)progress_done / (float)progress_total, 6, GAME_ACCENT);
        else {
            float at = previewing ? .3f : (float)(SDL_GetTicks() % 1800) / 1800, from = SDL_max(0, at * 968 - 200), to = SDL_min(768, at * 968);
            if (to > from) fill(40 + from, top + 287, to - from, 6, GAME_ACCENT);
        }
    }
    if (button("Controls", 40, top + 306, 129, 47, still)) { show(CONTROLS); return; }
    if (button("View log", 178, top + 306, 123, 47, 0)) { read_log(); show(LOG); return; }
    if (button(setup_label, 510, top + 302, 298, 54, PRIMARY | still)) begin_play();
}

static void use_connection(void) {
    options o = {.delay = role % 2 == 0 ? delay.text : NULL};
    for (field *f = &address; f; f = f == &address ? &room_code : f == &room_code ? &delay : NULL) {
        size_t skip = strspn(f->text, " "), n = strlen(f->text);
        while (n > skip && f->text[n - 1] == ' ') f->text[--n] = 0;
        memmove(f->text, f->text + skip, n - skip + 1);
        f->caret = strlen(f->text);
    }
    if (role == 0) o.host = address.text;
    else if (role == 1) o.join = address.text;
    else { o.relay = address.text; o.room = room_code.text; o.relay_host = role == 2; }
    const char *wrong = strlen(address.text) > 250 ? "The address is too long." : problem(&o);
    if (wrong) { snprintf(network_error, sizeof network_error, "%s", wrong); return; }
    connection.role = role;
    snprintf(connection.address, sizeof connection.address, "%.255s", address.text);
    snprintf(connection.room, sizeof connection.room, "%.15s", o.room ? o.room : "");
    snprintf(connection.delay, sizeof connection.delay, "%.15s", o.delay ? o.delay : "");
    online = true;
    usual_status();
    show(MAIN);
}

static void network_page(void) {
    static const char *const labels[] = {"LISTEN PORT", "HOST ADDRESS", "RELAY ADDRESS", "RELAY ADDRESS"};
    static const char *const hints[] = {"7845", "Host or IPv4, e.g. 192.168.1.8:7845", "Relay host and port, e.g. relay.example:7847",
                                        "Relay host and port, e.g. relay.example:7847"};
    const float top = BANNER;
    write_text("Online play", 40, top + 19, 768, 24, 1, GAME_TEXT);
    write_text("Both players need matching builds. Use a trusted network or a relay you know.", 40, top + 54, 768, 14, 0, GAME_SOFT);
    rows(roles, 4, top + 79, role, true, set_role);
    write_text(labels[role], 40, top + 162, 405, 13, 1, GAME_ACCENT);
    write_text("ROOM CODE", 487, top + 162, 132, 13, 1, role >= 2 ? GAME_ACCENT : GAME_SOFT);
    write_text("DELAY  /  FRAMES", 634, top + 162, 180, 13, 1, role % 2 == 0 ? GAME_ACCENT : GAME_SOFT);
    text_field(&address, hints[role], 40, top + 180, 430, true);
    text_field(&room_code, "", 487, top + 180, 131, role >= 2);
    text_field(&delay, "", 634, top + 180, 174, role % 2 == 0);
    write_text(role == 0 ? "The guest connects to your IP and port. Use 1 to 30 frames of input delay." :
               role == 1 ? "Enter the host\u2019s address and port. The host sets the input delay." :
               "Both players use the same relay and a room code from 1 to 999999. The host sets the delay.",
               40, top + 250, 768, 14, 0, GAME_SOFT);
    write_text(network_error, 40, top + 278, 768, 14, 0, GAME_GOLD);
    if (button("Back", 40, top + 306, 127, 47, 0)) { show(MAIN); return; }
    if (button("Use connection", 510, top + 302, 298, 54, PRIMARY)) use_connection();
}

static void controls_page(void) {
    static const char *const left[] = {"Move", "Start  /  Select", "Cross  /  Circle  /  Square  /  Triangle", "L1  /  R1     \u00b7     L2  /  R2     \u00b7     L3  /  R3"};
    static const char *const classic[] = {"Arrow keys", "Enter  /  Right Shift", "Z  /  X  /  A  /  S", "Q E    \u00b7    1 3    \u00b7    C V"};
    static const char *const second[] = {"W A S D or arrows", "Enter  /  Tab", "E or Space  /  F  /  V  /  C", "L Ctrl R   \u00b7   Q L Shift   \u00b7   Z X"};
    static const char *const other[] = {"I J K L", "Right Ctrl  /  Backspace", "N  /  M  /  U  /  O", "Y P    \u00b7    7 9    \u00b7    B H"};
    const float top = BANNER;
    write_text("Controls", 40, top + 19, 400, 24, 1, GAME_TEXT);
    write_text("Both online players use the P1 layout.", 40, top + 54, 420, 14, 0, GAME_SOFT);
    int before = wasd;
    if (button("Classic", 478, top + 11, 160, 43, wasd ? 0 : SELECTED)) wasd = false;
    if (button("WASD", 646, top + 11, 162, 43, wasd ? SELECTED : 0)) wasd = true;
    if (wasd != before) { usual_status(); save_settings(); }
    write_text("BUTTONS", 40, top + 98, 310, 13, 1, GAME_ACCENT);
    write_text("P1", 361, top + 98, 200, 13, 1, GAME_ACCENT);
    write_text("LOCAL P2", 609, top + 98, 190, 13, 1, GAME_ACCENT);
    for (int i = 0; i < 4; i++) {
        float y = top + 128 + 22 * (float)i;
        write_text(left[i], 40, y, 312, 14, 0, GAME_SOFT);
        write_text(wasd ? second[i] : classic[i], 361, y, 240, 14, 0, GAME_TEXT);
        write_text(other[i], 609, y, 200, 14, 0, GAME_TEXT);
    }
    write_text("GAMEPADS", 40, top + 238, 185, 13, 1, GAME_ACCENT);
    write_text("Move with the D-pad or left stick. Press Start or Menu to begin.", 40, top + 263, 768, 14, 0, GAME_SOFT);
    write_text("The bottom, right, left and top buttons correspond to Cross, Circle, Square and Triangle.", 40, top + 284, 768, 14, 0, GAME_SOFT);
    if (button("Back", 40, top + 312, 127, 44, 0)) show(MAIN);
}

static void log_page(void) {
    const float top = BANNER, spacing = 19;
    const char *user = getenv("HOME");
    size_t n = user ? strlen(user) : 0;
    char where[PATH + 32];
    snprintf(where, sizeof where, "%s%s/setup.log", n && !strncmp(home, user, n) ? "~" : "", n && !strncmp(home, user, n) ? home + n : home);
    write_text("Session log", 40, top + 19, 300, 24, 1, GAME_TEXT);
    write_text(where, 40, top + 54, 768, 14, 0, GAME_SOFT);
    fill(40, top + 79, 768, 210, GAME_FIELD);
    const char *text = session && session[0] ? session : "No activity yet.";
    if (drawing) {
        int count = 0, visible = 10;
        for (const char *p = text; *p; count++) { p += line_length(p, 740, 13, 0); if (*p) p++; }
        float furthest = SDL_max(0, (float)(count - visible));
        log_scroll = SDL_clamp(log_scroll, 0, furthest);            /* in lines, up from the end */
        int first = (int)(furthest - log_scroll), i = 0;
        for (const char *p = text; *p && i < first + visible; i++) {
            size_t length = line_length(p, 740, 13, 0);
            if (i >= first) write_line(p, length, 52, top + 94 + spacing * (float)(i - first), 0, 13, 0, LEFT, GAME_TEXT);
            p += length;
            if (*p) p++;
        }
        if (furthest > 0) fill(803, top + 81 + 206 * (float)first / (float)count, 3, 206 * (float)visible / (float)count, GAME_EDGE);
    }
    if (button("Back", 40, top + 306, 127, 47, 0)) { show(MAIN); return; }
    if (button("Open folder", 640, top + 306, 168, 47, previewing ? DISABLED : 0)) {
        char url[PATH + 8];
        make_folders(home);
        snprintf(url, sizeof url, "file://%s", home);
        SDL_OpenURL(url);
    }
}

static void updates_page(void) {
    const float top = BANNER;
    char title[80];
    int still = installing ? DISABLED : 0;
    snprintf(title, sizeof title, GAME_NAME " %s is available", offer);
    write_text(title, 40, top + 19, 768, 24, 1, GAME_TEXT);
    write_paragraph(update_text, 40, top + 72, 768, 23, 16, GAME_SOFT);
    if (button("Back", 40, top + 306, 117, 47, still)) { show(MAIN); return; }
    if (button(choosing ? "Use current" : "Play current", 288, top + 306, 190, 47, still)) { show(MAIN); begin_play(); return; }
    if (button(installing ? "Installing\u2026" : errors[INSTALL_JOB][0] ? "Retry installation" : choosing ? "Install and open" : "Install and play",
               492, top + 302, 316, 54, PRIMARY | still)) install_update();
}

static void run_page(void) {
    static void (*const pages[])(void) = {main_page, network_page, log_page, controls_page, updates_page,
#ifdef GAME_EDITIONS
        media_page
#endif
    };
    ui.count = 0;
    ui.typing = false;
    if (drawing) {
        fill(0, 0, WIDTH, HEIGHT, GAME_BODY);
        if (!banner_scaled || banner_scaled->w != canvas->w) {
            SDL_DestroySurface(banner_scaled);
            banner_scaled = SDL_ScaleSurface(banner, canvas->w, px(BANNER), SDL_SCALEMODE_LINEAR);
        }
        if (banner_scaled) SDL_BlitSurface(banner_scaled, NULL, canvas, NULL);
    }
    bool least = button("\u2212", 760, 14, 32, 29, 0), last = button("\u00d7", 798, 14, 32, 29, installing ? DISABLED : 0);
    if (least && window) SDL_MinimizeWindow(window);
    if (last) { SDL_Event e = {.type = SDL_EVENT_QUIT}; SDL_PushEvent(&e); }
    pages[shown]();
}

/* ---- the window -------------------------------------------------------------------------------------------- */
static void input(int pass) {
    ui.pass = pass;
    drawing = false;
    run_page();
    ui.pass = NOTHING;
}

/* Move the focus to the next widget in order, or to the nearest one in a direction. */
static void move_focus(int step, float dx, float dy) {
    input(NOTHING);
    ui.marked = true;
    int best = -1;
    if (step) {
        for (int i = 1, at = ui.focus; i <= ui.count; i++) {
            at = (SDL_max(at, step > 0 ? -1 : 0) + step + ui.count) % ui.count;
            if (ui.on[at]) { best = at; break; }
        }
    } else if (ui.focus < 0 || ui.focus >= ui.count) {
        for (best = ui.count - 1; best > 0 && !ui.on[best]; best--) {}
    } else {
        SDL_FRect from = ui.at[ui.focus];
        float least = 1e9f;
        for (int i = 0; i < ui.count; i++) {
            float x = ui.at[i].x + ui.at[i].w / 2 - from.x - from.w / 2, y = ui.at[i].y + ui.at[i].h / 2 - from.y - from.h / 2;
            float along = x * dx + y * dy, across = fabsf(x * dy) + fabsf(y * dx);
            if (i == ui.focus || !ui.on[i] || along < 8 || across > 2 * along) continue;
            if (along + 2 * across < least) { least = along + 2 * across; best = i; }
        }
    }
    if (best >= 0) ui.focus = best;
}

static void back(void) {
#ifdef GAME_EDITIONS
    if (shown == MEDIA) select_edition(edition);
#endif
    if (shown != MAIN && !installing) show(MAIN);
}

static void primary(void) {
    if (shown == MAIN || shown == MEDIA) begin_play();
    else if (shown == NETWORK) use_connection();
    else back();
}

static void on_key(const SDL_KeyboardEvent *k) {
    ui.key = k->key;
    ui.mod = k->mod;
    bool typing = (input(NOTHING), ui.typing);
    if (k->key == SDLK_TAB) move_focus(k->mod & SDL_KMOD_SHIFT ? -1 : 1, 0, 0);
    else if (k->key == SDLK_ESCAPE) back();
    else if (shown == LOG && (k->key == SDLK_UP || k->key == SDLK_PAGEUP)) log_scroll += k->key == SDLK_UP ? 1 : 9;
    else if (shown == LOG && (k->key == SDLK_DOWN || k->key == SDLK_PAGEDOWN)) log_scroll -= k->key == SDLK_DOWN ? 1 : 9;
    else if (k->key == SDLK_UP) move_focus(0, 0, -1);
    else if (k->key == SDLK_DOWN) move_focus(0, 0, 1);
    else if (typing && k->key != SDLK_RETURN && k->key != SDLK_KP_ENTER) input(KEY);
    else if (k->key == SDLK_LEFT) move_focus(0, -1, 0);
    else if (k->key == SDLK_RIGHT) move_focus(0, 1, 0);
    else if (k->key == SDLK_RETURN || k->key == SDLK_KP_ENTER || k->key == SDLK_SPACE) {
        if (k->repeat) return;
        if ((ui.focus < 0 || typing || !ui.marked) && k->key != SDLK_SPACE) primary();
        else input(ACTIVATE);
    }
}

static void on_pad(int pressed) {
    switch (pressed) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: move_focus(0, 0, -1); break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: move_focus(0, 0, 1); break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: move_focus(0, -1, 0); break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: move_focus(0, 1, 0); break;
    case SDL_GAMEPAD_BUTTON_SOUTH: if (ui.focus < 0) primary(); else input(ACTIVATE); break;
    case SDL_GAMEPAD_BUTTON_EAST: back(); break;
    case SDL_GAMEPAD_BUTTON_START: primary(); break;
    }
}

/* The left stick moves like the D-pad, once for each push. */
static void on_stick(const SDL_GamepadAxisEvent *a) {
    static int held;
    if (a->axis != SDL_GAMEPAD_AXIS_LEFTX && a->axis != SDL_GAMEPAD_AXIS_LEFTY) return;
    int which = a->axis == SDL_GAMEPAD_AXIS_LEFTX ? 1 : 2, away = abs(a->value) > 20000;
    if (abs(a->value) < 10000) held &= ~which;
    if (!away || held & which) return;
    held |= which;
    if (which == 1) move_focus(0, a->value < 0 ? -1 : 1, 0);
    else move_focus(0, 0, a->value < 0 ? -1 : 1);
}

static void on_line(int kind, const char *text, bool error) {
    if (error) snprintf(errors[kind], sizeof errors[kind], "%s", text);
    if (kind == CHECK_JOB) {
        if (error || !strcmp(text, "CURRENT") || !strcmp(text, "SKIP")) return;
        if (!strncmp(text, "UPDATE v", 8) && strspn(text + 8, "0123456789.") == strlen(text + 8) && strlen(text) < 30)
            snprintf(offer, sizeof offer, "%s", text + 7);
        else snprintf(errors[kind], sizeof errors[kind], "Unexpected updater response");
        return;
    }
    if (kind == INSTALL_JOB) {
        if (!error) snprintf(next_path, sizeof next_path, "%s", text);
        return;
    }
    if (!error && !strcmp(text, "PLAYING")) {
        playing = true;
        SDL_HideWindow(window);
        return;
    }
    keep_log(text);
    say_status(text, false);
    const char *open = strrchr(text, '(');
    int done, total;
    progress_total = 0;
    if (open && sscanf(open, "(%d of %d)", &done, &total) == 2 && total > 0 && done <= total) { progress_done = done; progress_total = total; }
}

static void setup_ended(int code) {
    busy = false;
    result = code;
    if (!code) { quit = true; return; }
    if (playing) { playing = false; SDL_ShowWindow(window); SDL_RaiseWindow(window); }
    if (code == NEEDS_DISC && !choosing) {
        installed = false;
#ifdef GAME_EDITIONS
        choosing = true;
#else
        choose_disc(true);
#endif
    }
    snprintf(setup_label, sizeof setup_label, "%s", choosing ? "Set up and play" : "Try again");
    say_status(errors[SETUP_JOB][0] ? errors[SETUP_JOB] : code == NEEDS_DISC ? "Choose your files again to restore the local installation." :
               "Could not start the game. See the log for details.", true);
}

static void check_ended(int code) {
    checking = false;
    if (!code && offer[0]) {
        snprintf(check_status, sizeof check_status, "%s available", offer);
        if (shown == MAIN && !busy) show_offer();
    } else if (check_was_manual) {
        snprintf(check_status, sizeof check_status, "%s", code || errors[CHECK_JOB][0] ? "Update check failed. You can still play." : "You have the current release.");
    }
}

static void install_ended(int code) {
    installing = false;
    char expected[PATH + 256], folder[PATH], *error = errors[INSTALL_JOB];
    snprintf(folder, sizeof folder, "%s", base);
    if (strrchr(folder, '/')) *strrchr(folder, '/') = 0;
    snprintf(expected, sizeof expected, "%s/" GAME_NAME "-%s/" GAME_NAME, folder, offer);
    if (!code && (strcmp(expected, next_path) || access(next_path, X_OK))) {
        code = FAILED;
        snprintf(error, sizeof errors[0], "The updater did not return the expected launcher.");
    }
    if (code) {
        if (!error[0]) snprintf(error, sizeof errors[0], "The release server is unavailable.");
        snprintf(update_text, sizeof update_text, "Could not install this update. You can keep using your current version.\n\n%.900s", error);
        return;
    }
    save_settings();
    static options o;
    o = selected();
    argument_count = 0;
    add(next_path);
    if (choosing) add("--setup");
    else { add("--play"); add_player_options(&o); }
    for (int i = 0; i <= argument_count; i++) next_program[i] = arguments[i];
    quit = true;
}

static void close_window(void) {
    if (installing) snprintf(update_text, sizeof update_text, "Wait for installation to finish before closing.");
    else if (busy) { show(MAIN); say_status("Wait for setup to finish before closing.", false); }
    else quit = true;
}

static SDL_HitTestResult SDLCALL hit_test(SDL_Window *w, const SDL_Point *at, void *data) {
    (void)data;
    int width = WIDTH, height;
    SDL_GetWindowSize(w, &width, &height);
    float x = (float)at->x * WIDTH / (float)width, y = (float)at->y * WIDTH / (float)width;
    return y < BANNER && !(x >= 760 && y < 50) ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

static void mouse(float x, float y) {
    int width = WIDTH, height;
    SDL_GetWindowSize(window, &width, &height);
    ui.x = x * WIDTH / (float)width;
    ui.y = y * WIDTH / (float)width;
}

static void on_event(const SDL_Event *e) {
    if (e->type == our_event) {
        char *text = e->user.data1;
        int value = (int)(intptr_t)e->user.data2, kind = (int)e->user.windowID;
        if (e->user.code == LINE_EVENT) on_line(kind, text, value);
        else if (e->user.code == EXIT_EVENT) {
            if (kind == SETUP_JOB) setup_ended(value);
            else if (kind == CHECK_JOB) check_ended(value);
            else install_ended(value);
        } else if (!busy) {
#ifdef GAME_EDITIONS
            accept_file(kind, text);
#else
            if (value) say_status("No file chooser is installed. Drop your disc here, or paste its path.", true);
            else {
                if (!choosing) choose_disc(true);
                set_field(&disc, text);
                show(MAIN);
            }
#endif
        }
        SDL_free(text);
        return;
    }
    switch (e->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: close_window(); break;
    case SDL_EVENT_MOUSE_MOTION: mouse(e->motion.x, e->motion.y); break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: ui.x = ui.y = -1; break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        mouse(e->button.x, e->button.y);
        ui.marked = false;
        ui.held = -1;
        if (e->button.button == SDL_BUTTON_LEFT) input(PRESS);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        mouse(e->button.x, e->button.y);
        if (e->button.button == SDL_BUTTON_LEFT) input(RELEASE);
        ui.held = -1;
        break;
    case SDL_EVENT_MOUSE_WHEEL: if (shown == LOG) log_scroll += e->wheel.y * 3; break;
    case SDL_EVENT_KEY_DOWN: on_key(&e->key); break;
    case SDL_EVENT_TEXT_INPUT: ui.text = e->text.text; input(TYPE); break;
    case SDL_EVENT_DROP_FILE:
#ifdef GAME_EDITIONS
        if (!busy && e->drop.data && (shown == MAIN || shown == MEDIA)) drop_file(e->drop.data);
#else
        if (!busy && e->drop.data && (shown == MAIN)) { choose_disc(true); set_field(&disc, e->drop.data); }
#endif
        break;
    case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e->gdevice.which); break;
    case SDL_EVENT_GAMEPAD_REMOVED: SDL_CloseGamepad(SDL_GetGamepadFromID(e->gdevice.which)); break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: if (!playing) on_pad(e->gbutton.button); break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: if (!playing) on_stick(&e->gaxis); break;
    default: break;
    }
}

static void draw(void) {
    drawing = true;
    ui.pass = NOTHING;
    run_page();
    drawing = false;
}

static bool present(void) {
    SDL_Surface *target = SDL_GetWindowSurface(window);
    if (!target) return false;
    if (!canvas || canvas->w != target->w || canvas->h != target->h) {
        SDL_DestroySurface(canvas);
        canvas = SDL_CreateSurface(target->w, target->h, SDL_PIXELFORMAT_XRGB8888);
        scale = SDL_min((float)target->w / WIDTH, (float)target->h / HEIGHT);
        forget_glyphs();
    }
    if (!canvas) return false;
    draw();
    if (ui.typing != SDL_TextInputActive(window)) (ui.typing ? SDL_StartTextInput : SDL_StopTextInput)(window);
    return SDL_BlitSurface(canvas, NULL, target, NULL) && SDL_UpdateWindowSurface(window);
}

static bool load_art(void) {
    banner = SDL_LoadPNG_IO(SDL_IOFromConstMem(banner_png, sizeof banner_png), true);
    return stbtt_InitFont(&fonts[0], regular_ttf, 0) && stbtt_InitFont(&fonts[1], bold_ttf, 0) && banner;
}

static bool open_window(void) {
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    float size = SDL_GetDisplayContentScale(display);
    if (!(size > 0)) size = 1;
    SDL_Rect area;
    if (SDL_GetDisplayUsableBounds(display, &area) && area.w > 0 && area.h > 0)
        size = SDL_min(size, SDL_min((float)area.w / WIDTH, (float)area.h / HEIGHT));
    window = SDL_CreateWindow(GAME_NAME, (int)lroundf(WIDTH * size), (int)lroundf(HEIGHT * size),
                              SDL_WINDOW_BORDERLESS | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) return false;
    SDL_SetWindowHitTest(window, hit_test, NULL);
    SDL_Surface *icon = SDL_LoadPNG_IO(SDL_IOFromConstMem(icon_png, sizeof icon_png), true);
    if (icon) SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
    return true;
}

static void prepare_pages(options *o) {
    if (!previewing) {
        installed = exists(in(home, "game/ready.json"));
        load_settings(o);
    }
    mode = SDL_max(0, mode_number(o->mode));
    wasd = o->layout && !strcmp(o->layout, "wasd");
    set_field(&address, destinations[0]);
    set_field(&room_code, "1999");
    set_field(&delay, "2");
    if (o->disc) set_field(&disc, o->disc);
#ifdef GAME_EDITIONS
    prepare_edition(o);
#else
    choose_disc(o->setup || !installed || o->disc);
#endif
}

/* Draw a page into a PNG, for the guide and for checks without a screen. */
static int preview(options *o) {
    previewing = true;
    snprintf(home, sizeof home, "%s/.local/share/" GAME_NAME "/us", getenv("HOME") ? getenv("HOME") : "");
    installed = strcmp(o->state, "setup") && strcmp(o->state, "working");
    prepare_pages(o);
    ui.focus = -1;
    ui.x = ui.y = -1;
    if (!strcmp(o->state, "online")) { set_role(2); set_field(&address, "relay.example:7847"); show(NETWORK); }
    else if (!strcmp(o->state, "controls")) show(CONTROLS);
    else if (!strcmp(o->state, "log")) { keep_log("Checking the disc and local installation\u2026"); show(LOG); }
    else if (!strcmp(o->state, "update")) { snprintf(offer, sizeof offer, "v9.9.9"); show_offer(); }
    else if (!strcmp(o->state, "working")) { on_line(SETUP_JOB, "Compiling player (42 of 75)...", false); busy = true; snprintf(setup_label, sizeof setup_label, "Setting up\u2026"); }
#ifdef GAME_EDITIONS
    else if (game_edition(o->state)) { installed = false; select_edition(game_edition(o->state) - 1); open_media(); }
#endif
    else if (strcmp(o->state, "setup") && strcmp(o->state, "ready")) { fprintf(stderr, "Invalid preview state.\n"); return USAGE; }
    scale = o->scale;
    canvas = SDL_CreateSurface((int)lroundf(WIDTH * scale), (int)lroundf(HEIGHT * scale), SDL_PIXELFORMAT_XRGB8888);
    if (!canvas || !load_art()) { fprintf(stderr, "%s\n", SDL_GetError()); return FAILED; }
    draw();
    if (SDL_SavePNG(canvas, o->preview)) return 0;
    fprintf(stderr, "%s\n", SDL_GetError());
    return FAILED;
}

static int run_window(options *o) {
    SDL_SetAppMetadata(GAME_NAME, NULL, "io.github.CodaLilitari." GAME_NAME);
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    if (!SDL_Init(SDL_INIT_VIDEO) || !load_art() || !open_window()) {
        fprintf(stderr, "Could not open a window: %s\nRun ./" GAME_NAME " --help for commands that work without one.\n", SDL_GetError());
        return FAILED;
    }
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    our_event = SDL_RegisterEvents(1);
    ui.x = ui.y = -1;
    prepare_pages(o);
#ifdef GAME_EDITIONS
    if (o->disc || o->archive || o->variant) begin_play();
#else
    if (o->disc) begin_play();
#endif
    else if (!o->setup) check_updates(false);
    while (!quit) {
        SDL_Event e;
        if (!playing && !present()) { fprintf(stderr, "Could not draw the window: %s\n", SDL_GetError()); if (!busy) return FAILED; }
        bool moving = busy && !playing && !progress_total && shown == MAIN;       /* the bar without an end */
        bool got = moving ? SDL_WaitEventTimeout(&e, 60) : SDL_WaitEvent(&e);
        if (got) do on_event(&e); while (!quit && SDL_PollEvent(&e));
    }
    SDL_Quit();
    return result;
}

static void help(void) {
#ifdef GAME_EDITIONS
    puts(GAME_EDITION_HELP);
#endif
    puts(GAME_NAME " [--setup] [--disc PATH] [--mode solo|two|mixed] [--kb-layout classic|wasd]\n"
         "  --setup-only --disc PATH     Prepare without playing\n"
         "  --check-updates              Check for a release without installing\n"
         "  --verify-reference           Check against the reference movie\n"
         "  --smoke-test                 Verify the local player\n"
         "  --play                       Start directly using the selected options\n"
         "  --input-delay FRAMES         Set host delay from 1 to 30 frames\n"
         "  --host PORT | --join HOST[:PORT] | --relay HOST[:PORT] --room CODE [--relay-host]");
}

int main(int argc, char **argv) {
    options o;
    const char *wrong = parse(argc, argv, &o);
    if (wrong) { fprintf(stderr, "%s\n", wrong); return USAGE; }
    if (o.help) { help(); return 0; }
    if (o.preview) return preview(&o);
    bool quiet = o.check || o.smoke || o.verify || o.prepare || o.play;
    static char full[PATH];
    if (o.disc && realpath(o.disc, full)) o.disc = full;
#ifdef GAME_EDITIONS
    static char archive_path[PATH], variant_path[PATH];
    if (o.archive && realpath(o.archive, archive_path)) o.archive = archive_path;
    if (o.variant && realpath(o.variant, variant_path)) o.variant = variant_path;
#endif
    wrong = find_places();
    if (!wrong && !lock_game()) wrong = GAME_NAME " is already running.";
    if (wrong) {
        fprintf(stderr, "%s\n", wrong);
        if (!quiet) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, GAME_NAME, wrong, NULL);
        return FAILED;
    }
    if (quiet) {
        job j = {.line = print_line, .log = o.check ? NULL : open_log()};
        if (o.check) { python("psxupdate.py"); add("--check-now"); }
        else setup_arguments(&o);
        int code = launch(&j) ? finish_job(&j) : FAILED;
        if (code == NEEDS_DISC) fprintf(stderr, "Set the game up first. See ./" GAME_NAME " --help\n");
        return code;
    }
    int code = run_window(&o);
    if (next_program[0]) {            /* the new release uses the same lock and local files */
        close(lock_file);
        execv(next_program[0], (char *const *)next_program);
        fprintf(stderr, "Could not start %s: %s\n", next_program[0], strerror(errno));
        return FAILED;
    }
    return code;
}
