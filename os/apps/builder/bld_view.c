/* bld_view.c -- what stands above the input in DeviBuilder (builder.h): the things that can go along with a question, and what waits for the
 * owner's click.  A click on one of them shows exactly what will be sent.  And the ideas in the empty window.  The Window look puts the attach
 * buttons into the composer (attach_list), and draws the rest as rounded cards and real buttons. */
#include "builder.h"
#include "ui_clip.h"

#define WIN (view_look == LOOK_WINDOW)
#define LX (WIN ? view_col_x : VIEW_PAD)                    /* where the column of the talk begins, and how wide it is */
#define LW (WIN ? view_col_w : win_w - 2 * VIEW_PAD)
static int dark(void) { struct ui_theme t; ui_theme_get(&t); return t.dark; }

int attach_list(int i)                                       /* the composer's buttons: the screen, a file, this computer, the clipboard when it has text */
{
    static const int b[] = { B_SCREEN, B_FILE, B_COMPUTER, B_CLIP };
    if (i == 3 && !win_clip && !ui_clip_has_text()) return 0;
    return i >= 0 && i < 4 ? b[i] : 0;
}

static int shown(int i)
{
    const void *o = view_over_is();
    return o && (o == &pend[i].data || o == &pend[i].pic);
}

/* ------------------------------------------------------------ the empty window: something to click */
int ideas(int y, int w, int draw)                            /* a list of ideas, one a line; returns its height */
{
    int n = 0, cw = view_cw, ch = view_ch, tw = KMIN(w - 4 * cw, 64 * cw), x = VIEW_PAD + (w - tw) / 2;
    while (idea[n].t) n++;
    if (proj_cur()) return 0;                                /* a project knows what it is about */
    if (WIN) {                                               /* cards, two in a row */
        int cols = w >= 520 ? 2 : 1, gw = KMIN(w, 620), cwid = (gw - (cols - 1) * 10) / cols, ch_ = view_bh + 12, rows = (n + cols - 1) / cols;
        x = view_col_x + (w - gw) / 2;
        for (int i = 0; draw && i < n; i++) {
            int cx = x + i % cols * (cwid + 10), cy = y + i / cols * (ch_ + 10), hot = hot_id == B_IDEA && hot_arg == i;
            view_round(cx, cy, cwid, ch_, 10, hot ? view_col(VC_HOVER) : dark() ? view_col(VC_ELEM) : view_col(VC_BG), view_col(VC_BORDER));
            view_icon(VI_SPARK, cx + 14, cy + (ch_ - 16) / 2, 16, hot ? view_col(VC_ACCENT) : view_col(VC_MUTED));
            ui_text_box(&view_gc, view_font(UI_FONT_BODY), (struct ui_rect){ cx + 40, cy, cwid - 52, ch_ }, idea[i].t, hot ? view_col(VC_TEXT) : view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            view_hit(cx, cy, cwid, ch_, B_IDEA, i);
        }
        return rows * (ch_ + 10) + ch / 2;
    }
    for (int i = 0; draw && i < n; i++) {
        int yy = y + i * ch, hot = hot_id == B_IDEA && hot_arg == i;
        ui_text(&view_gc, view_font(UI_FONT_BODY), x, yy, "\xE2\x86\x92", -1, hot ? view_agent_col() : view_col(VC_DIM));
        ui_text_box(&view_gc, view_font(UI_FONT_BODY), (struct ui_rect){ x + 2 * cw, yy, tw - 2 * cw, ch }, idea[i].t, hot ? view_col(VC_ACCENT) : view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x, yy, KMIN(tw, 2 * cw + ui_text_width(view_font(UI_FONT_BODY), idea[i].t, -1)), ch, B_IDEA, i);
    }
    return n * ch + ch / 2;
}

/* ------------------------------------------------------------ from the bottom up: the buttons, then the chips, then what waits.  Each returns its top */
#define CH view_ch
#define CW view_cw

static int buttons(int bottom)                               /* one line: what can go along with the question, as links; what is ready, as buttons */
{
    static const struct { const char *t; int id; } b[] = { { "+ screen", B_SCREEN }, { "+ file", B_FILE }, { "+ computer", B_COMPUTER }, { "+ clipboard", B_CLIP } };
    if (WIN) {                                               /* the attach buttons are in the composer: here only what is ready */
        int x = LX, y = bottom - view_bh, any = 0;
        if (mend_ready()) { int w = view_button_w("Let it be mended", 1); view_button(x, y, w, view_bh, "Let it be mended", B_MEND, 0, 1); x += w + 8; any = 1; }
        if (os_wish_ready()) { int w = view_button_w("Change DeviOS", 1); view_button(x, y, w, view_bh, "Change DeviOS", B_WISH, 0, 1); any = 1; }
        return any ? y - 8 : bottom;
    }
    int y = bottom - CH, x = VIEW_PAD;
    if (mend_ready()) {
        int w = view_button_w("Let it be mended", 1);
        view_button(x, y, w, CH, "Let it be mended", B_MEND, 0, 1);
        x += w + CW;
    }
    if (os_wish_ready()) {
        int w = view_button_w("Change DeviOS", 1);
        view_button(x, y, w, CH, "Change DeviOS", B_WISH, 0, 1);
        x += w + CW;
    }
    for (int i = 0; i < (int)KARRAY_SIZE(b); i++) {
        int w = view_button_w(b[i].t, 2);
        if (b[i].id == B_CLIP && !win_clip && !ui_clip_has_text()) continue;
        if (x + w > win_w - VIEW_PAD) { x = VIEW_PAD; y -= CH; }
        view_button(x, y, w, CH, b[i].t, b[i].id, 0, 2);
        x += w + 2 * CW;
    }
    return y;
}

static int front_button(int y)                               /* a picture of the screen: all of it, or its front window only */
{
    const char *f = attach_front_title();
    char t[120];
    for (int i = 0; f && i < npend; i++) if (pend[i].screen) {
        if (pend[i].screen == 1) ksnprintf(t, sizeof t, "send only the front window (%s)", f);
        else strlcpy(t, "send the whole screen", sizeof t);
        y -= CH;
        view_button(LX, y, KMIN(view_button_w(t, 2), LW), CH, t, B_FRONT, i, 2);
    }
    return y;
}

#define CHIP_H (2 * CH)
static void chip(int i, int x, int y, int w)                 /* what goes along: a block with a bar, its name, what it is, and x */
{
    struct att *a = &pend[i];
    int tx = x + 2 * CW, on = shown(i) || (hot_id == B_CHIP && hot_arg == i);
    if (WIN) {                                               /* a rounded chip: the picture or an icon, the name, what it is, and x */
        view_round(x, y, w, CHIP_H, 10, on ? view_col(VC_HOVER) : dark() ? view_col(VC_ELEM) : view_col(VC_BG), on ? view_agent_col() : view_col(VC_BORDER));
        tx = x + 12;
        if (a->pic.px) {
            int h = CHIP_H - 12, pw = KMIN((int)((int64_t)a->pic.w * h / a->pic.h), 64);
            ui_image_scaled(&view_gc, tx, y + 6, KMAX(pw, 4), h, &a->pic);
            tx += pw + 10;
        } else { view_icon(a->screen ? VI_SCREEN : !strcmp(a->name, "This computer") ? VI_CHIP : VI_FILE, tx, y + (CHIP_H - 16) / 2, 16, view_col(VC_MUTED)); tx += 26; }
        ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ tx, y + 4, x + w - 40 - tx, CH }, a->name, view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        ui_text_box(&view_gc, view_font(UI_FONT_SMALL), (struct ui_rect){ tx, y + CH, x + w - 40 - tx, CH - 6 }, a->about, view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x, y, w - 36, CHIP_H, B_CHIP, i);
        int hx = hot_id == B_UNCHIP && hot_arg == i;
        if (hx) view_round(x + w - 34, y + (CHIP_H - 26) / 2, 26, 26, 6, view_col(VC_HOVER), 0);
        view_icon(VI_CROSS, x + w - 34 + 5, y + (CHIP_H - 16) / 2, 16, hx ? view_col(VC_TEXT) : view_col(VC_MUTED));
        view_hit(x + w - 34, y + (CHIP_H - 26) / 2, 26, 26, B_UNCHIP, i);
        return;
    }
    ui_fill(&view_gc, x, y, w, CHIP_H, view_col(VC_ELEM));
    ui_fill(&view_gc, x, y, 3, CHIP_H, on ? view_agent_col() : view_col(VC_BORDER));
    if (a->pic.px) {
        int h = CHIP_H - 8, pw = KMIN((int)((int64_t)a->pic.w * h / a->pic.h), 64);
        ui_image_scaled(&view_gc, tx, y + 4, KMAX(pw, 4), h, &a->pic);
        tx += pw + CW;
    }
    ui_text_box(&view_gc, view_font(UI_FONT_BOLD), (struct ui_rect){ tx, y, x + w - 4 * CW - tx, CH }, a->name, view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    ui_text_box(&view_gc, view_font(UI_FONT_BODY), (struct ui_rect){ tx, y + CH, x + w - 4 * CW - tx, CH }, a->about, view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, w - 3 * CW, CHIP_H, B_CHIP, i);
    view_button(x + w - 3 * CW, y + CH / 2, 2 * CW, CH, "\xC3\x97", B_UNCHIP, i, 0);
}

/* A card waits, inline as a terminal agent asks: what, and Allow once / Always / Reject.  The yes is a click on the keeper's own card and nowhere
 * else (a changed DeviBuilder could click here): Allow once and Always bring that card on top, Reject is a no and needs no click there */
static int win_waiting(int bottom)                           /* the Window look: a card with a shield, the question, and real buttons */
{
    const struct font *f = view_font(UI_FONT_BODY), *b = view_font(UI_FONT_BOLD), *sm = view_font(UI_FONT_SMALL);
    static const char *const l[] = { "Allow once", "Always", "Reject" };
    static const int id[] = { B_ALLOW, B_ALWAYS, B_CARDNO }, st[] = { 1, 0, 3 };
    int x = LX, w = LW, tx = x + 52, tw = w - 52 - 18;
    int th = KMIN(ui_text_box(0, f, (struct ui_rect){ 0, 0, tw, 400 }, card_title(), 0, UI_TEXT_WRAP), 2 * ui_font_height(f));
    int h = 14 + CH + th + 12 + view_bh + 10 + CH + 10, y = bottom - h;
    ui_color wc = view_col(VC_WARN);
    view_round(x, y, w, h, 12, (wc & 0xFFFFFF) | 0x1E000000u, (wc & 0xFFFFFF) | 0x90000000u);
    view_round(x + 14, y + 14, 28, 28, 8, (wc & 0xFFFFFF) | 0x38000000u, 0);
    view_icon(VI_SHIELD, x + 20, y + 20, 16, wc);
    char head[100];
    ksnprintf(head, sizeof head, "Permission required%s%s", *sess_label(sess_now) ? ", " : "", sess_label(sess_now));      /* several sessions: which one asks */
    ui_text_box(&view_gc, b, (struct ui_rect){ tx, y + 12, tw, CH }, head, view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    ui_text_box(&view_gc, f, (struct ui_rect){ tx, y + 12 + CH, tw, th }, card_title(), view_col(VC_MUTED), UI_TEXT_WRAP);
    int by = y + 12 + CH + th + 12, bx = tx;
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !card_always()) continue;
        int bw = view_button_w(l[i], st[i]) + 8;
        view_button(bx, by, bw, view_bh, l[i], id[i], 0, st[i]);
        bx += bw + 8;
    }
    ui_text_box(&view_gc, sm, (struct ui_rect){ tx, by + view_bh + 6, tw, CH }, "The yes is your click on DeviBuilder's own card: Allow once and Always bring it on top, Enter too.",
                view_col(VC_MUTED), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return y - 8;
}

static int waiting(int bottom)
{
    const struct font *f = view_font(UI_FONT_BODY), *b = view_font(UI_FONT_BOLD);
    static const char *const l[] = { "Allow once", "Always", "Reject" };
    static const int id[] = { B_ALLOW, B_ALWAYS, B_CARDNO };
    if (WIN) return win_waiting(bottom);
    int w = win_w - 2 * VIEW_PAD, h = 5 * CH, y = bottom - h, x = VIEW_PAD + 2 * CW, bx = x;
    ui_fill(&view_gc, VIEW_PAD, y, w, h, view_col(VC_ELEM));
    ui_fill(&view_gc, VIEW_PAD, y, 3, h, view_col(VC_WARN));
    char head[100];
    ksnprintf(head, sizeof head, "! Permission required%s%s", *sess_label(sess_now) ? ", " : "", sess_label(sess_now));
    ui_text(&view_gc, b, x, y + CH / 2, head, -1, view_col(VC_WARN));
    ui_text_box(&view_gc, f, (struct ui_rect){ x, y + CH * 3 / 2, w - 4 * CW, CH }, card_title(), view_col(VC_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !card_always()) continue;
        int bw = view_button_w(l[i], i ? 0 : 1);
        view_button(bx, y + CH * 3, bw, CH, l[i], id[i], 0, i ? 0 : 1);
        bx += bw + CW;
    }
    ui_text_box(&view_gc, f, (struct ui_rect){ bx + CW, y + CH * 3, VIEW_PAD + w - bx - 2 * CW, CH }, "the yes is your click on DeviBuilder's card \xC2\xB7 enter: the card on top",
                view_col(VC_DIM), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return y;
}

int tools_draw(int bottom)
{
    int wait = card_on(), y = front_button(wait ? bottom : buttons(bottom));
    int cols = LW >= 540 ? 2 : 1, cw = (LW - (cols - 1) * CW) / cols, rows = (npend + cols - 1) / cols;
    if (npend) y -= rows * (CHIP_H + CH / 4) + CH / 4;
    for (int i = 0; i < npend; i++) chip(i, LX + i % cols * (cw + CW), y + i / cols * (CHIP_H + CH / 4), cw);
    return wait ? waiting(npend ? y - CH / 4 : y) : y;
}

/* ------------------------------------------------------------ the buttons */
int tools_press(int id, int arg)
{
    if (sess_press(id, arg)) return 1;
    if (id == B_CARDNO) { if (talk_tool()) talk_stop(); else card_drop(); return 1; }
    if (side_press(id, arg)) return 1;
    if (id == B_NEW) { cmds_new(); return 1; }                 /* the talk goes into the list of sessions */
    if (id == B_STOP) { card_drop(); return 0; }              /* the talk does the rest */
    if (id == B_ALLOW || id == B_ALWAYS) { ask_show(KS_CARD); return 1; }        /* the yes is a click on the keeper's card, never here */
    if (id == B_MEND) mend();
    else if (id == B_WISH) os_wish();
    else if (id == B_IDEA) talk_send(idea[arg].say, (int)strlen(idea[arg].say));
    else if (id == B_SCREEN || id == B_FILE || id == B_COMPUTER || id == B_CLIP) attach_ask(id);
    else if (id == B_CHIP) {
        if (arg >= npend || shown(arg)) view_over(0, 0, 0);
        else view_over("This is what will be sent:", pend[arg].pic.px ? 0 : &pend[arg].data, pend[arg].pic.px ? &pend[arg].pic : 0);
    }
    else if (id == B_UNCHIP) { view_over(0, 0, 0); pend_drop(arg); }
    else if (id == B_FRONT && arg < npend) { view_over(0, 0, 0); attach_front(arg); }
    else return 0;
    return 1;
}

const char *tools_question(const struct att *a)             /* only Send: the question that fits */
{
    return a->screen ? "What is on my screen? Does something there need my attention?" : a->kind == A_PIC ? "What is in this picture?" :
           !strcmp(a->name, "This computer") ? "How is this computer doing? What is slow or wrong, and what can I do about it?" : "What is in this?";
}
