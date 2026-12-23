/* input.h -- round-3 contract: ONE input event queue for the keyboard and
 * the pointer, whatever the device.
 *
 * Consumer:  the desktop loop  via input_next(), which routes events
 *            to windows (ui.h).  Global hotkeys use input_add_filter.
 *
 * KEY CODES are USB HID usage IDs (usage page 0x07), so a USB keyboard's
 * report maps 1:1 and ps2.c maps scan code set 1 (with E0 prefixes) onto
 * them.  The layout (US QWERTY by default) turns code + modifiers into the
 * typed character `ch`.  Autorepeat is generated here (repeat = 1) for every
 * producer, from input_set_repeat's delay and rate (default 500 ms, 30 Hz).
 *
 * POINTER: the queue keeps an absolute position clamped to the screen
 * (input_set_bounds); relative producers (PS/2, USB mouse) push deltas,
 * absolute producers (usb-tablet, the remote viewer) push positions.  Wheel:
 * +1 per detent away from the user (scroll up).
 *
 * Compatibility this round: ps2.h keeps exporting mouse_x, mouse_y and
 * mouse_left as mirrors of the pointer (old code reads them), and
 * input_push_legacy_key accepts the round-2 desktop key codes that the
 *
 * CPU 0 only (producers run in kloop pollers).  Never blocks. */
#ifndef INPUT_H
#define INPUT_H
#include <stdint.h>

#define INPUT_KEY    1
#define INPUT_MOUSE  2

#define INPUT_SRC_PS2     1
#define INPUT_SRC_USB     2
#define INPUT_SRC_REMOTE  3
#define INPUT_SRC_TEST    4

/* modifier bits (state after the event) */
#define MOD_LSHIFT  0x0001
#define MOD_RSHIFT  0x0002
#define MOD_LCTRL   0x0004
#define MOD_RCTRL   0x0008
#define MOD_LALT    0x0010
#define MOD_RALT    0x0020     /* AltGr on layouts that have one */
#define MOD_LGUI    0x0040
#define MOD_RGUI    0x0080
#define MOD_CAPS    0x0100     /* Caps Lock is on */
#define MOD_NUM     0x0200     /* Num Lock is on */
#define MOD_SHIFT   (MOD_LSHIFT | MOD_RSHIFT)
#define MOD_CTRL    (MOD_LCTRL | MOD_RCTRL)
#define MOD_ALT     (MOD_LALT | MOD_RALT)
#define MOD_GUI     (MOD_LGUI | MOD_RGUI)

/* mouse buttons */
#define INPUT_BTN_LEFT    0x01
#define INPUT_BTN_RIGHT   0x02
#define INPUT_BTN_MIDDLE  0x04

/* key codes: USB HID usage page 7 */
#define KEY_A 0x04
#define KEY_B 0x05
#define KEY_C 0x06
#define KEY_D 0x07
#define KEY_E 0x08
#define KEY_F 0x09
#define KEY_G 0x0A
#define KEY_H 0x0B
#define KEY_I 0x0C
#define KEY_J 0x0D
#define KEY_K 0x0E
#define KEY_L 0x0F
#define KEY_M 0x10
#define KEY_N 0x11
#define KEY_O 0x12
#define KEY_P 0x13
#define KEY_Q 0x14
#define KEY_R 0x15
#define KEY_S 0x16
#define KEY_T 0x17
#define KEY_U 0x18
#define KEY_V 0x19
#define KEY_W 0x1A
#define KEY_X 0x1B
#define KEY_Y 0x1C
#define KEY_Z 0x1D
#define KEY_1 0x1E
#define KEY_2 0x1F
#define KEY_3 0x20
#define KEY_4 0x21
#define KEY_5 0x22
#define KEY_6 0x23
#define KEY_7 0x24
#define KEY_8 0x25
#define KEY_9 0x26
#define KEY_0 0x27
#define KEY_ENTER       0x28
#define KEY_ESC         0x29
#define KEY_BACKSPACE   0x2A
#define KEY_TAB         0x2B
#define KEY_SPACE       0x2C
#define KEY_MINUS       0x2D
#define KEY_EQUAL       0x2E
#define KEY_LEFTBRACE   0x2F
#define KEY_RIGHTBRACE  0x30
#define KEY_BACKSLASH   0x31
#define KEY_NONUS_HASH  0x32
#define KEY_SEMICOLON   0x33
#define KEY_APOSTROPHE  0x34
#define KEY_GRAVE       0x35
#define KEY_COMMA       0x36
#define KEY_DOT         0x37
#define KEY_SLASH       0x38
#define KEY_CAPSLOCK    0x39
#define KEY_F1          0x3A
#define KEY_F2          0x3B
#define KEY_F3          0x3C
#define KEY_F4          0x3D
#define KEY_F5          0x3E
#define KEY_F6          0x3F
#define KEY_F7          0x40
#define KEY_F8          0x41
#define KEY_F9          0x42
#define KEY_F10         0x43
#define KEY_F11         0x44
#define KEY_F12         0x45
#define KEY_SYSRQ       0x46     /* Print Screen */
#define KEY_SCROLLLOCK  0x47
#define KEY_PAUSE       0x48
#define KEY_INSERT      0x49
#define KEY_HOME        0x4A
#define KEY_PAGEUP      0x4B
#define KEY_DELETE      0x4C
#define KEY_END         0x4D
#define KEY_PAGEDOWN    0x4E
#define KEY_RIGHT       0x4F
#define KEY_LEFT        0x50
#define KEY_DOWN        0x51
#define KEY_UP          0x52
#define KEY_NUMLOCK     0x53
#define KEY_KPSLASH     0x54
#define KEY_KPASTERISK  0x55
#define KEY_KPMINUS     0x56
#define KEY_KPPLUS      0x57
#define KEY_KPENTER     0x58
#define KEY_KP1         0x59
#define KEY_KP2         0x5A
#define KEY_KP3         0x5B
#define KEY_KP4         0x5C
#define KEY_KP5         0x5D
#define KEY_KP6         0x5E
#define KEY_KP7         0x5F
#define KEY_KP8         0x60
#define KEY_KP9         0x61
#define KEY_KP0         0x62
#define KEY_KPDOT       0x63
#define KEY_102ND       0x64     /* the extra key left of Z on ISO boards */
#define KEY_COMPOSE     0x65     /* Menu / Application */
#define KEY_POWER       0x66
#define KEY_MUTE        0x7F
#define KEY_VOLUMEUP    0x80
#define KEY_VOLUMEDOWN  0x81
#define KEY_LEFTCTRL    0xE0
#define KEY_LEFTSHIFT   0xE1
#define KEY_LEFTALT     0xE2
#define KEY_LEFTMETA    0xE3
#define KEY_RIGHTCTRL   0xE4
#define KEY_RIGHTSHIFT  0xE5
#define KEY_RIGHTALT    0xE6
#define KEY_RIGHTMETA   0xE7
/* outside HID page 7: laptop media keys (PS/2 E0 codes) */
#define KEY_PLAYPAUSE   0x100
#define KEY_NEXTSONG    0x101
#define KEY_PREVSONG    0x102
#define KEY_BRIGHTNESSDOWN 0x103
#define KEY_BRIGHTNESSUP   0x104
#define KEY_MAX         0x110

struct input_key {
    uint16_t code;      /* KEY_* */
    uint8_t  down;      /* 1 press (or autorepeat), 0 release */
    uint8_t  repeat;    /* 1 for an autorepeat press */
    uint16_t mods;      /* MOD_* state after this event */
    uint16_t pad;
    uint32_t ch;        /* the Unicode character this press types under the
                           layout with Shift/Caps/AltGr applied, IGNORING Ctrl
                           and (left) Alt: Ctrl+C gives ch = 'c'.  0 for keys
                           that type nothing (arrows, F-keys, modifiers) and
                           for releases.  Enter = '\n', Tab = '\t',
                           Backspace = 0x08, Esc = 0x1B, Delete = 0x7F. */
};

struct input_mouse {
    int32_t  x, y;      /* absolute pointer position after this event */
    int16_t  dx, dy;    /* movement in this event (0 for an absolute source's first event) */
    int8_t   wheel;     /* +1 per detent up (away from the user), -1 down */
    int8_t   hwheel;    /* +1 right */
    uint8_t  buttons;   /* INPUT_BTN_* held after this event */
    uint8_t  changed;   /* INPUT_BTN_* that changed in this event */
};

struct input_event {
    uint16_t type;      /* INPUT_KEY or INPUT_MOUSE */
    uint16_t source;    /* INPUT_SRC_* */
    uint32_t time_ms;   /* low 32 bits of clock_ms() when it was queued */
    union {
        struct input_key   key;
        struct input_mouse mouse;
    };
};

/* PS/2 bring-up and the input poller (kloop).  Logs "input: ps2 keyboard"
 * and "input: ps2 mouse" (or "...: none").  Called from kern_main. */
void input_init(void);

/* Consumer (the desktop): 1 and *ev filled, or 0 when the queue is empty.
 * The queue holds at least 256 events; when full, the oldest MOUSE motion
 * events are merged first, key events are never dropped silently (an
 * overflow logs "input: queue overflow"). */
int  input_next(struct input_event *ev);
int  input_pending(void);

/* Producers. */
void input_push_key(uint16_t code, int down, uint16_t source);
void input_push_mouse_rel(int dx, int dy, int wheel, int hwheel, uint8_t buttons, uint16_t source);
void input_push_mouse_abs(int x, int y, int wheel, uint8_t buttons, uint16_t source);
/* round-2 desktop codes (Esc=1 Enter=2 Up=3 Down=4 Left=5 Right=6 F1=7
 * Backspace=8 F2=9 Tab=10, 0x100|ASCII = that character): a press and a
 * release of the matching key, with Shift for characters that need it. */
void input_push_legacy_key(uint32_t code, uint16_t source);

/* State. */
uint16_t input_mods(void);
void     input_pointer(int *x, int *y, uint8_t *buttons);
void     input_set_pointer(int x, int y);          /* warp (no event) */
void     input_set_bounds(int w, int h);           /* the screen size */
void     input_set_repeat(uint32_t delay_ms, uint32_t rate_hz);
int      input_set_layout(const char *name);       /* "us" (default); 0 / -ENOENT */
int      input_key_name(uint16_t code, char *buf, int cap);   /* "Enter", "F12", "A" */

/* Global hotkeys: a filter sees every event before the queue; returning 1 swallows it. At most 8 filters. */
typedef int (*input_filter_fn)(const struct input_event *ev, void *arg);
int  input_add_filter(input_filter_fn fn, void *arg);
void input_remove_filter(input_filter_fn fn, void *arg);   /* a module's, before it goes */
/* a module's filter: run through its guard, dropped when it goes */
struct module;
int  input_add_filter_mod(input_filter_fn fn, void *arg, struct module *owner);

#endif /* INPUT_H */
