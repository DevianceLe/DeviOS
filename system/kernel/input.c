/* input.c -- the one keyboard/pointer event queue (input.h). Producers (ps2.c, USB HID, the remote viewer)
 * push HID key codes and pointer motion; this file keeps the modifier and pointer state, applies the
 * keyboard layout (code + Shift/Caps/AltGr/NumLock -> the typed character), generates autorepeat for every
 * source from a kloop poller, runs the global filters and queues the events for the desktop. CPU 0 only;
 * never blocks. */
#include "input.h"
#include "klib.h"
#include "task.h"
#include "debug.h"
#include "clock.h"
#include "ps2.h"
#include "module.h"

#define IQ_SIZE 512
static struct input_event iq[IQ_SIZE];
static unsigned iq_head, iq_tail;      /* head = next to read */
static uint16_t in_mods = MOD_NUM;
static int in_x, in_y, in_w = 1920, in_h = 1080;
static uint8_t in_buttons;
static uint32_t rep_delay = 500, rep_rate = 30;
static uint16_t rep_code;              /* key being held (0 = none) */
static uint16_t rep_src;
static uint64_t rep_next;
static uint8_t key_down[KEY_MAX / 8 + 1];
#define MAX_FILTERS 8
static struct { input_filter_fn fn; void *arg; struct module *mod; } filters[MAX_FILTERS];
static int nfilters;

/* ----------------------------------------------------------- the layout
 * US QWERTY: [code] = unshifted, shifted (codes 0x04 .. 0x38) */
static const char us_plain[] =
    "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
static const char us_shift[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";

static uint32_t layout_char(uint16_t code, uint16_t mods)
{
    int shift = (mods & MOD_SHIFT) != 0;
    if (code >= KEY_A && code <= KEY_SLASH) {
        int i = code - KEY_A;
        if (code <= KEY_Z && (mods & MOD_CAPS)) shift = !shift;
        return (uint8_t)(shift ? us_shift[i] : us_plain[i]);
    }
    switch (code) {
    case KEY_DELETE:     return 0x7F;
    case KEY_KPSLASH:    return '/';
    case KEY_KPASTERISK: return '*';
    case KEY_KPMINUS:    return '-';
    case KEY_KPPLUS:     return '+';
    case KEY_KPENTER:    return '\n';
    case KEY_102ND:      return shift ? '|' : '\\';
    }
    if (code >= KEY_KP1 && code <= KEY_KPDOT && (mods & MOD_NUM) && !shift)
        return (uint32_t)"1234567890."[code - KEY_KP1];
    return 0;
}

static int is_modifier(uint16_t c) { return c >= KEY_LEFTCTRL && c <= KEY_RIGHTMETA; }

/* ----------------------------------------------------------- the queue */
static void queue(struct input_event *ev)
{
    ev->time_ms = (uint32_t)clock_ms();
    for (int i = 0; i < nfilters; i++) {
        input_filter_fn fn = filters[i].fn;
        if (!fn) continue;
        if (filters[i].mod ? (int)mod_call(filters[i].mod, (const void *)(uintptr_t)fn, (long)(uintptr_t)ev,
                                           (long)(uintptr_t)filters[i].arg, 0, 0) > 0
                           : fn(ev, filters[i].arg)) return;
    }
    if (iq_tail - iq_head >= IQ_SIZE) {
        /* full: merge the oldest pair of mouse motions, else drop the oldest */
        for (unsigned i = iq_head; i + 1 < iq_tail; i++) {
            struct input_event *a = &iq[i % IQ_SIZE], *b = &iq[(i + 1) % IQ_SIZE];
            if (a->type == INPUT_MOUSE && b->type == INPUT_MOUSE && !a->mouse.changed && !b->mouse.changed &&
                !a->mouse.wheel && !b->mouse.wheel) {
                b->mouse.dx = (int16_t)(b->mouse.dx + a->mouse.dx);
                b->mouse.dy = (int16_t)(b->mouse.dy + a->mouse.dy);
                for (unsigned j = i; j > iq_head; j--) iq[j % IQ_SIZE] = iq[(j - 1) % IQ_SIZE];
                iq_head++;
                break;
            }
        }
        if (iq_tail - iq_head >= IQ_SIZE) {
            klog(KLOG_WARN, "input: queue overflow");
            iq_head++;
        }
    }
    iq[iq_tail++ % IQ_SIZE] = *ev;
}

int input_next(struct input_event *ev)
{
    if (iq_head == iq_tail) return 0;
    *ev = iq[iq_head++ % IQ_SIZE];
    return 1;
}
int input_pending(void) { return (int)(iq_tail - iq_head); }

static uint16_t mod_bit(uint16_t code)
{
    switch (code) {
    case KEY_LEFTCTRL: return MOD_LCTRL;   case KEY_RIGHTCTRL: return MOD_RCTRL;
    case KEY_LEFTSHIFT: return MOD_LSHIFT; case KEY_RIGHTSHIFT: return MOD_RSHIFT;
    case KEY_LEFTALT: return MOD_LALT;     case KEY_RIGHTALT: return MOD_RALT;
    case KEY_LEFTMETA: return MOD_LGUI;    case KEY_RIGHTMETA: return MOD_RGUI;
    }
    return 0;
}

static void emit_key(uint16_t code, int down, int repeat, uint16_t src)
{
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = INPUT_KEY;
    ev.source = src;
    ev.key.code = code;
    ev.key.down = (uint8_t)down;
    ev.key.repeat = (uint8_t)repeat;
    ev.key.mods = in_mods;
    /* the character ignores Ctrl and left Alt; AltGr (right Alt) has no
     * extra characters on the US layout */
    ev.key.ch = down ? layout_char(code, in_mods) : 0;
    queue(&ev);
}

void input_push_key(uint16_t code, int down, uint16_t src)
{
    if (code >= KEY_MAX) return;
    int was = (key_down[code / 8] >> (code % 8)) & 1;
    if (down && was) return;               /* hardware typematic: we repeat ourselves */
    if (!down && !was) return;
    if (down) key_down[code / 8] |= (uint8_t)(1 << (code % 8));
    else key_down[code / 8] &= (uint8_t)~(1 << (code % 8));
    uint16_t mb = mod_bit(code);
    if (mb) { if (down) in_mods |= mb; else in_mods &= (uint16_t)~mb; }
    if (down && code == KEY_CAPSLOCK) in_mods ^= MOD_CAPS;
    if (down && code == KEY_NUMLOCK) in_mods ^= MOD_NUM;
    emit_key(code, down, 0, src);
    if (down && !is_modifier(code) && code != KEY_CAPSLOCK && code != KEY_NUMLOCK && code != KEY_SCROLLLOCK &&
        code != KEY_PAUSE && code != KEY_SYSRQ) {
        rep_code = code;
        rep_src = src;
        rep_next = clock_ms() + rep_delay;
    } else if (!down && code == rep_code) {
        rep_code = 0;
    }
}

static int8_t clamp8(int v) { return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v); }

static void emit_mouse(int dx, int dy, int wheel, int hwheel, uint8_t buttons, uint16_t src)
{
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = INPUT_MOUSE;
    ev.source = src;
    ev.mouse.x = in_x;
    ev.mouse.y = in_y;
    ev.mouse.dx = (int16_t)dx;
    ev.mouse.dy = (int16_t)dy;
    ev.mouse.wheel = clamp8(wheel);
    ev.mouse.hwheel = clamp8(hwheel);
    ev.mouse.changed = (uint8_t)(buttons ^ in_buttons);
    ev.mouse.buttons = buttons;
    in_buttons = buttons;
    mouse_x = in_x;
    mouse_y = in_y;
    mouse_left = buttons & INPUT_BTN_LEFT ? 1 : 0;
    queue(&ev);
}

void input_push_mouse_rel(int dx, int dy, int wheel, int hwheel, uint8_t buttons, uint16_t src)
{
    in_x = KCLAMP(in_x + dx, 0, in_w - 1);
    in_y = KCLAMP(in_y + dy, 0, in_h - 1);
    if (!dx && !dy && !wheel && !hwheel && buttons == in_buttons) return;
    emit_mouse(dx, dy, wheel, hwheel, buttons, src);   /* the device's own movement: games turn past the screen's edge */
}

void input_push_mouse_abs(int x, int y, int wheel, uint8_t buttons, uint16_t src)
{
    int ox = in_x, oy = in_y;
    in_x = KCLAMP(x, 0, in_w - 1);
    in_y = KCLAMP(y, 0, in_h - 1);
    if (in_x == ox && in_y == oy && !wheel && buttons == in_buttons) return;
    emit_mouse(in_x - ox, in_y - oy, wheel, 0, buttons, src);
}

/* the HID code and Shift for an ASCII character, on the US layout */
static int char_key(uint32_t c, uint16_t *code)
{
    for (int i = 0; i <= KEY_SLASH - KEY_A; i++) {
        if ((uint8_t)us_plain[i] == c) { *code = (uint16_t)(KEY_A + i); return 0; }
        if ((uint8_t)us_shift[i] == c) { *code = (uint16_t)(KEY_A + i); return 1; }
    }
    if (c == '\r') { *code = KEY_ENTER; return 0; }
    if (c == 0x7F) { *code = KEY_DELETE; return 0; }
    *code = 0;
    return 0;
}

void input_push_legacy_key(uint32_t code, uint16_t src)
{
    static const uint16_t map[] = { 0, KEY_ESC, KEY_ENTER, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
                                    KEY_F1, KEY_BACKSPACE, KEY_F2, KEY_TAB };
    uint16_t k = 0;
    int shift = 0;
    if (code < KARRAY_SIZE(map)) k = map[code];
    else if (code & 0x100) {
        uint32_t c = code & 0xFF;
        if (c >= 1 && c <= 26 && c != 8 && c != 9 && c != 10 && c != 13) {   /* Ctrl+letter */
            input_push_key(KEY_LEFTCTRL, 1, src);
            input_push_key((uint16_t)(KEY_A + c - 1), 1, src);
            input_push_key((uint16_t)(KEY_A + c - 1), 0, src);
            input_push_key(KEY_LEFTCTRL, 0, src);
            return;
        }
        shift = char_key(c, &k);
    }
    if (!k) return;
    int had = (in_mods & MOD_SHIFT) != 0;
    if (shift && !had) input_push_key(KEY_LEFTSHIFT, 1, src);
    input_push_key(k, 1, src);
    input_push_key(k, 0, src);
    if (shift && !had) input_push_key(KEY_LEFTSHIFT, 0, src);
}

uint16_t input_mods(void) { return in_mods; }
void input_pointer(int *x, int *y, uint8_t *b) { if (x) *x = in_x; if (y) *y = in_y; if (b) *b = in_buttons; }
void input_set_pointer(int x, int y)
{
    in_x = KCLAMP(x, 0, in_w - 1);
    in_y = KCLAMP(y, 0, in_h - 1);
    mouse_x = in_x;
    mouse_y = in_y;
}
void input_set_bounds(int w, int h)
{
    if (w > 0) in_w = w;
    if (h > 0) in_h = h;
    input_set_pointer(in_x, in_y);
}
void input_set_repeat(uint32_t delay_ms, uint32_t rate_hz)
{
    rep_delay = KCLAMP(delay_ms, 100u, 2000u);
    rep_rate = KCLAMP(rate_hz, 1u, 60u);
}
static char layout_name[8] = "us";
int input_set_layout(const char *name)
{
    if (strcmp(name, "us")) return -ENOENT;
    strlcpy(layout_name, name, sizeof layout_name);
    return 0;
}

static const char *const key_names[] = {
    [KEY_ENTER] = "Enter", [KEY_ESC] = "Esc", [KEY_BACKSPACE] = "Backspace", [KEY_TAB] = "Tab",
    [KEY_SPACE] = "Space", [KEY_CAPSLOCK] = "CapsLock", [KEY_SYSRQ] = "PrintScreen",
    [KEY_SCROLLLOCK] = "ScrollLock", [KEY_PAUSE] = "Pause", [KEY_INSERT] = "Insert", [KEY_HOME] = "Home",
    [KEY_PAGEUP] = "PageUp", [KEY_DELETE] = "Delete", [KEY_END] = "End", [KEY_PAGEDOWN] = "PageDown",
    [KEY_RIGHT] = "Right", [KEY_LEFT] = "Left", [KEY_DOWN] = "Down", [KEY_UP] = "Up",
    [KEY_NUMLOCK] = "NumLock", [KEY_KPENTER] = "KPEnter", [KEY_COMPOSE] = "Menu", [KEY_POWER] = "Power",
    [KEY_MUTE] = "Mute", [KEY_VOLUMEUP] = "VolumeUp", [KEY_VOLUMEDOWN] = "VolumeDown",
    [KEY_LEFTCTRL] = "LeftCtrl", [KEY_LEFTSHIFT] = "LeftShift", [KEY_LEFTALT] = "LeftAlt",
    [KEY_LEFTMETA] = "LeftMeta", [KEY_RIGHTCTRL] = "RightCtrl", [KEY_RIGHTSHIFT] = "RightShift",
    [KEY_RIGHTALT] = "RightAlt", [KEY_RIGHTMETA] = "RightMeta",
};
int input_key_name(uint16_t code, char *buf, int cap)
{
    if (code >= KEY_F1 && code <= KEY_F12) return ksnprintf(buf, (size_t)cap, "F%d", code - KEY_F1 + 1);
    if (code >= KEY_KP1 && code <= KEY_KP0) return ksnprintf(buf, (size_t)cap, "KP%d", (code - KEY_KP1 + 1) % 10);
    if (code < KARRAY_SIZE(key_names) && key_names[code]) return ksnprintf(buf, (size_t)cap, "%s", key_names[code]);
    if (code >= KEY_A && code <= KEY_SLASH) {
        uint32_t c = layout_char(code, 0);
        return ksnprintf(buf, (size_t)cap, "%c", (char)(c >= 'a' && c <= 'z' ? c - 32 : c));
    }
    if (code == KEY_PLAYPAUSE) return ksnprintf(buf, (size_t)cap, "PlayPause");
    return ksnprintf(buf, (size_t)cap, "0x%x", code);
}

int input_add_filter(input_filter_fn fn, void *arg) { return input_add_filter_mod(fn, arg, 0); }

/* a module's filter runs through its guard and goes with the module */
static void filter_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < nfilters; i++)
        if (filters[i].mod == m) { filters[i].fn = 0; filters[i].mod = 0; }
}

int input_add_filter_mod(input_filter_fn fn, void *arg, struct module *owner)
{
    static int hooked;
    if (owner && !hooked) hooked = mod_on_gone(filter_mod_gone) == 0;
    for (int i = 0; i < nfilters; i++)          /* a slot input_remove_filter emptied */
        if (!filters[i].fn) { filters[i].arg = arg; filters[i].mod = owner; filters[i].fn = fn; return 0; }
    if (nfilters >= MAX_FILTERS) return -ENOSPC;
    filters[nfilters].fn = fn;
    filters[nfilters].arg = arg;
    filters[nfilters].mod = owner;
    nfilters++;
    return 0;
}

/* a module's filter goes with the module (the slot stays, empty) */
void input_remove_filter(input_filter_fn fn, void *arg)
{
    for (int i = 0; i < nfilters; i++)
        if (filters[i].fn == fn && filters[i].arg == arg) { filters[i].fn = 0; filters[i].mod = 0; }
}

/* autorepeat, for every source */
static int input_poll(void *arg)
{
    (void)arg;
    if (rep_code) {
        uint64_t now = clock_ms();
        if (now >= rep_next) {
            emit_key(rep_code, 1, 1, rep_src);
            rep_next = now + 1000 / rep_rate;
        }
    }
    return 0;
}

void input_init(void)
{
    in_x = in_w / 2;
    in_y = in_h / 2;
    ps2_bringup();
    kloop_add("ps2", ps2_drain, 0);          /* the 8042 into the queue (the stub's loop did this) */
    kloop_add("input", input_poll, 0);
}
