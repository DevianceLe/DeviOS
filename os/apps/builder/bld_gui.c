/* bld_gui.c -- DeviBuilder's Window look around the talk (builder.h; the talk itself is apps/chat/chat_view.c):
 *   the sidebar at the left   DeviBuilder's mark, "New session", the projects (apps, DeviOS, the folders the owner opened) and the sessions of the shown one's project,
 *                             and at its foot Full mode, the fence and DeviBuilder's record.  x from -view_left to 0
 *   the bar at the top        the title of the talk and what it is, the model (a drop-down), Build|Plan, the panel's button
 *   the panel at the right    how much of the context the talk uses, the to-do list, the files this talk changed (a click shows the diff), the
 *                             project and its files, DeviOS's changes.  x from win_w on; the owner can close it
 * Nothing here is a right of its own: Full mode and the fence open the keeper's cards, as everywhere. */
#include "builder.h"

#define CW view_cw
#define CH view_ch
#define G (&view_gc)
#define TOP_H 56                                             /* the bar at the top */
#define ROW_H (CH + 10)                                      /* a row of a list */
#define FOOT_H (3 * 38 + 14)                                 /* the left sidebar's foot */
static int ltop, ldoc, rtop, rdoc;                           /* the sidebars: scrolled to, how high all of it is */
static struct ui_rect model_r;                               /* the model's drop-down, for its list */

static ui_color col(int c) { return view_col(c); }
static ui_color alpha(int c, int a) { return (col(c) & 0xFFFFFF) | (uint32_t)a << 24; }
static int dark(void) { struct ui_theme t; ui_theme_get(&t); return t.dark; }
static ui_color card_bg(void) { return dark() ? col(VC_ELEM) : col(VC_BG); }
static const char *title_now(void)
{
    const struct proj *p = proj_cur();
    return p ? (proj_os() ? "DeviOS itself" : p->name) : "Just talk";
}
static void what_now(char *t, int cap)                       /* under the title: how the project stands */
{
    const struct proj *p = proj_cur();
    if (p && proj_os()) { if (!os_build_at(t, cap) && !t[0]) strlcpy(t, "DeviOS's own source", (size_t)cap); }
    else if (p && p->build) ksnprintf(t, (size_t)cap, "Version %d%s%s", p->build, p->start ? " \xC2\xB7 in Start" : "", app_runs() ? " \xC2\xB7 running" : "");
    else if (p && p->folder) strlcpy(t, p->path[0] ? p->path : "A folder of yours", (size_t)cap);
    else if (p) strlcpy(t, "Not built yet", (size_t)cap);
    else strlcpy(t, "No project open", (size_t)cap);
}

/* ------------------------------------------------------------ pieces */
static int heading(int x, int y, int w, const char *t, const char *right)     /* PROJECTS             3 */
{
    const struct font *sm = view_font(UI_FONT_SMALL);
    ui_text_box(G, view_font(UI_FONT_BOLD), (struct ui_rect){ x, y, w, CH }, t, col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (right) ui_text_box(G, sm, (struct ui_rect){ x, y, w, CH }, right, col(VC_DIM), UI_VALIGN_MIDDLE | UI_ALIGN_RIGHT);
    return y + CH + 4;
}

/* a row of a list: hover, the one that is open tinted; icon, its name, a dim line under it or a hint at the right */
static int row(int x, int y, int w, int icon, const char *t, const char *sub, const char *hint, int id, int arg, int on, int y0, int y1)
{
    int h = sub ? ROW_H + 14 : ROW_H, hot = hot_id == id && hot_arg == arg;
    if (y + h > y0 && y < y1) {
        const struct font *f = view_font(on ? UI_FONT_BOLD : UI_FONT_BODY), *sm = view_font(UI_FONT_SMALL);
        if (on) view_round(x, y, w, h, 8, alpha(VC_FILL, dark() ? 0x3C : 0x24), 0);
        else if (hot) view_round(x, y, w, h, 8, col(VC_HOVER), 0);
        int tx = x + 12, r = x + w - 10;
        if (icon) { view_icon(icon, tx, y + (ROW_H - 16) / 2, 16, on ? col(VC_ACCENT) : col(VC_MUTED)); tx += 26; }
        if (hint) { int hw = ui_text_width(sm, hint, -1); ui_text_box(G, sm, (struct ui_rect){ r - hw, y, hw, ROW_H }, hint, col(VC_DIM), UI_VALIGN_MIDDLE); r -= hw + 8; }
        ui_text_box(G, f, (struct ui_rect){ tx, y, r - tx, ROW_H }, t, on || hot ? col(VC_TEXT) : col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (sub) ui_text_box(G, sm, (struct ui_rect){ tx, y + ROW_H - 6, r - tx, 18 }, sub, on ? col(VC_ACCENT) : col(VC_DIM), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (id && y >= y0 && y + h <= y1) view_hit(x, y, w, h, id, arg);
    }
    return y + h + 2;
}

static void toggle(int x, int y, int on, ui_color c)        /* a switch, drawn: what it says; the click goes to the keeper */
{
    view_round(x, y, 34, 18, 9, on ? c : col(VC_BORDER), 0);
    gfx_circle(G, 2 * (on ? x + 25 : x + 9), 2 * (y + 9), 14, UI_HEX(0xFFFFFF));
}

/* ------------------------------------------------------------ the sidebar at the left */
int sess_armed = -1;                                         /* a session's \xC3\x97 was clicked once: the second click deletes it (both looks) */
static int sess_row(int x, int y, int w, int i, int y0, int y1)      /* a session of the project: its title, when, open or not; \xC3\x97 deletes it */
{
    int tab = sess_tab(i), on = tab >= 0 && tab == sess_shown, h = ROW_H + 14, arm = sess_armed == i;
    int hot = (hot_id == B_OLD || hot_id == B_SESSDEL) && hot_arg == i;
    int ny = row(x, y, w, tab >= 0 ? VI_SPARK : VI_CLOCK, sess_title(i), arm ? "Click \xC3\x97 again to delete it" : sess_when(i), 0, B_OLD, i, on, y0, y1);
    if (y >= y0 && y + h <= y1) {
        int cx = x + w - 30, cy = y + (h - 24) / 2, xh = hot_id == B_SESSDEL && hot_arg == i;
        if (hot || arm) {
            if (xh || arm) view_round(cx, cy, 24, 24, 6, arm ? col(VC_BAD) : col(VC_HOVER), 0);
            ui_text_box(G, view_font(UI_FONT_SMALL), (struct ui_rect){ cx, cy, 24, 24 }, "\xC3\x97", arm ? UI_HEX(0xFFFFFF) : xh ? col(VC_BAD) : col(VC_DIM), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
        }
        view_hit(cx, cy, 24, 24, B_SESSDEL, i);
    }
    return ny;
}

static void left(void)
{
    if (!view_left) return;
    const struct font *f = view_font(UI_FONT_BODY);
    int X = -view_left, W = view_left, x = X + 10, w = W - 20, ty = (TOP_H - view_bh) / 2, y0 = TOP_H + 8, y1 = win_h - FOOT_H;
    ui_gc keep = view_gc;
    ui_fill(G, X, 0, W, win_h, col(VC_PANEL));
    ui_fill(G, -1, 0, 1, win_h, col(VC_BORDER));
    view_icon(VI_LOGO, X + 16, (TOP_H - 26) / 2, 26, col(VC_FILL));      /* only the mark: the window's title says the name */
    int nx = X + 54, nw = W - 64;
    view_button(nx, ty, nw, view_bh, "New session", B_NEW, 0, 0);       /* with a + before its words */
    view_icon(VI_PLUS, nx + (nw - ui_text_width(f, "New session", -1)) / 2 - 24, ty + (view_bh - 16) / 2, 16, col(VC_TEXT));
    ui_fill(G, X, TOP_H - 1, W - 1, 1, col(VC_BORDER));
    ltop = KCLAMP(ltop, 0, KMAX(ldoc - (y1 - y0), 0));
    gfx_gc_clip(G, view_gc.ox + X, view_gc.oy + y0, W - 1, y1 - y0);
    int y = y0 + 4 - ltop;
    char t[400], h[24];
    ksnprintf(h, sizeof h, "%d", nproj + 1);
    y = heading(x + 8, y, w - 16, "Projects", h);
    y = row(x, y, w, VI_CHAT, "Just talk", 0, 0, B_TALK, 0, !proj_open_id[0], y0, y1);
    for (int k = 2; k >= 0; k--) for (int i = 0; i < nproj; i++) {            /* DeviOS first, then the apps, then the folders the owner opened (the newest first) */
        int os = !strcmp(proj[i].id, DEVIOS), on = !strcmp(proj[i].id, proj_open_id);
        if ((os ? 2 : proj[i].folder ? 0 : 1) != k) continue;
        const char *sub = 0, *hint = 0;
        if (os && !on && os_build_at(t, sizeof t)) sub = t;               /* it builds while another project is open; the open one says it in the bar */
        if (k == 1 && proj[i].build) { ksnprintf(h, sizeof h, "v%d", proj[i].build); hint = h; }
        if (k == 0 && proj[i].path[0]) sub = proj[i].path;
        y = row(x, y, w, os ? VI_GEAR : k ? VI_APP : VI_FOLDER, os ? "DeviOS" : proj[i].name, sub, hint, B_PROJ, i, on, y0, y1);
    }
    y = row(x, y, w, VI_PLUS, "New app", 0, 0, B_NEWAPP, 0, 0, y0, y1);
    y = row(x, y, w, VI_FOLDER, "Open folder\xE2\x80\xA6", 0, 0, B_OPENDIR, 0, 0, y0, y1);
    y += 14;
    int ns = sess_count();
    ksnprintf(h, sizeof h, "%d", ns);
    const char *pn = proj_os() ? "DeviOS" : title_now();
    ksnprintf(t, sizeof t, "Sessions \xC2\xB7 %s", pn);
    y = heading(x + 8, y, w - 16, t, h);
    ksnprintf(t, sizeof t, "New session in %s", pn);
    y = row(x, y, w, VI_PLUS, t, 0, 0, B_NEWIN, 0, 0, y0, y1);
    if (sess_armed >= ns || (hot_id != B_SESSDEL && hot_id != B_OLD)) sess_armed = -1;            /* the mouse went away: no delete waits */
    for (int i = 0; i < ns; i++) y = sess_row(x, y, w, i, y0, y1);
    ldoc = y + ltop - y0 + 8;
    view_gc = keep;
    /* the foot: Full mode, the fence, the record */
    int fy = y1 + 7, full = FULL, out = (win_flags & KH_UNFENCED) != 0, hot;
    ui_fill(G, X, y1, W - 1, 1, col(VC_BORDER));
    hot = hot_id == (full ? B_FULLOFF : B_FULL);
    if (hot) view_round(x, fy, w, 36, 8, col(VC_HOVER), 0);
    view_icon(VI_BOLT, x + 12, fy + 10, 16, full ? col(VC_BAD) : col(VC_MUTED));
    ui_text_box(G, f, (struct ui_rect){ x + 38, fy, w - 90, 36 }, full ? "Full mode is on" : "Full mode", full ? col(VC_BAD) : col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    toggle(x + w - 46, fy + 9, full, col(VC_BAD));
    view_hit(x, fy, w, 36, full ? B_FULLOFF : B_FULL, 0);
    fy += 38;
    hot = hot_id == B_FENCE;
    if (hot) view_round(x, fy, w, 36, 8, col(VC_HOVER), 0);
    view_icon(VI_SHIELD, x + 12, fy + 10, 16, out ? col(VC_WARN) : col(VC_OK));
    ui_text_box(G, f, (struct ui_rect){ x + 38, fy, w - 90, 36 }, out ? "Outside the fence" : "Fence", col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    toggle(x + w - 46, fy + 9, !out, col(VC_OK));
    view_hit(x, fy, w, 36, B_FENCE, 0);
    fy += 38;
    hot = hot_id == B_HIST;
    if (hot) view_round(x, fy, w, 36, 8, col(VC_HOVER), 0);
    view_icon(VI_CLOCK, x + 12, fy + 10, 16, col(VC_MUTED));
    ui_text_box(G, f, (struct ui_rect){ x + 38, fy, w - 50, 36 }, "What DeviBuilder did", col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, fy, w, 36, B_HIST, 0);
}

/* ------------------------------------------------------------ the panel at the right */
static int card(int x, int y, int w, int h, const char *t, const char *right, int y0, int y1, int draw)
{
    if (!draw || y + h < y0 || y > y1) return y + 12 + CH;
    view_round(x, y, w, h, 10, card_bg(), col(VC_BORDER));
    return heading(x + 14, y + 10, w - 28, t, right);
}

static int context_card(int x, int y, int w, int y0, int y1)
{
    char t[80], n[24], m[24], pc[16] = "";
    int h = 12 + CH + 4 + 10 + 6 + 8 + CH + 10, at = 0;
    if (talk_ctx && talk_ctx_max) { at = (int)KMIN((int64_t)talk_ctx * 100 / talk_ctx_max, 100); ksnprintf(pc, sizeof pc, "%d%%", at); }
    int yy = card(x, y, w, h, "Context", pc[0] ? pc : 0, y0, y1, 1);
    if (y + h < y0 || y > y1) return y + h + 12;
    int bx = x + 14, bw = w - 28;
    view_round(bx, yy + 6, bw, 6, 3, col(VC_BORDER), 0);
    if (at) view_round(bx, yy + 6, KMAX(bw * at / 100, 6), 6, 3, at > 90 ? col(VC_BAD) : at > 75 ? col(VC_WARN) : col(VC_FILL), 0);
    if (talk_ctx) {
        thousands(n, sizeof n, talk_ctx);
        if (talk_ctx_max) { thousands(m, sizeof m, talk_ctx_max); ksnprintf(t, sizeof t, "%s of %s tokens", n, m); }
        else ksnprintf(t, sizeof t, "%s tokens", n);
    } else strlcpy(t, "Nothing sent yet", sizeof t);
    ui_text_box(G, view_font(UI_FONT_SMALL), (struct ui_rect){ bx, yy + 20, bw, CH }, t, col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return y + h + 12;
}

/* a to-do's words, wrapped as ui_text_box wraps them, each line drawn on its own (g 0: only measured); a done one has every line struck
 * through at that line's width.  Returns the height.  The Terminal look's sidebar (bld_side.c) draws its to-dos with it too */
int todo_words(ui_gc *g, const struct font *f, int x, int y, int w, const char *s, ui_color c, int strike)
{
    int n = (int)strlen(s), lh = ui_font_height(f), h = 0, i = 0;
    while (i < n) {
        const char *nl = memchr(s + i, '\n', (size_t)(n - i));
        int pe = nl ? (int)(nl - s) : n, k = ui_text_fit(f, s + i, pe - i, w), e = i + k, next;
        if (e < pe) {                                        /* too long: back to the last space, or the word is cut where it ends */
            int sp = e;
            while (sp > i && s[sp] != ' ') sp--;
            if (sp > i) e = sp;
            else if (e == i) e = i + 1;
            while (e < pe && (s[e] & 0xC0) == 0x80) e++;    /* never inside a letter */
            next = e < pe && s[e] == ' ' ? e + 1 : e;
        } else next = pe + 1;
        if (g) {
            ui_text(g, f, x, y + h, s + i, e - i, c);
            int lw = ui_text_width(f, s + i, e - i);
            if (strike && lw) ui_fill(g, x, y + h + lh / 2 + 1, lw, 1, c);
        }
        h += lh;
        i = next;
    }
    return h ? h : lh;
}

static int todo_card(int x, int y, int w, int y0, int y1)
{
    char t[24];
    int done = 0, tw = w - 28 - 28, hs[TODO_MAX], h = 12 + CH + 4 + 8;
    for (int i = 0; i < ntodo; i++) {                        /* each takes all its lines, in the font it is drawn with */
        done += todos[i].st == 2;
        hs[i] = KMAX(todo_words(0, view_font(todos[i].st == 1 ? UI_FONT_BOLD : UI_FONT_BODY), 0, 0, tw, todos[i].text, 0, 0), 16) + 8;
        h += hs[i];
    }
    ksnprintf(t, sizeof t, "%d/%d", done, ntodo);
    int yy = card(x, y, w, h, "To-do", t, y0, y1, 1);
    if (y + h < y0 || y > y1) return y + h + 12;
    for (int i = 0; i < ntodo; i++) {
        const struct todo *d = &todos[i];
        const struct font *f = view_font(d->st == 1 ? UI_FONT_BOLD : UI_FONT_BODY);
        int bx = x + 14, by = yy + 4 + (ui_font_height(f) - 16) / 2 - 1;
        if (d->st == 2) { view_round(bx, by, 16, 16, 4, col(VC_OK), 0); view_icon(VI_CHECK, bx, by, 16, UI_HEX(0xFFFFFF)); }
        else if (d->st == 1) { view_round(bx, by, 16, 16, 4, 0, col(VC_ACCENT)); view_round(bx + 4, by + 4, 8, 8, 2, col(VC_ACCENT), 0); }
        else view_round(bx, by, 16, 16, 4, 0, col(VC_DIM));
        ui_color c = d->st == 2 ? col(VC_DIM) : d->st == 1 ? col(VC_TEXT) : col(VC_MUTED);
        todo_words(G, f, bx + 28, yy + 3, tw, d->text, c, d->st == 2);
        yy += hs[i];
    }
    return y + h + 12;
}

static int file_line(int x, int y, int w, const char *name, int add, int del, int id, int arg, int y0, int y1)   /* main.c       +12 -3 */
{
    const struct font *f = view_font(UI_FONT_BODY), *sm = view_font(UI_FONT_SMALL);
    char a[16] = "", d[16] = "";
    int hot = id && hot_id == id && hot_arg == arg, r = x + w - 8;
    if (y + ROW_H > y0 && y < y1) {
        if (hot) view_round(x, y, w, ROW_H, 6, col(VC_HOVER), 0);
        view_icon(VI_FILE, x + 8, y + (ROW_H - 16) / 2, 16, col(VC_MUTED));
        if (del) { ksnprintf(d, sizeof d, "-%d", del); r -= ui_text_width(sm, d, -1); ui_text_box(G, sm, (struct ui_rect){ r, y, 60, ROW_H }, d, col(VC_BAD), UI_VALIGN_MIDDLE); r -= 6; }
        if (add) { ksnprintf(a, sizeof a, "+%d", add); r -= ui_text_width(sm, a, -1); ui_text_box(G, sm, (struct ui_rect){ r, y, 60, ROW_H }, a, col(VC_OK), UI_VALIGN_MIDDLE); r -= 6; }
        const char *b = strrchr(name, '/');
        ui_text_box(G, f, (struct ui_rect){ x + 32, y, r - x - 38, ROW_H }, b ? b + 1 : name, hot ? col(VC_TEXT) : col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (id && y >= y0 && y + ROW_H <= y1) view_hit(x, y, w, ROW_H, id, arg);
    }
    return y + ROW_H;
}

static int changes_card(int x, int y, int w, int y0, int y1)
{
    char t[40];
    int sa = 0, sd = 0, h = 12 + CH + 4 + 10 + (ntal ? ntal * ROW_H : CH + 4);
    for (int j = 0; j < ntal; j++) { sa += tal[j].add; sd += tal[j].del; }
    ksnprintf(t, sizeof t, ntal ? "+%d -%d" : "", sa, sd);
    int yy = card(x, y, w, h, "Changes", ntal ? t : 0, y0, y1, 1);
    if (y + h < y0 || y > y1) return y + h + 12;
    if (!ntal) ui_text_box(G, view_font(UI_FONT_SMALL), (struct ui_rect){ x + 14, yy, w - 28, CH }, "Nothing changed in this session", col(VC_DIM), UI_VALIGN_MIDDLE);
    for (int j = 0; j < ntal; j++) yy = file_line(x + 6, yy, w - 12, tal[j].name, tal[j].add, tal[j].del, B_DIFF, j, y0, y1);
    return y + h + 12;
}

static int plink(int x, int y, int w, int icon, const char *t, int id, int arg, int y0, int y1)
{
    return row(x, y, w, icon, t, 0, 0, id, arg, 0, y0, y1);
}

static int project_card(int x, int y, int w, const struct proj *p, int y0, int y1)
{
    char t[400], v[40];
    int nl = p->folder ? 1 : 4 + (last_build ? 1 : 0), h = 12 + CH + 4 + CH + 6 + nl * (ROW_H + 2) + (nfiles ? 8 + CH + nfiles * ROW_H : 0) + 10;
    int yy = card(x, y, w, h, p->name, 0, y0, y1, 1);
    if (y + h < y0 || y > y1) return y + h + 12;
    what_now(t, sizeof t);
    ui_text_box(G, view_font(UI_FONT_SMALL), (struct ui_rect){ x + 14, yy - 4, w - 28, CH }, t, col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    yy += CH + 2;
    if (last_build && !p->folder) { ksnprintf(v, sizeof v, "Go to version %d, the newest", last_build); yy = plink(x + 6, yy, w - 12, VI_CLOCK, v, B_BACKTO, last_build, y0, y1); }
    if (p->folder) yy = plink(x + 6, yy, w - 12, VI_CROSS, "Forget this folder (its files stay)", B_FORGET, 0, y0, y1);     /* out of the list, no card */
    else {
        yy = plink(x + 6, yy, w - 12, VI_TERMINAL, p->build ? "Build it again" : "Build it", B_BUILD, 0, y0, y1);
        yy = plink(x + 6, yy, w - 12, VI_GLOBE, p->net ? "Internet: yes \xC2\xB7 take it back" : "Internet: no \xC2\xB7 allow it", B_NET, 0, y0, y1);
        yy = plink(x + 6, yy, w - 12, VI_SHIELD, p->out ? "Outside the fence \xC2\xB7 put the fence back" : "Fence: on \xC2\xB7 run it outside", B_OUT, 0, y0, y1);
        yy = plink(x + 6, yy, w - 12, VI_CROSS, "Delete this project", B_DELPROJ, 0, y0, y1);     /* the keeper's card asks first (bld_proj.c) */
    }
    if (nfiles) {
        yy = heading(x + 14, yy + 6, w - 28, "Files", 0);
        for (int k = 0; k < nfiles; k++) yy = file_line(x + 6, yy, w - 12, files[k].name, 0, 0, B_SRC, k, y0, y1);
    }
    return y + h + 12;
}

static void right(void)
{
    if (!view_right) return;
    const struct proj *p = proj_cur();
    int X = win_w, W = view_right, x = X + 12, w = W - 24, y0 = TOP_H, y1 = win_h;
    ui_gc keep = view_gc;
    ui_fill(G, X, 0, W, win_h, col(VC_PANEL));
    ui_fill(G, X, 0, 1, win_h, col(VC_BORDER));
    ui_text_box(G, view_font(UI_FONT_BOLD), (struct ui_rect){ x + 4, 0, w - 40, TOP_H }, "This session", col(VC_TEXT), UI_VALIGN_MIDDLE);
    int hot = hot_id == B_PANEL;
    if (hot) view_round(X + W - 44, (TOP_H - 32) / 2, 32, 32, 8, col(VC_HOVER), 0);
    view_icon(VI_PANEL, X + W - 44 + 8, (TOP_H - 16) / 2, 16, hot ? col(VC_TEXT) : col(VC_MUTED));
    view_hit(X + W - 44, (TOP_H - 32) / 2, 32, 32, B_PANEL, 0);
    ui_fill(G, X + 1, TOP_H - 1, W - 1, 1, col(VC_BORDER));
    rtop = KCLAMP(rtop, 0, KMAX(rdoc - (y1 - y0), 0));
    gfx_gc_clip(G, view_gc.ox + X + 1, view_gc.oy + y0, W - 1, y1 - y0);
    int y = y0 + 12 - rtop;
    tally();
    y = context_card(x, y, w, y0, y1);
    if (ntodo) y = todo_card(x, y, w, y0, y1);
    y = changes_card(x, y, w, y0, y1);
    if (p && !proj_os()) y = project_card(x, y, w, p, y0, y1);
    if (p && proj_os()) {
        y = heading(x + 4, y, w - 8, "Your changes of DeviOS", 0);
        y = os_side(y) + 8;
        if (nfiles) {
            y = heading(x + 4, y, w - 8, "Modified files", 0);
            for (int k = 0; k < nfiles; k++) y = file_line(x, y, w, files[k].name, 0, 0, B_SRC, k, y0, y1);
        }
    }
    rdoc = y + rtop - y0 + 12;
    view_gc = keep;
}

void gui_side(void) { left(); right(); }

/* ------------------------------------------------------------ the bar at the top, and the rows under it */
static int full_banner(int y)                                /* Full mode: over every talk as long as it is on */
{
    static const char off[] = "Turn it off";
    int x = view_col_x, w = view_col_w, h = view_bh + 16, bw = view_button_w(off, 0);
    view_round(x, y + 8, w, h, 10, alpha(VC_BAD, 0x26), alpha(VC_BAD, 0x90));
    view_icon(VI_BOLT, x + 14, y + 8 + (h - 16) / 2, 16, col(VC_BAD));
    ui_text_box(G, view_font(UI_FONT_BOLD), (struct ui_rect){ x + 40, y + 8, w - 60 - bw, h }, "Full mode: DeviBuilder does everything without asking you", col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_button(x + w - 8 - bw, y + 16, bw, view_bh, off, B_FULLOFF, 0, 3);
    return y + h + 12;
}

/* the open project's buttons, in the bar at the top: the app's Open, Add to Start, Go back one version; DeviOS's are os_buttons() */
static int app_buttons(struct tbtn *b, const struct proj *p)
{
    int n = 0;
    b[n++] = app_runs() ? (struct tbtn){ "Close it", B_STOPAPP, 0, 0 } : (struct tbtn){ "Open", B_START, 0, 1 };
    b[n++] = p->start ? (struct tbtn){ "Take out of Start", B_REMOVE, 0, 0 } : (struct tbtn){ "Add to Start", B_ADD, 0, 0 };
    if (prev_build) b[n++] = (struct tbtn){ "Go back one version", B_BACKTO, prev_build, 0 };
    return n;
}
static int waits(int id) { return (talk_busy || card_on()) && (id == B_BRINGALL || id == B_OFFER || id == B_ADD || id == B_REMOVE); }   /* the keeper's: after the answer */
static int buttons_w(const struct tbtn *b, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++) w += view_button_w(b[i].t, b[i].style) + (i ? 8 : 0);
    return w;
}
static void buttons_at(int x, int y, const struct tbtn *b, int n)
{
    for (int i = 0; i < n; i++) {
        int w = view_button_w(b[i].t, b[i].style);
        view_button(x, y, w, view_bh, b[i].t, b[i].id, b[i].arg, waits(b[i].id) ? 4 : b[i].style);
        x += w + 8;
    }
}

int gui_top(int y)                                           /* the bar: the title, one line about the project, its buttons, the model, Build|Plan */
{
    const struct proj *p = proj_cur();
    const struct font *b = view_font(UI_FONT_BOLD), *sm = view_font(UI_FONT_SMALL);
    int x = 20, r = win_w - 16, mid = y + TOP_H / 2, hot;
    char t[400];
    ui_fill(G, 0, y, win_w, TOP_H, col(VC_BG));
    ui_fill(G, 0, y + TOP_H - 1, win_w, 1, col(VC_BORDER));
    if (!view_right) {                                       /* the panel's button */
        hot = hot_id == B_PANEL;
        if (hot) view_round(r - 32, mid - 16, 32, 32, 8, col(VC_HOVER), 0);
        view_icon(VI_PANEL, r - 24, mid - 8, 16, hot ? col(VC_TEXT) : col(VC_MUTED));
        view_hit(r - 32, mid - 16, 32, 32, B_PANEL, 0);
        r -= 40;
    }
    if (!view_left) {                                        /* no sidebar at the left: "New session" here */
        hot = hot_id == B_NEW;
        if (hot) view_round(x - 6, mid - 16, 32, 32, 8, col(VC_HOVER), 0);
        view_icon(VI_PLUS, x + 2, mid - 8, 16, hot ? col(VC_TEXT) : col(VC_MUTED));
        view_hit(x - 6, mid - 16, 32, 32, B_NEW, 0);
        x += 36;
    }
    int sw = 64, sx = r - 2 * sw;                            /* Build | Plan */
    view_round(sx, mid - 16, 2 * sw, 32, 9, col(VC_PANEL), col(VC_BORDER));
    for (int k = 0; k < 2; k++) {
        int on = talk_agent == k, hk = hot_id == B_SEG && hot_arg == k;
        ui_color c = view_col(k ? VC_PLAN : VC_ACCENT);
        if (on) view_round(sx + 3 + k * sw, mid - 13, sw - 6, 26, 7, dark() ? alpha(k ? VC_PLAN : VC_ACCENT, 0x40) : card_bg(), on && !dark() ? col(VC_BORDER) : 0);
        else if (hk) view_round(sx + 3 + k * sw, mid - 13, sw - 6, 26, 7, col(VC_HOVER), 0);
        ui_text_box(G, on ? b : view_font(UI_FONT_BODY), (struct ui_rect){ sx + k * sw, mid - 13, sw, 26 }, k ? "Plan" : "Build", on ? c : col(VC_MUTED), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
        view_hit(sx + 3 + k * sw, mid - 13, sw - 6, 26, B_SEG, k);
    }
    r = sx - 10;
    /* the project's buttons stand here too, so that the talk keeps its height; the model gives way first (the input names it too), and only a
     * narrow window puts the buttons in a row under the bar */
    struct tbtn bt[4];
    int nb = p && proj_os() ? os_buttons(bt) : p && p->build ? app_buttons(bt, p) : 0, bbw = nb ? buttons_w(bt, nb) + 12 : 0, room = 170;
    const char *mo = model_name();                           /* the model: a drop-down */
    if (!mo || !*mo) mo = "Model not reached yet";          /* none named, and the server has not said which it runs (model_name) */
    int mw = KMIN(ui_text_width(sm, mo, -1), 200), bw = mw + 26 + 26;
    int inbar = r - bbw >= x + room, model = inbar ? r - bbw - bw - 10 >= x + room : r - bw > x + 140;
    model_r.w = 0;
    if (model) {
        hot = hot_id == B_MODELS;
        model_r = (struct ui_rect){ r - bw, mid - 16, bw, 32 };
        view_round(r - bw, mid - 16, bw, 32, 8, hot ? col(VC_HOVER) : card_bg(), col(VC_BORDER));
        view_icon(VI_CHIP, r - bw + 8, mid - 8, 16, col(VC_MUTED));
        ui_text_box(G, sm, (struct ui_rect){ r - bw + 30, mid - 16, mw, 32 }, mo, col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_icon(VI_CHEV_D, r - 20, mid - 6, 12, col(VC_MUTED));
        view_hit(r - bw, mid - 16, bw, 32, B_MODELS, 0);
        r -= bw + 10;
    }
    if (nb && inbar) { buttons_at(r - bbw + 12, mid - view_bh / 2, bt, nb); r -= bbw; }
    int at = p && proj_os() && os_build_at(t, sizeof t), tx = x;          /* the line under the title: once, and cut with "..." */
    what_now(t, sizeof t);
    ui_text_box(G, b, (struct ui_rect){ x, y + 9, r - x, CH }, title_now(), col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (at) { gui_spinner(G, x, y + 9 + CH - 2 + 3, 12, col(VC_ACCENT), (int)(clock_ms() / 100 % 8)); tx += 18; }
    ui_text_box(G, sm, (struct ui_rect){ tx, y + 9 + CH - 2, r - tx, 18 }, t, at ? col(VC_ACCENT) : col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    y += TOP_H;
    if (FULL) y = full_banner(y);
    y = sess_tabs(y);
    if (nb && !inbar) { buttons_at(view_col_x, y + 10, bt, nb); y += view_bh + 20; }
    return y;
}

/* ------------------------------------------------------------ the wheel and the buttons */
int gui_wheel(int dy)
{
    if (view_mx < 0 && view_mx > -view_left) { ltop -= dy * 3 * CH; view_dirty = 1; return 1; }
    if (view_mx >= win_w && view_mx < win_w + view_right) { rtop -= dy * 3 * CH; view_dirty = 1; return 1; }
    return 0;
}

void gui_diff(const char *file)                              /* the calls of this talk that wrote the file, each its part of the diff */
{
    static struct sb text;
    char t[160];
    sb_free(&text);
    for (int i = 0; i < nmsg; i++) {
        struct look *k = msgs[i].lk;
        if (msgs[i].who != W_LOOK || !k || (!k->add && !k->del)) continue;
        struct sb f = { 0 };
        arg_text(k, "file", &f);
        if (f.p && !strcmp(f.p, file)) {
            sb_fmt(&text, "@@ %s\n", msgs[i].t.p ? msgs[i].t.p : file);
            if (k->show.n) { sb_put(&text, k->show.p, k->show.n); if (k->show.p[k->show.n - 1] != '\n') sb_put(&text, "\n", 1); }
            sb_put(&text, "\n", 1);
        }
        sb_free(&f);
    }
    if (!text.n) { view_say("This file was not changed in this session."); return; }
    ksnprintf(t, sizeof t, "%s: what this session changed", file);
    view_diff(t, &text);
}

int gui_press(int id, int arg)
{
    if (id == B_OLD) { sess_armed = -1; sess_open(arg); }
    else if (id == B_SESSDEL) {
        /* The second click deletes only when it stands alone: a click within 300 ms of the one before it on a × (a double click, a button that
         * repeats) is never the yes. Each pair deleted the row under the
         * pointer, the next one slid there, and 42 sessions went, the long DeviOS talk among them. */
        static uint64_t last, armed_at;
        uint64_t now = clock_ms();
        int stream = now - last < 300;
        last = now;
        if (sess_armed != arg) { sess_armed = arg; armed_at = now; }
        else if (!stream && now - armed_at >= 300) { sess_armed = -1; sess_del(arg); }
        view_dirty = 1;
    }
    else if (id == B_NEWIN) proj_new_session();
    else if (id == B_OPENDIR) proj_open_folder();
    else if (id == B_FORGET) proj_forget(proj_open_id);
    else if (id == B_DIFF && arg >= 0 && arg < ntal) gui_diff(tal[arg].name);
    else if (id == B_MODELS) {
        if (model_r.w && view_look == LOOK_WINDOW && view_my < TOP_H) view_pick_anchor(model_r.x + model_r.w - KMAX(model_r.w, 320), model_r.y + model_r.h + 6, KMAX(model_r.w, 320));
        cmds_do("models");
    } else return 0;
    return 1;
}
