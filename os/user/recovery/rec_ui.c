/* rec_ui.c -- the Recovery screen, on /dev/fb and /dev/input:
 * no compositor, no shell, no window toolkit (only its drawing and fonts).
 * Every page is the same: a heading, some text, a list of choices; the arrow
 * keys and Enter do everything, the mouse too.  Long steps run on a thread.
 *
 * Markers: "recovery: page <id>", "recovery: item \"<title>\" x,y,w,h",
 * "recovery: chose \"<title>\"", "recovery: step done: <text>". */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "input.h"
#include "task.h"
#include "ui_priv.h"
#include "devshell.h"
#include "dvsys.h"
#include "../software/sw.h"
#include "own.h"
#include "buildnum.h"                   /* Build 289.1 */

void power_request(int reboot);

enum { P_HOME, P_ASK, P_BUSY, P_SAY, P_RESET, P_WRONG, P_LOG, P_MOVED };
static const char *const page_id[] = { "home", "ask", "busy", "say", "reset", "wrong", "log", "moved" };
enum { A_NONE, A_NORMAL, A_BACK, A_SAFE, A_CHECK, A_RESETS, A_WRONG, A_TERM, A_RESTART, A_OFF,
       A_HOME, A_LOG, A_R0, A_R1, A_R2, A_DO_BACK, A_DO_SAFE, A_DO_REPAIR, A_DO_RESET, A_OWN, A_DO_OWN, A_DRIVE, A_DO_DRIVE, A_MOVE, A_OWN_MODEL };

struct item { int act, off; char title[80], desc[160]; struct ui_rect r; };
static struct item items[14];
static int nitems, sel, page;
static char head[96], body[6000], hint[160];
static struct rec_undo undo;                                 /* "Undo all DeviBuilder changes to DeviOS": what goes back */
static int undo_model;                                       /* the owner said yes to ending the model too */
static int fb = -1, in = -1, W, H, quit = -1;
static uint32_t *px;
static ui_gc g;
static const char *came;
static struct rec_back back;
static struct rec_check chk;
static struct rec_drive drv;
static int reset_what;
static int broken, at_step;                    /* the program ended in the middle of it before; the step that is on the page */
static uint64_t restart_at;                     /* it restarts by itself then */

/* ------------------------------------------------------------------ drawing */
static ui_color col(int c) { return ui_color_of(c); }

/* s in lines no wider than w: the height; drawn when on */
static int para(int x, int y, int w, const char *s, const struct font *f, ui_color c, int on, int y1)
{
    int y0 = y;
    while (*s) {
        const char *e = strchr(s, '\n');
        int n = e ? (int)(e - s) : (int)strlen(s);
        const char *p = s;
        do {
            int k = n - (int)(p - s), fit = k;
            while (fit > 0 && ui_text_width(f, p, fit) > w) {
                int q = fit - 1;
                while (q > 0 && p[q] != ' ') q--;
                fit = q > 0 ? q : fit - 1;
            }
            if (on && y + f->line_h <= y1) ui_text(&g, f, x, y, p, fit, c);
            y += f->line_h + 3;
            p += fit;
            while (p < s + n && *p == ' ') p++;
        } while (p < s + n);
        s = e ? e + 1 : s + n;
    }
    return y - y0;
}

static int pct_v = -1;
static char prog_v[140], prog_shown[140];

/* the log viewer */
static char *logt;
static const char **logl;
static int logn, logtop, logrows;

static void present(void)
{
    struct fbio_rect all = { 0, 0, 0, 0 };
    dv_syscall(16, fb, FBIO_PRESENT, (long)&all, 0, 0, 0);
}

static int body_x, body_w, bar_y;

static void draw_bar(void)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    int hgt = 14;
    ui_fill(&g, body_x, bar_y - 2, body_w, hgt + f->line_h + 26, UI_HEX(0x0F2A28));
    ui_fill_round(&g, body_x, bar_y, body_w, hgt, 7, col(UI_C_RAISED));
    if (pct_v >= 0) {
        int w = body_w * (pct_v > 100 ? 100 : pct_v) / 100;
        if (w < 14) w = 14;
        ui_fill_round(&g, body_x, bar_y, w, hgt, 7, col(UI_C_ACCENT));
    } else {                                                /* no number: a block that moves */
        int w = body_w / 5, x = (int)((clock_ms() / 4) % (uint64_t)(body_w - w));
        ui_fill_round(&g, body_x + x, bar_y, w, hgt, 7, col(UI_C_ACCENT));
    }
    ui_text(&g, f, body_x, bar_y + hgt + 14, prog_shown, -1, col(UI_C_TEXT_DIM));
}

static void draw(int say)
{
    const struct font *ft = ui_font(UI_FONT_TITLE), *fh = ui_font(UI_FONT_HEADING), *fb1 = ui_font(UI_FONT_BOLD),
                      *f = ui_font(UI_FONT_BODY), *fs = ui_font(UI_FONT_SMALL), *fm = ui_font(UI_FONT_MONO);
    int pad = W > 1200 ? 48 : 24;
    ui_gradient(&g, 0, 0, W, H, UI_HEX(0x153937), UI_HEX(0x081A19));
    /* the band: the name, why it is here, the build */
    int bh = 24 + ft->line_h + 6 + f->line_h + 18;
    ui_fill(&g, 0, 0, W, bh, UI_HEX(0x0C2624));
    ui_fill(&g, 0, bh, W, 3, col(UI_C_ACCENT));
    int x = ui_text(&g, ft, pad, 20, "Recovery", -1, col(UI_C_TEXT));
    (void)x;
    ui_text(&g, f, pad + 2, 24 + ft->line_h + 2, came, -1, col(UI_C_TEXT_DIM));
    char b[96], id[32], nb[24];
    int num;
    rec_installed(id, sizeof id, &num);
    if (num) ksnprintf(b, sizeof b, "DeviOS Build %s", build_num(nb, sizeof nb, num, rec_installed_point()));
    else ksnprintf(b, sizeof b, "DeviOS build %s", id);
    ui_text(&g, fb1, W - pad - ui_text_width(fb1, b, -1), 28, b, -1, col(UI_C_TEXT));
    /* the hint bar */
    int by = H - fs->line_h - 22;
    ui_fill(&g, 0, by, W, H - by, UI_HEX(0x0C2624));
    ui_text(&g, fs, pad, by + 11, hint, -1, col(UI_C_TEXT_DIM));

    int cw = W - 2 * pad < 980 ? W - 2 * pad : 980, cx = (W - cw) / 2, y = bh + 26, y1 = by - 14;
    if (page == P_LOG) {
        cx = pad;
        cw = W - 2 * pad;
        ui_text(&g, fh, cx, y - 6, head, -1, col(UI_C_TEXT));
        y += fh->line_h + 6;
        ui_fill_round(&g, cx - 10, y - 8, cw + 20, y1 - y + 8, 10, col(UI_C_DESKTOP));
        logrows = (y1 - y - 8) / (fm->line_h + 1);
        for (int i = 0; i < logrows && logtop + i < logn; i++) {
            const char *l = logl[logtop + i];
            int n = 0;
            while (l[n] && l[n] != '\n') n++;
            while (n && ui_text_width(fm, l, n) > cw) n = n * cw / ui_text_width(fm, l, n) - (n > 8);
            ui_text(&g, fm, cx, y + i * (fm->line_h + 1), l, n, l[0] == '-' ? col(UI_C_LINK) : col(UI_C_TEXT_DIM));
        }
        present();
        return;
    }
    if (page != P_HOME) {
        /* a card with the text and its choices */
        int ch = 28 + fh->line_h + 12 + para(0, 0, cw - 64, body, f, 0, 0, 0) + 20 +
                 (page == P_BUSY ? 14 + f->line_h + 50 : nitems * (fb1->line_h + fs->line_h + 24) + 8);
        if (y + ch > y1) ch = y1 - y;
        ui_fill_round(&g, cx, y, cw, ch, 14, UI_HEX(0x0F2A28));
        ui_frame_round(&g, cx, y, cw, ch, 14, 1, col(UI_C_BORDER));
        ui_text(&g, fh, cx + 32, y + 22, head, -1, col(UI_C_TEXT));
        body_x = cx + 32;
        body_w = cw - 64;
        int ty = y + 28 + fh->line_h + 8;
        int room = y + ch - ty - nitems * (fb1->line_h + fs->line_h + 24) - 16;
        ty += KMIN(para(body_x, ty, body_w, body, f, col(UI_C_TEXT_DIM), 1, ty + room), room);
        cx += 24;
        cw -= 48;
        y = ty + 16;
        if (page == P_BUSY) { bar_y = y + 4; strlcpy(prog_shown, prog_v, sizeof prog_shown); draw_bar(); }
    }
    int ih = fb1->line_h + fs->line_h + 18, gap = 6;
    if (nitems && y + nitems * (ih + gap) > y1) { gap = 3; ih = (y1 - y) / nitems - gap; }
    int desc = ih >= fb1->line_h + fs->line_h + 6;
    for (int i = 0; i < nitems; i++) {
        struct item *it = &items[i];
        it->r = (struct ui_rect){ cx, y, cw, ih };
        int on = i == sel;
        ui_fill_round(&g, cx, y, cw, ih, 10, on ? UI_HEX(0x14605E) : UI_HEX(0x143230));
        if (on) ui_frame_round(&g, cx, y, cw, ih, 10, 2, UI_HEX(0x4FE0D8));
        ui_color ct = it->off ? col(UI_C_TEXT_DISABLED) : col(UI_C_TEXT);
        int tx = cx + 20;
        if (page == P_HOME) {
            char n[4];
            ksnprintf(n, sizeof n, "%d", i + 1);
            ui_text(&g, fb1, tx, y + (ih - fb1->line_h) / 2, n, -1, it->off ? ct : col(UI_C_LINK));
            tx += 32;
        }
        if (desc && it->desc[0]) {
            int t0 = y + (ih - fb1->line_h - fs->line_h - 2) / 2;
            ui_text(&g, fb1, tx, t0, it->title, -1, ct);
            ui_text(&g, fs, tx, t0 + fb1->line_h + 2, it->desc, -1, it->off ? ct : col(UI_C_TEXT_DIM));
        } else ui_text(&g, fb1, tx, y + (ih - fb1->line_h) / 2, it->title, -1, ct);
        if (say) klog(KLOG_INFO, "recovery: item \"%s\"%s %d,%d,%d,%d", it->title, it->off ? " (off)" : "", cx, y, cw, ih);
        y += ih + gap;
    }
    present();
}

/* ------------------------------------------------------------------ pages */
static const char KEYS[] = "Up and Down: choose     Enter: open     Esc: back";

static void add(int act, const char *title, const char *desc)
{
    if (nitems >= (int)KARRAY_SIZE(items)) return;
    struct item *it = &items[nitems++];
    memset(it, 0, sizeof *it);
    it->act = act;
    strlcpy(it->title, title, sizeof it->title);
    strlcpy(it->desc, desc, sizeof it->desc);
}

static void open_page(int p, const char *h)
{
    page = p;
    nitems = sel = 0;
    strlcpy(head, h, sizeof head);
    strlcpy(hint, KEYS, sizeof hint);
}

static void show(void)
{
    klog(KLOG_INFO, "recovery: page %s \"%s\"", page_id[page], head);
    draw(1);
}

static void back_name(char *out, size_t cap)
{
    char x[24];
    if (back.number) ksnprintf(out, cap, "Build %s", build_num(x, sizeof x, back.number, back.point));
    else ksnprintf(out, cap, "build %s", back.id);
}

static void home(void)
{
    char t[80], d[160], n[48];
    open_page(P_HOME, "");
    strlcpy(hint, "Up and Down: choose     Enter: open     1 to 9: open at once     Nothing here erases your files or the drive", sizeof hint);
    rec_back_info(&back);
    back_name(n, sizeof n);
    add(A_NORMAL, "Start DeviOS normally", "Restarts the computer into the desktop.");
    if (back.can) {
        ksnprintf(t, sizeof t, back.forward ? "Go forward again to %s" : "Go back to the previous version (%s)", n);
        ksnprintf(d, sizeof d, back.forward ? "The newer version%s%s that was left. The one you have now is kept." :
                  "The version before the last update%s%s. The one you have now is kept, so you can undo it.",
                  back.built[0] ? ", made " : "", back.built);
        add(A_BACK, t, d);
    } else {
        add(A_BACK, "Go back to the previous version", "There is no other version on this computer.");
        items[nitems - 1].off = 1;
    }
    if (rec_undo_look(&undo) > 0) add(A_OWN, "Undo all DeviBuilder changes to DeviOS", "Programs, add-ons, the kernel and the settings DeviBuilder's changes wrote go back. Your apps stay.");
    add(A_SAFE, "Safe start", "Once: only the parts DeviOS needs, the default look, and no apps opened by themselves.");
    add(A_CHECK, "Check and repair DeviOS", "Compares every system file with the signed list and replaces only the broken ones.");
    if (rec_drive_on(d, sizeof d, t, sizeof t)) add(A_DRIVE, "Check the drive", "Looks for damage in how the files lie on the drive, after a power cut for example.");
    add(A_RESETS, "Reset settings", "The look, the saved session or the network. Your documents are never touched.");
    add(A_WRONG, "What went wrong", "The last crash and the last start that failed, in plain words.");
    add(A_TERM, "Terminal", "Type commands. The word exit brings you back here.");
    add(A_RESTART, "Restart", "");
    add(A_OFF, "Shut down", "");
    show();
}

static void ask(const char *h, const char *text, int act, const char *yes, const char *yesd)
{
    open_page(P_ASK, h);
    strlcpy(body, text, sizeof body);
    add(act, yes, yesd);
    add(A_HOME, "No, leave it as it is", "Nothing is changed.");
    sel = 1;
    show();
}

static void say(const char *h, const char *text, int restart)
{
    open_page(P_SAY, h);
    strlcpy(body, text, sizeof body);
    if (restart) add(A_RESTART, "Restart now", "");
    add(A_HOME, "Back to the list", "");
    show();
}

static void resets(void)
{
    open_page(P_RESET, "Reset settings");
    strlcpy(body, "Choose what goes back to how it was when DeviOS was new. The old settings are put away on this computer, not "
            "deleted. Your documents, pictures and apps stay as they are.", sizeof body);
    add(A_R0, "The look", "Colours, wallpaper, animations and screen brightness.");
    add(A_R1, "The saved session", "Which apps were open. DeviOS then starts with an empty desktop.");
    add(A_R2, "The network", "The saved Wi-Fi networks. You will have to type the Wi-Fi password again.");
    add(A_HOME, "Back to the list", "");
    show();
}

static void wrong(void)
{
    open_page(P_WRONG, "What went wrong");
    rec_what_wrong(body, sizeof body);
    add(A_LOG, "See the log", "For somebody who knows computers. The L key opens it too.");
    add(A_HOME, "Back to the list", "");
    strlcpy(hint, "L: the log     Esc: back", sizeof hint);
    sel = 1;
    show();
}

static void log_open(void)
{
    size_t n = 0;
    open_page(P_LOG, "The log");
    strlcpy(hint, "Up, Down, Page Up, Page Down, Home, End: move     Esc: back", sizeof hint);
    kmfree(logt);
    kmfree(logl);
    logt = rec_log(&n);
    logn = 1;
    for (size_t i = 0; logt && i < n; i++) logn += logt[i] == '\n';
    logl = kcalloc((size_t)logn + 1, sizeof *logl);
    if (!logt || !logl) { logn = 0; show(); return; }
    int k = 0;
    logl[k++] = logt;
    for (size_t i = 0; i < n; i++) if (logt[i] == '\n' && k < logn) logl[k++] = logt + i + 1;
    logtop = 0;
    show();
}

/* ------------------------------------------------------------------ long steps, on a thread */
static volatile int step_on, step_done, step_rc, step_fixed;
static int step_act;
static char step_why[200];

static void prog(int pct, const char *text) { pct_v = pct; strlcpy(prog_v, text, sizeof prog_v); }

static void step_main(void *a)
{
    (void)a;
    int f = 0;
    if (step_act == A_DO_BACK) step_rc = rec_go_back(prog, step_why, sizeof step_why);
    else if (step_act == A_DO_OWN) step_rc = rec_undo_run(undo_model, prog, step_why, sizeof step_why);
    else if (step_act == A_CHECK) step_rc = rec_check_run(&chk, prog);
    else if (step_act == A_MOVE) step_rc = rec_move_run(broken, prog);
    else if (step_act == A_DRIVE || step_act == A_DO_DRIVE) step_rc = rec_drive_run(&drv, step_act == A_DO_DRIVE, prog);
    else step_rc = rec_repair_run(&chk, prog, &f);
    step_fixed = f;
    __asm__ volatile ("" ::: "memory");
    step_done = 1;
}

static void step(int act, const char *h, const char *text)
{
    open_page(P_BUSY, h);
    strlcpy(body, text, sizeof body);
    strlcpy(hint, "Please wait. Do not turn the computer off.", sizeof hint);
    if (act == A_MOVE) at_step = rec_move_text(body, sizeof body);
    pct_v = -1;
    prog_v[0] = 0;
    step_act = act;
    step_done = 0;
    step_on = 1;
    show();
    if (task_spawn("step", step_main, 0, 256 * 1024) < 0) step_main(0);
}

/* how it went, and then the restart, whether somebody is there or not.  No way to the list from here: the drive takes no writing */
static void moved(void)
{
    char t[1600];
    int wait = step_rc ? 60 : 5;
    open_page(P_MOVED, step_rc ? rec_move_left() ? "Something went wrong" : "The drive stays as it was" : "This drive has ext4 now");
    if (!step_rc) strlcpy(t, "Every file was compared with how it was before. None differs. DeviOS starts from it now.", sizeof t);
    else ksnprintf(t, sizeof t, "%s\n\n%s\nWhat happened is also in the file /var/lib/devios/recovery/move-ext4.txt after the start.", rec_move_why(),
                   rec_move_left() ? "Your files are where they were on the drive." : "DeviOS starts as before, with every file. It does not try this again by itself.");
    strlcpy(body, t, sizeof body);
    add(A_RESTART, "Restart now", "");
    restart_at = clock_ms() + (uint64_t)wait * 1000;
    ksnprintf(hint, sizeof hint, "The computer restarts by itself in %d seconds.", wait);
    show();
}

static void step_end(void)
{
    char t[2400], n[48];
    size_t o = 0;
    step_on = 0;
    klog(KLOG_NOTICE, "recovery: step done: %s: %d", head, step_rc);
    if (step_act == A_MOVE) { moved(); return; }
    if (step_act == A_DO_BACK) {
        back_name(n, sizeof n);
        if (step_rc) {
            ksnprintf(t, sizeof t, "%s could not be put back completely.\n%s\nChoose the same entry again to go on where it stopped.", n, step_why);
            say("That did not work", t, 0);
        } else {
            ksnprintf(t, sizeof t, "%s is in place. It starts with the next restart. The version you left is kept: the same entry in "
                      "the list brings it back.", n);
            say(back.forward ? "The newer version is back" : "The previous version is back", t, 1);
        }
        return;
    }
    if (step_act == A_DO_OWN) {
        if (step_rc < 0) {
            ksnprintf(t, sizeof t, "Not everything could be put back.\n%s\nChoose the same entry again to go on where it stopped, or \"Check and repair DeviOS\".", step_why);
            say("That did not work", t, 0);
        } else if (step_rc == 2) say("Nothing to undo", "DeviOS has no changes of DeviBuilder's.", 1);
        else {
            ksnprintf(t, sizeof t, "%s%s%sDeviBuilder still has your changes, by name: there you can put them in again. A copy of what was undone is kept: "
                      "after the start, dv-builder --undo-back in a Terminal takes this undo back.", step_why, step_why[0] ? "\n" : "",
                      step_rc == 1 ? "Some of it counts from the next start: restart when you like. " : "");
            say("DeviOS is as it came", t, 1);
        }
        return;
    }
    if (step_act == A_DRIVE || step_act == A_DO_DRIVE) {
        if (step_rc && !drv.restart) { say("The drive could not be checked", drv.why, 0); return; }
        if (step_rc) {
            ksnprintf(t, sizeof t, "%s\nRestart now: nothing can be written to the drive before that. Then check it once more. When it is damaged again, "
                      "copy your documents to a USB stick: the drive may be wearing out.", drv.why);
            say("The repair did not finish", t, 1);
        } else if (step_act == A_DO_DRIVE) {
            say(drv.mended ? "The drive is repaired" : "The drive is in order", drv.mended ?
                "Restart now: nothing can be written to the drive before that. Files that had lost their name are in the folder /lost+found. "
                "Afterwards \"Check and repair DeviOS\" finds out whether a system file was hit." :
                "There was nothing to repair. Restart now: nothing can be written to the drive before that.", 1);
        } else if (!drv.found) {
            say("The drive is in order", "Every file and folder is where it should be. Nothing was changed.", 0);
        } else {
            ksnprintf(t, sizeof t, "The check found damage on the drive. It can be repaired. Files that were hit may lose their last change, or their name: those are "
                      "put into the folder /lost+found. If you have a document that you cannot do without, copy it to a USB stick first.\n"
                      "\"What went wrong\" on the list has the details: press L there.");
            ask("The drive has damage", t, A_DO_DRIVE, "Yes, repair the drive", "The computer restarts afterwards.");
        }
        return;
    }
    if (step_act == A_CHECK) {
        if (step_rc) { say("The check could not be done", chk.why[0] ? chk.why : "The computer ran out of memory.", 0); return; }
        if (!chk.nbroken && !chk.db) {
            if (chk.own) ksnprintf(t, sizeof t, "All %d system files are as they should be. %d of them you changed yourself with DeviBuilder.", chk.files, chk.own);
            else ksnprintf(t, sizeof t, "All %d system files are as they should be.", chk.files);
            say("DeviOS is in order", t, 0);
            return;
        }
        if (chk.nbroken) o = (size_t)ksnprintf(t, sizeof t, "%d of %d system files %s broken or missing:\n", chk.nbroken, chk.files, chk.nbroken == 1 ? "is" : "are");
        else o = (size_t)ksnprintf(t, sizeof t, "All %d system files are as they should be.\n", chk.files);
        for (int i = 0; i < chk.nshown && i < 8; i++) o += (size_t)ksnprintf(t + o, sizeof t - o, "    %s\n", chk.broken[i]);
        if (chk.nbroken > 8) o += (size_t)ksnprintf(t + o, sizeof t - o, "    and %d more\n", chk.nbroken - 8);
        if (chk.db) o += (size_t)ksnprintf(t + o, sizeof t - o, "The list of what is installed is damaged too.\n");
        ksnprintf(t + o, sizeof t - o, "They can be replaced with the right ones: from copies on this computer, or from the update server over the "
                  "cable or a Wi-Fi network DeviOS knows. Nothing else is changed.");
        ask("Something is broken", t, A_DO_REPAIR, "Yes, repair it", "Only the files above are replaced. The broken ones are put away.");
        return;
    }
    if (!step_rc) {
        ksnprintf(t, sizeof t, "%d file%s replaced%s. DeviOS is in order again. Restart to use it.", step_fixed,
                  step_fixed == 1 ? " was" : "s were", chk.db ? " and the list of what is installed was repaired" : "");
        say("Repaired", t, 1);
    } else {
        ksnprintf(t, sizeof t, "%d of %d files were replaced.\n%s\nConnect the network cable, or go near a Wi-Fi network DeviOS knows, and "
                  "check again.", step_fixed, chk.nbroken, chk.why);
        say("Not everything could be repaired", t, 0);
    }
}

/* ------------------------------------------------------------------ choices */
static void choose(const struct item *it)
{
    char t[600], y[80], n[48];
    if (it->off) return;
    klog(KLOG_NOTICE, "recovery: chose \"%s\"", it->title);
    switch (it->act) {
    case A_HOME: home(); break;
    case A_NORMAL: case A_RESTART: power_request(1); break;
    case A_OFF: power_request(0); break;
    case A_TERM: quit = 10; break;
    case A_BACK:
        back_name(n, sizeof n);
        ksnprintf(t, sizeof t, "This puts back %s%s%s: the system, its add-ons and its built-in apps together. Your documents and your "
                  "settings stay. The version you have now is kept, and the same entry brings it back.",
                  n, back.built[0] ? ", made " : "", back.built);
        ksnprintf(y, sizeof y, "Yes, go %s to %s", back.forward ? "forward" : "back", n);
        ask(back.forward ? "Go forward again?" : "Go back to the previous version?", t, A_DO_BACK, y, "It starts with the next restart.");
        break;
    case A_DO_BACK: step(A_DO_BACK, "Changing the version", "The files of the other version are being put in place."); break;
    case A_OWN: {
        char *b = kzalloc(sizeof body);
        if (!b) break;
        undo_model = 0;
        if (rec_undo_look(&undo) <= 0) { kmfree(b); say("Nothing to undo", "DeviOS has no changes of DeviBuilder's.", 1); break; }
        rec_undo_words(&undo, b, sizeof body);
        ask("Undo all DeviBuilder changes to DeviOS?", b, undo.model ? A_OWN_MODEL : A_DO_OWN, "Yes, undo all of it", undo.core ? "It needs no network. The kernel counts from the next start." : "It needs no network.");
        kmfree(b);
        break;
    }
    case A_OWN_MODEL: {
        char b[600];
        ksnprintf(b, sizeof b, "Among what goes back is %s. Putting it back ends the model if it runs on this computer on the graphics card. "
                  "Say no, and nothing at all is changed.", undo.model_names);
        ask("This ends the running model", b, A_DO_OWN, "Yes, end the model and undo all", "No: Esc goes back without changing anything.");
        undo_model = 1;
        break;
    }
    case A_DO_OWN: step(A_DO_OWN, "Undoing DeviBuilder's changes to DeviOS", "Programs, add-ons and settings files go back to DeviOS's own. A copy is kept."); break;
    case A_SAFE:
        ask("Start safely, once?", "The computer restarts with only the parts it needs for the drive, the screen, the keyboard and the "
            "network. There is no sound and no 3D graphics, the look is the default one, and no app opens by itself. The restart after "
            "that is a normal one. Nothing is changed.", A_DO_SAFE, "Yes, start safely", "Restarts the computer now.");
        break;
    case A_DO_SAFE:
        if (rec_want("safe")) say("That did not work", "The drive could not be written.", 0);
        else power_request(1);
        break;
    case A_CHECK: step(A_CHECK, "Checking DeviOS", "Every system file is compared with the signed list of this version. Nothing is changed."); break;
    case A_DRIVE: step(A_DRIVE, "Checking the drive", "Every file and folder on the drive is looked at. Nothing is changed. A big drive takes some minutes."); break;
    case A_DO_DRIVE: step(A_DO_DRIVE, "Repairing the drive", "Leave the computer on until this is done."); break;
    case A_DO_REPAIR: step(A_DO_REPAIR, "Repairing DeviOS", "The broken files are replaced with the right ones. Each one is checked against the signed list first."); break;
    case A_RESETS: resets(); break;
    case A_R0: case A_R1: case A_R2: {
        static const char *const what[] = { "Reset the look?", "Forget the saved session?", "Reset the network?" };
        static const char *const text[] = {
            "The colours, the wallpaper, the animations and the brightness go back to the default. The old settings are put away.",
            "DeviOS forgets which apps were open and starts with an empty desktop. The files you had open are not touched.",
            "DeviOS forgets the saved Wi-Fi networks. The cable goes on working. You will have to type the Wi-Fi password again." };
        reset_what = it->act - A_R0;
        ask(what[reset_what], text[reset_what], A_DO_RESET, "Yes, reset it", "It counts from the next restart.");
        break;
    }
    case A_DO_RESET: {
        char why[160];
        int r = rec_reset(reset_what, why, sizeof why);
        if (r < 0) say("That did not work", why, 0);
        else say(r ? "Nothing to reset" : "Done", r ? "These settings are the default ones already." :
                 "The settings are the default ones again. Restart to use them.", !r);
        break;
    }
    case A_WRONG: wrong(); break;
    case A_LOG: log_open(); break;
    }
}

static void esc(void)
{
    if (page == P_LOG) wrong();
    else if (page != P_HOME && page != P_BUSY && page != P_MOVED) home();
}

static void log_move(int d)
{
    int t = logtop + d, max = logn - logrows;
    if (t > max) t = max;
    if (t < 0) t = 0;
    if (t != logtop) { logtop = t; draw(0); }
}

static void on_key(const struct input_key *k)
{
    if (!k->down || page == P_BUSY) return;
    if (page == P_LOG) {
        switch (k->code) {
        case KEY_UP: log_move(-1); return;
        case KEY_DOWN: log_move(1); return;
        case KEY_PAGEUP: log_move(-logrows + 1); return;
        case KEY_PAGEDOWN: case KEY_SPACE: log_move(logrows - 1); return;
        case KEY_HOME: log_move(-logn); return;
        case KEY_END: log_move(logn); return;
        case KEY_ESC: case KEY_ENTER: case KEY_BACKSPACE: if (!k->repeat) esc(); return;
        }
        return;
    }
    int d = k->code == KEY_DOWN || (k->code == KEY_TAB && !(k->mods & (MOD_LSHIFT | MOD_RSHIFT))) ? 1 :
            k->code == KEY_UP || k->code == KEY_TAB ? -1 : 0;
    if (d) { sel = (sel + d + nitems) % nitems; draw(0); return; }
    if (k->repeat) return;
    if (k->code == KEY_HOME) { sel = 0; draw(0); return; }
    if (k->code == KEY_END) { sel = nitems - 1; draw(0); return; }
    if (k->code == KEY_ESC) { esc(); return; }
    if (page == P_WRONG && (k->ch == 'l' || k->ch == 'L')) { log_open(); return; }
    if (page == P_HOME && k->ch >= '1' && k->ch <= '9' && (int)k->ch - '1' < nitems) {
        sel = (int)k->ch - '1';
        draw(0);
        choose(&items[sel]);
        return;
    }
    if (k->code == KEY_ENTER || k->code == KEY_SPACE || k->code == KEY_KPENTER) choose(&items[sel]);
}

static void on_mouse(const struct input_event *ev)
{
    static int was;
    int hit = -1, b = ev->mouse.buttons & 1;
    if (page == P_LOG && ev->mouse.wheel) { log_move(-3 * ev->mouse.wheel); return; }
    for (int i = 0; i < nitems; i++) {
        const struct ui_rect *r = &items[i].r;
        if (ev->mouse.x >= r->x && ev->mouse.x < r->x + r->w && ev->mouse.y >= r->y && ev->mouse.y < r->y + r->h) hit = i;
    }
    int press = b && !was;
    was = b;
    if (page == P_BUSY || page == P_LOG || hit < 0) return;
    if (hit != sel) { sel = hit; draw(0); }
    if (press) choose(&items[hit]);
}

int rec_screen(const char *why)
{
    fb = dv_open("/dev/fb", 2 | DV_O_CLOEXEC, 0);
    in = dv_open("/dev/input", DV_O_CLOEXEC, 0);
    struct fbio_size sz;
    if (fb < 0 || in < 0 || dv_syscall(16, fb, FBIO_GETSIZE, (long)&sz, 0, 0, 0)) {
        klog(KLOG_ERR, "recovery: no screen or no input (%d, %d)", fb, in);
        return 1;
    }
    W = sz.w;
    H = sz.h;
    size_t bytes = ((size_t)sz.stride * (size_t)H * 4 + 4095) & ~(size_t)4095;
    px = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fb, 0);
    if (px == DV_MAP_FAILED) { klog(KLOG_ERR, "recovery: the screen cannot be mapped"); return 1; }
    for (int i = 0; i < 60 && dv_syscall(16, fb, FBIO_ACQUIRE, 1, 0, 0, 0); i++) {     /* a desktop that is just ending */
        if (i == 59) { klog(KLOG_ERR, "recovery: another program has the screen"); return 1; }
        dv_poll(0, 0, 50);
    }
    dv_syscall(16, in, DVIN_GRAB, 1, 0, 0, 0);
    gfx_gc_init(&g, px, sz.stride, W, H, 0);
    ui_theme_apply(&ui_cur_theme);                  /* the default look, whatever ui.conf says */
    ui_fonts_load();
    came = !strcmp(why, "failed") ? "DeviOS did not reach a working desktop three times in a row. What would you like to do?" :
           !strcmp(why, "desktop") ? "The desktop could not be started. What would you like to do?" :
           !strcmp(why, "drive") ? "The drive can only be read, not written to: it may be damaged. Choose \"Check the drive\" first." :
           !strcmp(why, "key") ? "You pressed F8 while the computer started. What would you like to do?" : "What would you like to do?";
    int mv = rec_move_wanted(why);
    if (mv) {
        came = "This computer moves its drive to another file system, as you asked.";
        broken = mv == 2;
        step(A_MOVE, "Moving this drive to ext4", "");
    } else home();
    while (quit < 0) {
        struct dv_pollfd pf = { in, DV_POLLIN, 0 };
        long r = dv_poll(&pf, 1, step_on ? 60 : restart_at ? 200 : 1000);
        if (r > 0 && (pf.revents & DV_POLLIN)) {
            struct input_event ev[32];
            long n = dv_read(in, ev, sizeof ev);
            for (long i = 0; i < n / (long)sizeof ev[0] && quit < 0; i++) {
                if (ev[i].type == INPUT_KEY) on_key(&ev[i].key);
                else if (ev[i].type == INPUT_MOUSE) on_mouse(&ev[i]);
            }
        }
        if (step_on) {
            if (step_done) step_end();
            else if (step_act == A_MOVE && rec_move_text(body, sizeof body) != at_step) { at_step = rec_move_text(body, sizeof body); draw(0); }
            else { strlcpy(prog_shown, prog_v, sizeof prog_shown); draw_bar(); present(); }
        } else if (restart_at && clock_ms() >= restart_at) {
            restart_at = 0;
            power_request(1);
        }
    }
    dv_syscall(16, in, DVIN_GRAB, 0, 0, 0, 0);
    dv_syscall(16, fb, FBIO_ACQUIRE, 0, 0, 0, 0);
    return quit;
}
