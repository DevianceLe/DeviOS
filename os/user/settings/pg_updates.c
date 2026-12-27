/* pg_updates.c -- Updates: how things stand, in the very words of Software (dv-software --say),
 * and how updates come: by themselves or not, a pause, the restart (update.conf).  What is new, the installation, going
 * back and the check of DeviOS's files are Software's window: one place does them. */
#include "set.h"
#include "../software/sw_words.h"
#include "buildnum.h"                   /* Build 289.1 */
#define UCONF "/etc/devios/update.conf"
#define UPDATE "/usr/bin/devios-update"
/* a display that is not there: an older Software (after "Go back") that does not know --say can't open its window then */
#define SAY "WAYLAND_DISPLAY=none exec /usr/bin/dv-software --say"
enum { ID_AUTO = 2, ID_RESTART, ID_TOP, ID_PAUSE, ID_FILES, ID_RUN, ID_HIST, ID_HARD, ID_APPS };    /* 2, 3 and 4: the search knows them (pg_ext.c) */
enum { J_LOOK, J_CONF };
static char said[4096];                                         /* what Software said last */
static uint64_t said_ms;
static int looking, asking, mute;                               /* mute: this Software knows no --say */

/* a line "key=value" of what Software said; 0: none */
static int say(const char *key, char *out, size_t cap)
{
    size_t l = strlen(key);
    out[0] = 0;
    for (const char *p = said; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (strncmp(p, key, l) || p[l] != '=') continue;
        const char *v = p + l + 1, *e = strchr(v, '\n');
        size_t n = e ? (size_t)(e - v) : strlen(v);
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        return n > 0;
    }
    return 0;
}
static int say_n(const char *key) { char b[24]; return say(key, b, sizeof b) ? (int)kstrtol(b, 0, 10) : 0; }
static void told(struct job *j)
{
    asking = 0;
    said_ms = clock_ms();
    if (j->rc || !j->out || strncmp(j->out, "state=", 6)) { if (!mute) klog(KLOG_WARN, "settings: updates: Software does not say how things stand (%d)", j->rc); mute = 1; said[0] = 0; return; }
    strlcpy(said, j->out, sizeof said);
}
static void ask_software(void)
{
    if (asking || mute) return;
    said_ms = clock_ms();
    asking = job_run(told, 0, "/bin/sh", "-c", SAY, 0, 0) == 0;
}
static void ended(struct job *j)
{
    if (j->arg == J_LOOK) { looking = 0; klog(KLOG_INFO, "settings: update check %d", j->rc); }
    ask_software();
}
static void look(void)
{
    static uint64_t last;                                       /* a key held down: one look, not one after the other */
    if (looking || (last && clock_ms() - last < 1500)) return;
    last = clock_ms();
    looking = job_run(ended, J_LOOK, UPDATE, "--check", 0, 0, 0) == 0;
}

static uint64_t hard_ms;                                        /* since when the button restarts or closes programs; 0: it does not */
static int hard(const char *does) { return !strcmp(does, "restart") || !strcmp(does, "finish"); }
static void build(void)
{
    char t[200], d[560], b[60], what[16], v[24], x[24];
    const char *debug_build_label(void);
    int here = exists("/etc/devios-release"), bar;
    if (clock_ms() - said_ms > (say("left", t, sizeof t) || say_n("checking") ? 1000 : 3000)) ask_software();
    ksnprintf(t, sizeof t, "DeviOS Build %s", build_num(x, sizeof x, say_n("number"), say_n("point")));     /* what is installed, as Software says it; the label is from this program's start */
    f_head(say_n("number") > 0 ? t : debug_build_label());
    if (looking) { strlcpy(t, W_LOOKING, sizeof t); strlcpy(d, W_LOOKING_TEXT, sizeof d); }
    else if (!say("title", t, sizeof t)) { strlcpy(t, "Software", sizeof t); strlcpy(d, mute ? "Shows what is new and installs it." : " ", sizeof d); }
    else say("text", d, sizeof d);
    if (!say("button", b, sizeof b)) strlcpy(b, mute ? W_LOOK : "Show", sizeof b);
    say("does", what, sizeof what);
    /* "Restart now" and "Close and finish" are a row of their own: neither what a click left on this place nor the search
     * ("Look for an update") puts the keyboard on them, so no key presses them by chance */
    int h = hard(what);
    if (h && !hard_ms) hard_ms = clock_ms();
    if (!h) hard_ms = 0;
    f_item(h ? ID_HARD : ID_TOP, 0, UI_ICON_INSTALLER, t, d, 0, !strcmp(what, "cancel") ? "Show" : b, 0, 0);
    f_busy(looking || (!strcmp(what, "look") && say_n("off")));
    if (!looking && say("left", t, sizeof t) && (bar = say_n("bar")) >= 0) { say("right", d, sizeof d); f_bar(t, d, bar); }
    if (!here) return;                                          /* from the network or a stick: said above, and nothing to choose */

    f_head(W_COMES);
    int on = !conf(UCONF, "auto", v, sizeof v) || (v[0] != '0' && strncmp(v, "off", 3));
    f_switch(ID_AUTO, 0, W_AUTO, on ? W_AUTO_ON : W_AUTO_OFF, on);
    if (conf_n(UCONF, "pause", 0) > clock_time()) {
        int until = say("paused", t, sizeof t);
        f_button(ID_PAUSE, 1, until ? t : "Paused", until ? W_PAUSED_TEXT : "Nothing is installed by itself", W_GOON);
    } else { f_item(ID_PAUSE, 0, 0, W_PAUSE, W_PAUSE_TEXT, 0, W_DAY, W_WEEK, 0); f_off(!on); }
    int by_itself = !(conf(UCONF, "restart", v, sizeof v) && !strncmp(v, "offer", 5));
    f_switch(ID_RESTART, 0, W_RESTART, by_itself ? W_RESTART_ON : W_RESTART_OFF, by_itself);
    int apps = !(conf(UCONF, "apps", v, sizeof v) && !strncmp(v, "wait", 4));      /* auto-update: on by default */
    f_switch(ID_APPS, 0, W_APPS, apps ? W_APPS_ON : W_APPS_OFF, apps);

    f_head(W_FILES);
    if (!say("check", t, sizeof t)) { strlcpy(t, W_FILES_NONE, sizeof t); strlcpy(d, W_FILES_TEXT, sizeof d); }
    else say("checktext", d, sizeof d);
    f_button(ID_FILES, 0, t, d, say_n("broken") ? W_REPAIR : W_CHECK);
    f_busy(say_n("checking"));

    f_head("Software");
    f_button(ID_RUN, 0, "Open Software", "What is new, the programs of this computer and what the catalog has", "Open");
    f_button(ID_HIST, 0, "History", "Every update of this computer, and the way back to an earlier build", "Open");
}
static void event(int id, int arg, int v)
{
    char b[16], a[24];
    switch (id) {
    case ID_TOP: case ID_HARD:
        say("does", b, sizeof b);
        if (mute || !strcmp(b, "look")) { look(); break; }
        if (hard(b) && (id != ID_HARD || clock_ms() - hard_ms < 500)) break;       /* it became this one under the finger */
        if (!strcmp(b, "goon")) { event(ID_PAUSE, 1, 0); break; }
        ksnprintf(a, sizeof a, "do-%s", b);
        ui_app_launch("update", !b[0] || !strcmp(b, "cancel") ? "updates" : a);
        break;
    case ID_AUTO:
        klog(KLOG_INFO, "settings: automatic updates %d", v);
        if (conf_set(UCONF, "auto", v ? "1" : "0") < 0) { ui_message_box(set_win, "Updates", W_NOT_SAVED, UI_ICON_ERROR, 0, 0, 0); break; }
        job_run(ended, J_CONF, UPDATE, "--auto", v ? "on" : "off", 0, 0);
        break;
    case ID_PAUSE:
        ksnprintf(a, sizeof a, "%lld", (long long)clock_time() + (v ? 7 : 1) * 86400);
        cmd_say(arg ? "updates go on" : v ? "updates wait a week" : "updates wait a day", conf_set(UCONF, "pause", arg ? 0 : a));
        job_run(ended, J_CONF, UPDATE, "--pause", arg ? "off" : v ? "week" : "day", 0, 0);
        break;
    case ID_RESTART: cmd_say(v ? "restart for an update: by itself" : "restart for an update: asks", conf_set(UCONF, "restart", v ? "auto" : "offer")); ask_software(); break;
    case ID_APPS: cmd_say(v ? "apps restart right away after an update" : "apps take an update when they next start", conf_set(UCONF, "apps", v ? "now" : "wait")); break;
    case ID_FILES: ui_app_launch("update", say_n("broken") ? "do-repair" : "do-check"); break;
    case ID_RUN: ui_app_launch("update", "updates"); break;
    case ID_HIST: ui_app_launch("update", "history"); break;
    }
}
static void enter(int on) { if (on) { mute = 0; ask_software(); } }
const struct page pg_updates = { "updates", "Updates", G_UPDATE, "update upgrade automatic restart apps programs pause wait check repair files history build version new go back rollback", build, event, enter };
