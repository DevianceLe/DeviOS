/* bld_view.c -- what stands above the input in DeviBuilder (builder.h): the things that can go along with a question, and what waits for the
 * owner's click.  A click on one of them shows exactly what will be sent.  And the ideas in the empty window. */
#include "builder.h"
#include "ui_clip.h"

static int shown(int i)
{
    const void *o = view_over_is();
    return o && (o == &pend[i].data || o == &pend[i].pic);
}

/* ------------------------------------------------------------ the empty window: something to click */
int ideas(int y, int w, int draw)                            /* rows of buttons in the middle; returns their height */
{
    int n = 0, h = 10;
    while (idea[n].t) n++;
    if (proj_cur()) return 0;                                /* a project knows what it is about */
    for (int i = 0; i < n; ) {
        int k = i, sum = 0, bw;
        while (k < n && (k == i || sum + 8 + view_button_w(idea[k].t, 0) <= KMIN(w, 640))) sum += (k > i ? 8 : 0) + view_button_w(idea[k].t, 0), k++;
        int x = VIEW_PAD + (w - sum) / 2;
        for (; i < k; i++) {
            bw = view_button_w(idea[i].t, 0);
            if (draw) view_button(x, y + h, bw, 34, idea[i].t, B_IDEA, i, 0);
            x += bw + 8;
        }
        h += 42;
    }
    return h;
}

/* ------------------------------------------------------------ from the bottom up: the buttons, then the chips, then what waits.  Each returns its top */
#define CHIP_H 44

static int buttons(int bottom)
{
    static const struct { const char *t; int id; } b[] = { { "This screen", B_SCREEN }, { "A file", B_FILE }, { "This computer", B_COMPUTER }, { "Clipboard text", B_CLIP } };
    int y = bottom - 30, x = VIEW_PAD;
    if (mend_ready()) {
        int w = view_button_w("Let it be mended", 0);
        view_button(x, y, w, 28, "Let it be mended", B_MEND, 0, 1);
        x += w + 8;
    }
    if (os_wish_ready()) {
        int w = view_button_w("Change DeviOS", 0);
        view_button(x, y, w, 28, "Change DeviOS", B_WISH, 0, 1);
        x += w + 8;
    }
    for (int i = 0; i < (int)KARRAY_SIZE(b); i++) {
        int w = ui_text_width(ui_font(UI_FONT_BODY), b[i].t, -1) + 24;
        if (b[i].id == B_CLIP && !win_clip && !ui_clip_has_text()) continue;
        if (x + w > win_w - VIEW_PAD) { x = VIEW_PAD; y -= 34; }
        view_button(x, y, w, 28, b[i].t, b[i].id, 0, 0);
        x += w + 8;
    }
    return y;
}

static int front_button(int y)                               /* a picture of the screen: all of it, or its front window only */
{
    const char *f = attach_front_title();
    char t[120];
    for (int i = 0; f && i < npend; i++) if (pend[i].screen) {
        if (pend[i].screen == 1) ksnprintf(t, sizeof t, "Send only the front window (%s)", f);
        else strlcpy(t, "Send the whole screen", sizeof t);
        y -= 28;
        view_button(VIEW_PAD - 6, y, KMIN(view_button_w(t, 2), win_w - 2 * VIEW_PAD), 22, t, B_FRONT, i, 2);
    }
    return y;
}

static void chip(int i, int x, int y, int w)
{
    struct att *a = &pend[i];
    int tx = x + 12;
    ui_fill_round(&view_gc, x, y, w, CHIP_H, UI_CTRL_R, ui_color_of(UI_C_RAISED));
    ui_frame_round(&view_gc, x, y, w, CHIP_H, UI_CTRL_R, 1, ui_color_of(shown(i) || (hot_id == B_CHIP && hot_arg == i) ? UI_C_ACCENT : UI_C_BORDER));
    if (a->pic.px) {
        int h = CHIP_H - 10, pw = KMIN((int)((int64_t)a->pic.w * h / a->pic.h), 72);
        ui_image_scaled(&view_gc, x + 6, y + 5, KMAX(pw, 4), h, &a->pic);
        tx = x + 6 + pw + 10;
    }
    ui_text_box(&view_gc, ui_font(UI_FONT_BODY), (struct ui_rect){ tx, y + 3, x + w - 34 - tx, 22 }, a->name, ui_color_of(UI_C_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    ui_text_box(&view_gc, ui_font(UI_FONT_SMALL), (struct ui_rect){ tx, y + 23, x + w - 34 - tx, 17 }, a->about, ui_color_of(UI_C_TEXT_DIM), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, w - 32, CHIP_H, B_CHIP, i);
    view_button(x + w - 32, y + 8, 26, 26, "\xC3\x97", B_UNCHIP, i, 2);
}

/* a card waits: it is in a window of the keeper's, and only a click there counts.  Here is where to look, and a way out of it */
static int waiting(int bottom)
{
    char t[260];
    int w = win_w - 2 * VIEW_PAD, y = bottom - 44, bw = view_button_w("Don't", 0);
    ksnprintf(t, sizeof t, "%s: DeviBuilder asks you in a window of its own. Only your click there counts.", card_title());
    ui_fill_round(&view_gc, VIEW_PAD, y, w, 40, 10, ui_color_of(UI_C_RAISED));
    ui_frame_round(&view_gc, VIEW_PAD, y, w, 40, 10, 2, ui_color_of(UI_C_ACCENT));
    ui_text_box(&view_gc, ui_font(UI_FONT_BODY), (struct ui_rect){ VIEW_PAD + 14, y, w - bw - 34, 40 }, t, ui_color_of(UI_C_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_button(VIEW_PAD + w - bw - 8, y + 6, bw, 28, "Don't", B_CARDNO, 0, 0);
    return y;
}

int tools_draw(int bottom)
{
    int wait = card_on(), y = front_button(wait ? bottom : buttons(bottom));
    int cols = win_w >= 560 ? 2 : 1, cw = (win_w - 2 * VIEW_PAD - (cols - 1) * 8) / cols, rows = (npend + cols - 1) / cols;
    if (npend) y -= rows * (CHIP_H + 6) + 2;
    for (int i = 0; i < npend; i++) chip(i, VIEW_PAD + i % cols * (cw + 8), y + i / cols * (CHIP_H + 6), cw);
    return wait ? waiting(npend ? y - 4 : y) : y;
}

/* ------------------------------------------------------------ the buttons */
int tools_press(int id, int arg)
{
    if (id == B_CARDNO) { if (talk_tool()) talk_stop(); else card_drop(); return 1; }
    if (side_press(id, arg)) return 1;
    if (id == B_NEW || id == B_STOP) { card_drop(); return 0; }      /* the talk does the rest */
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
