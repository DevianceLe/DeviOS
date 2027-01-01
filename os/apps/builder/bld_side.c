/* bld_side.c -- the Terminal look's sidebar at the right of the talk and the row over it (builder.h); the Window look's are in bld_gui.c.  The sidebar says what this talk is (its title),
 * how much of the model's context it uses, the files with the lines written and taken out in this talk, the changes of DeviOS, the sessions (the
 * projects with the shown one's sessions), and at its foot Full mode, the fence and DeviBuilder's record.  Its x runs from win_w (where the talk ends) to
 * win_w + SIDE_W; a narrow window has none, and the row over the talk says the title instead. */
#include "builder.h"

#define X0   win_w
#define CW   view_cw
#define CH   view_ch
#define SX   (X0 + 2 * CW)                                   /* where its text begins */
#define SWI  ((view_look == LOOK_WINDOW ? view_right : SIDE_W) - 4 * CW)     /* how wide its text may be */
#define FOOT (view_look == LOOK_WINDOW ? 0 : 5 * CH)         /* "Full mode", "Fence", "What DeviBuilder did", DeviBuilder's name; the Window look's panel has no foot */
#define TOP0 (view_look == LOOK_WINDOW ? 56 : 0)              /* ... but a head */
int side_on = 1;
static int top, doc_h;                                       /* scrolled to; how high all of it is */

void side_layout(int w)                                      /* where the talk goes, and the sidebars beside it */
{
    if (view_look == LOOK_TERMINAL) {
        side_on = w >= SIDE_MIN;
        view_left = 0;
        view_right = side_on ? SIDE_W : 0;
    } else {
        side_on = 1;
        view_left = w >= LEFT_MIN ? LEFT_W : 0;
        view_right = view_panel && w - view_left - RIGHT_W >= TALK_MIN ? RIGHT_W : 0;
    }
    win_w = w - view_left - view_right;
}

/* ------------------------------------------------------------ the pieces: each draws at y and returns where the next one begins */
static int shown(int y) { return y + CH > 0 && y < win_h - FOOT; }
static int whole(int y) { return y >= TOP0 && y + CH <= win_h - FOOT; }

int side_row(int y, const char *t, int id, int arg, int on)  /* a session or a change: "* its name" */
{
    if (shown(y)) {
        int hot = hot_id == id && hot_arg == arg;
        if (on) ui_fill(&view_gc, X0 + CW, y, SIDE_W - 2 * CW, CH, view_col(VC_ELEM));
        ui_color dc = on ? view_agent_col() : view_col(VC_DIM);
        if (view_look == LOOK_WINDOW) gfx_circle(&view_gc, 2 * SX + 8, 2 * y + CH, 5, dc);     /* a dot at the line's middle */
        else ui_text_box(&view_gc, view_font(UI_FONT_BODY), (struct ui_rect){ SX, y, 2 * CW, CH }, "\xE2\x80\xA2", dc, UI_VALIGN_MIDDLE);
        ui_text_box(&view_gc, view_font(on ? UI_FONT_BOLD : UI_FONT_BODY), (struct ui_rect){ SX + 2 * CW, y, SWI - 2 * CW, CH }, t,
                    hot ? view_col(VC_ACCENT) : on ? view_col(VC_TEXT) : view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (whole(y)) view_hit(X0 + CW, y, SIDE_W - 2 * CW, CH, id, arg);
    }
    return y + CH;
}

int side_link(int y, const char *t, int id, int arg)
{
    if (whole(y)) view_button(SX, y, KMIN(view_button_w(t, 2), SWI), CH, t, id, arg, 2);
    return y + CH;
}

static int text_at(int x, int y, const char *t, int font, int color)
{
    struct ui_rect r = { x, y, SX + SWI - x, 400 };
    int h = ui_text_box(0, view_font(font), r, t, 0, UI_TEXT_WRAP);
    r.h = h;
    if (y + h > 0 && y < win_h - FOOT) ui_text_box(&view_gc, view_font(font), r, t, color == UI_C_ACCENT ? view_col(VC_ACCENT) : color == UI_C_TEXT_DIM ? view_col(VC_MUTED) : ui_color_of(color), UI_TEXT_WRAP);
    return y + h;
}
int side_text(int y, const char *t, int font, int color) { return text_at(SX, y, t, font, color); }       /* wraps; color: a UI_C_* role */
int side_note(int y, const char *t, int font, int color) { return text_at(SX + 2 * CW, y, t, font, color); }   /* the same, under a row's words */

static int heading(int y, const char *t)
{
    if (shown(y)) ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ SX, y, SWI, CH }, t, view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return y + CH;
}

void thousands(char *o, int cap, int n)                      /* 12345 -> "12,345" */
{
    char b[24];
    int l = ksnprintf(b, sizeof b, "%d", n), k = 0;
    for (int i = 0; i < l && k < cap - 1; i++) {
        if (i && (l - i) % 3 == 0 && k < cap - 2) o[k++] = ',';
        o[k++] = b[i];
    }
    o[k] = 0;
}

/* ------------------------------------------------------------ the files this talk wrote: lines in and out, from the calls still in memory */
struct tal tal[48];
int ntal;
void tally(void)
{
    ntal = 0;
    for (int i = 0; i < nmsg; i++) {
        struct look *k = msgs[i].lk;
        if (msgs[i].who != W_LOOK || !k || (!k->add && !k->del)) continue;
        struct sb f = { 0 };
        arg_text(k, "file", &f);
        int j = 0;
        while (j < ntal && strcmp(tal[j].name, f.p ? f.p : "")) j++;
        if (j == ntal && ntal < (int)KARRAY_SIZE(tal)) { strlcpy(tal[ntal].name, f.p ? f.p : "", sizeof tal[0].name); tal[ntal].add = tal[ntal].del = 0; ntal++; }
        if (j < ntal) { tal[j].add += k->add; tal[j].del += k->del; }
        sb_free(&f);
    }
}

static int file_row(int y, const char *name, int add, int del, int id, int arg)       /* "main.c        +12 -3" */
{
    char a[16] = "", d[16] = "";
    const struct font *f = view_font(UI_FONT_BODY);
    if (add) ksnprintf(a, sizeof a, "+%d", add);
    if (del) ksnprintf(d, sizeof d, " -%d", del);
    int aw = ui_text_width(f, a, -1), dw = ui_text_width(f, d, -1), r = SX + SWI, hot = hot_id == id && hot_arg == arg;
    if (shown(y)) {
        const char *b = strrchr(name, '/');
        ui_text_box(&view_gc, f, (struct ui_rect){ SX, y, SWI - aw - dw - CW, CH }, b ? b + 1 : name, hot ? view_col(VC_ACCENT) : view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (a[0]) ui_text(&view_gc, f, r - aw - dw, y, a, -1, view_col(VC_OK));
        if (d[0]) ui_text(&view_gc, f, r - dw, y, d, -1, view_col(VC_BAD));
        if (id && whole(y)) view_hit(SX, y, SWI, CH, id, arg);
    }
    return y + CH;
}

static int files_part(int y)                                 /* the open project's files, with what this talk did to them */
{
    tally();
    if (!nfiles && !ntal) return y;
    y = heading(y, proj_os() ? "Modified files" : "Files");
    for (int k = 0; k < nfiles; k++) {
        int a = 0, d = 0;
        for (int j = 0; j < ntal; j++) if (!strcmp(tal[j].name, files[k].name)) { a = tal[j].add; d = tal[j].del; }
        y = file_row(y, files[k].name, a, d, B_SRC, k);
    }
    for (int j = 0; j < ntal; j++) {                         /* written in this talk, not (yet) in the list */
        int in = 0;
        for (int k = 0; k < nfiles; k++) in |= !strcmp(tal[j].name, files[k].name);
        if (!in) y = file_row(y, tal[j].name, tal[j].add, tal[j].del, 0, 0);
    }
    return y + CH / 2;
}

/* ------------------------------------------------------------ the model's to-do list */
static int todo_part(int y)
{
    int done = 0;
    char t[40];
    for (int i = 0; i < ntodo; i++) done += todos[i].st == 2;
    ksnprintf(t, sizeof t, "Todo  %d/%d", done, ntodo);
    y = heading(y, t);
    for (int i = 0; i < ntodo; i++) {                        /* all its lines, measured in the font they are drawn with; a done one struck through line by line */
        const struct todo *d = &todos[i];
        const struct font *f = view_font(d->st == 1 ? UI_FONT_BOLD : UI_FONT_BODY);
        ui_color c = d->st == 2 ? view_col(VC_DIM) : d->st == 1 ? view_col(VC_ACCENT) : view_col(VC_MUTED);
        int h = todo_words(0, f, 0, 0, SWI - 4 * CW, d->text, 0, 0);
        if (y + h > 0 && y < win_h - FOOT) {
            ui_text(&view_gc, f, SX, y, d->st == 2 ? "[x]" : d->st == 1 ? "[*]" : "[ ]", -1, d->st == 2 ? view_col(VC_OK) : c);
            todo_words(&view_gc, f, SX + 4 * CW, y, SWI - 4 * CW, d->text, c, d->st == 2);
        }
        y += h;
    }
    return y + CH / 2;
}

/* ------------------------------------------------------------ the sidebar */
static int app_part(int y, const struct proj *p)             /* what can be done with the open app */
{
    char t[80];
    y = heading(y, "Project");
    if (last_build) { ksnprintf(t, sizeof t, "go to version %d, the newest", last_build); y = side_link(y, t, B_BACKTO, last_build); }
    y = side_link(y, p->build ? "build it again" : "build it", B_BUILD, 0);
    y = side_link(y, p->net ? "internet: yes \xC2\xB7 take it back" : "internet: no \xC2\xB7 allow it", B_NET, 0);
    y = side_link(y, p->out ? "outside the fence \xC2\xB7 put the fence back" : "fence: on \xC2\xB7 run it outside", B_OUT, 0);
    y = side_link(y, "delete this project", B_DELPROJ, 0);  /* the keeper's card asks first (bld_proj.c) */
    return y + CH / 2;
}

static void foot(void)
{
    const char *f = FULL ? "Full mode: on" : "Full mode: off", *o = win_flags & KH_UNFENCED ? "Fence: off, it runs outside" : "Fence: on";
    int y = win_h - FOOT + CH / 2;
    ui_fill(&view_gc, X0, win_h - FOOT, SIDE_W, FOOT, view_col(VC_PANEL));
    view_button(SX, y, KMIN(view_button_w(f, 2), SWI), CH, f, B_FULL, 0, 2);
    view_button(SX, y + CH, KMIN(view_button_w(o, 2), SWI), CH, o, B_FENCE, 0, 2);
    view_button(SX, y + 2 * CH, KMIN(view_button_w("What DeviBuilder did", 2), SWI), CH, "What DeviBuilder did", B_HIST, 0, 2);
    const struct font *b = view_font(UI_FONT_BOLD);
    ui_fill(&view_gc, SX, y + 3 * CH + 3, 3, CH - 6, view_col(VC_ACCENT));
    ui_text(&view_gc, b, SX + CW, y + 3 * CH, "DeviBuilder", -1, view_col(VC_TEXT));
}

void side_draw(void)
{
    if (view_look == LOOK_WINDOW) { gui_side(); return; }
    if (!side_on) return;
    ui_gc keep = view_gc;
    const struct proj *p = proj_cur();
    char t[160], n[24], m[24];
    int y;
    ui_fill(&view_gc, X0, 0, SIDE_W, win_h, view_col(VC_PANEL));
    top = KCLAMP(top, 0, KMAX(doc_h - (win_h - FOOT), 0));
    gfx_gc_clip(&view_gc, view_gc.ox + X0, view_gc.oy, SIDE_W, win_h - FOOT);
    y = CH - top;
    /* the title, and under it what it is */
    const char *title = p ? (proj_os() ? "DeviOS itself" : p->name) : "Just talk";
    struct ui_rect r = { SX, y, SWI, 2 * CH };
    if (shown(y)) ui_text_box(&view_gc, view_font(UI_FONT_BOLD), r, title, view_col(VC_TEXT), UI_TEXT_WRAP | UI_TEXT_ELLIPSIS);
    y += KMIN(ui_text_box(0, view_font(UI_FONT_BOLD), (struct ui_rect){ 0, 0, SWI, 400 }, title, 0, UI_TEXT_WRAP), 2 * CH);
    if (p && proj_os()) { if (!os_build_at(t, sizeof t) && !t[0]) strlcpy(t, "DeviOS's own source", sizeof t); }
    else if (p && p->build) ksnprintf(t, sizeof t, "version %d%s%s", p->build, p->start ? " \xC2\xB7 in Start" : "", app_runs() ? " \xC2\xB7 running" : "");
    else if (p && p->folder) strlcpy(t, p->path[0] ? p->path : "a folder of yours", sizeof t);
    else if (p) strlcpy(t, "not built yet", sizeof t);
    else strlcpy(t, "no project open", sizeof t);
    y = side_text(y, t, UI_FONT_BODY, UI_C_TEXT_DIM);
    if (nmsg) y = side_link(y, "+ new session", B_NEW, 0);
    y += CH / 2;
    /* how much of the model's context the last request took */
    y = heading(y, "Context");
    if (talk_ctx) {
        thousands(n, sizeof n, talk_ctx);
        ksnprintf(t, sizeof t, "%s tokens", n);
        y = side_text(y, t, UI_FONT_BODY, UI_C_TEXT_DIM);
        if (talk_ctx_max) {
            thousands(m, sizeof m, talk_ctx_max);
            ksnprintf(t, sizeof t, "%d%% used of %s", (int)((int64_t)talk_ctx * 100 / talk_ctx_max), m);
            y = side_text(y, t, UI_FONT_BODY, UI_C_TEXT_DIM);
        }
    } else y = side_text(y, "nothing sent yet", UI_FONT_BODY, UI_C_TEXT_DIM);
    y += CH / 2;
    if (ntodo) y = todo_part(y);
    if (p && !proj_os() && !p->folder) y = app_part(y, p);
    if (p && p->folder) { y = heading(y, "Project"); y = side_link(y, "forget this folder (its files stay)", B_FORGET, 0); y += CH / 2; }
    if (p) y = files_part(y);
    if (p && proj_os()) { y = heading(y, "Changes"); y = os_side(y); }
    /* the projects, then the sessions of the shown one's */
    y = heading(y, "Projects");
    y = side_row(y, "Just talk", B_TALK, 0, !proj_open_id[0]);
    for (int k = 2; k >= 0; k--) for (int i = 0; i < nproj; i++) {         /* DeviOS first, then the apps, then the folders the owner opened */
        int os = !strcmp(proj[i].id, DEVIOS), on = !strcmp(proj[i].id, proj_open_id);
        if ((os ? 2 : proj[i].folder ? 0 : 1) != k) continue;
        y = side_row(y, os ? "DeviOS" : proj[i].name, B_PROJ, i, on);
        if (!on && os && os_build_at(t, sizeof t)) y = side_note(y, t, UI_FONT_BODY, UI_C_ACCENT);     /* it goes on while another project is open */
        if (k == 0 && proj[i].path[0]) y = side_note(y, proj[i].path, UI_FONT_BODY, UI_C_TEXT_DIM);
    }
    y = side_link(y, "+ new app", B_NEWAPP, 0);
    y = side_link(y, "+ open folder", B_OPENDIR, 0);
    y += CH / 2;
    int ns = sess_count();
    ksnprintf(t, sizeof t, "Sessions \xC2\xB7 %s", title);
    y = heading(y, t);
    y = side_link(y, "+ new session here", B_NEWIN, 0);
    if (sess_armed >= ns || (hot_id != B_SESSDEL && hot_id != B_OLD)) sess_armed = -1;
    for (int i = 0; i < ns; i++) {
        int tab = sess_tab(i), arm = sess_armed == i;
        int ry = y;
        y = side_row(y, sess_title(i), B_OLD, i, tab >= 0 && tab == sess_shown);
        y = side_note(y, arm ? "x again deletes it" : sess_when(i), UI_FONT_BODY, arm ? UI_C_ACCENT : UI_C_TEXT_DIM);
        if (whole(ry)) {                                     /* x: to DeviBuilder's trash, at the second click */
            int hot = (hot_id == B_OLD || hot_id == B_SESSDEL) && hot_arg == i, xh = hot_id == B_SESSDEL && hot_arg == i;
            if (hot || arm) ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ X0 + SIDE_W - 3 * CW, ry, 2 * CW, CH }, "x", xh || arm ? view_col(VC_BAD) : view_col(VC_DIM), UI_VALIGN_MIDDLE);
            view_hit(X0 + SIDE_W - 3 * CW, ry, 2 * CW, CH, B_SESSDEL, i);
        }
    }
    doc_h = y + top + CH;
    view_gc = keep;
    foot();
}

/* ------------------------------------------------------------ the mark of Full mode: over every talk as long as it is on */
static int full_bar(int y)
{
    static const char off[] = "turn it off";
    int w = view_button_w(off, 0), x = win_w - VIEW_PAD - w, h = 2 * CH;
    ui_fill(&view_gc, 0, y, win_w, h, view_col(VC_BAD));
    ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ VIEW_PAD, y, x - VIEW_PAD - CW, h }, "! Full mode: DeviBuilder does everything without asking you", UI_ARGB(255, 32, 0, 8), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_button(x, y + CH / 2, w, CH, off, B_FULLOFF, 0, 0);
    return y + h;
}

/* ------------------------------------------------------------ the row over the talk: the title when there is no sidebar, the open app's buttons */
int side_bar(int y)
{
    const struct proj *p = proj_cur();
    if (view_look == LOOK_WINDOW) return gui_top(y);
    if (FULL) y = full_bar(y);
    y = sess_tabs(y);
    if (!side_on) {                                          /* no room for the sidebar: its title stands here */
        const char *title = p ? (proj_os() ? "DeviOS itself" : p->name) : "Just talk";
        int nw = nmsg ? view_button_w("+ new session", 2) : 0;
        ui_text(&view_gc, view_font(UI_FONT_BOLD), VIEW_PAD, y + CH / 2, "#", 1, view_col(VC_DIM));
        ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ VIEW_PAD + 2 * CW, y + CH / 2, win_w - 2 * VIEW_PAD - 3 * CW - nw, CH }, title, view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (nw) view_button(win_w - VIEW_PAD - nw, y + CH / 2, nw, CH, "+ new session", B_NEW, 0, 2);
        y += 2 * CH;
    }
    if (p && proj_os()) return os_bar(y);
    if (!p || !p->build) return y;
    int x = VIEW_PAD, run = app_runs(), at = y + CH / 2, w;
    const char *a = run ? "Close it" : "Open", *b = "Go back one version", *c = p->start ? "Take out of Start" : "Add to Start";
    w = view_button_w(a, 0);
    view_button(x, at, w, CH, a, run ? B_STOPAPP : B_START, 0, run ? 0 : 1);
    x += w + CW;
    w = view_button_w(c, 0);
    view_button(x, at, w, CH, c, p->start ? B_REMOVE : B_ADD, 0, 0);
    x += w + CW;
    if (prev_build) {
        w = view_button_w(b, 0);
        view_button(x, at, w, CH, b, B_BACKTO, prev_build, 0);
        x += w + 2 * CW;
    }
    char t[48];
    ksnprintf(t, sizeof t, run ? "version %d is running" : "version %d", p->build);
    if (win_w - VIEW_PAD - x >= ui_text_width(view_font(UI_FONT_BODY), t, -1))
        ui_text_box(&view_gc, view_font(UI_FONT_BODY), (struct ui_rect){ x, at, win_w - VIEW_PAD - x, CH }, t, view_col(VC_DIM), UI_VALIGN_MIDDLE | UI_ALIGN_RIGHT);
    ui_fill(&view_gc, 0, y + 2 * CH - 1, win_w, 1, view_col(VC_BORDER));
    return y + 2 * CH;
}

int side_wheel(int dy)
{
    if (view_look == LOOK_WINDOW) return gui_wheel(dy);
    if (hot_id != B_PROJ && hot_id != B_TALK && hot_id != B_SRC && hot_id != B_CHANGE && hot_id != B_NEWAPP && hot_id != B_NEW && hot_id != B_OLD &&
        hot_id != B_SESSDEL && hot_id != B_NEWIN && hot_id != B_OPENDIR && hot_id != B_FORGET) return 0;
    top -= dy * 3 * CH;
    view_dirty = 1;
    return 1;
}

/* ------------------------------------------------------------ the buttons */
static void nothing(struct answer *a) { if (a->rc && a->why[0]) view_say(a->why); }
void ask_show(int what)                                      /* the keeper shows it in a window of its own */
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)what);
    ask_keeper(W_SHOW, &w, nothing);
}

static void full_mode(int show)                             /* 1: the keeper's window for it, where the click has to be; 0: off, at once */
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)show);
    ask_keeper(W_FULL, &w, nothing);
}

static void source_came(struct answer *a)
{
    static struct sb text;
    if (a->rc || !a->text[0].n) { view_say(a->rc ? "This file can't be shown." : "This file is empty."); return; }
    if (view_over_is() == &text) view_over(0, 0, 0);
    sb_free(&text);
    text = a->text[0];
    memset(&a->text[0], 0, sizeof a->text[0]);
    view_over(a->name, &text, 0);
}

void view_source(const char *file)
{
    struct kp_w w = { 0 };
    kp_t(&w, file, -1);
    struct answer *a = ask_keeper(W_READ, &w, source_came);
    if (a) strlcpy(a->name, file, sizeof a->name);
}

static void internet(const struct proj *p)
{
    struct kp_w w = { 0 };
    if (!p->net) {
        if (card_on() || talk_busy) view_say("This waits for the answer that is still coming: press it again when the answer has ended, or press Stop first.");
        else ask_card(KC_NET, p->id, p->name, 0);
        return;
    }
    kp_t(&w, p->id, -1);
    ask_keeper(W_NONET, &w, nothing);
    line_add(0, "Internet taken back: %s%s", p->name, app_runs() ? ", from its next start on" : "");
    proj_refresh(0);
}

/* "Run NAME outside the fence": out only by the keeper's card (W_CARD KC_OUT), the fence back at once (W_INFENCE) */
static void outside(const struct proj *p)
{
    struct kp_w w = { 0 };
    if (!p->out) {
        if (card_on() || talk_busy) view_say("This waits for the answer that is still coming: press it again when the answer has ended, or press Stop first.");
        else ask_out(p->id, p->name, 0, "");
        return;
    }
    kp_t(&w, p->id, -1);
    ask_keeper(W_INFENCE, &w, nothing);
    line_add(0, "Fence put back: %s%s", p->name, app_runs() ? ", from its next start on" : "");
    proj_refresh(0);
}

static void project(const char *to)                          /* a click on one of them: a clean session in it (bld_proj.c) */
{
    char t[40];
    strlcpy(t, to, sizeof t);
    proj_pick(t);
}

int side_press(int id, int arg)
{
    const struct proj *p = proj_cur();
    if (os_press(id, arg) || gui_press(id, arg)) return 1;
    if (id == B_NEWAPP) new_owner();
    else if (id == B_TALK) project("");
    else if (id == B_PROJ) project(arg < nproj ? proj[arg].id : proj_open_id);
    else if (id == B_START) start_owner();
    else if (id == B_STOPAPP) stop_app();
    else if (id == B_BUILD) build_owner();
    else if (id == B_BACKTO) back_owner(arg);
    else if ((id == B_ADD || id == B_REMOVE) && p) {
        if (card_on() || talk_busy) view_say("This waits for the answer that is still coming: press it again when the answer has ended, or press Stop first.");
        else ask_card(id == B_ADD ? KC_ADD : KC_REMOVE, p->id, p->name, 0);
    } else if (id == B_NET && p) internet(p);
    else if (id == B_OUT && p) outside(p);
    else if (id == B_DELPROJ && p) proj_delete(p->id);
    else if (id == B_SRC && arg < nfiles) view_source(files[arg].name);
    else if (id == B_HIST) ask_show(KS_HISTORY);
    else if (id == B_VERSIONS) ask_show(KS_VERSIONS);
    else if (id == B_FENCE) ask_show(KS_FENCE);                /* only the keeper's card can change it */
    else if (id == B_FULL || id == B_FULLOFF) full_mode(id == B_FULL);
    else return 0;
    return 1;
}
