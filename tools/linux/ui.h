/* What a launcher's window is made of: text, buttons, fields and the window itself, drawn in software, so that it
 * needs nothing from the graphics driver. launcher.c is the launcher of games for two players. A port can have one of
 * its own with this: define GAME_NAME and the GAME_ colours as launcher.c's launcher.h does, include this, and write
 * run_page(), which calls the widgets of the page on show. GAME_BUTTON, if defined, draws a button's face.
 * On Windows other programs can read the page and press its buttons: see ../windows/access.h.
 *
 * Copyright 2026 Andrei Kiralv. See LICENSE, LICENSE-ADDENDUM.md and NOTICE. C23, for #embed, and SDL3.
 */
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

static const unsigned char regular_ttf[] = {
#embed "Inter-Regular.ttf"
};
static const unsigned char bold_ttf[] = {
#embed "Inter-Bold.ttf"
};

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

/* What the page says: every text and widget, written down while it is drawn, for programs that ask (windows/access.h). */
enum { IS_TEXT, IS_BUTTON, IS_CHOICE, IS_CHECK, IS_FIELD };
typedef struct field field;
typedef struct element {
    int kind, widget;                 /* widget: its number on the page, or -1 for text */
    bool on, chosen;
    SDL_FRect at;
    field *field;
    char name[400];
} element;
static element elements[128];
static int element_count;

static element *record(int kind, const char *name, size_t length, float x, float y, float w, float h) {
    if (!drawing || !length || element_count == (int)SDL_arraysize(elements)) return NULL;
    element *e = &elements[element_count++];
    *e = (element){.kind = kind, .widget = -1, .at = {x, y, w, h}};
    for (size_t i = 0, n = 0; i < length && n < sizeof e->name - 1; i++)       /* without the spaces of the layout */
        if (name[i] != ' ' || (n && e->name[n - 1] != ' ')) e->name[n++] = name[i];
    return e;
}

static void write_text(const char *text, float x, float middle, float w, int size, int bold, uint32_t rgb) {
    size_t length = strlen(text);
    record(IS_TEXT, text, length, x, middle - (float)size, w > 0 ? w : measure(text, length, size, bold), 2 * (float)size);
    write_line(text, length, x, middle, w, size, bold, LEFT, rgb);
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
    element *all = record(IS_TEXT, text, strlen(text), x, middle - (float)size, w, 2 * (float)size);
    float first = middle;
    while (*text) {
        size_t length = line_length(text, w, size, 0);
        write_line(text, length, x, middle, 0, size, 0, LEFT, rgb);
        middle += spacing;
        text += length;
        if (*text == ' ' || *text == '\n') text++;
    }
    if (all) all->at.h += middle - first - spacing;
    return middle;
}

/* ---- widgets ------------------------------------------------------------------------------------------------ */
/* A page is one function, run once for each input and once to draw. Its widgets are numbered in order. */
enum { NOTHING, PRESS, RELEASE, ACTIVATE, KEY, TYPE };
enum { PRIMARY = 1, SELECTED = 2, DISABLED = 4, CHOICE = 8 };      /* CHOICE: one of several, of which one is SELECTED */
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
static const char *named;             /* what the next widget is called, if its label alone does not say it */

/* The widget that was drawn last. */
static void record_widget(int kind, const char *label, bool chosen, field *f) {
    int id = ui.count - 1;
    const char *name = named ? named : label;
    element *e = record(kind, name, strlen(name), ui.at[id].x, ui.at[id].y, ui.at[id].w, ui.at[id].h);
    named = NULL;
    if (!e) return;
    e->widget = id;
    e->on = ui.on[id];
    e->chosen = chosen;
    e->field = f;
}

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
    record_widget(flags & CHOICE ? IS_CHOICE : IS_BUTTON, label, selected, NULL);
    if (!drawing) return chosen;
    bool down = hot && ui.held == ui.count - 1;
    bool active = on && (selected || hot);
#ifdef GAME_BUTTON                     /* the port draws its own */
    GAME_BUTTON(x, y, w, h, primary && on, active, selected && on, hot, down);
#else
    uint32_t face = primary && on ? GAME_GOLD : selected ? mix(GAME_SURFACE, 0xffffff, .06f) : GAME_SURFACE;
    if (down) face = mix(face, 0, .12f);
    else if (hot) face = mix(face, 0xffffff, primary ? .25f : .07f);
    fill(x, y, w, h, face);
    outline(x, y, w, h, primary && on ? GAME_GOLD : active ? GAME_ACCENT : GAME_EDGE);
    if (selected && on) fill(x, y + h - 4, w, 4, GAME_ACCENT);
#endif
    if (focused && ui.marked) outline(x + 4, y + 4, w - 8, h - 8, primary ? GAME_FIELD : GAME_TEXT);
    write_line(label, strlen(label), x + 4, y + h / 2, w - 8, primary ? 18 : 14, 1, CENTER,
               !on ? GAME_SOFT : primary ? GAME_FIELD : active ? GAME_ACCENT : GAME_TEXT);
    return chosen;
}

static bool check_box(const char *label, float x, float y, float w, float h, bool checked, bool on) {
    bool hot, focused, chosen = widget(x, y, w, h, on, &hot, &focused);
    float side = h / 2, top = y + (h - side) / 2;
    record_widget(IS_CHECK, label, checked, NULL);
    outline(x, top, side, side, checked ? GAME_ACCENT : GAME_SOFT);
    if (checked) {
        stroke(x + side * .24f, top + side * .52f, x + side * .43f, top + side * .72f, 2, GAME_ACCENT);
        stroke(x + side * .43f, top + side * .72f, x + side * .78f, top + side * .28f, 2, GAME_ACCENT);
    }
    write_line(label, strlen(label), x + side + 10, y + h / 2, 0, 13, 0, LEFT, hot ? GAME_TEXT : GAME_SOFT);
    if (focused && ui.marked) outline(x + side + 5, y + 3, w - side - 5, h - 6, GAME_TEXT);
    return chosen;
}

struct field { char text[1024]; size_t caret; bool all; };      /* all: the whole text is selected */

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
    record_widget(IS_FIELD, hint, false, f);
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
        write_line(hint, strlen(hint), x + (focused ? 18 : 13), y + 23, room - 5, 15, 0, LEFT, mix(GAME_FIELD, GAME_SOFT, .75f));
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

/* ---- input and the window ----------------------------------------------------------------------------------- */
static void run_page(void);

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

/* Whether a press of a mouse button is the last one again. On X11 SDL hears of each twice, and tells them apart by the
 * number of the last request, which a redraw in between changes. It happens where the window manager looks at clicks
 * first, as Openbox does (seen with SDL 3.4.22). Nobody clicks twice in 20 milliseconds. */
static bool repeated(const SDL_MouseButtonEvent *press) {
    static Uint64 last;
    bool again = last && press->timestamp - last < SDL_MS_TO_NS(20);
    last = press->timestamp;
    return again;
}

/* A press by another program names a widget of the page as it was then. */
static int asked = -1;
static Uint32 page_mark, choice_mark, asked_on;     /* which widgets the page has, and which are chosen */

static void draw(void) {
    drawing = true;
    ui.pass = NOTHING;
    element_count = 0;
    run_page();
    drawing = false;
    page_mark = choice_mark = 0;
    for (const element *e = elements; e < elements + element_count; e++) {
        if (e->widget < 0) continue;
        page_mark = SDL_crc32(page_mark, e->name, strlen(e->name) + 1) + e->on;
        choice_mark = SDL_crc32(choice_mark, &e->chosen, 1);
    }
}

#ifdef _WIN32
#include "../windows/access.h"
#endif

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
    if (asked >= 0) {
        int id = asked;
        asked = -1;
        if (asked_on == page_mark) {
            ui.focus = id;
            input(ACTIVATE);
            draw();
        }
    }
#ifdef _WIN32
    announce();
#endif
    if (ui.typing != SDL_TextInputActive(window)) (ui.typing ? SDL_StartTextInput : SDL_StopTextInput)(window);
    return SDL_BlitSurface(canvas, NULL, target, NULL) && SDL_UpdateWindowSurface(window);
}

static bool open_window(const void *icon_png, size_t icon_size) {
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");       /* a click that brings the window to the front counts */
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
#ifdef _WIN32
    watch_window();
#endif
    SDL_Surface *icon = SDL_LoadPNG_IO(SDL_IOFromConstMem(icon_png, icon_size), true);
    if (icon) SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
    return true;
}

static bool load_fonts(void) {
    return stbtt_InitFont(&fonts[0], regular_ttf, 0) && stbtt_InitFont(&fonts[1], bold_ttf, 0);
}
#pragma clang diagnostic pop
