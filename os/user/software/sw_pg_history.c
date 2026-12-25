/* sw_pg_history.c -- the History page of Software: every update of this computer, what each one brought, and going back
 * to any build that the update server still has.
 *
 * The updates are in /var/lib/dvpkg/history.txt (sw_hist.c), newest first: kind 'u' an update, 'b' went back, 'f' one that
 * did not install.  The builds to go back to come from sw_builds(), which asks the server: a thread does that when the
 * list is opened, and F5 asks again.
 * Markers: "software: history <n>", "software: builds <n>", "software: go back to <build>". */
#include "sw_page.h"
#include "sw_ui.h"
#include "sw_upd.h"
#include "sw.h"
#include "input.h"
#include "pkg.h"

enum { ID_BACK = 300, ID_BUILD, ID_ENTRY };
#define BUILDS 16

static struct form *f;
static struct sw_hist *hist;
static int nhist = -1, on_show;
static int64_t open_when;                       /* the entry that is unfolded: its time (a new one may come above it) */
static char *notes;                             /* its notes */
static int back_open, asking, asked;            /* the list of builds: shown, being asked for, answered */
static struct sw_build builds[BUILDS], got[BUILDS], want;       /* want: the one the question is about */
static char *first[BUILDS];                     /* a build's first note */
static int nbuilds, ngot;
static uint64_t load_ms;
static char loaded[96];

static const char *name_of(char *out, size_t cap, const char *id, int n)
{
    if (!n) n = !strcmp(id, sw_st.build) ? sw_st.number : !strcmp(id, sw_st.latest) ? sw_st.latest_number : 0;
    return sw_bname(out, cap, id, n);
}
static void load(void)
{
    char k[96];
    uint64_t t = clock_ms();
    if (sw_st.state == UPD_CHECKING) return;
    ksnprintf(k, sizeof k, "%d %s %s %u", sw_st.state == UPD_FETCHING || sw_st.state == UPD_APPLYING, sw_st.build, sw_st.latest, pkg_gen());
    if (nhist >= 0 && !strcmp(k, loaded) && t - load_ms < 5000) return;
    strlcpy(loaded, k, sizeof loaded);
    load_ms = t;
    if (!hist) hist = kmalloc(SWH_KEEP * sizeof *hist);
    int was = nhist;
    nhist = hist ? sw_hist_load(hist, SWH_KEEP) : 0;
    if (nhist < 0) nhist = 0;
    if (nhist != was) klog(KLOG_INFO, "software: history %d", nhist);
}

/* ------------------------------------------------------------ the builds to go back to */
static void got_builds(void *a)
{
    (void)a;
    asking = 0;
    asked = 1;
    for (int i = 0; i < BUILDS; i++) { kmfree(first[i]); first[i] = 0; }
    nbuilds = 0;                                /* only earlier ones: a newer one is what Update now is for */
    for (int i = 0; i < ngot; i++) if (!got[i].number || !sw_st.number || got[i].number <= sw_st.number) builds[nbuilds++] = got[i];
    for (int i = 0; i < nbuilds; i++) {
        int n;
        first[i] = sw_notes(builds[i].id, &n);
        char *e = first[i] ? strchr(first[i], '\n') : 0;
        if (e) *e = 0;
    }
    klog(KLOG_INFO, "software: builds %d", nbuilds);
    form_refresh(f);
}
static void ask_task(void *a) { (void)a; int n = sw_builds(got, BUILDS); ngot = n < 0 ? 0 : n; ui_post(got_builds, 0); }
static void ask_builds(void)
{
    if (asking) return;
    asking = 1;
    if (ui_task_spawn(ask_task, 0) < 0) { asking = 0; asked = 1; }
}
static void go(int arg)
{
    char n[64];
    (void)arg;
    klog(KLOG_NOTICE, "software: go back to %s", want.id);
    int r = sw_build_go(want.id);
    if (r) { sw_tell("Go back", r == -EBUSY ? "An update runs right now. Try again when it is done." : "That did not start: the update service does not run right now. Restart DeviOS, then try again."); return; }
    back_open = 0;
    ksnprintf(n, sizeof n, "going %s %d", want.id, want.number);
    sw_win_go("updates", n);
}
static void size_words(const struct sw_build *b, char *out, size_t cap)
{
    char s[24];
    sw_size(b->bytes, s, sizeof s);
    if (b->kept) strlcpy(out, "nothing to download", cap);
    else if (b->bytes) ksnprintf(out, cap, "%s to download", s);
    else out[0] = 0;
}
static void ask_go(int i)
{
    const struct sw_build *b = &builds[i];
    char q[700], t[80], n[48], m[48], s[48];
    const char *newest = sw_st.latest[0] && sw_st.latest_number >= sw_st.number ? sw_st.latest : sw_st.build;
    name_of(n, sizeof n, b->id, b->number);
    name_of(m, sizeof m, newest, 0);
    size_words(b, s, sizeof s);
    ksnprintf(t, sizeof t, "Go back to %s", n);
    ksnprintf(q, sizeof q, "DeviOS becomes %s%s: %s%s%s.\n\nYour files, your settings and your programs stay.\n\nIt then stays on %s until something newer than %s is there, or until you press Update now.",
              n, b->when ? " again" : "", b->restart ? "with a restart at the end" : "without a restart", s[0] ? ", " : "", s, n, m);
    want = *b;
    sw_ask(t, q, "Go back", go, 0);
}

/* ------------------------------------------------------------ the page */
static void build_back(void)
{
    char n[48], w[64], s[48], d[700], r[32];
    r[0] = 0;
    if (asked && nbuilds) ksnprintf(r, sizeof r, "%d build%s", nbuilds, nbuilds == 1 ? "" : "s");
    f_head("Go back");
    f_item(ID_BACK, 0, -PIC_BACK, "Go back to an earlier build", "When something worked better before. Your files, settings and programs stay.", back_open ? r : 0, 0, 0, 1);
    f_open(back_open);
    if (!back_open) return;
    if (!asked) { f_progress("Asking the update server what it still has", 0, -1, 0); return; }
    if (!nbuilds) { f_text(sw_away(0) ? "The update server does not answer right now, and this computer keeps no earlier build." : "There is no earlier build to go back to."); f_tone(TONE_DIM); return; }
    int busy = sw_busy() && sw_st.state != UPD_CHECKING;
    for (int i = 0; i < nbuilds; i++) {
        const struct sw_build *b = &builds[i];
        name_of(n, sizeof n, b->id, b->number);
        if (b->when) { sw_when_in(b->when, w, sizeof w); ksnprintf(d, sizeof d, "Installed here %s", w); }
        else strlcpy(d, "Was never on this computer", sizeof d);
        size_words(b, s, sizeof s);
        size_t k = strlen(d);
        ksnprintf(d + k, sizeof d - k, ". %s%s%s.%s%s", b->restart ? "With a restart" : "No restart", s[0] ? ", " : "", s, first[i] ? "\n" : "", first[i] ? first[i] : "");
        f_item(ID_BUILD, i, 0, n, d, 0, "Go back", 0, 0);
        f_off(busy);
    }
}
static void build(void)
{
    char a[48], b[48], t[120], d[600], w[64], s[24];
    build_back();
    f_head("Updates of this computer");
    if (nhist <= 0) {
        f_text(sw_st.state == UPD_NETBOOT ? "DeviOS runs from the network here: every start brings the newest build, so there is no history." : "No updates yet. Every one will be listed here: when it came, and what it brought.");
        f_tone(TONE_DIM);
        return;
    }
    for (int i = 0; i < nhist; i++) {
        const struct sw_hist *h = &hist[i];
        int open = h->when == open_when, fail = h->kind == 'f', back = h->kind == 'b';
        name_of(a, sizeof a, h->from, h->from_n);
        name_of(b, sizeof b, h->to, h->to_n);
        if (fail) ksnprintf(t, sizeof t, "%s did not install", b);
        else ksnprintf(t, sizeof t, back ? "Back to %s" : "%s", b);
        sw_cap(t);
        if (fail) {
            strlcpy(d, h->notes, sizeof d);
            char *e = strchr(d, '\x1f');
            if (e) *e = 0;                                      /* the headline; its sentence is inside */
        } else ksnprintf(d, sizeof d, "From %s, %s, %s", a, h->by_auto ? "by itself" : "by you", h->restart == 1 ? "with a restart" : "without a restart");
        sw_when(h->when, w, sizeof w);
        f_item(ID_ENTRY, i, fail ? -PIC_WARN : back ? -PIC_BACK : -PIC_OK, t, d, w, 0, 0, 1);
        f_open(open);
        if (!open) continue;
        if (fail) {
            const char *p = strchr(h->notes, '\x1f');
            if (p && p[1]) f_text(p + 1);
            ksnprintf(d, sizeof d, "DeviOS stayed on %s.", a);
            f_text(d);
            continue;
        }
        if (!back) {
            f_sub("What was new");
            for (char *l = notes; l && *l; ) {
                char *e = strchr(l, '\n');
                if (e) *e = 0;
                f_dot(l);
                if (e) *e = '\n';
                l = e ? e + 1 : 0;
            }
            if (!notes) { f_text("It came without notes."); f_tone(TONE_DIM); }
        }
        if (h->parts[0]) { f_sub("What changed"); sw_join(h->parts, d, sizeof d); f_text(d); }
        if (h->bytes) { sw_size(h->bytes, s, sizeof s); ksnprintf(d, sizeof d, "%s downloaded", s); f_sub(d); }
    }
}
static void event(int id, int arg, int v)
{
    (void)v;
    switch (id) {
    case ID_BACK:
        back_open = !back_open;
        if (back_open) { asked = 0; ask_builds(); }
        return;
    case ID_BUILD: if (arg >= 0 && arg < nbuilds) ask_go(arg); return;
    case ID_ENTRY:
        if (arg < 0 || arg >= nhist) return;
        kmfree(notes);
        notes = 0;
        if (hist[arg].when == open_when) { open_when = 0; return; }
        open_when = hist[arg].when;
        if (hist[arg].kind == 'u') { int n; notes = sw_notes(hist[arg].to, &n); }
        return;
    }
}
static void make(ui_window *w) { f = form_new(w, "history", build, event); }
static void place(struct ui_rect r) { form_place(f, r); }
static void tick(void) { if (on_show) { load(); form_refresh(f); } }
static void show(int on, const char *arg)
{
    on_show = on;
    if (on) load();
    if (on && arg && !strcmp(arg, "back") && !back_open) event(ID_BACK, 0, 0);
    form_show(f, on);
    if (on && arg) form_top(f);
}
static void paint(ui_gc *g, struct ui_rect r) { (void)g; (void)r; }
static int on_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_KEY || !ev->key.down) return 0;
    if (ev->key.code == KEY_ESC && (open_when || back_open)) { open_when = 0; back_open = 0; form_refresh(f); return 1; }
    if (ev->key.code == KEY_F5 && ev->key.repeat) return 1;
    if (ev->key.code == KEY_F5) { load_ms = 0; nhist = -1; load(); if (back_open) { asked = 0; ask_builds(); } form_refresh(f); return 1; }
    return 0;
}
const struct sw_page page_history = { "history", "History", make, place, show, paint, on_event, tick, 0 };
