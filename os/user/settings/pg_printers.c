/* pg_printers.c -- Settings > Printers (docs/printing.md): the printers of this computer (/etc/devios/printers.conf, through the
 * package print's dv-print), those found on the network, adding one by its address, the default, removing, a test page, a
 * printer's state, its ink or toner, its queue.  Settings keeps nothing of its own: every value is dv-print's answer
 * (`dv-print --list --raw`, `dv-print --info NAME`), asked on a job thread when the page opens, after a change and every 10 s.
 * Without the package print the page says how to get it.  Markers: "settings: printer <what>" (printer names only). */
#include "set.h"

#define DVPRINT "/usr/bin/dv-print"
enum { ID_PRN = 1, ID_FOUND, ID_LOOK, ID_ADD, ID_TEST, ID_DEFAULT, ID_REMOVE, ID_JOB, ID_INSTALL };
#define NP 16
static struct { char name[48], uri[220], info[96]; int dflt; } prn[NP], fnd[NP];
static int nprn = -1, nfnd, sel = -1, listing, infoing;
static uint64_t info_at;
/* the selected printer as dv-print --info said it */
#define NM 8
#define NJ 12
static struct {
    char name[48], state[24], reasons[160], message[96], model[96], takes[80], err[200];
    int color, duplex, needs_mupdf, nmk, nj, ok;
    struct { int level; char color[16], type[24], name[48]; } mk[NM];
    struct { int id, pages; char state[16], name[64]; } job[NJ];
} inf;
static char said[200];                                          /* what the last action said */

static const char *dvprint(void) { const char *p = dv_getenv("DV_PRINT_BIN"); return p && *p ? p : DVPRINT; }
static int installed(void) { return exists(dvprint()); }

/* ------------------------------------------------------------ dv-print's answers */
static char *col(char **s)                                      /* the next tab-separated field */
{
    char *b = *s, *t = b ? strchr(b, '\t') : 0;
    if (t) { *t = 0; *s = t + 1; } else *s = 0;
    return b ? b : "";
}
static void list_done(struct job *j)
{
    listing = 0;
    int n = 0, f = 0;
    for (char *l = j->out; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *s = l;
        const char *kind = col(&s);
        if (!strcmp(kind, "printer") && n < NP) {
            strlcpy(prn[n].name, col(&s), sizeof prn[n].name);
            strlcpy(prn[n].uri, col(&s), sizeof prn[n].uri);
            strlcpy(prn[n].info, col(&s), sizeof prn[n].info);
            prn[n].dflt = col(&s)[0] == '1';
            n++;
        } else if (!strcmp(kind, "found") && f < NP) {
            strlcpy(fnd[f].name, col(&s), sizeof fnd[f].name);
            strlcpy(fnd[f].uri, col(&s), sizeof fnd[f].uri);
            strlcpy(fnd[f].info, col(&s), sizeof fnd[f].info);
            f++;
        }
        l = e ? e + 1 : 0;
    }
    nprn = n; nfnd = f;
    if (sel >= nprn) sel = -1;
    if (sel < 0) for (int i = 0; i < nprn; i++) if (prn[i].dflt) sel = i;
    if (sel < 0 && nprn) sel = 0;
    info_at = 0;
}
static void ask_list(void)
{
    if (listing || !installed()) return;
    listing = 1;
    if (job_run(list_done, 0, dvprint(), "--list", "--raw", 0, 0) < 0) listing = 0;
}
static void info_done(struct job *j)
{
    infoing = 0;
    info_at = clock_ms();
    memset(&inf, 0, sizeof inf);
    char v[220];
    for (char *l = j->out; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *sp = strchr(l, ' ');
        if (sp) {
            *sp = 0;
            strlcpy(v, sp + 1, sizeof v);
            if (!strcmp(l, "name")) strlcpy(inf.name, v, sizeof inf.name);
            else if (!strcmp(l, "state")) strlcpy(inf.state, v, sizeof inf.state);
            else if (!strcmp(l, "reasons")) strlcpy(inf.reasons, v, sizeof inf.reasons);
            else if (!strcmp(l, "message")) strlcpy(inf.message, v, sizeof inf.message);
            else if (!strcmp(l, "model")) strlcpy(inf.model, v, sizeof inf.model);
            else if (!strcmp(l, "takes")) strlcpy(inf.takes, v, sizeof inf.takes);
            else if (!strcmp(l, "error")) strlcpy(inf.err, v, sizeof inf.err);
            else if (!strcmp(l, "color")) inf.color = v[0] == 'y';
            else if (!strcmp(l, "duplex")) inf.duplex = v[0] == 'y';
            else if (!strcmp(l, "needs")) inf.needs_mupdf = 1;
            else if (!strcmp(l, "marker") && inf.nmk < NM) {
                char *s = v;
                inf.mk[inf.nmk].level = (int)kstrtol(col(&s), 0, 10);
                strlcpy(inf.mk[inf.nmk].color, col(&s), sizeof inf.mk[0].color);
                strlcpy(inf.mk[inf.nmk].type, col(&s), sizeof inf.mk[0].type);
                strlcpy(inf.mk[inf.nmk].name, col(&s), sizeof inf.mk[0].name);
                inf.nmk++;
            } else if (!strcmp(l, "job") && inf.nj < NJ) {
                char *s = v;
                inf.job[inf.nj].id = (int)kstrtol(col(&s), 0, 10);
                strlcpy(inf.job[inf.nj].state, col(&s), sizeof inf.job[0].state);
                inf.job[inf.nj].pages = (int)kstrtol(col(&s), 0, 10);
                strlcpy(inf.job[inf.nj].name, col(&s), sizeof inf.job[0].name);
                inf.nj++;
            }
        } else if (!strcmp(l, "needs")) inf.needs_mupdf = 1;
        l = e ? e + 1 : 0;
    }
    inf.ok = inf.state[0] && strcmp(inf.state, "unreachable");
}
static void ask_info(void)
{
    if (infoing || sel < 0 || sel >= nprn) return;
    infoing = 1;
    if (job_run(info_done, 0, dvprint(), "--info", prn[sel].name, 0, 0) < 0) infoing = 0;
}
static void act_done(struct job *j)
{
    char *o = j->out ? j->out : "";
    size_t n = strlen(o);
    while (n && (o[n - 1] == '\n' || o[n - 1] == ' ')) o[--n] = 0;
    char *last = strrchr(o, '\n');
    const char *w = last ? last + 1 : o;
    if (!strncmp(w, "dv-print: ", 10)) w += 10;
    strlcpy(said, j->rc ? "" : w, sizeof said);
    if (j->rc) ksnprintf(said, sizeof said, "That did not work: %s", w[0] ? w : "dv-print stopped");
    klog(KLOG_INFO, "settings: printer action %s", j->rc ? "failed" : "done");
    ask_list();
}
static void act(const char *a0, const char *a1, const char *a2, const char *a3)
{
    said[0] = 0;
    job_run(act_done, 0, dvprint(), a0, a1, a2, a3);
}

/* ------------------------------------------------------------ the page */
static void enter(int on)
{
    if (!on) return;
    said[0] = 0;
    ask_list();
}
static const char *state_words(const char *st)
{
    return !strcmp(st, "idle") ? "Ready" : !strcmp(st, "printing") ? "Printing" : !strcmp(st, "stopped") ? "Stopped" :
           !strcmp(st, "unreachable") ? "Can't reach it" : "Asking...";
}
static void build(void)
{
    char b[300], n2[160];
    if (!installed()) {
        f_head("Printers");
        f_note("Printing is not installed on this computer. The package print brings it: DeviOS's own driverless printing for "
               "network printers (IPP Everywhere, AirPrint printers too).");
        f_button(ID_INSTALL, 0, "Install printing", "pkg install print (Software can do it too)", "Open Software");
        return;
    }
    if (sel >= 0 && !infoing && (!info_at || clock_ms() - info_at > 10000)) ask_info();
    f_head("Printers");
    if (nprn < 0) { f_state(0, "Printers", "Looking..."); f_busy(1); }
    else if (!nprn) f_note("No printer is set up yet. Add one found on the network below, or add one by its address.");
    for (int i = 0; i < nprn; i++) {
        const char *st = i == sel && !strcasecmp(inf.name, prn[i].name) ? state_words(inf.state) : "";
        ksnprintf(n2, sizeof n2, "%s%s", prn[i].name, prn[i].dflt ? " (default)" : "");
        f_item(ID_PRN, i, UI_ICON_FILE, n2, prn[i].info[0] ? prn[i].info : prn[i].uri, i == sel ? st : "", 0, 0, i != sel);
    }
    if (said[0]) f_note(said);
    if (sel >= 0 && sel < nprn) {
        ksnprintf(b, sizeof b, "%s", prn[sel].name);
        f_head(b);
        int have = !strcasecmp(inf.name, prn[sel].name);
        if (!have) { f_state(0, "State", "Asking the printer..."); f_busy(1); }
        else {
            if (!inf.ok) ksnprintf(b, sizeof b, "Can't reach it (%s)", inf.err[0] ? inf.err : "no answer");
            else ksnprintf(b, sizeof b, "%s%s%s", state_words(inf.state), strcmp(inf.reasons, "none") && inf.reasons[0] ? ": " : "",
                           strcmp(inf.reasons, "none") ? inf.reasons : "");
            f_state(0, "State", b);
            if (inf.message[0]) f_state(0, "It says", inf.message);
            if (inf.model[0]) f_state(0, "Model", inf.model);
            f_state(0, "Address", prn[sel].uri);
            if (inf.ok) {
                ksnprintf(b, sizeof b, "%s; %s; %s", inf.takes[0] ? inf.takes : "-", inf.color ? "colour" : "black and white",
                          inf.duplex ? "two-sided" : "one-sided");
                f_state(0, "Takes", b);
            }
            if (inf.needs_mupdf) f_note("This printer takes pictures of the pages, not PDF: the package mupdf-tools draws them (pkg install mupdf-tools).");
            for (int i = 0; i < inf.nmk; i++) {
                int lv = inf.mk[i].level;
                const char *what = inf.mk[i].name[0] ? inf.mk[i].name : inf.mk[i].type;
                if (lv >= 0) { ksnprintf(b, sizeof b, "%d%%", lv > 100 ? 100 : lv); f_bar(what, b, (lv > 100 ? 100 : lv) * 10); }
                else f_state(0, what, lv == -3 ? "Some left" : "The printer does not say");
            }
        }
        f_button(ID_TEST, sel, "Test page", "A page of DeviOS's own: colours, grey steps, lines and what this printer is", "Print");
        if (!prn[sel].dflt) f_button(ID_DEFAULT, sel, "Default printer", "Programs print here unless told otherwise", "Make default");
        f_button(ID_REMOVE, sel, "Remove this printer", "From this computer only; nothing changes on the printer", "Remove");
        if (have && inf.ok) {
            ksnprintf(b, sizeof b, "Waiting at %s", prn[sel].name);
            f_head(b);
            if (!inf.nj) f_note("Nothing is waiting.");
            for (int i = 0; i < inf.nj; i++) {
                char t[40], r[64];
                ksnprintf(t, sizeof t, "Job %d", inf.job[i].id);
                ksnprintf(r, sizeof r, "%s%s", inf.job[i].state, inf.job[i].pages ? ", pages done" : "");
                f_item(ID_JOB, i, UI_ICON_FILE, t, inf.job[i].name, r, "Cancel", 0, 0);
            }
        }
    }
    f_head("Found on the network");
    if (listing && nprn >= 0) f_busy(1);
    if (nprn >= 0 && !nfnd) f_note("No other printer answered. A printer must be on and on the same network; some need IPP or AirPrint switched on in their own settings.");
    for (int i = 0; i < nfnd; i++) f_item(ID_FOUND, i, UI_ICON_NETWORK, fnd[i].name, fnd[i].info, fnd[i].uri, "Add", 0, 0);
    f_button(ID_LOOK, 0, "Look again", "Printers answer mDNS questions (IPP Everywhere, AirPrint)", "Look");
    f_button(ID_ADD, 0, "Add a printer by its address", "ipp://ADDRESS/ipp/print, or ipps:// for a secure one", "Add...");
}
static void add_typed(const char *t, int arg)
{
    (void)arg;
    char u[220];
    while (*t == ' ') t++;
    if (!*t) return;
    if (!strstr(t, "://")) ksnprintf(u, sizeof u, "ipp://%s/ipp/print", t);   /* an address alone */
    else strlcpy(u, t, sizeof u);
    klog(KLOG_INFO, "settings: printer add by address");
    act("--add", u, 0, 0);
}
static void remove_yes(int i)
{
    if (i < 0 || i >= nprn) return;
    klog(KLOG_INFO, "settings: printer remove %s", prn[i].name);
    act("--remove", prn[i].name, 0, 0);
    sel = -1;
}
static void event(int id, int arg, int v)
{
    (void)v;
    char b[200];
    switch (id) {
    case ID_INSTALL: { const char *av[] = { "/usr/bin/dv-software", 0 }; start_program(av); return; }
    case ID_PRN: if (arg >= 0 && arg < nprn) { sel = arg; info_at = 0; memset(&inf, 0, sizeof inf); ask_info(); } return;
    case ID_FOUND:
        if (arg >= 0 && arg < nfnd) { klog(KLOG_INFO, "settings: printer add %s", fnd[arg].name); act("--add", fnd[arg].uri, fnd[arg].name, 0); }
        return;
    case ID_LOOK: ask_list(); return;
    case ID_ADD: ask_text("Add a printer", "The printer's address (an IP address, or ipp://ADDRESS/ipp/print):", "", 0, add_typed, 0); return;
    case ID_TEST:
        if (arg >= 0 && arg < nprn) {
            klog(KLOG_INFO, "settings: printer test page %s", prn[arg].name);
            ksnprintf(said, sizeof said, "Sending a test page to %s...", prn[arg].name);
            job_run(act_done, 0, dvprint(), "--test", "--printer", prn[arg].name, "--no-wait");
        }
        return;
    case ID_DEFAULT: if (arg >= 0 && arg < nprn) { klog(KLOG_INFO, "settings: printer default %s", prn[arg].name); act("--default", prn[arg].name, 0, 0); } return;
    case ID_REMOVE:
        if (arg >= 0 && arg < nprn) {
            ksnprintf(b, sizeof b, "Remove %s from this computer?", prn[arg].name);
            ask("Remove a printer", b, "Remove", remove_yes, arg);
        }
        return;
    case ID_JOB:
        if (sel >= 0 && arg >= 0 && arg < inf.nj) {
            ksnprintf(b, sizeof b, "%s:%d", prn[sel].name, inf.job[arg].id);
            klog(KLOG_INFO, "settings: printer cancel a job on %s", prn[sel].name);
            act("--cancel", b, 0, 0);
            info_at = 0;
        }
        return;
    }
}
const struct page pg_printers = { "printers", "Printers", G_PRINT, "printers printer print printing ipp airprint ink toner paper queue jobs scanner",
                                  build, event, enter, 0 };
