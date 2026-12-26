/* sw_pg_updates.c -- the Updates page of Software: how things stand in one line, one main button, what is new, what
 * changes, new programs, how updates come, and DeviOS's own files.
 *
 * say() puts the updater's status into words, once for this page and for Settings > Updates (`dv-software --say`), so
 * that the two never say different things.  The daemon looks for updates every few minutes: that is not shown, only a
 * look the user asked for; and a server that does not answer is no failure (sw_away).
 * Markers: "software: offer <build> parts <n> restart <0|1|2>", "software: waiting <n> (programs open <n>)",
 * "software: cancel", "software: finish closing <n> programs". */
#include "sw_page.h"
#include "sw_ui.h"
#include "sw_upd.h"
#include "sw_words.h"
#include "sw.h"
#include "sw_live.h"
#include "pkg.h"
#include "vfs.h"
#include "task.h"
#include "dvsys.h"
#include "update_progress.h"

enum { ID_TOP = 100, ID_PARTS, ID_PROGS, ID_AUTO, ID_PAUSE, ID_RESTART, ID_CHECK };
enum { A_NONE, A_LOOK, A_UPDATE, A_CANCEL, A_RESTART, A_LATER, A_NOTNOW, A_FINISH, A_GOON, A_BACK };
static const char *const act_name[] = { "", "look", "update", "cancel", "restart", "later", "notnow", "finish", "goon", "back" };
#define UCONF "/etc/devios/update.conf"

/* the top of the page, in words */
struct say {
    int pic, plain, off1, off2, bar, secs, of, act1, act2;
    char title[160], text[520], left[120], right[60];
    const char *b1, *b2;
};
static struct form *f;
static struct say top;
static struct sw_offer *offer;
static struct sw_hist *hist;                    /* the newest few */
static struct sw_wait waits[16];
static struct sw_openapp apps[16];
static struct sw_check check;
static char *news;                              /* the notes of the build in news_of, one a line */
static char news_of[32], now_what[160], now_parts[700], hold[160];
static int news_n, nhist, nwait, napps, unfold, on_show;
static char loaded[200];
static uint64_t load_ms, open_ms, hold_ms;
static int asked, opened, cancel_sent, pressed;     /* asked: a look the user wants to see; pressed: 1 + the state when Update now was */
static uint64_t asked_ms, pressed_ms, dl_t0, act_ms;    /* act_ms: since when the main button does act_was */
static int act_was, unchoose, counting;                 /* unchoose: a button that restarts or closes programs came: Enter must not press it unasked */
static int trial;                              /* the installed build is in its first minute, not confirmed: the next one waits for that */
static int dl_p0, calm = -1, open_busy;             /* calm: the state before a look, -1: not seen yet */

/* ------------------------------------------------------------ what is known */
static char going[32];                          /* History sent this computer back to this build; also seen in the stage */
static char missed[32], went[32];                /* missed: the way back to this build did not happen, because the server was away; went: the last one asked for */
static int missed_n, went_n;
static uint64_t pause_ms;                       /* the row of the pause changed its buttons */
static int going_n, going_fwd;                  /* its number; 1: forward again */
static uint64_t going_ms;
static int waits_for(char kind) { for (int i = 0; i < nwait; i++) if (waits[i].kind == kind) return 1; return 0; }
static int offer_ok(void) { return offer && offer->build[0] && !strcmp(offer->build, sw_st.latest); }
static int newer(void) { return sw_st.latest[0] && strcmp(sw_st.latest, sw_st.build) != 0; }
static const char *bname(char *out, size_t cap, const char *id) /* a build of the status by its number */
{
    const struct upd_status *s = &sw_st;
    int n = !strcmp(id, s->latest) ? s->latest_number : !strcmp(id, s->build) ? s->number : !strcmp(id, going) ? going_n : 0;
    for (int i = 0; i < nhist && !n; i++) n = !strcmp(id, hist[i].to) ? hist[i].to_n : !strcmp(id, hist[i].from) ? hist[i].from_n : 0;
    return sw_bname(out, cap, id, n);
}
static void going_seen(void)
{
    static const char *const how[] = { "Going back to build ", "Going forward again to build " };
    static int ran;                                             /* it was seen at work: when it ends, it is over */
    int run = sw_st.state == UPD_FETCHING || sw_st.state == UPD_APPLYING;
    int there = going[0] && !run && !strcmp(sw_st.build, going);        /* a small one is over before a look at it (250 ms) */
    for (int i = 0; run && i < 2; i++) {
        size_t l = strlen(how[i]);
        if (strncmp(sw_st.stage, how[i], l) || !strcmp(sw_st.stage + l, going)) continue;
        strlcpy(going, sw_st.stage + l, sizeof going);
        going_n = 0;
        going_fwd = i;
    }
    if (run) { going_ms = clock_ms(); ran = going[0] != 0; }
    else if (going[0] && (ran || there || clock_ms() - going_ms > 5000)) {
        going[0] = 0;
        if ((ran || there) && !going_fwd && sw_st.state == UPD_UPTODATE) sw_look();    /* it is back: what would Update now bring? */
        ran = 0;
    }
}
int sw_back_to(void)                            /* the number of the older build whose files are being put in place right now, 0: none */
{
    char n[48];
    if (!going[0] || going_fwd || sw_st.state != UPD_APPLYING) return 0;
    bname(n, sizeof n, going);
    return strncmp(n, "Build ", 6) ? 0 : build_parse(n + 6, 0);         /* "Build 289.1": 289 */
}
static int stands(void) { return sw_st.state == UPD_CHECKING || sw_st.state == UPD_IDLE ? calm : sw_st.state; }
static const char *news_build(void)             /* the build that the page tells the news of */
{
    int st = stands();
    if (st == UPD_RESTART) return sw_st.restart_build[0] ? sw_st.restart_build : sw_st.build;
    if (st == UPD_FAILED && !strcmp(sw_st.skip, sw_st.latest)) return sw_st.build;     /* that one is left out from now on */
    return newer() && st != UPD_UPTODATE ? sw_st.latest : sw_st.build;
}
static int known(void)                          /* the updater just started, or looks: what stands without it */
{
    return sw_st.restart || sw_st.core_pending || sw_st.restart_build[0] ? UPD_RESTART : newer() ? UPD_AVAILABLE : sw_st.checked ? UPD_UPTODATE : UPD_IDLE;
}
static void load(void)
{
    const struct upd_status *s = &sw_st;
    char k[200];
    uint64_t t = clock_ms();
    int run = s->state == UPD_FETCHING || s->state == UPD_APPLYING;
    going_seen();
    if (s->state != UPD_CHECKING && s->state != UPD_IDLE) calm = s->state;
    else if (calm < 0 || s->state == UPD_IDLE) calm = known();
    if (run && t - hold_ms >= 500) { hold_ms = t; sw_now_load(now_what, sizeof now_what, now_parts, sizeof now_parts); }
    if (!run) now_what[0] = now_parts[0] = 0;
    ksnprintf(k, sizeof k, "%d %s %s %s %u %lld", stands(), s->build, s->latest, s->restart_build, pkg_gen(), (long long)s->checked);
    if (!strcmp(k, loaded) && t - load_ms < 5000) return;
    int fresh = strcmp(k, loaded) != 0;
    strlcpy(loaded, k, sizeof loaded);
    load_ms = t;
    if (!hist) hist = kzalloc(6 * sizeof *hist);
    if (!offer) offer = kzalloc(sizeof *offer);
    nhist = hist ? sw_hist_load(hist, 6) : 0;
    if (nhist < 0) nhist = 0;
    if (offer && sw_offer_load(offer)) offer->build[0] = 0;
    if (fresh && offer_ok() && newer()) klog(KLOG_INFO, "software: offer %s parts %d restart %d", offer->build, offer->n, offer->restart);
    char b[32];
    int was = nwait;
    nwait = s->state == UPD_RESTART ? sw_wait_load(b, sizeof b, waits, 16) : 0;
    if (nwait && strcmp(b, s->build) && strcmp(b, s->restart_build)) nwait = 0;
    if (nwait != was) klog(KLOG_INFO, "software: waiting %d (programs open %d)", nwait, napps);
    trial = newer() && s->state != UPD_NETBOOT && upd_core_trial();
    strlcpy(news_of, news_build(), sizeof news_of);
    kmfree(news);
    news = sw_notes(news_of, &news_n);
}
/* the programs that are open: asking takes a moment, so a thread does it */
static struct sw_openapp got[16];
static int ngot;
static void open_done(void *a)
{
    (void)a;
    open_busy = 0;
    if (ngot != napps) klog(KLOG_INFO, "software: waiting %d (programs open %d)", nwait, ngot);
    napps = ngot;
    memcpy(apps, got, sizeof apps);
    form_refresh(f);
}
static void open_task(void *a) { (void)a; ngot = sw_open_apps(got, 16); ui_post(open_done, 0); }
static void open_names(char *out, size_t cap)
{
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < napps && k + 4 < cap; i++) {
        ksnprintf(out + k, cap - k, "%s%s", !i ? "" : i + 1 == napps ? " and " : ", ", apps[i].name);
        k = strlen(out);
    }
}

/* ------------------------------------------------------------ how things stand */
static void put(struct say *o, int pic, const char *title, const char *text)
{
    o->pic = pic;
    strlcpy(o->title, title, sizeof o->title);
    strlcpy(o->text, text, sizeof o->text);
}
static void main_button(struct say *o, int act, const char *t) { o->act1 = act; o->b1 = t; }
static void time_left(int permille, char *out, size_t cap)      /* from what was seen of it */
{
    uint64_t now = clock_ms();
    out[0] = 0;
    if (permille <= 0) { dl_t0 = 0; return; }
    if (!dl_t0 || permille < dl_p0) { dl_t0 = now; dl_p0 = permille; return; }
    uint64_t el = now - dl_t0;
    int dp = permille - dl_p0;
    if (el < 3000 || dp <= 0) return;
    uint64_t s = (uint64_t)(1000 - permille) * el / (uint64_t)dp / 1000;
    if (s < 10) strlcpy(out, "a few seconds left", cap);
    else if (s < 60) ksnprintf(out, cap, "about %d s left", (int)(s / 5 * 5 + 5));
    else if (s < 3600) ksnprintf(out, cap, "about %d min left", (int)((s + 30) / 60));
    else strlcpy(out, "more than an hour left", cap);
}
/* the updater's line without its verb, which stands above it; of a single file only the amount: "1 of 1 files (0 KB of 356 KB)" */
static const char *amounts(const char *t)
{
    static char b[64];
    if (!strncmp(t, "Downloading ", 12)) t += 12;
    else if (!strncmp(t, "Installing ", 11) && t[11] >= '0' && t[11] <= '9') t += 11;
    if (strncmp(t, "1 of 1 files", 12)) return t;
    strlcpy(b, t[12] == ' ' && t[13] == '(' ? t + 14 : "", sizeof b);
    char *e = strchr(b, ')');
    if (e) *e = 0;
    return b;
}
/* a repair fetches and writes as an update does, but it is none: it has no progress of an update, and no program's name */
static int repairing(void)
{
    struct upr_view pv;
    if (!check.running || now_what[0] || (sw_st.state != UPD_FETCHING && sw_st.state != UPD_APPLYING) || !strcmp(sw_st.stage, "Getting ready")) return 0;
    update_progress_view(&pv);
    return pv.stage < UPR_BEGIN || pv.stage > UPR_CORE;
}
static void say_run(struct say *o)                              /* a download or an installation */
{
    const struct upd_status *s = &sw_st;
    struct upr_view pv;
    char n[48], t[160];
    int get = s->state == UPD_FETCHING, unpack = !strncmp(s->stage, "Unpacking ", 10);
    update_progress_view(&pv);
    int live = pv.stage >= UPR_BEGIN && pv.stage <= UPR_CORE;
    o->bar = s->pct * 10;                                       /* of the whole run; the progress view begins again with each stage */
    if (repairing()) {                                          /* the card below says how it ends */
        put(o, PIC_WORK, "Repairing DeviOS's files", "What is damaged comes new from the update server. You can keep working.");
        const char *a = amounts(s->stage);
        if (*a >= '0' && *a <= '9') strlcpy(o->left, a, sizeof o->left);
        if (!s->pct) o->bar = -1;
        return;
    }
    if (now_what[0]) {
        const char *what = now_what[0] == '+' || now_what[0] == '-' || now_what[0] == '~' ? now_what + 1 : now_what;
        ksnprintf(t, sizeof t, "%s %s", now_what[0] == '-' ? "Removing" : get ? "Downloading" : now_what[0] == '~' ? "Updating" : "Installing", what);
        put(o, get ? PIC_DOWN : PIC_WORK, t, get ? "You can keep working." : "This takes a moment and can't be stopped. You can keep working.");
        strlcpy(o->left, amounts(s->stage), sizeof o->left);
    } else if (going[0]) {
        bname(n, sizeof n, going);
        ksnprintf(t, sizeof t, "Going %s to %s", going_fwd ? "forward again" : "back", strncmp(n, "Build ", 6) ? "another build" : n);
        put(o, going_fwd ? PIC_NEW : PIC_BACK, t, get ? "You can keep working. Nothing is changed until everything is here." : "Your files, settings and programs stay. This takes a moment and can't be stopped.");
        const char *a = amounts(live && pv.text[0] && !unpack && (get || pv.stage != UPR_DOWNLOAD) ? pv.text : s->stage);
        if (strncmp(a, "Going ", 6) && strcmp(a, "Installing the update")) strlcpy(o->left, a, sizeof o->left);
        else if (!live && !s->pct) o->bar = -1;
    } else if (!strcmp(s->stage, "Getting ready") || (live && pv.stage == UPR_BEGIN)) {
        ksnprintf(t, sizeof t, "Software compares this computer with %s.", bname(n, sizeof n, s->latest));
        put(o, PIC_LOOK, "Getting ready", t);
        o->bar = -1;
    } else {
        ksnprintf(t, sizeof t, "%s %s", get ? "Downloading" : "Installing", bname(n, sizeof n, s->latest));
        put(o, get ? PIC_DOWN : PIC_WORK, t, get ? "You can keep working. Nothing is changed until everything is here." :
            strstr(s->stage, "itself") ? "Software went first and is new already. Now the rest follows; this can't be stopped." :
            "This takes a moment and can't be stopped. You can keep working.");
        if (live && pv.text[0] && !unpack && (get || pv.stage != UPR_DOWNLOAD)) strlcpy(o->left, amounts(pv.text), sizeof o->left);     /* not the download's last words */
        else if (!strstr(s->stage, "itself")) strlcpy(o->left, amounts(s->stage), sizeof o->left);
    }
    if (get) {
        if (!unpack) time_left(live && pv.stage == UPR_DOWNLOAD ? pv.permille : now_what[0] ? s->pct * 10 : 0, o->right, sizeof o->right);
        main_button(o, A_CANCEL, cancel_sent ? "Stopping" : "Cancel");
        o->plain = 1;
        o->off1 = cancel_sent;
    }
}
static void say_restart(struct say *o)                          /* installed; something finishes later */
{
    const struct upd_status *s = &sw_st;
    char n[48], m[48], t[200], d[500], a[200];
    int left = sw_restart_in();
    bname(n, sizeof n, s->restart_build[0] ? s->restart_build : s->build);
    if (left > 0) {
        ksnprintf(d, sizeof d, "%s is installed, and nobody uses the computer. Move the mouse or press a key, and it waits.", n);
        put(o, PIC_COUNT, "DeviOS is about to restart", d);
        o->secs = left;
        o->of = left > 60 ? left : left > 30 ? 60 : 30;
        main_button(o, A_RESTART, "Restart now");
        o->b2 = "Not now"; o->act2 = A_NOTNOW;
        return;
    }
    if (s->restart == 2 && !s->core_pending) {      /* only the desktop program: no restart; it takes over when no window is open */
        ksnprintf(t, sizeof t, "%s is almost finished", n);
        open_names(a, sizeof a);
        if (napps) ksnprintf(d, sizeof d, "No restart is needed. The part that draws the screen is new: it takes over by itself when no window is open. Now open: %s.", a);
        else strlcpy(d, "No restart is needed. The part that draws the screen is new: it takes over by itself in a moment, or right now. The screen goes dark for that moment.", sizeof d);
        put(o, PIC_WAIT, t, d);
        main_button(o, A_FINISH, napps ? "Close and finish" : "Finish now");
        o->b2 = "Later"; o->act2 = A_LATER;
        return;
    }
    ksnprintf(t, sizeof t, "Restart to finish %s", n);
    if (!sw_restart_auto()) strlcpy(d, "Everything is installed. The new core starts when you restart; it waits until you do.", sizeof d);
    else if (hold[0]) ksnprintf(d, sizeof d, "%s DeviOS waits for that, and restarts by itself when nobody uses the computer.", hold);
    else strlcpy(d, "Everything is installed. DeviOS restarts by itself when nobody uses the computer, or now if you like.", sizeof d);
    int next = s->core_pending && newer() && strcmp(s->latest, s->restart_build);
    for (int i = 0; i < nwait && !next; i++)                    /* why the core could not change while the computer runs */
        if (waits[i].kind == 'c') { sw_live_wait_words(&waits[i], a, sizeof a); size_t l = strlen(d); ksnprintf(d + l, sizeof d - l, "%s", a); break; }
    if (next) {                                                 /* one new core at a time (update.c, core_first) */
        size_t l = strlen(d);
        ksnprintf(d + l, sizeof d - l, " %s is there too. It goes in after that, when %s has shown that it works.", bname(m, sizeof m, s->latest), n);
    }
    put(o, PIC_RESTART, t, d);
    main_button(o, A_RESTART, "Restart now");
    o->b2 = "Later"; o->act2 = A_LATER;
}
static int went_away(const char *head) { return strstr(head, "reach the update server") || strstr(head, "server had a problem"); }
static void say(struct say *o)
{
    const struct upd_status *s = &sw_st;
    char n[48], m[48], t[200], d[520], w[64], sz[24], head[120];
    int64_t tried = 0, pause = sw_pause_get(), now = clock_time();
    int away = sw_away(&tried), st = s->state;
    memset(o, 0, sizeof *o);
    o->bar = BAR_NONE;
    if (pause <= now) pause = 0;
    if (pause) sw_when_in(pause, w, sizeof w);
    if (st == UPD_CHECKING && !going[0] && !strcmp(s->stage, "Getting ready")) {      /* Update now began: it looks what comes */
        ksnprintf(t, sizeof t, "Software compares this computer with %s.", newer() ? bname(n, sizeof n, s->latest) : "the update server");
        put(o, PIC_LOOK, "Getting ready", t);
        o->bar = -1;
        return;
    }
    if (st == UPD_CHECKING) {
        if (asked || (opened && clock_ms() - asked_ms > 900) || (!s->checked && !away)) {
            put(o, PIC_LOOK, W_LOOKING, W_LOOKING_TEXT);
            main_button(o, A_LOOK, W_LOOK);
            o->off1 = 1;
            return;
        }
        st = calm;
    }
    if (st == UPD_IDLE) st = known();
    if (st != UPD_FETCHING) dl_t0 = 0;
    bname(n, sizeof n, s->build);
    bname(m, sizeof m, s->latest);
    head[0] = 0;
    if (st == UPD_FAILED) {
        sw_plain_split(s->error, head, sizeof head, d, sizeof d);
        if (went_away(head)) away = 1;
        if (strstr(d, "comes from there")) {                    /* a way back: no calm words about looking again by itself */
            away = 0;
            if (went[0]) { strlcpy(missed, went, sizeof missed); missed_n = went_n; went[0] = 0; }
        }
    } else if (missed[0] && (st == UPD_FETCHING || st == UPD_APPLYING || st == UPD_RESTART)) missed[0] = 0;
    if (missed[0] && !going[0] && st != UPD_FETCHING && st != UPD_APPLYING) {
        ksnprintf(d, sizeof d, "The update server did not answer, and %s comes from there. Nothing was changed; you can try it again.", sw_bname(w, sizeof w, missed, missed_n));
        put(o, PIC_WARN, "Going back did not happen", d);
        main_button(o, A_BACK, "Try again");
        o->b2 = "Never mind"; o->act2 = A_NONE;
        return;
    }
    if (going[0] && st != UPD_FETCHING && st != UPD_APPLYING) {    /* History asked for it; the updater begins in a moment */
        ksnprintf(t, sizeof t, "Going %s to %s", going_fwd ? "forward again" : "back", strncmp(bname(d, sizeof d, going), "Build ", 6) ? "another build" : d);
        put(o, going_fwd ? PIC_NEW : PIC_BACK, t, "Your files, settings and programs stay.");
        o->bar = -1;
        return;
    }
    switch (st) {
    case UPD_NETBOOT:
        put(o, PIC_NET, "DeviOS runs from the network", "It is not installed on this computer: every start brings the newest build, so there is nothing to update.");
        return;
    case UPD_BUILDING:
        put(o, PIC_WORK, "Building DeviOS from its source", "This computer compiles its own system. That takes a while; you can keep working.");
        o->bar = -1;
        return;
    case UPD_FETCHING: case UPD_APPLYING: say_run(o); return;
    case UPD_RESTART: say_restart(o); return;
    case UPD_AVAILABLE: {
        uint64_t by = s->bytes;
        int rs = -1, back = nhist && hist[0].kind == 'b' && !strcmp(hist[0].to, s->build);
        if (offer_ok()) { if (offer->bytes > by) by = offer->bytes; rs = offer->restart; }
        sw_size(by, sz, sizeof sz);
        if (!by) strlcpy(sz, "nothing to download", sizeof sz);     /* it is all here already */
        main_button(o, A_UPDATE, "Update now");
        if (!newer()) {
            ksnprintf(t, sizeof t, "Parts of %s are missing", n);
            ksnprintf(d, sizeof d, "%s%s. Update now puts them in their place.", sz, by ? " to download" : "");
            sw_cap(d);
            put(o, PIC_NEW, t, d);
            break;
        }
        if (back && !strcmp(s->skip, s->latest)) {
            ksnprintf(t, sizeof t, "Back on %s", n);
            ksnprintf(d, sizeof d, "DeviOS stays on it until something newer than %s is there. Update now brings %s back (%s).", m, m, sz);
            put(o, PIC_BACK, t, d);
            o->plain = 1;
            break;
        }
        ksnprintf(t, sizeof t, "%s is ready", m);
        ksnprintf(d, sizeof d, "%s, %s. %s", sz, rs == 1 ? "with a restart at the end" : rs == 2 || rs == 0 ? "no restart" : "a restart only if it needs one",
                  !strcmp(s->skip, s->latest) ? "It was put back once, so it does not come by itself." :
                  sw_cancelled(s->latest) || strstr(s->error, "cancelled") ? "You stopped it: it waits for Update now." :
                  away ? (s->auto_on && !pause ? "The update server does not answer right now; it installs by itself when it does." : "The update server does not answer right now.") :
                  !s->auto_on ? "It waits for you." : pause ? "Updates are paused, so it waits for you." : "It installs by itself in a few minutes.");
        if (trial) {                                            /* one new core at a time (update.c, core_first) */
            ksnprintf(d, sizeof d, "%s, %s. It waits until %s has shown that it works, about a minute after its first start. So there is always a good one to go back to. %s",
                      sz, rs == 1 ? "with a restart at the end" : rs >= 0 ? "no restart" : "a restart only if it needs one", n,
                      s->auto_on && !pause && strcmp(s->skip, s->latest) ? "Then it installs by itself." : "Then you can install it.");
            o->off1 = 1;
        }
        sw_cap(d);
        put(o, PIC_NEW, t, d);
        break;
    }
    case UPD_FAILED:
        if (away) break;
        put(o, strstr(head, "disk") ? PIC_BAD : PIC_WARN, head, d);
        if (newer() && strcmp(s->skip, s->latest) && !strstr(head, "did not start") && !strstr(head, "no longer has")) main_button(o, A_UPDATE, "Try again");
        else main_button(o, A_LOOK, W_LOOK);                /* that build is left out from now on, or gone: only a newer one helps */
        break;
    default: {
        const struct sw_hist *h = nhist && !strcmp(hist[0].to, s->build) && hist[0].kind != 'f' ? &hist[0] : 0;
        char at[64] = "";
        main_button(o, A_LOOK, W_LOOK);
        if (s->checked) { if (now - s->checked < 60) strlcpy(at, "Looked just now.", sizeof at); else { char q[48]; sw_when_in(s->checked, q, sizeof q); ksnprintf(at, sizeof at, "Last looked %s.", q); } }
        if (st == UPD_IDLE && !s->checked) { ksnprintf(t, sizeof t, "This is %s", n); put(o, PIC_OK, t, "Software has not looked for updates yet."); }
        else if (pause) {
            ksnprintf(t, sizeof t, "Updates are paused until %s", !strncmp(w, "on ", 3) ? w + 3 : w);
            ksnprintf(d, sizeof d, "DeviOS stays on %s. It looks for updates again after that, or when you go on now.", n);
            put(o, PIC_PAUSE, t, d);
            main_button(o, A_GOON, W_GOON);
        } else if (h && h->kind == 'b') {
            ksnprintf(t, sizeof t, "Back on %s", n);
            ksnprintf(d, sizeof d, "DeviOS stays on it until something newer than %s is there. %s", bname(m, sizeof m, h->from), at);
            if (h->from_n && h->to_n > h->from_n) {              /* a way back that was undone: its core did not start, or the power went */
                ksnprintf(t, sizeof t, "Still on %s", n);
                ksnprintf(d, sizeof d, "Going back to %s was not finished, so everything is as it was before. %s", m, at);
            }
            put(o, PIC_BACK, t, d);
        } else if (h && now - h->when < 6 * 3600) {
            char q[48];
            sw_when_in(h->when, q, sizeof q);
            ksnprintf(t, sizeof t, "Updated to %s", n);
            ksnprintf(d, sizeof d, "%s %s, %s restart. %s", h->by_auto ? "Installed by itself" : "You installed it", q, h->restart == 1 ? "with a" : "without a", at);
            put(o, PIC_OK, t, d);
        } else {
            ksnprintf(d, sizeof d, "%s is the newest. %s", n, at);
            put(o, PIC_OK, "DeviOS is up to date", d);
        }
    }
    }
    if (!away) return;
    if (st == UPD_AVAILABLE) return;                            /* known already: said above */
    if (s->checked) { sw_when_in(s->checked, w, sizeof w); ksnprintf(d, sizeof d, "It last answered %s. ", w); } else d[0] = 0;
    size_t l = strlen(d);
    ksnprintf(d + l, sizeof d - l, "%s", "Software asks again by itself every few minutes; there is nothing you have to do.");
    put(o, PIC_AWAY, "The update server does not answer", d);
    main_button(o, A_LOOK, W_LOOK);
    o->plain = 0;
}

/* ------------------------------------------------------------ the page */
static void part_note(const struct sw_offer_part *p, char *out, size_t cap)     /* what its summary says besides its name */
{
    size_t l = strlen(p->human);
    const char *s = sw_human_rest(p->summary);
    if (!strncmp(s, p->human, l)) s += l;
    while (*s == ' ' || *s == '(' || *s == ',') s++;
    strlcpy(out, s, cap);
    l = strlen(out);
    if (l && out[l - 1] == ')' && !strchr(out, '(')) out[l - 1] = 0;
    sw_cap(out);
}
static void build_news(void)
{
    char t[120], n[48], sz[24], r[48];
    int st = stands(), coming = newer() && !strcmp(news_of, sw_st.latest);
    const struct sw_hist *h = 0;
    for (int i = 0; i < nhist && !h; i++) if (!strcmp(hist[i].to, news_of) && hist[i].kind != 'f') h = &hist[i];
    if (now_what[0]) {                                          /* a program comes: what it brings with it */
        if (now_what[0] == '-' || !now_parts[0]) return;
        f_head("What comes");
        for (char *l = now_parts; *l; ) {
            char *e = strchr(l, '\n'), *tab = strchr(l, '\t');
            if (!e || !tab || tab > e) break;
            char name[96];
            size_t k = (size_t)(tab - l);
            if (k >= sizeof name) k = sizeof name - 1;
            memcpy(name, l, k); name[k] = 0;
            sw_size(kstrtoull(tab + 1, 0, 10), sz, sizeof sz);
            f_item(0, 0, 0, name, 0, sz, 0, 0, 0);
            l = e + 1;
        }
        return;
    }
    if (going[0]) return;                                       /* the way back, from its first moment: what it leaves is not news */
    if (st == UPD_NETBOOT || (!news && !coming && !h) || (h && h->kind == 'b' && !coming)) return;
    ksnprintf(t, sizeof t, "What's new in %s", bname(n, sizeof n, news_of));
    f_head(t);
    for (char *l = news; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        f_dot(l);
        if (e) *e = '\n';
        l = e ? e + 1 : 0;
    }
    if (!news) { f_text("This build came without notes."); f_tone(TONE_DIM); }
    /* what changes, part by part: folded in until wanted */
    if (coming && offer_ok() && offer->n) {
        ksnprintf(r, sizeof r, "%d part%s", offer->n, offer->n == 1 ? "" : "s");
        f_item(ID_PARTS, 0, 0, "What changes", 0, r, 0, 0, 1);
        f_open(unfold);
        if (unfold) {                                           /* does it need a restart, and why (sw_live.c) */
            char w[300];
            sw_live_offer_words(offer, w, sizeof w);
            f_text(w);
        }
        for (int i = 0; unfold && i < offer->n; i++) {
            const struct sw_offer_part *p = &offer->p[i];
            char note[128];
            part_note(p, note, sizeof note);
            sw_size(p->bytes, sz, sizeof sz);
            if (p->act == '-') strlcpy(r, "goes away", sizeof r);
            else ksnprintf(r, sizeof r, "%s%s%s", p->act == '+' ? "new" : "", p->act == '+' && p->bytes ? ", " : "", p->bytes ? sz : "");
            f_item(0, 0, sw_pkg_icon(p->name), p->human, note, r, 0, 0, 0);
        }
    } else if (h && h->parts[0]) {
        char all[600];
        int np = 1;
        for (const char *p = h->parts; *p; p++) if (*p == '\x1f') np++;
        ksnprintf(r, sizeof r, "%d part%s", np, np == 1 ? "" : "s");
        f_item(ID_PARTS, 0, 0, "What changed", 0, r, 0, 0, 1);
        f_open(unfold);
        sw_join(h->parts, all, sizeof all);
        if (unfold) f_text(all);
    }
}
static void build_waits(void)                                   /* what finishes later, and why */
{
    char h[64], t[200], a[160];
    if (sw_st.state != UPD_RESTART || !nwait || (nwait == 1 && (waits[0].kind == 'c' || waits[0].kind == 'a'))) return;   /* the top says it */
    f_head("What is left to finish");
    for (int i = 0; i < nwait; i++) {
        const struct sw_wait *w = &waits[i];
        sw_pkg_human(w->pkg, h, sizeof h);
        t[0] = 0;
        if (w->kind == 'c') { strlcpy(h, "The core of DeviOS", sizeof h); strlcpy(t, "Starts with the restart.", sizeof t); sw_live_wait_words(w, t + strlen(t), sizeof t - strlen(t)); }
        else if (w->kind == 'a') {
            strlcpy(h, strcmp(w->id, "dvshell") ? "The part that draws the screen" : "The taskbar and the Start menu", sizeof h);
            open_names(a, sizeof a);
            if (napps) ksnprintf(t, sizeof t, "Takes over by itself when no window is open, or with a restart. Now open: %s.", a);
            else strlcpy(t, "Takes over by itself in a moment.", sizeof t);
        } else if (w->kind == 'm') strlcpy(t, "Finishes when it is not in use, or with a restart.", sizeof t);
        else {                                                  /* add-ons in the core's file (sw_live.c): "disk and keyboard" */
            ksnprintf(h, sizeof h, "Parts of the start: %s", sw_live_boot_words(w->id, a, sizeof a));
            strlcpy(t, "They begin with the next restart.", sizeof t);
        }
        f_item(0, 0, w->kind == 'c' || w->kind == 'x' ? UI_ICON_SETTINGS : sw_pkg_icon(w->pkg), h, t, 0, 0, 0, 0);
    }
}
static void build_progs(void)
{
    static struct sw_prog_new v[64];
    uint64_t by = 0;
    int libs = 0, n = sw_progs_new(v, 64, &by, &libs);
    char t[80], d[400], sz[24];
    size_t k = 0;
    if (n <= 0) return;
    if (n == 1) ksnprintf(t, sizeof t, "%s has a newer version", v[0].human);
    else ksnprintf(t, sizeof t, "%d programs have a newer version", n);
    d[0] = 0;
    for (int i = 0; i < n && i < 4 && n > 1; i++) {
        ksnprintf(d + k, sizeof d - k, "%s%s %s", !i ? "" : i + 1 == n ? " and " : ", ", v[i].human, v[i].to);
        k = strlen(d);
    }
    if (n == 1) ksnprintf(d, sizeof d, "%s is here, %s is ready", v[0].from, v[0].to);
    else if (n > 4) ksnprintf(d + k, sizeof d - k, " and %d more", n - 4);
    k = strlen(d);
    sw_size(by, sz, sizeof sz);
    if (by) ksnprintf(d + k, sizeof d - k, ". %s%s", sz, !libs ? " to download" : n == 1 ? " with its libraries" : " with their libraries");
    k = strlen(d);
    ksnprintf(d + k, sizeof d - k, ".");
    f_head("Your programs");
    f_item(ID_PROGS, 0, UI_ICON_PROGRAM, t, d, 0, n == 1 ? "Update" : "Update all", "Show", 0);
    f_off(sw_busy() && sw_st.state != UPD_CHECKING);
}
static int paused_words(char *l, size_t cap)                    /* 0: they are not paused */
{
    char w[64];
    int64_t until = sw_pause_get();
    l[0] = 0;
    if (until <= clock_time()) return 0;
    sw_when_in(until, w, sizeof w);
    ksnprintf(l, cap, "Paused until %s", !strncmp(w, "on ", 3) ? w + 3 : w);
    return 1;
}
static int broken(void) { return check.when && !check.ok; }
static void check_words(char *l, size_t lc, char *d, size_t dc)
{
    const struct sw_check *c = &check;
    char w[64];
    int fix = c->mended && c->ok, rep = repairing() || (c->running && c->broken);
    strlcpy(l, rep ? "Repairing" : c->running ? "Looking at every file" : !c->when ? W_FILES_NONE : c->ok ? (fix ? "Mended" : "All in order") : "Something is broken", lc);
    strlcpy(d, rep ? "What is damaged comes new from the update server. You can keep working." : c->running ? "Each one is compared with the signed list of this build. You can keep working." : c->when ? c->text : W_FILES_TEXT, dc);
    if (c->running || !c->when) return;
    size_t k = strlen(d);
    sw_when_in(c->when, w, sizeof w);
    ksnprintf(d + k, dc - k, "%sChecked %s.", k ? " " : "", w);
}
static void build(void)
{
    char l[80], d[400];
    struct hero h = { 0 };
    say(&top);
    h.pic = top.pic; h.title = top.title; h.text = top.text; h.b1 = top.b1; h.b2 = top.b2; h.plain = top.plain; h.off1 = top.off1; h.off2 = top.off2;
    h.bar = top.bar; h.left = top.left; h.right = top.right; h.secs = top.secs; h.of = top.of;
    if (pressed) h.off1 = 1;
    if (top.act1 != act_was) {
        act_was = top.act1;
        act_ms = clock_ms();
        unchoose = act_was == A_RESTART || act_was == A_FINISH || (act_was == A_CANCEL && !form_ring(f));    /* no ring: Update now was clicked */
    }
    f_hero(ID_TOP, &h);
    build_waits();
    build_news();
    build_progs();
    if (sw_st.state == UPD_NETBOOT) return;
    f_head(W_COMES);
    f_switch(ID_AUTO, 0, W_AUTO, sw_st.auto_on ? W_AUTO_ON : W_AUTO_OFF, sw_st.auto_on);
    if (paused_words(l, sizeof l)) f_button(ID_PAUSE, 1, l, W_PAUSED_TEXT, W_GOON);
    else {
        f_item(ID_PAUSE, 0, 0, W_PAUSE, W_PAUSE_TEXT, 0, W_DAY, W_WEEK, 0);
        f_off(!sw_st.auto_on);
    }
    f_switch(ID_RESTART, 0, W_RESTART, sw_restart_auto() ? W_RESTART_ON : W_RESTART_OFF, sw_restart_auto());
    f_head(W_FILES);
    check_words(l, sizeof l, d, sizeof d);
    f_item(ID_CHECK, 0, 0, l, d, 0, broken() ? W_REPAIR : W_CHECK, broken() ? "Check again" : 0, 0);
    if (check.running) { f_run(check.pct * 10); f_busy(" "); }
}

/* ------------------------------------------------------------ what the user does */
static void restart_task(void *a) { (void)a; upd_restart(); }
static void later_task(void *a) { (void)a; upd_restart_later(); }
/* restart=auto|offer in update.conf: this line only, the others stay as they are */
static void restart_choice_task(void *a)
{
    void *d = 0;
    size_t n = 0, k = 0;
    if (vfs_read_all(UCONF, &d, &n, 16384)) { d = 0; n = 0; }
    char *o = kmalloc(n + 32);
    for (char *l = d; o && l && *l; ) {
        char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l) + 1 : strlen(l);
        if (strncmp(l, "restart=", 8)) { memcpy(o + k, l, ll); k += ll; if (o[k - 1] != '\n') o[k++] = '\n'; }
        l += ll;
    }
    if (o) {
        ksnprintf(o + k, 32, "restart=%s\n", a ? "auto" : "offer");
        int r = vfs_write_all(UCONF, o, strlen(o));
        klog(KLOG_INFO, "software: restart by itself %s%s", a ? "on" : "off", r ? ": not saved" : "");
    }
    kmfree(o);
    kmfree(d);
}
static void do_restart(int a) { (void)a; task_spawn("update-restart", restart_task, 0, 16 * 1024); }
static void finish_go(int a)
{
    (void)a;
    for (int j = 0; j < napps; j++) sw_app_quit(apps[j].id);
    klog(KLOG_NOTICE, "software: finish closing %d programs", napps);
    if (sw_daemon_request("finish")) { sw_tell("Finish the update", "The update service does not run right now, so this can't finish here. Restart DeviOS to finish the update."); return; }
    ui_window_close(sw_win);                                    /* Software is a program with a window too */
}
static void go_back_seen(const char *arg)                       /* "going <build> <its number>", from History */
{
    strlcpy(going, arg + 6, sizeof going);
    char *sp = strchr(going, ' ');
    if (sp) *sp = 0;
    going_n = sp ? (int)kstrtol(sp + 1, 0, 10) : 0;
    going_fwd = 0;
    going_ms = clock_ms();
    strlcpy(went, going, sizeof went);
    went_n = going_n;
    missed[0] = 0;
}
static void act(int a)
{
    char q[600], n[220], why[160];
    switch (a) {
    case A_LOOK: asked = 1; asked_ms = clock_ms(); sw_look(); break;
    case A_NONE: missed[0] = 0; break;                          /* "Never mind" */
    case A_BACK: {
        char b[48];
        ksnprintf(b, sizeof b, "going %s %d", missed, missed_n);
        if (sw_build_go(missed)) { sw_tell("Go back", "An update runs right now. Try again when it is done."); break; }
        missed[0] = 0;
        go_back_seen(b);
        break;
    }
    case A_UPDATE: going[0] = 0; missed[0] = 0; pressed = 1 + sw_st.state; pressed_ms = clock_ms(); upd_spawn(UPD_OP_APPLY); break;
    case A_CANCEL:
        if (sw_st.state != UPD_FETCHING || cancel_sent) break;
        cancel_sent = 1;
        klog(KLOG_NOTICE, "software: cancel");
        sw_cancel_ask();
        break;
    case A_RESTART:
        if (!sw_hold(why, sizeof why)) { do_restart(0); break; }
        ksnprintf(q, sizeof q, "%s A restart ends it. Restart all the same?", why);
        sw_ask("Restart now", q, "Restart", do_restart, 0);
        break;
    case A_NOTNOW: task_spawn("update-later", later_task, 0, 16 * 1024); break;
    case A_LATER: task_spawn("update-later", later_task, 0, 16 * 1024); ui_window_close(sw_win); break;
    case A_FINISH:
        open_names(n, sizeof n);
        if (napps) ksnprintf(q, sizeof q, "%s and Software close as if you closed their windows: if one asks about unsaved work, answer it. The screen goes dark "
                             "for a moment, and you can open them again right after. DeviOS does not restart.", n);
        else strlcpy(q, "Software closes, and the screen goes dark for a moment. DeviOS does not restart.", sizeof q);
        sw_ask("Finish the update", q, napps ? "Close and finish" : "Finish", finish_go, 0);
        break;
    case A_GOON: sw_pause_set(0); break;
    }
}
static void event(int id, int arg, int v)
{
    int64_t now = clock_time();
    switch (id) {
    case ID_TOP:
        if (!v && top.act1 != A_LOOK && clock_ms() - act_ms < 500) return;     /* the button became another one under the finger */
        act(v ? top.act2 : top.act1);
        return;
    case ID_PARTS: unfold = !unfold; return;
    case ID_PROGS: if (v) sw_win_go("programs", "updates"); else sw_progs_update(0); return;
    case ID_AUTO: sw_auto_set(v); return;
    case ID_PAUSE:
        if (clock_ms() - pause_ms < 700) return;                /* the second click of a double one: "Go on now" stands where "A week" was */
        pause_ms = clock_ms();
        if (sw_pause_set(arg ? 0 : now + (v ? 7 : 1) * 86400)) sw_tell("Pause updates", W_NOT_SAVED); return;
    case ID_RESTART: task_spawn("update-conf", restart_choice_task, (void *)(uintptr_t)(v != 0), 16 * 1024); return;
    case ID_CHECK: {
        int r = sw_check_start(!v && broken());
        sw_check_get(&check);
        if (r) sw_tell(W_FILES, r == -EBUSY ? "An update runs right now. Try again when it is done." : "The check could not start. Try again in a moment.");
        return;
    }
    }
}
/* "do-update", "do-restart" ...: the user pressed that button in Settings; it is pressed here if it is still the same one */
static char want[16];
static uint64_t want_ms;
static void wanted(void)
{
    int a = 0;
    if (!strcmp(want, "check") || !strcmp(want, "repair")) { if (!check.running) event(ID_CHECK, 0, !strcmp(want, "check")); form_find(f, ID_CHECK, 0); }
    else if (top.act1 && !strcmp(act_name[top.act1], want) && !top.off1) a = top.act1;
    klog(KLOG_INFO, "software: from Settings: %s%s", want, a || want[0] == 'c' || !strcmp(want, "repair") ? "" : ", not so any more");
    want[0] = 0;
    if (a) act(a);
    form_refresh(f);
}
/* what Enter presses in a window opened by hand: the main button when it looks, updates or goes on.  A restart, the end of
 * open programs and Cancel want somebody who goes to that button and sees its ring.  While it counts down: "Not now", as
 * any other key says too */
static void choose(int by_hand)
{
    if (top.secs > 0) form_choose_second(f, ID_TOP);
    else form_choose(f, by_hand && (top.act1 == A_LOOK || top.act1 == A_UPDATE || top.act1 == A_GOON) ? ID_TOP : 0);
}
static void tick(void)
{
    uint64_t t = clock_ms();
    int st = sw_st.state, was = counting;
    load();
    if (asked && st != UPD_CHECKING && t - asked_ms > 700) asked = 0;
    if (opened && t - asked_ms > 5000) opened = 0;
    if (st != UPD_FETCHING) cancel_sent = 0;
    if (pressed && (st != pressed - 1 || t - pressed_ms > 3000)) pressed = 0;
    if (st == UPD_RESTART && on_show && t - hold_ms >= 1000) { hold_ms = t; if (!sw_hold(hold, sizeof hold)) hold[0] = 0; }
    if (waits_for('a') && on_show && !open_busy && t - open_ms >= 3000) { open_ms = t; open_busy = 1; ui_task_spawn(open_task, 0); }
    if (!waits_for('a')) napps = 0;
    sw_check_get(&check);
    form_refresh(f);
    counting = top.secs > 0;
    if (counting > was || (counting < was && form_chosen(f, ID_TOP) == 1) || unchoose) choose(0);   /* a ring that was moved elsewhere stays */
    unchoose = 0;
    if (want[0] && on_show && t - want_ms > 200) wanted();
}
static void make(ui_window *w) { f = form_new(w, "updates", build, event); opened = 1; asked_ms = clock_ms(); }
static void place(struct ui_rect r) { form_place(f, r); }
static void show(int on, const char *arg)
{
    on_show = on;
    if (on) tick();
    form_show(f, on);
    if (on && arg) form_top(f);                                 /* a start, or the way from History: how things stand comes first */
    if (on) choose(!arg || strcmp(arg, "offer"));               /* "offer": the window opened by itself, maybe under somebody's typing */
    if (!on || !arg) return;
    if (!strcmp(arg, "check")) form_find(f, ID_CHECK, 0);
    else if (!strncmp(arg, "do-", 3)) { strlcpy(want, arg + 3, sizeof want); want_ms = clock_ms(); }
    else if (!strncmp(arg, "going ", 6)) go_back_seen(arg);
}
static void paint(ui_gc *g, struct ui_rect r) { (void)g; (void)r; }
static int on_event(const struct ui_event *ev) { (void)ev; return 0; }
static int badge(void)
{
    int st = stands();
    return (st == UPD_AVAILABLE && strcmp(sw_st.skip, sw_st.latest)) || st == UPD_RESTART;
}
const struct sw_page page_updates = { "updates", "Updates", make, place, show, paint, on_event, tick, badge };

/* ------------------------------------------------------------ dv-software --say: the same words for Settings > Updates */
static void line(const char *k, const char *v) { char b[700]; ksnprintf(b, sizeof b, "%s=%s\n", k, v); dv_write(1, b, strlen(b)); }
static void num(const char *k, long long v) { char b[32]; ksnprintf(b, sizeof b, "%lld", v); line(k, b); }
int sw_say_main(void)
{
    char l[80], d[400];
    upd_ring3_init();
    sw_status();
    if (sw_st.state == UPD_CHECKING)                            /* the daemon looks: say what was known before */
        calm = known();
    sw_check_get(&check);
    load();
    if (sw_st.state == UPD_RESTART && !sw_hold(hold, sizeof hold)) hold[0] = 0;
    if (waits_for('a')) napps = sw_open_apps(apps, 16);
    say(&top);
    num("state", sw_st.state); num("number", sw_st.number); num("point", UPD_POINT(&sw_st));     /* Build 289.1 */
    line("title", top.title); line("text", top.text);
    line("button", top.b1 ? top.b1 : ""); line("does", act_name[top.act1]); num("off", top.off1);
    num("bar", top.bar); line("left", top.left); line("right", top.right);
    paused_words(l, sizeof l);
    line("paused", l);
    check_words(l, sizeof l, d, sizeof d);
    line("check", l); line("checktext", d); num("checking", check.running); num("broken", broken());
    return 0;
}
