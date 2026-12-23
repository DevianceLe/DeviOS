/* ps2.c -- the 8042 PS/2 keyboard and mouse, as an input.h producer. The 8042 shares one data port (0x60)
 * between keyboard and mouse. Status bit 5 (0x20, "auxiliary output buffer full") says which device produced
 * the waiting byte: set = mouse, clear = keyboard. KEYBOARD: scan code set 1 (the 8042 translates set 2 by
 * default). Make codes < 0x80, breaks are make | 0x80, 0xE0 prefixes an extended key, E1 1D 45 E1 9D C5 is
 * Pause, and Print Screen comes as E0 2A E0 37 (the E0 2A / E0 AA "fake shifts" are dropped). Codes become
 * USB HID usages (input.h); the keyboard's own typematic repeats are filtered by input.c, which repeats
 * every source itself. MOUSE: the IntelliMouse handshake (sample rates 200, 100, 80 -> ID 3: wheel; then
 * 200, 200, 80 -> ID 4: wheel and buttons 4/5) gives 4-byte packets. Byte 0 always has bit 3 set (resync),
 * bits 0-2 the buttons, 4/5 the X/Y signs, 6/7 overflow. LEGACY (round 2): ps2_init/ps2_poll/ps2_idle and
 * mouse_x/y/left stay for the base desktop.c loop. */
#include "ps2.h"
#include "io.h"
#include "vga.h"
#include "input.h"
#include "klib.h"
#include "task.h"
#include "debug.h"

int mouse_x = 400, mouse_y = 300;
int mouse_left = 0;

static int ps2_up, has_mouse, has_kbd, mouse_id;

static int in_empty(void)
{
    int t = 100000;
    while (--t && (inb(0x64) & 0x02)) { }
    return !(inb(0x64) & 0x02);
}
static int read_byte(int *out)
{
    int t = 200000;
    while (--t) if (inb(0x64) & 0x01) { *out = inb(0x60); return 1; }
    return 0;
}
/* a byte to the MOUSE (0xD4 prefix), wait for its ACK (0xFA) */
static int mouse_cmd(uint8_t cmd)
{
    if (!in_empty()) return 0;
    outb(0x64, 0xD4);
    if (!in_empty()) return 0;
    outb(0x60, cmd);
    int r;
    return read_byte(&r) && r == 0xFA;
}
static int kbd_cmd(uint8_t cmd)
{
    if (!in_empty()) return 0;
    outb(0x60, cmd);
    int r;
    for (int i = 0; i < 4; i++) {
        if (!read_byte(&r)) return 0;
        if (r == 0xFA) return 1;
        if (r == 0xFE) return 0;
    }
    return 0;
}
static int mouse_rate(int r) { return mouse_cmd(0xF3) && mouse_cmd((uint8_t)r); }
static int mouse_get_id(void)
{
    int id = 0;
    if (!mouse_cmd(0xF2)) return -1;
    if (!read_byte(&id)) return -1;
    return id;
}

/* Bring the controller, the keyboard and the mouse up once (input_init). */
void ps2_bringup(void)
{
    if (ps2_up) return;
    ps2_up = 1;
    input_set_bounds(vga_w, vga_h);
    input_set_pointer(vga_w / 2, vga_h / 2);
    mouse_x = vga_w / 2;
    mouse_y = vga_h / 2;
    for (int n = 0; n < 32 && (inb(0x64) & 0x01); n++) inb(0x60);   /* flush */
    if (in_empty()) outb(0x64, 0xA8);      /* enable the aux port */
    mouse_cmd(0xFF);                       /* reset: ACK, then 0xAA 0x00 */
    { int b; read_byte(&b); read_byte(&b); }
    mouse_cmd(0xF6);                       /* defaults */
    mouse_id = 0;
    if (mouse_rate(200) && mouse_rate(100) && mouse_rate(80) && mouse_get_id() == 3) {
        mouse_id = 3;
        if (mouse_rate(200) && mouse_rate(200) && mouse_rate(80) && mouse_get_id() == 4) mouse_id = 4;
    }
    mouse_rate(100);
    has_mouse = mouse_cmd(0xF4);           /* enable reporting */
    if (in_empty()) outb(0x64, 0xAE);      /* keyboard port on */
    has_kbd = kbd_cmd(0xF4);               /* enable scanning: ACK = there is a keyboard */
    for (int n = 0; n < 32 && (inb(0x64) & 0x01); n++) inb(0x60);
    if (in_empty()) {                      /* IRQ1 + IRQ12 on, both clocks on, translation kept */
        outb(0x64, 0x20);
        int cfg;
        if (read_byte(&cfg)) {
            cfg = (cfg | 0x03) & ~0x30;
            if (in_empty()) outb(0x64, 0x60);
            if (in_empty()) outb(0x60, (uint8_t)cfg);
        }
    }
    klog(KLOG_INFO, has_kbd ? "input: ps2 keyboard" : "input: ps2 keyboard none");
    if (has_mouse)
        klog(KLOG_INFO, "input: ps2 mouse id %d (%s)", mouse_id,
             mouse_id == 4 ? "wheel, 5 buttons" : mouse_id == 3 ? "wheel" : "3 buttons");
    else
        klog(KLOG_INFO, "input: ps2 mouse none");
}

int ps2_init(void)
{
    ps2_bringup();
    return has_mouse;
}

/* ---------------------------------------------------------- scan codes */
static const uint8_t set1[0x59] = {
    0, KEY_ESC, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_MINUS, KEY_EQUAL,
    KEY_BACKSPACE, KEY_TAB,
    KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P, KEY_LEFTBRACE, KEY_RIGHTBRACE,
    KEY_ENTER, KEY_LEFTCTRL, KEY_A, KEY_S,
    KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L, KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE,
    KEY_LEFTSHIFT, KEY_BACKSLASH, KEY_Z, KEY_X, KEY_C, KEY_V,
    KEY_B, KEY_N, KEY_M, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_RIGHTSHIFT, KEY_KPASTERISK,
    KEY_LEFTALT, KEY_SPACE, KEY_CAPSLOCK, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5,
    KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_NUMLOCK, KEY_SCROLLLOCK, KEY_KP7,
    KEY_KP8, KEY_KP9, KEY_KPMINUS, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KPPLUS, KEY_KP1,
    KEY_KP2, KEY_KP3, KEY_KP0, KEY_KPDOT, 0, 0, KEY_102ND, KEY_F11, KEY_F12,
};
static uint16_t ext_code(uint8_t m)
{
    switch (m) {
    case 0x1C: return KEY_KPENTER;   case 0x1D: return KEY_RIGHTCTRL;
    case 0x35: return KEY_KPSLASH;   case 0x37: return KEY_SYSRQ;
    case 0x38: return KEY_RIGHTALT;  case 0x46: return KEY_PAUSE;      /* Ctrl+Break */
    case 0x47: return KEY_HOME;      case 0x48: return KEY_UP;
    case 0x49: return KEY_PAGEUP;    case 0x4B: return KEY_LEFT;
    case 0x4D: return KEY_RIGHT;     case 0x4F: return KEY_END;
    case 0x50: return KEY_DOWN;      case 0x51: return KEY_PAGEDOWN;
    case 0x52: return KEY_INSERT;    case 0x53: return KEY_DELETE;
    case 0x5B: return KEY_LEFTMETA;  case 0x5C: return KEY_RIGHTMETA;
    case 0x5D: return KEY_COMPOSE;   case 0x5E: return KEY_POWER;
    case 0x20: return KEY_MUTE;      case 0x2E: return KEY_VOLUMEDOWN;
    case 0x30: return KEY_VOLUMEUP;  case 0x22: return KEY_PLAYPAUSE;
    case 0x19: return KEY_NEXTSONG;  case 0x10: return KEY_PREVSONG;
    }
    return 0;
}

static int kb_ext, kb_e1;
static void kbd_byte(uint8_t b)
{
    if (b == 0xE0) { kb_ext = 1; return; }
    if (b == 0xE1) { kb_e1 = 1; return; }
    if (kb_e1) {                           /* E1 1D 45 E1 9D C5 */
        if (kb_e1 == 1 && (b & 0x7F) == 0x1D) { kb_e1 = 2; return; }
        if (kb_e1 == 2 && (b & 0x7F) == 0x45) {
            kb_e1 = 0;
            if (!(b & 0x80)) { input_push_key(KEY_PAUSE, 1, INPUT_SRC_PS2); input_push_key(KEY_PAUSE, 0, INPUT_SRC_PS2); }
            return;
        }
        kb_e1 = 0;
        return;
    }
    int ext = kb_ext, down = !(b & 0x80);
    uint8_t m = b & 0x7F;
    kb_ext = 0;
    uint16_t code;
    if (ext) {
        if (m == 0x2A || m == 0x36) return;            /* fake shifts around Print Screen etc. */
        code = ext_code(m);
    } else {
        code = m < sizeof set1 ? set1[m] : 0;
    }
    if (code) input_push_key(code, down, INPUT_SRC_PS2);
    else if (down) klog(KLOG_DEBUG, "ps2: no key for scan code %s%02x", ext ? "e0 " : "", m);
}

static int mstate, mlen = 3;
static uint8_t mpkt[4];
static void mouse_byte(uint8_t b)
{
    if (mstate == 0 && !(b & 0x08)) return;          /* not a flag byte: resync */
    mpkt[mstate++] = b;
    if (mstate < mlen) return;
    mstate = 0;
    uint8_t f = mpkt[0];
    int dx = 0, dy = 0, wheel = 0;
    if (!(f & 0xC0)) {
        dx = mpkt[1] - ((f & 0x10) ? 256 : 0);
        dy = mpkt[2] - ((f & 0x20) ? 256 : 0);
    }
    uint8_t btn = f & 0x07;
    if (mlen == 4) {
        int z = mpkt[3] & 0x0F;
        if (mouse_id == 3) z = (int8_t)mpkt[3];
        else if (z & 0x08) z -= 16;
        wheel = -z;                         /* PS/2: negative z = wheel up */
        if (mouse_id == 4) btn |= (uint8_t)((mpkt[3] >> 1) & 0x18);
    }
    input_push_mouse_rel(dx, -dy, wheel, 0, btn, INPUT_SRC_PS2);
}

/* Drain the 8042 into the input queue (the kloop poller and ps2_poll). */
int ps2_drain(void *arg)
{
    (void)arg;
    mlen = mouse_id >= 3 ? 4 : 3;
    for (int n = 0; n < 64; n++) {
        uint8_t st = inb(0x64);
        if (!(st & 0x01)) break;
        uint8_t b = inb(0x60);
        if (st & 0x20) mouse_byte(b);
        else kbd_byte(b);
    }
    return 0;
}

/* ---------------------------------------------------------- legacy loop The base desktop.c calls ps2_poll()
 * once per loop iteration and wants a round-2 key code. without it, every key press is translated here. */
extern uint32_t apps_stub_loop_hook(void) __attribute__((weak));

static uint32_t legacy_code(const struct input_event *ev)
{
    if (ev->type != INPUT_KEY || !ev->key.down) return 0;
    switch (ev->key.code) {
    case KEY_ESC: return 1;
    case KEY_ENTER: case KEY_KPENTER: case KEY_SPACE: return 2;
    case KEY_UP: return 3;
    case KEY_DOWN: return 4;
    case KEY_LEFT: return 5;
    case KEY_RIGHT: return 6;
    case KEY_F1: return ev->key.repeat ? 0 : 7;
    }
    return 0;
}

uint32_t ps2_poll(void)
{
    ps2_drain(0);
    if (apps_stub_loop_hook) return apps_stub_loop_hook();
    struct input_event ev;
    while (input_next(&ev)) {
        uint32_t k = legacy_code(&ev);
        if (k) return k;
    }
    return 0;
}

uint32_t ps2_legacy_code(const struct input_event *ev) { return legacy_code(ev); }

/* Sleep until the next interrupt unless input or background work waits. */
void ps2_idle(void)
{
    __asm__ volatile ("cli");
    if (!(inb(0x64) & 0x01) && !input_pending() && !kloop_busy())
        __asm__ volatile ("sti\n\thlt\n\tcli");
}
