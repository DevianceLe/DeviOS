/* pg_power.c -- Power: the plans (/proc/powerplan, dv-power), the fan (/proc/sensors). */
#include "set.h"
enum { ID_PLAN = 1, ID_NOW, ID_FAN, ID_BUTTON, ID_SCREEN };
static const char *const pid[3] = { "saver", "balanced", "performance" };
static const char *const pname[3] = { "Power saver", "Balanced", "Performance" };
static const char *const fid[4] = { "auto", "quiet", "normal", "max" };
static const char *const fname[4] = { "By temperature", "Quiet", "Normal", "Full speed" };

static void build(void)
{
    char pl[24], k[32], v[256], f[64];
    char *t = rd("/proc/powerplan", 4096), *s = rd("/proc/sensors", 2048);
    f_head("Power plan");
    field(t, "plan", pl, sizeof pl);
    for (int i = 0; t && i < 3; i++) {
        ksnprintf(k, sizeof k, "desc.%s", pid[i]);
        field(t, k, v, sizeof v);
        int on = !strcmp(pl, pid[i]);
        f_item(ID_PLAN, i, 0, pname[i], v, on ? "In use" : 0, on ? 0 : "Use", 0, 0);
    }
    if (!t) f_state(ID_PLAN, "Plans", "The power add-on is not loaded.");
    if (field(t, "now", v, sizeof v) && v[0]) f_state(ID_NOW, "Now", v);
    if (field(s, "@fan", f, sizeof f)) {
        int sel = -1;
        for (int i = 0; i < 4; i++) if (!strncmp(f, fid[i], strlen(fid[i]))) sel = i;
        f_head("Fan");
        f_choice(ID_FAN, 0, "Fan", "When the processor is too hot the fan runs at full speed, whatever is set.", fname, 4, sel);
    }
    f_head("Screen and power button");
    f_button(ID_SCREEN, 0, "Dimming and switching off the screen", 0, "Display");
    f_state(ID_BUTTON, "Power button", "Shuts the computer down, after closing the programs");
    kmfree(t);
    kmfree(s);
}
static void event(int id, int arg, int v)
{
    char b[40];
    if (id == ID_PLAN) { ksnprintf(b, sizeof b, "power plan %s", pid[arg]); cmd_say(b, wr("/proc/powerplan", pid[arg])); }
    if (id == ID_FAN) { ksnprintf(b, sizeof b, "fan %s\n", fid[v]); cmd_say("fan", wr("/proc/sensors", b)); }
    if (id == ID_SCREEN) set_open("display:2");
}
const struct page pg_power = { "power", "Power", G_POWER, "power plan powerplan battery saver performance fan sleep button", build, event, 0 };
