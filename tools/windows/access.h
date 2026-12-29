/* What a launcher's page says, for other programs on Windows. A window that draws its own buttons is a blank surface to
 * a program that reads the screen aloud, or that presses buttons by their names. This answers them with the elements
 * that ui.h drew last, through Microsoft Active Accessibility, which UI Automation reads as well. A press from outside
 * waits for the launcher's own loop and then goes the way of the Enter key. ui.h includes this.
 *
 * Copyright 2026 Andrei Kiralv. See LICENSE, LICENSE-ADDENDUM.md and NOTICE.
 */
#define COBJMACROS
#include <oleacc.h>

static HWND surface;
static WNDPROC sdl_proc;
static IAccessible *standard;         /* Windows' own answers about the window, for all that is not about its elements */

static const element *element_of(VARIANT which) {
    return which.vt == VT_I4 && which.lVal > 0 && which.lVal <= element_count ? &elements[which.lVal - 1] : NULL;
}

static bool is_window(VARIANT which) { return which.vt == VT_I4 && which.lVal == CHILDID_SELF; }

static HRESULT answer_text(const char *text, BSTR *out) {
    int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    *out = length > 0 ? SysAllocStringLen(NULL, (UINT)length - 1) : NULL;
    if (!*out) return E_OUTOFMEMORY;
    MultiByteToWideChar(CP_UTF8, 0, text, -1, *out, length);
    return S_OK;
}

static HRESULT answer_number(LONG number, VARIANT *out) {
    *out = (VARIANT){.vt = VT_I4, .lVal = number};
    return S_OK;
}

/* Have the launcher's loop come round. */
static void wake(void) {
    SDL_Event e = {.window = {.type = SDL_EVENT_WINDOW_EXPOSED, .windowID = SDL_GetWindowID(window)}};
    SDL_PushEvent(&e);
}

static HRESULT STDMETHODCALLTYPE ask_interface(IAccessible *self, REFIID id, void **out) {
    bool known = IsEqualIID(id, &IID_IUnknown) || IsEqualIID(id, &IID_IDispatch) || IsEqualIID(id, &IID_IAccessible);
    *out = known ? self : NULL;
    return known ? S_OK : E_NOINTERFACE;
}

/* It is there as long as the program is. */
static ULONG STDMETHODCALLTYPE keep(IAccessible *self) { (void)self; return 2; }
static ULONG STDMETHODCALLTYPE let_go(IAccessible *self) { (void)self; return 1; }

static HRESULT STDMETHODCALLTYPE count_types(IAccessible *self, UINT *out) { (void)self; *out = 0; return S_OK; }

static HRESULT STDMETHODCALLTYPE get_type(IAccessible *self, UINT type, LCID language, ITypeInfo **out) {
    (void)self; (void)type; (void)language;
    *out = NULL;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE get_ids(IAccessible *self, REFIID id, LPOLESTR *names, UINT count, LCID language, DISPID *out) {
    (void)self; (void)id; (void)names; (void)count; (void)language; (void)out;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE invoke(IAccessible *self, DISPID member, REFIID id, LCID language, WORD flags, DISPPARAMS *given,
                                        VARIANT *out, EXCEPINFO *error, UINT *wrong) {
    (void)self; (void)member; (void)id; (void)language; (void)flags; (void)given; (void)out; (void)error; (void)wrong;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE get_parent(IAccessible *self, IDispatch **out) {
    (void)self;
    return IAccessible_get_accParent(standard, out);
}

static HRESULT STDMETHODCALLTYPE get_child_count(IAccessible *self, LONG *out) {
    (void)self;
    *out = element_count;
    return S_OK;
}

/* The elements have numbers and no objects of their own. */
static HRESULT STDMETHODCALLTYPE get_child(IAccessible *self, VARIANT which, IDispatch **out) {
    (void)self;
    *out = NULL;
    return element_of(which) ? S_FALSE : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE get_name(IAccessible *self, VARIANT which, BSTR *out) {
    (void)self;
    const element *e = element_of(which);
    *out = NULL;
    return e ? answer_text(e->name, out) : is_window(which) ? IAccessible_get_accName(standard, which, out) : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE get_value(IAccessible *self, VARIANT which, BSTR *out) {
    (void)self;
    const element *e = element_of(which);
    *out = NULL;
    return e && e->field ? answer_text(e->field->text, out) : DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE get_no_text(IAccessible *self, VARIANT which, BSTR *out) {
    (void)self; (void)which;
    *out = NULL;
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE get_no_topic(IAccessible *self, BSTR *file, VARIANT which, LONG *out) {
    (void)self; (void)which;
    *file = NULL;
    *out = 0;
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE get_role(IAccessible *self, VARIANT which, VARIANT *out) {
    static const LONG roles[] = {[IS_TEXT] = ROLE_SYSTEM_STATICTEXT, [IS_BUTTON] = ROLE_SYSTEM_PUSHBUTTON, [IS_CHOICE] = ROLE_SYSTEM_RADIOBUTTON,
                                 [IS_CHECK] = ROLE_SYSTEM_CHECKBUTTON, [IS_FIELD] = ROLE_SYSTEM_TEXT};
    (void)self;
    const element *e = element_of(which);
    out->vt = VT_EMPTY;
    return e ? answer_number(roles[e->kind], out) : is_window(which) ? IAccessible_get_accRole(standard, which, out) : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE get_state(IAccessible *self, VARIANT which, VARIANT *out) {
    (void)self;
    const element *e = element_of(which);
    out->vt = VT_EMPTY;
    if (!e) return is_window(which) ? IAccessible_get_accState(standard, which, out) : E_INVALIDARG;
    LONG state = e->widget < 0 ? STATE_SYSTEM_READONLY : e->on ? STATE_SYSTEM_FOCUSABLE : STATE_SYSTEM_UNAVAILABLE;
    if (e->chosen) state |= STATE_SYSTEM_CHECKED;
    if (e->on && e->widget >= 0 && e->widget == ui.focus && SDL_GetKeyboardFocus() == window) state |= STATE_SYSTEM_FOCUSED;
    return answer_number(state, out);
}

static HRESULT STDMETHODCALLTYPE get_focus(IAccessible *self, VARIANT *out) {
    (void)self;
    out->vt = VT_EMPTY;
    if (SDL_GetKeyboardFocus() != window) return S_FALSE;
    for (int i = 0; i < element_count; i++)
        if (elements[i].widget >= 0 && elements[i].widget == ui.focus) return answer_number(i + 1, out);
    return answer_number(CHILDID_SELF, out);
}

static HRESULT STDMETHODCALLTYPE get_selection(IAccessible *self, VARIANT *out) {
    (void)self;
    out->vt = VT_EMPTY;
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE get_action(IAccessible *self, VARIANT which, BSTR *out) {
    (void)self;
    const element *e = element_of(which);
    *out = NULL;
    if (!e || e->widget < 0 || e->kind == IS_FIELD) return DISP_E_MEMBERNOTFOUND;
    return answer_text(e->kind != IS_CHECK ? "Press" : e->chosen ? "Uncheck" : "Check", out);
}

static HRESULT STDMETHODCALLTYPE act(IAccessible *self, VARIANT which) {
    (void)self;
    const element *e = element_of(which);
    if (!e || e->widget < 0 || !e->on || !IsWindowVisible(surface)) return DISP_E_MEMBERNOTFOUND;
    asked = e->widget;
    asked_on = page_mark;
    wake();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE select_element(IAccessible *self, LONG how, VARIANT which) {
    const element *e = element_of(which);
    if (how & SELFLAG_TAKESELECTION) return act(self, which);
    if (!(how & SELFLAG_TAKEFOCUS)) return E_INVALIDARG;
    if (e && e->widget >= 0 && e->on) {
        ui.focus = e->widget;
        ui.marked = true;
        wake();
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE get_place(IAccessible *self, LONG *x, LONG *y, LONG *w, LONG *h, VARIANT which) {
    (void)self;
    const element *e = element_of(which);
    *x = *y = *w = *h = 0;
    if (!e) return is_window(which) ? IAccessible_accLocation(standard, x, y, w, h, which) : E_INVALIDARG;
    POINT corner = {0, 0};
    ClientToScreen(surface, &corner);
    *x = corner.x + px(e->at.x);
    *y = corner.y + px(e->at.y);
    *w = px(e->at.x + e->at.w) - px(e->at.x);
    *h = px(e->at.y + e->at.h) - px(e->at.y);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE navigate(IAccessible *self, LONG way, VARIANT from, VARIANT *out) {
    (void)self; (void)way; (void)from;
    out->vt = VT_EMPTY;
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE find_at(IAccessible *self, LONG x, LONG y, VARIANT *out) {
    (void)self;
    POINT at = {x, y};
    RECT inside;
    out->vt = VT_EMPTY;
    if (!GetClientRect(surface, &inside) || !ScreenToClient(surface, &at) || !PtInRect(&inside, at)) return S_FALSE;
    for (int i = element_count; i-- > 0;) {
        const SDL_FRect *r = &elements[i].at;
        if (at.x >= px(r->x) && at.y >= px(r->y) && at.x < px(r->x + r->w) && at.y < px(r->y + r->h)) return answer_number(i + 1, out);
    }
    return answer_number(CHILDID_SELF, out);
}

static HRESULT STDMETHODCALLTYPE set_name(IAccessible *self, VARIANT which, BSTR name) {
    (void)self; (void)which; (void)name;
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT STDMETHODCALLTYPE set_value(IAccessible *self, VARIANT which, BSTR value) {
    (void)self;
    const element *e = element_of(which);
    char text[sizeof(field)];
    if (!e || !e->field || !e->on) return DISP_E_MEMBERNOTFOUND;
    if (!WideCharToMultiByte(CP_UTF8, 0, value ? value : L"", -1, text, sizeof text, NULL, NULL)) return E_INVALIDARG;
    set_field(e->field, text);
    wake();
    return S_OK;
}

static IAccessibleVtbl answers = {
    ask_interface, keep, let_go, count_types, get_type, get_ids, invoke, get_parent, get_child_count, get_child, get_name, get_value,
    get_no_text, get_role, get_state, get_no_text, get_no_topic, get_no_text, get_focus, get_selection, get_action, select_element,
    get_place, navigate, find_at, act, set_name, set_value};
static IAccessible page_object = {&answers};

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_GETOBJECT && (LONG)l == OBJID_CLIENT) {
        if (standard || SUCCEEDED(CreateStdAccessibleObject(hwnd, OBJID_CLIENT, &IID_IAccessible, (void **)&standard)))
            return LresultFromObject(&IID_IAccessible, w, (IUnknown *)&page_object);
    }
    /* SDL puts a press where it last saw the mouse. When the mouse has only just come in, that can be where it was
     * before, and another button would take the press. The message says where it is. */
    if (message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK || message == WM_LBUTTONUP) CallWindowProcW(sdl_proc, hwnd, WM_MOUSEMOVE, w, l);
    return CallWindowProcW(sdl_proc, hwnd, message, w, l);
}

static void watch_window(void) {
    surface = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    if (surface) sdl_proc = (WNDPROC)SetWindowLongPtrW(surface, GWLP_WNDPROC, (LONG_PTR)window_proc);
}

/* Tell those who listen that the page is another one, or that something else has the focus. */
static void announce(void) {
    static Uint32 page, choices;
    static int focus = -1;
    int now = -1;
    for (int i = 0; i < element_count; i++) if (elements[i].widget >= 0 && elements[i].widget == ui.focus) now = i;
    if (page != page_mark) NotifyWinEvent(EVENT_OBJECT_REORDER, surface, OBJID_CLIENT, CHILDID_SELF);
    if (now >= 0 && SDL_GetKeyboardFocus() == window) {
        if (page != page_mark || focus != now) NotifyWinEvent(EVENT_OBJECT_FOCUS, surface, OBJID_CLIENT, now + 1);
        else if (choices != choice_mark) NotifyWinEvent(EVENT_OBJECT_STATECHANGE, surface, OBJID_CLIENT, now + 1);
    }
    page = page_mark;
    choices = choice_mark;
    focus = now;
}
