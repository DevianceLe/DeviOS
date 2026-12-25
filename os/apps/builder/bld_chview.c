/* bld_chview.c -- the project DeviOS at the left and over its talk (builder.h): the owner's changes by name, how each stands, and its buttons. */
#include "builder.h"

static int sel = -1;                                         /* the change whose buttons are shown */

static int color_of(int state) { return state == OWN_GIVEN_UP ? UI_C_ERROR : state == OWN_TRIED || state == OWN_ASKING || state == OWN_BEHIND ? UI_C_ACCENT : UI_C_TEXT_DIM; }

static int behind(void) { int n = 0; for (int i = 0; i < nchanges; i++) n += changes[i].state == OWN_BEHIND; return n; }
static int is_in(const struct change *c) { return c->state == OWN_TRIED || c->state == OWN_ASKING || c->state == OWN_KEPT; }
static int any_in(void) { for (int i = 0; i < nchanges; i++) if (is_in(&changes[i])) return 1; return 0; }

int os_side(int y)                                          /* below the open "DeviOS"; returns where it ends */
{
    if (proj_loading()) return side_text(y, proj_loading(), UI_FONT_SMALL, UI_C_ACCENT) + 8;
    if (!nchanges) y = side_text(y, "Nothing changed yet", UI_FONT_SMALL, UI_C_TEXT_DIM);
    for (int i = nchanges - 1; i >= 0; i--) {                /* the newest first */
        const struct change *c = &changes[i];
        y = side_row(y, c->name, B_CHANGE, c->id, sel == c->id) - 8;
        y = side_text(y, change_state(c), UI_FONT_SMALL, color_of(c->state));
        if (sel != c->id) continue;
        y = side_link(y, "What it changes", B_WHAT, c->id);
        if (is_in(c)) y = side_link(y, "Take it back", B_TAKEBACK, c->id);
        if (c->state == OWN_BEHIND) y = side_link(y, "Bring it over to the new DeviOS", B_BRING, c->id);
    }
    y += 4;
    if (behind() > 1) y = side_link(y, "Bring all over", B_BRINGALL, 0);
    if (any_in()) y = side_link(y, "Take all back", B_ALLBACK, 0);
    y = side_link(y, "Versions of DeviBuilder", B_VERSIONS, 0);
    for (int i = 0; i < nfiles; i++) {
        const char *b = strrchr(files[i].name, '/');
        if (!i) y = side_text(y + 6, "Changed files", UI_FONT_SMALL, UI_C_TEXT_DIM);
        y = side_link(y, b ? b + 1 : files[i].name, B_SRC, i);
    }
    return y + 8;
}

int os_bar(int y)                                           /* the row over the talk; returns its bottom */
{
    int x = VIEW_PAD, top = y + 7, w;
    char t[120];
    int at = os_build_at(t, sizeof t);
    if (!change_open && !behind() && !t[0]) return y;
    if (behind()) {
        w = view_button_w("Bring my changes over", 0) + 8;
        view_button(x, top, w, 30, "Bring my changes over", B_BRINGALL, 0, 1);
        x += w + 8;
    }
    if (change_open && !at) {
        w = view_button_w("Build it", 0) + 8;
        view_button(x, top, w, 30, "Build it", B_BUILD, 0, 0);
        x += w + 8;
    }
    if (change_open && os_build_no() && !at) {
        w = view_button_w("Put it in", 0) + 8;
        view_button(x, top, w, 30, "Put it in", B_OFFER, 0, 1);
        x += w + 8;
    }
    ui_text_box(&view_gc, ui_font(UI_FONT_SMALL), (struct ui_rect){ x, top, win_w - VIEW_PAD - x, 30 }, t, ui_color_of(at ? UI_C_TEXT : UI_C_TEXT_DIM), UI_VALIGN_MIDDLE | UI_ALIGN_RIGHT | UI_TEXT_ELLIPSIS);
    ui_fill(&view_gc, 0, y + 44, win_w, 1, ui_color_of(UI_C_BORDER));
    return y + 45;
}

static void what(int id)                                     /* a click on "What it changes" */
{
    static struct sb text;
    const struct change *c = change_find(id);
    if (!c) return;
    sb_free(&text);
    sb_fmt(&text, "%s\n\n%s. Made on Build %d of DeviOS.\n", c->name, change_state(c), c->base);
    if (c->kinds) sb_fmt(&text, "It changes %s%s%s%s.\n", c->kinds & 1 << OWN_PROGRAM ? "programs" : "", c->kinds & 1 << OWN_ADDON ? c->kinds & 1 << OWN_PROGRAM ? " and add-ons of the kernel" : "add-ons of the kernel" : "",
                         c->kinds & 1 << OWN_CORE && c->kinds & (1 << OWN_PROGRAM | 1 << OWN_ADDON) ? " and " : "", c->kinds & 1 << OWN_CORE ? "the kernel's core" : "");
    if (c->flags & OWN_F_RESTART) sb_put(&text, "It needs a restart.\n", -1);
    if (c->flags & OWN_F_DISK) sb_put(&text, "It is about writing to the drive: a mistake there can damage files.\n", -1);
    if (c->flags & OWN_F_PROTECTS) sb_put(&text, "It changes something that protects this computer.\n", -1);
    if (id == change_open) { sb_put(&text, "\nThe parts of DeviOS that hang on it:\n", -1); os_parts(&text); }
    view_over("One of your changes of DeviOS", &text, 0);
}

int os_press(int id, int arg)
{
    if (id == B_TAKEBACK || id == B_ALLBACK || id == B_BRING || id == B_BRINGALL || id == B_OFFER) view_over(0, 0, 0);
    if (id == B_CHANGE) sel = sel == arg ? -1 : arg;
    else if (id == B_WHAT) what(arg);
    else if (id == B_TAKEBACK) os_back(arg);
    else if (id == B_ALLBACK) os_back(0);
    else if (id == B_BRING) os_bring(arg);
    else if (id == B_BRINGALL) os_bring(0);
    else if (id == B_OFFER) os_offer();
    else return 0;
    return 1;
}
