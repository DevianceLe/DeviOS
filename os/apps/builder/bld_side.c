/* bld_side.c -- the panel at the left and the row of buttons over the talk (builder.h).  The panel lists the projects, with the open one's
 * files; what the owner does most with it stands over its talk.  Its x runs from -SIDE_W to 0: the talk begins at 0. */
#include "builder.h"

#define X0   (-SIDE_W)
#define HEAD 46                                              /* "Projects" and "New app" */
#define FOOT 56                                              /* "Full mode", "What DeviBuilder did" */
static int top, doc_h;                                       /* scrolled to; how high all of it is */

/* ------------------------------------------------------------ the pieces: each draws at y and returns where the next one begins */
int side_row(int y, const char *t, int id, int arg, int on)
{
    if (y + 32 > HEAD && y < win_h - FOOT) {
        if (on) ui_fill_round(&view_gc, X0 + 8, y, SIDE_W - 17, 32, UI_CTRL_R, ui_color_of(UI_C_RAISED));
        else if (hot_id == id && hot_arg == arg) ui_fill_round(&view_gc, X0 + 8, y, SIDE_W - 17, 32, UI_CTRL_R, UI_ARGB(20, 255, 255, 255));
        if (on) ui_fill_round(&view_gc, X0 + 8, y + 6, 3, 20, 1, ui_color_of(UI_C_ACCENT));
        ui_text_box(&view_gc, ui_font(on ? UI_FONT_BOLD : UI_FONT_BODY), (struct ui_rect){ X0 + 18, y, SIDE_W - 36, 32 }, t, ui_color_of(UI_C_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (y >= HEAD && y + 32 <= win_h - FOOT) view_hit(X0 + 8, y, SIDE_W - 17, 32, id, arg);
    }
    return y + 34;
}

int side_link(int y, const char *t, int id, int arg)
{
    if (y >= HEAD && y + 22 <= win_h - FOOT) view_button(X0 + 12, y, KMIN(view_button_w(t, 2), SIDE_W - 26), 22, t, id, arg, 2);
    return y + 23;
}

int side_text(int y, const char *t, int font, int color)     /* wraps */
{
    struct ui_rect r = { X0 + 18, y, SIDE_W - 36, 200 };
    int h = ui_text_box(0, ui_font(font), r, t, 0, UI_TEXT_WRAP);
    r.h = h;
    if (y + h > HEAD && y < win_h - FOOT) ui_text_box(&view_gc, ui_font(font), r, t, ui_color_of(color), UI_TEXT_WRAP);
    return y + h + 4;
}

/* ------------------------------------------------------------ the panel */
static int app_side(int y, const struct proj *p)             /* below the open app */
{
    char t[80];
    if (p->build) ksnprintf(t, sizeof t, "Version %d%s", p->build, p->start ? ", in Start" : "");
    else strlcpy(t, "Not built yet", sizeof t);
    y = side_text(y + 2, t, UI_FONT_SMALL, UI_C_TEXT_DIM);
    if (last_build) { ksnprintf(t, sizeof t, "Go to version %d, the newest", last_build); y = side_link(y, t, B_BACKTO, last_build); }
    y = side_link(y, p->build ? "Build it again" : "Build it", B_BUILD, 0);
    y = side_link(y, p->net ? "Internet: yes. Take it back" : "Internet: no. Allow it", B_NET, 0);
    for (int k = 0; k < nfiles; k++) y = side_link(y, files[k].name, B_SRC, k);
    return y + 8;
}

void side_draw(void)
{
    ui_gc keep = view_gc;
    char at[120];
    int w = view_button_w("New app", 0), y;
    ui_fill(&view_gc, X0, 0, SIDE_W, win_h, ui_color_of(UI_C_SURFACE));
    ui_fill(&view_gc, -1, 0, 1, win_h, ui_color_of(UI_C_BORDER));
    ui_text_box(&view_gc, ui_font(UI_FONT_BOLD), (struct ui_rect){ X0 + 18, 0, SIDE_W - w - 36, HEAD }, "Projects", ui_color_of(UI_C_TEXT), UI_VALIGN_MIDDLE);
    view_button(-w - 9, 7, w, 32, "New app", B_NEWAPP, 0, 0);
    top = KCLAMP(top, 0, KMAX(doc_h - (win_h - FOOT - HEAD), 0));
    gfx_gc_clip(&view_gc, view_gc.ox + X0, view_gc.oy + HEAD, SIDE_W - 1, win_h - FOOT - HEAD);
    y = HEAD + 4 - top;
    y = side_row(y, "Just talk", B_TALK, 0, !proj_open_id[0]);
    for (int os = 1; os >= 0; os--) for (int i = 0; i < nproj; i++) {        /* DeviOS first, then the apps */
        int on = !strcmp(proj[i].id, proj_open_id);
        if (!strcmp(proj[i].id, DEVIOS) != os) continue;
        y = side_row(y, os ? "DeviOS" : proj[i].name, B_PROJ, i, on);
        if (on) y = os ? os_side(y) : app_side(y, &proj[i]);
        else if (os && os_build_at(at, sizeof at)) y = side_text(y, at, UI_FONT_SMALL, UI_C_ACCENT);     /* it goes on while another project is open */
    }
    doc_h = y + top - HEAD;
    view_gc = keep;
    ui_fill(&view_gc, X0, win_h - FOOT, SIDE_W - 1, FOOT, ui_color_of(UI_C_SURFACE));
    const char *f = FULL ? "Full mode: on" : "Full mode: off";
    view_button(X0 + 12, win_h - 52, view_button_w(f, 2), 22, f, B_FULL, 0, 2);
    view_button(X0 + 12, win_h - 28, view_button_w("What DeviBuilder did", 2), 22, "What DeviBuilder did", B_HIST, 0, 2);
}

/* ------------------------------------------------------------ the mark of Full mode: over every talk as long as it is on */
static int full_bar(int y)
{
    static const char off[] = "Turn it off";
    int w = view_button_w(off, 0), x = win_w - VIEW_PAD - w;
    ui_fill(&view_gc, 0, y, win_w, 36, ui_color_of(UI_C_ERROR));
    ui_icon(&view_gc, UI_ICON_WARNING, 16, VIEW_PAD, y + 10);
    ui_text_box(&view_gc, ui_font(UI_FONT_BOLD), (struct ui_rect){ VIEW_PAD + 26, y, x - VIEW_PAD - 34, 36 }, "Full mode: DeviBuilder does everything without asking you", UI_ARGB(255, 32, 0, 8), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_button(x, y + 4, w, 28, off, B_FULLOFF, 0, 0);
    return y + 36;
}

/* ------------------------------------------------------------ the row over the talk, once there is something to open */
int side_bar(int y)
{
    const struct proj *p = proj_cur();
    if (FULL) y = full_bar(y);
    if (p && proj_os()) return os_bar(y);
    if (!p || !p->build) return y;
    int x = VIEW_PAD, run = app_runs(), at = y + 7, w;
    const char *a = run ? "Close it" : "Open", *b = "Go back one version", *c = p->start ? "Take out of Start" : "Add to Start";
    w = view_button_w(a, 0) + 8;
    view_button(x, at, w, 30, a, run ? B_STOPAPP : B_START, 0, run ? 0 : 1);
    x += w + 8;
    w = view_button_w(c, 0);
    view_button(x, at, w, 30, c, p->start ? B_REMOVE : B_ADD, 0, 0);
    x += w + 8;
    if (prev_build) {
        w = view_button_w(b, 0);
        view_button(x, at, w, 30, b, B_BACKTO, prev_build, 0);
        x += w + 12;
    }
    char t[48];
    ksnprintf(t, sizeof t, run ? "Version %d is running" : "Version %d", p->build);
    if (win_w - VIEW_PAD - x >= ui_text_width(ui_font(UI_FONT_SMALL), t, -1))
        ui_text_box(&view_gc, ui_font(UI_FONT_SMALL), (struct ui_rect){ x, at, win_w - VIEW_PAD - x, 30 }, t, ui_color_of(UI_C_TEXT_DIM), UI_VALIGN_MIDDLE | UI_ALIGN_RIGHT);
    ui_fill(&view_gc, 0, y + 44, win_w, 1, ui_color_of(UI_C_BORDER));
    return y + 45;
}

int side_wheel(int dy)
{
    if (hot_id != B_PROJ && hot_id != B_TALK && hot_id != B_SRC && hot_id != B_CHANGE) return 0;
    top -= dy * 60;
    view_dirty = 1;
    return 1;
}

/* ------------------------------------------------------------ the buttons */
static void nothing(struct answer *a) { if (a->rc && a->why[0]) view_say(a->why); }
static void ask_show(int what)                               /* the keeper shows it in a window of its own */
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
        if (card_on() || talk_busy) view_say("One thing at a time: wait for the answer that is still coming.");
        else ask_card(KC_NET, p->id, p->name, 0);
        return;
    }
    kp_t(&w, p->id, -1);
    ask_keeper(W_NONET, &w, nothing);
    line_add(0, "Internet taken back: %s%s", p->name, app_runs() ? ", from its next start on" : "");
    proj_refresh(0);
}

static void project(const char *to)                          /* a click on one of them */
{
    char t[40];
    if (!strcmp(to, proj_open_id)) return;
    strlcpy(t, to, sizeof t);
    if (talk_busy) view_say("The model is still answering here. Wait for it, or press Stop.");
    else proj_open(t, 0);
}

int side_press(int id, int arg)
{
    const struct proj *p = proj_cur();
    if (os_press(id, arg)) return 1;
    if (id == B_NEWAPP) new_owner();
    else if (id == B_TALK) project("");
    else if (id == B_PROJ) project(arg < nproj ? proj[arg].id : proj_open_id);
    else if (id == B_START) start_owner();
    else if (id == B_STOPAPP) stop_app();
    else if (id == B_BUILD) build_owner();
    else if (id == B_BACKTO) back_owner(arg);
    else if ((id == B_ADD || id == B_REMOVE) && p) {
        if (card_on() || talk_busy) view_say("One thing at a time: wait for the answer that is still coming.");
        else ask_card(id == B_ADD ? KC_ADD : KC_REMOVE, p->id, p->name, 0);
    } else if (id == B_NET && p) internet(p);
    else if (id == B_SRC && arg < nfiles) view_source(files[arg].name);
    else if (id == B_HIST) ask_show(KS_HISTORY);
    else if (id == B_VERSIONS) ask_show(KS_VERSIONS);
    else if (id == B_FULL || id == B_FULLOFF) full_mode(id == B_FULL);
    else return 0;
    return 1;
}
