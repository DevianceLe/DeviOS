/* pg_input.c -- Mouse and keyboard: key repeat (/proc/devctl), the keyboard's light (/proc/sensors), main
 * button and scroll direction (/etc/devios/mouse.conf, dv-compositor looks at it). */
#include "set.h"
void devctl_repeat(uint32_t *delay_ms, uint32_t *rate_hz);
void input_set_repeat(uint32_t delay_ms, uint32_t rate_hz);
#define MCONF "/etc/devios/mouse.conf"

enum { ID_SWAP = 1, ID_REVERSE, ID_DELAY, ID_RATE, ID_LAYOUT, ID_LIGHT, ID_LIGHT_OFF };
static const char *const btn[] = { "Left", "Right" };
static const char *const lv[3][4] = { { "Off", "On" }, { "Off", "Low", "High" }, { "Off", "Low", "Medium", "High" } };
static const char *const tn[5] = { "10 seconds", "30 seconds", "1 minute", "5 minutes", "15 minutes" };
static const int tmo[5] = { 10, 30, 60, 300, 900 };

static void build(void)
{
    uint32_t d = 500, r = 25;
    char b[64];
    devctl_repeat(&d, &r);
    if (exists("/tmp/.dv-mouse-conf")) {         /* made by a dv-compositor that looks at mouse.conf */
    f_head("Mouse and touchpad");
    f_choice(ID_SWAP, 0, "Main button", "The button that selects and opens; the other one shows menus.", btn, 2, (int)conf_n(MCONF, "swap", 0) ? 1 : 0);
    f_switch(ID_REVERSE, 0, "The page follows the fingers", "Scrolling goes the other way round, as on a phone.", (int)conf_n(MCONF, "reverse", 0));
    }
    f_head("Keyboard");
    f_slider(ID_DELAY, 0, "A held key repeats after", 0, 150, 1000, (int)d, " ms");
    f_late();
    f_slider(ID_RATE, 0, "and then this often", 0, 2, 40, (int)r, " a second");
    f_late();
    if (dc_field("layout", b, sizeof b)) f_state(ID_LAYOUT, "Layout", !strcmp(b, "us") ? "English (US), the only one DeviOS has" : b);
    char *t = rd("/proc/sensors", 2048), *ut = 0, v[64];
    int source = 0;
    if (field(t, "@kbd", v, sizeof v)) source = 1;
    else {
        ut = rd("/proc/lights", 2048);
        if (ut && field(ut, "@usb_kbd", v, sizeof v)) source = 2;
    }
    if (source) {
        int n[4] = { 0, 1, 0, 0 };
        char *p = v;
        for (int i = 0; i < 4; i++) n[i] = (int)kstrtol(p, &p, 10);
        int mx = n[1] < 1 ? 1 : n[1] > 3 ? 3 : n[1], k = 0;
        for (int i = 1; i < 5; i++) if (n[2] >= tmo[i]) k = i;
        f_head("Keyboard light");
        f_choice(ID_LIGHT, 0, "Light", 0, lv[mx - 1], mx + 1, n[0] > mx ? mx : n[0]);
        if (source == 1 && n[3]) f_choice(ID_LIGHT_OFF, 0, "Goes off without typing after", 0, tn, 5, k);
    }
    kmfree(t);
    kmfree(ut);
}
static void event(int id, int arg, int v)
{
    uint32_t d = 500, r = 25;
    char b[40];
    (void)arg;
    switch (id) {
    case ID_SWAP: cmd_say("main mouse button", conf_set(MCONF, "swap", v ? "1" : "0")); break;
    case ID_REVERSE: cmd_say("scroll direction", conf_set(MCONF, "reverse", v ? "1" : "0")); break;
    case ID_DELAY: case ID_RATE:
        devctl_repeat(&d, &r);
        if (id == ID_DELAY) d = (uint32_t)v; else r = (uint32_t)v;
        input_set_repeat(d, r);
        klog(KLOG_INFO, "settings: repeat %u ms %u Hz", (unsigned)d, (unsigned)r);
        break;
    case ID_LIGHT: ksnprintf(b, sizeof b, "kbd %d\n", v); cmd_say("keyboard light", wr("/proc/cmd/lights", b)); break;
    case ID_LIGHT_OFF: ksnprintf(b, sizeof b, "kbdtimeout %d\n", tmo[v]); cmd_say("keyboard light time", wr("/proc/sensors", b)); break;
    }
}
const struct page pg_input = { "input", "Mouse and keyboard", G_INPUT, "mouse keyboard touchpad scroll scrolling button left handed key repeat layout light backlight", build, event, 0 };
