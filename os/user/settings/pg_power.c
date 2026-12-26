/* pg_power.c -- Power: the plans (/proc/powerplan, dv-power), the fan (/proc/sensors). */
#include "set.h"
enum { ID_PLAN = 1, ID_NOW, ID_FAN, ID_FANLVL, ID_FANNOW, ID_BUTTON, ID_SCREEN };
static const char *const pid[3] = { "saver", "balanced", "performance" };
static const char *const pname[3] = { "Power saver", "Balanced", "Performance" };
static const char *const fid[5] = { "auto", "quiet", "normal", "max", "manual" };
static const char *const fname[5] = { "Automatic (BIOS)", "Quiet", "Normal", "Full speed", "Manual" };
static const char *const lid[3] = { "off", "low", "high" };
static const char *const lname[3] = { "Off", "Low", "High" };
static int fmap[5], lmap[3];             /* the choice shown at i: which mode / level (what the sensors module offers) */

static int offered(const char *list, const char *w)   /* w is a word of list; no list (an older module): the four modes */
{
    if (!list) return strcmp(w, "manual") != 0;
    size_t n = strlen(w);
    for (const char *p = list; (p = strstr(p, w)); p += n)
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return 1;
    return 0;
}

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
        char ms[64], ls[32], w[4][12] = { "", "", "", "" };
        int hm = field(s, "@fanmodes", ms, sizeof ms), hl = field(s, "@fanlevels", ls, sizeof ls), sel = -1, lsel = -1, nf = 0, nl = 0;
        const char *names[5], *lnames[3];
        for (int i = 0, k = 0, j = 0; f[i] && k < 4; i++) {        /* "MODE NOW HOT MANUAL-LEVEL" */
            if (f[i] == ' ') { w[k][j] = 0; k++; j = 0; }
            else if (j < 11) { w[k][j++] = f[i]; w[k][j] = 0; }
        }
        char da[12];
        int dv = field(s, "@fanauto", da, sizeof da) && !strcmp(da, "devios");   /* this BIOS has not had the fans since a level */
        for (int i = 0; i < 5; i++)
            if (offered(hm ? ms : 0, fid[i])) {
                if (!strcmp(w[0], fid[i])) sel = nf;
                fmap[nf] = i;
                names[nf++] = !i && dv ? "Automatic (DeviOS, until the next restart)" : fname[i];
            }
        f_head("Fan");
        f_choice(ID_FAN, 0, "Fan", "When the processor is too hot the fan runs at full speed, whatever is set.", names, nf, sel);
        if (!strcmp(w[0], "manual")) {
            for (int i = 0; i < 3; i++)
                if (offered(hl ? ls : "low high", lid[i])) { if (!strcmp(w[3], lid[i])) lsel = nl; lmap[nl] = i; lnames[nl++] = lname[i]; }
            f_choice(ID_FANLVL, 0, "Speed", "Off and Low go to Low from 60 \xC2\xB0" "C and to High from 70 \xC2\xB0" "C, each until 10 degrees lower.",
                     lnames, nl, lsel);
        }
        if (w[2][0] == '1') {
            char now[96];
            ksnprintf(now, sizeof now, "The processor's temperature overrides the choice: the fans run at %s.", w[1]);
            f_state(ID_FANNOW, "Now", now);
        }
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
    if (id == ID_FAN && v >= 0 && v < 5) { ksnprintf(b, sizeof b, "fan %s\n", fid[fmap[v]]); cmd_say("fan", wr("/proc/sensors", b)); }
    if (id == ID_FANLVL && v >= 0 && v < 3) { ksnprintf(b, sizeof b, "fanlvl %s\n", lid[lmap[v]]); cmd_say("fan speed", wr("/proc/sensors", b)); }
    if (id == ID_SCREEN) set_open("display:2");
}
const struct page pg_power = { "power", "Power", G_POWER, "power plan powerplan battery saver performance fan manual speed sleep button", build, event, 0 };
