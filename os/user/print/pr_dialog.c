/* pr_dialog.c -- `dv-print --dialog FILE` (package print, docs/printing.md): the window other DeviOS programs open to print a file
 * (the PDF viewer's Print button, ui_print_file()).  A printer (the computer's, then those found on the network), copies, pages,
 * one or two sides, colour, paper; Print sends it on a worker thread and the window follows the job to its end; Cancel cancels a
 * job already at the printer.  The printer's answers (what it can, its state) come on a worker thread too.
 * Log: "print: dialog up", "print: job <printer> <id> <state>", "print: failed <printer> (<why>)": never the file's name. */
#include "print.h"
#include "ui.h"

#define WIN_W 470
#define WIN_H 412
#define M     16
#define LX    120
#define ROW   30
enum { C_PRINTER = 1, C_PRINT, C_CANCEL, C_SIDES, C_COLOR, C_PAPER, C_SETTINGS, C_COPIES, C_PAGES };
enum { T_CLOSE = 1 };

static ui_window *win;
static ui_widget *dd_printer, *l_state, *tf_copies, *tf_pages, *dd_sides, *dd_color, *dd_paper, *bar, *l_status, *b_print, *b_cancel, *b_set;
static const char *file;
static char file_label[200];

#define NP 24
static struct { char name[48], uri[220], label[120]; int found; } prn[NP];
static int nprn, sel = -1, asked_for = -1;
static struct pr_caps caps;
static int caps_ok;
static const char *sides_items[3] = { "One side", "Two sides (book)", "Two sides (flip up)" };
static const char *color_items[2] = { "Colour", "Black and white" };
static const struct { const char *pwg, *label; } papers[] = {
    { "iso_a4_210x297mm", "A4" }, { "na_letter_8.5x11in", "Letter" }, { "na_legal_8.5x14in", "Legal" }, { "iso_a5_148x210mm", "A5" },
    { "iso_a3_297x420mm", "A3" }, { "na_executive_7.25x10.5in", "Executive" }, { "jis_b5_182x257mm", "B5 (JIS)" },
    { "na_index-4x6_4x6in", "Photo 4 x 6 in" }, { "om_small-photo_100x150mm", "Photo 10 x 15 cm" }, { "na_5x7_5x7in", "Photo 5 x 7 in" },
    { "iso_dl_110x220mm", "Envelope DL" }, { "na_number-10_4.125x9.5in", "Envelope #10" } };
#define NPAPER (sizeof papers / sizeof papers[0])
static const char *paper_items[NPAPER + 1];
static int paper_of[NPAPER + 1], npaper;
static const char *printer_items[NP + 1];

static volatile int busy, job_id, cancel_req, done_ok;
static void ask_caps(void);

static void set_status(const char *t) { if (l_status) ui_widget_set_text(l_status, t); }
static void controls(int on)
{
    ui_widget *w[] = { dd_printer, tf_copies, tf_pages, dd_sides, dd_color, dd_paper };
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) if (w[i]) ui_widget_enable(w[i], on);
    if (on && caps_ok) { ui_widget_enable(dd_sides, caps.duplex); ui_widget_enable(dd_color, caps.color); }
    ui_widget_enable(b_print, on && sel >= 0 && caps_ok);
}

/* ------------------------------------------------------------ the printers */
static void fill_printers(void)
{
    for (int i = 0; i < nprn; i++) printer_items[i] = prn[i].label;
    int n = nprn;
    if (!n) printer_items[n++] = "No printer yet: looking on the network...";
    ui_widget *old = dd_printer;
    dd_printer = ui_dropdown(win, LX, M + 36, WIN_W - LX - M - 100, ROW, printer_items, n, sel < 0 ? 0 : sel, C_PRINTER);
    if (old) ui_widget_destroy(old);
    ui_widget_enable(dd_printer, nprn > 0 && !busy);
}
struct found_res { struct pr_found f[12]; int n; };
static void found_ui(void *a)
{
    struct found_res *r = a;
    if (!win) { kmfree(r); return; }
    for (int i = 0; i < r->n && nprn < NP; i++) {
        char uri[220];
        pr_found_uri(&r->f[i], uri, sizeof uri);
        int have = 0;
        for (int k = 0; k < nprn; k++) if (!strcmp(prn[k].uri, uri)) have = 1;
        if (have) continue;
        pr_name_from(r->f[i].instance, prn[nprn].name, sizeof prn[nprn].name);
        strlcpy(prn[nprn].uri, uri, sizeof prn[nprn].uri);
        ksnprintf(prn[nprn].label, sizeof prn[nprn].label, "%s (on the network)", r->f[i].model[0] ? r->f[i].model : prn[nprn].name);
        prn[nprn].found = 1;
        nprn++;
    }
    kmfree(r);
    int first = sel < 0 && nprn > 0;
    if (first) sel = 0;
    fill_printers();
    if (!nprn) { ui_widget_set_text(l_state, "No printer answered. Add one in Settings > Printers."); return; }
    if (first) ask_caps();
}
static void find_thread(void *a)
{
    (void)a;
    struct found_res *r = kzalloc(sizeof *r);
    if (!r) return;
    r->n = pr_find(r->f, 12, 2000);
    ui_post(found_ui, r);
}

struct caps_res { int idx, rc; struct pr_caps c; char err[200], uri[220]; };
static void caps_ui(void *a)
{
    struct caps_res *r = a;
    if (!win || r->idx != sel) { kmfree(r); return; }
    char t[300];
    caps_ok = !r->rc;
    if (r->rc) ksnprintf(t, sizeof t, "Can't reach it: %s", r->err);
    else {
        caps = r->c;
        const char *st = caps.state == 5 ? "Stopped" : caps.state == 4 ? "Printing" : "Ready";
        char why[120] = "";
        if (strcmp(caps.reasons, "none") && caps.reasons[0]) ksnprintf(why, sizeof why, " (%s)", caps.reasons);
        ksnprintf(t, sizeof t, "%s%s%s", st, why, !caps.pdf && !pr_mutool() ? ". It needs the package mupdf-tools." : "");
        /* paper */
        npaper = 0;
        int dsel = 0;
        for (unsigned i = 0; i < NPAPER; i++)
            if (!caps.media[0] || strstr(caps.media, papers[i].pwg)) {
                if (!strcmp(caps.media_default, papers[i].pwg)) dsel = npaper;
                paper_of[npaper] = (int)i;
                paper_items[npaper++] = papers[i].label;
            }
        if (!npaper) { paper_of[0] = -1; paper_items[npaper++] = "The printer's own paper"; }
        ui_widget *old = dd_paper;
        dd_paper = ui_dropdown(win, LX, M + 36 + 5 * 36, 200, ROW, paper_items, npaper, dsel, C_PAPER);
        if (old) ui_widget_destroy(old);
        if (!caps.duplex) ui_widget_set_value(dd_sides, 0);
        else if (!strncmp(caps.sides_default, "two-sided", 9)) ui_widget_set_value(dd_sides, strstr(caps.sides_default, "short") ? 2 : 1);
        if (!caps.color) ui_widget_set_value(dd_color, 1);
    }
    ui_widget_set_text(l_state, t);
    controls(!busy);
    kmfree(r);
}
static void caps_thread(void *a)
{
    struct caps_res *r = a;
    r->rc = pr_attrs(r->uri, &r->c, r->err, sizeof r->err);
    ui_post(caps_ui, r);
}
static void ask_caps(void)
{
    if (sel < 0 || sel >= nprn) return;
    struct caps_res *r = kzalloc(sizeof *r);
    if (!r) return;
    r->idx = sel;
    strlcpy(r->uri, prn[sel].uri, sizeof r->uri);
    caps_ok = 0;
    asked_for = sel;
    ui_widget_set_text(l_state, "Asking the printer...");
    ui_widget_enable(b_print, 0);
    if (ui_task_spawn(caps_thread, r) < 0) kmfree(r);
}

/* ------------------------------------------------------------ printing */
struct prog { int pm; char words[200]; };
static void prog_ui(void *a)
{
    struct prog *p = a;
    if (win) {
        if (p->pm >= 0) ui_progress_set(bar, p->pm); else ui_progress_set(bar, -1);
        set_status(p->words);
    }
    kmfree(p);
}
struct job { char name[48], uri[220], err[300]; struct pr_opts o; int rc; };
static void progress(void *arg, int pm, const char *words)
{
    struct job *j = arg;
    if (cancel_req && job_id > 0) {                             /* Cancel was pressed: now the printer knows the job */
        char e[120];
        cancel_req = 0;
        pr_cancel(j->uri, job_id, e, sizeof e);
    }
    struct prog *p = kmalloc(sizeof *p);
    if (!p) return;
    p->pm = pm;
    strlcpy(p->words, words, sizeof p->words);
    ui_post(prog_ui, p);
}
static void job_ui(void *a)
{
    struct job *j = a;
    busy = 0;
    if (win) {
        if (!j->rc) {
            done_ok = 1;
            ui_progress_set(bar, 1000);
            set_status(j->o.wait ? "Printed." : "Sent to the printer.");
            ui_widget_set_text(b_cancel, "Close");
            klog(KLOG_INFO, "print: job %s %d completed", j->name, job_id);
            ui_timer_start(win, T_CLOSE, 2500, 0);              /* done: the window goes by itself */
        } else {
            char t[340];
            ksnprintf(t, sizeof t, "Not printed: %s", j->err);
            set_status(t);
            ui_progress_set(bar, 0);
            ui_widget_set_text(b_cancel, "Close");
            klog(KLOG_WARN, "print: failed %s (%s)", j->name, j->rc == -ECANCELED ? "canceled" : kstrerror(j->rc));
            controls(1);
        }
    }
    kmfree(j);
}
static void job_thread(void *a)
{
    struct job *j = a;
    int id = 0;
    job_id = 0;
    j->rc = pr_print(j->name, j->uri, file, &j->o, progress, j, (int *)&job_id, j->err, sizeof j->err);
    (void)id;
    ui_post(job_ui, j);
}
static void start_print(void)
{
    if (busy || sel < 0 || !caps_ok) return;
    if (win) ui_timer_stop(win, T_CLOSE);
    struct job *j = kzalloc(sizeof *j);
    if (!j) return;
    char t[48];
    ui_widget_text(tf_copies, t, sizeof t);
    j->o.copies = (int)kstrtol(t, 0, 10);
    if (j->o.copies < 1 || j->o.copies > 999) { set_status("Copies: a number from 1 to 999."); kmfree(j); return; }
    ui_widget_text(tf_pages, j->o.pages, sizeof j->o.pages);
    if (!strcasecmp(j->o.pages, "all")) j->o.pages[0] = 0;
    if (!pr_pages_valid(j->o.pages)) { set_status("Pages: leave it empty for all, or write 3, 2-5 or 1,4-6."); kmfree(j); return; }
    j->o.sides = caps.duplex ? ui_widget_value(dd_sides) + 1 : 0;
    j->o.mono = caps.color ? ui_widget_value(dd_color) == 1 : 0;
    int ps = ui_widget_value(dd_paper);
    if (ps >= 0 && ps < npaper && paper_of[ps] >= 0) strlcpy(j->o.media, papers[paper_of[ps]].pwg, sizeof j->o.media);
    j->o.wait = 1;
    strlcpy(j->name, prn[sel].name, sizeof j->name);
    strlcpy(j->uri, prn[sel].uri, sizeof j->uri);
    busy = 1; cancel_req = 0; done_ok = 0; job_id = 0;
    controls(0);
    ui_widget_show(bar, 1);
    ui_progress_set(bar, 0);
    ui_widget_set_text(b_cancel, "Cancel");
    set_status("Starting...");
    if (ui_task_spawn(job_thread, j) < 0) { busy = 0; controls(1); kmfree(j); set_status("Could not start."); }
}

/* ------------------------------------------------------------ the window */
static int on_event(const struct ui_event *ev)
{
    if (ev->win != win) return 0;
    switch (ev->type) {
    case UI_EV_COMMAND:
        if (ev->command.id == C_PRINT) { start_print(); return 1; }
        if (ev->command.id == C_CANCEL) {
            if (busy) { cancel_req = 1; set_status("Canceling..."); if (job_id > 0) set_status("Canceling the job at the printer..."); return 1; }
            ui_window_close(win);
            return 1;
        }
        if (ev->command.id == C_SETTINGS) { ui_app_launch("settings", "printers"); return 1; }
        return 0;
    case UI_EV_TIMER:
        if (ev->timer.id == T_CLOSE && done_ok && !busy) ui_window_close(win);
        return 1;
    case UI_EV_CHANGED:
        if (ev->command.id == C_PRINTER && ev->command.value >= 0 && ev->command.value < nprn && ev->command.value != sel) {
            sel = ev->command.value;
            ask_caps();
        }
        return 1;
    case UI_EV_CLOSE:
        if (busy && job_id > 0) { cancel_req = 0; }          /* the job stays at the printer: closing the window does not cancel it */
        return 0;
    case UI_EV_DESTROY:
        win = 0;
        ui_quit();
        return 0;
    }
    return 0;
}

int pr_dialog(int argc, char **argv, const char *f)
{
    if (!f || !*f) { pr_say(2, "usage: dv-print --dialog FILE\n"); return 2; }
    struct vfs_stat st;
    if (vfs_stat(f, &st)) { pr_say(2, "dv-print: the file can't be read\n"); return 1; }
    file = f;
    if (ui_init(argc, argv, "print")) return 1;
    struct pr_conf c;
    pr_conf_load(&c);
    for (int i = 0; i < c.n && nprn < NP; i++) {
        strlcpy(prn[nprn].name, c.p[i].name, sizeof prn[nprn].name);
        strlcpy(prn[nprn].uri, c.p[i].uri, sizeof prn[nprn].uri);
        ksnprintf(prn[nprn].label, sizeof prn[nprn].label, "%s%s%s%s", c.p[i].name, c.p[i].info[0] ? " (" : "", c.p[i].info, c.p[i].info[0] ? ")" : "");
        if (!strcasecmp(c.p[i].name, c.dflt)) sel = nprn;
        nprn++;
    }
    if (sel < 0 && nprn) sel = 0;
    const char *b = strrchr(f, '/');
    ksnprintf(file_label, sizeof file_label, "Print \"%s\"", b ? b + 1 : f);
    struct ui_window_desc d = { "Print", UI_POS_CENTER, UI_POS_CENTER, WIN_W, WIN_H, 0, 0, UI_WIN_DIALOG, UI_ICON_FILE, 0, on_event, 0, 0 };
    win = ui_window_open(&d);
    if (!win) return 1;
    ui_label(win, M, M, WIN_W - 2 * M, 26, file_label, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    static const char *const labels[6] = { "Printer", "", "Copies", "Sides", "Colour", "Paper" };
    for (int i = 0; i < 6; i++) if (labels[i][0]) ui_label(win, M, M + 36 + i * 36, LX - M - 8, ROW, labels[i], UI_VALIGN_MIDDLE);
    fill_printers();
    b_set = ui_button(win, WIN_W - M - 92, M + 36, 92, ROW, "Printers", C_SETTINGS);
    l_state = ui_label(win, LX, M + 36 + 36, WIN_W - LX - M, ROW, nprn ? "" : "Looking on the network...", UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    tf_copies = ui_textfield(win, LX, M + 36 + 2 * 36, 64, ROW, "1", C_COPIES);
    ui_label(win, LX + 80, M + 36 + 2 * 36, 56, ROW, "Pages", UI_VALIGN_MIDDLE);
    tf_pages = ui_textfield(win, LX + 136, M + 36 + 2 * 36, WIN_W - LX - 136 - M, ROW, "all", C_PAGES);
    dd_sides = ui_dropdown(win, LX, M + 36 + 3 * 36, 220, ROW, sides_items, 3, 0, C_SIDES);
    dd_color = ui_dropdown(win, LX, M + 36 + 4 * 36, 220, ROW, color_items, 2, 0, C_COLOR);
    paper_items[0] = "The printer's own paper"; paper_of[0] = -1; npaper = 1;
    dd_paper = ui_dropdown(win, LX, M + 36 + 5 * 36, 200, ROW, paper_items, 1, 0, C_PAPER);
    bar = ui_progress(win, M, M + 36 + 6 * 36 + 8, WIN_W - 2 * M, 14);
    l_status = ui_label(win, M, M + 36 + 6 * 36 + 28, WIN_W - 2 * M, 44, "", UI_TEXT_ELLIPSIS);
    b_cancel = ui_button(win, WIN_W - M - 2 * 104 - 8, WIN_H - M - ROW, 104, ROW, "Cancel", C_CANCEL);
    b_print = ui_button(win, WIN_W - M - 104, WIN_H - M - ROW, 104, ROW, "Print", C_PRINT);
    ui_button_set_style(b_print, UI_BUTTON_DEFAULT);
    ui_progress_set(bar, 0);
    controls(1);
    ui_widget_enable(b_print, 0);
    klog(KLOG_INFO, "print: dialog up (%d printers set up)", c.n);
    if (sel >= 0) ask_caps();
    ui_task_spawn(find_thread, 0);
    return ui_run();
}
