/* bld_chat.c -- the Help chat (builder.h): DeviBuilder's window for any account (Start menu), and in DeviBuilder's place for an account with
 * assistant=chat in its desktop.conf (user/login/simple.h).  The
 * keeper starts it with DV_CHAT=N (dv-builder --chat, apps/keeper/kp_main.c), N the account's number.  Its words to the model, its log lines and its
 * plain look: big text, the person's messages at the right, the answers at the left, a large input with Send; no steps, commands, cards, files or code.
 *
 * What it may do is the keeper's short list (apps/actions act_chat: the volume, the brightness, the text size, starting and closing a program), each
 * asked for in the keeper's own small window with one sentence, Yes and No.  The talk is kept in the account's home (HOME/.local/share/devios/helpchat).
 * The log gets no word of the talk: "chat: account N, message M" and "chat: account N, message M, action done|declined|not done". */
#include "builder.h"

int win_chat;                                                /* the account's number; 0: DeviBuilder as always */

/* ------------------------------------------------------------ what the model is told */
static const char words[] =
    "You are the Help chat on this computer, which runs DeviOS. You talk with the person who uses this account, who may not be technical. "
    "Write short, warm, plain sentences, one to three at a time, like a kind neighbour who knows computers. Never use technical words, commands, file names, "
    "code, lists of options, markdown, asterisks or headings.\n\n"
    "You can change only these things, each with its tool, and they are always asked first in a small window with Yes and No: the sound volume (volume), "
    "the brightness of the screen (brightness), the size of the text and of everything on the screen (text_size), an icon on their desktop for a web page or "
    "a program (put_on_desktop: a web page only with an address that begins with https://, like https://www.facebook.com/ for Facebook; take_off_desktop), "
    "and starting or closing a program (start_program and close_program; the names are like chrome, firefox, files, editor, settings, solitaire).\n"
    "Before you call a tool, say in one short sentence what you are going to do. When its answer says it was done, write only: Done. "
    "If they said no, say that nothing was changed.\n\n"
    "You never erase or delete anything, never install or remove programs or drivers, never change accounts or passwords, and never change the system "
    "beyond the things above. If they ask for any of that, or for anything your tools cannot do, say kindly in plain words that you cannot do it from here "
    "and that the owner of the computer can do it. Do not look for a way around it. If they ask how to do something themselves, explain it in a few "
    "simple steps without technical words.";

void chat_about(struct sb *o)
{
    spec_load();                                             /* the keeper's short list of actions */
    sb_put(o, words, -1);
}

const char *chat_tools(void)                                 /* only the actions the keeper lists for the Help chat */
{
    static struct sb s;
    const char *a = spec_acts();
    if (!a || !*a) return "[]";                             /* not here yet: none in this request */
    s.n = 0;
    sb_fmt(&s, "[%s]", a);
    return s.p;
}

static int msg_no(void)                                      /* the user's messages in this talk so far */
{
    int n = 0;
    for (int i = 0; i < nmsg; i++) n += msgs[i].who == W_YOU;
    return n;
}
void chat_sent(void) { klog(KLOG_INFO, "chat: account %d, message %d", win_chat, msg_no() + 1); }
void chat_action_ended(int rc, int asked)
{
    klog(KLOG_INFO, "chat: account %d, message %d, action %s", win_chat, msg_no(), !rc ? "done" : rc == -EACCES || !asked ? "declined" : "not done");
}

/* ------------------------------------------------------------ the plain look */
#define PAD   18
#define BP    14                                             /* inside a bubble */
#define HEAD  60
#define SENDW 132
#define MAXL  400
static int off, most;                                        /* scrolled up so many pixels from the newest; how far it can */
static struct ui_rect send_r, in_r, ask_r;                   /* ask_r: the line about a question that waits; a click brings the question on top again */
static int send_hot, send_down;
static int st[MAXL], ln[MAXL];

static const struct font *big(void) { return ui_font(UI_FONT_HEADING); }

/* greedy lines: a break at the last space that fits, else inside the word */
static int wrap(const struct font *f, const char *t, int n, int w, int *s0, int *l0, int max)
{
    int k = 0;
    for (int i = 0; k < max; ) {
        int e = i;
        while (e < n && t[e] != '\n') e++;
        int s = i;
        for (;;) {
            int fit = s < e ? ui_text_fit(f, t + s, e - s, w) : 0;
            if (s < e && fit <= 0) { fit = 1; while (s + fit < e && ((uint8_t)t[s + fit] & 0xC0) == 0x80) fit++; }
            int cut = s + fit;
            if (cut < e) { int b = cut; while (b > s && t[b] != ' ') b--; if (b > s) cut = b; }
            s0[k] = s; l0[k] = cut - s; k++;
            s = cut;
            while (s < e && t[s] == ' ') s++;
            if (s >= e || k >= max) break;
        }
        if (e >= n) break;
        i = e + 1;
    }
    return k;
}

/* what a call of the model's looks like here: a short line, or nothing (a refusal: the model says it in its own words) */
#define ASK_SAYS "Please click Yes or No in the box in the middle of this window. Can't see it? Click here."
static const char *step_says(const struct msg *m)
{
    const char *t = m->t.p ? m->t.p : "";
    struct steplook o;
    memset(&o, 0, sizeof o);
    if (!m->lk || !m->lk->round) return 0;
    if (!strncmp(t, "Not done", 8) || !strncmp(t, "Asked for", 9) || !strncmp(t, "There is no", 11)) return 0;
    if (!strncmp(t, "Asks", 4)) return ASK_SAYS;
    if (!strncmp(t, "You said no", 11) || !strncmp(t, "No answer", 9)) return "Nothing was changed.";
    if (!strncmp(t, "You said yes", 12) || !strncmp(t, "At work", 7)) return "One moment...";
    steps_look(m, &o);
    return o.state == ST_FAILED ? "That did not work." : "Done.";
}

struct bub { const char *t; int n, who, w, h, lines; };     /* who: 0 hers, 1 the chat's, 2 a short line in the middle */
static int bubble(struct bub *b, int maxw)
{
    const struct font *f = big();
    int nl = wrap(f, b->t, b->n, maxw - 2 * BP, st, ln, MAXL), w = 0;
    for (int i = 0; i < nl; i++) w = KMAX(w, ui_text_width(f, b->t + st[i], ln[i]));
    b->lines = nl;
    b->w = w + 2 * BP;
    b->h = nl * f->line_h + 2 * BP;
    return b->h;
}

static int gather(struct bub *b, int max)                    /* what the window shows, in order */
{
    int k = 0;
    for (int i = 0; i < nmsg && k < max - 1; i++) {
        const struct msg *m = &msgs[i];
        const char *s;
        if (m->who == W_YOU && m->t.n) b[k++] = (struct bub){ m->t.p, m->t.n, 0, 0, 0, 0 };
        else if (m->who == W_CHAT && m->t.n) b[k++] = (struct bub){ m->t.p, m->t.n, 1, 0, 0, 0 };
        else if (m->who == W_NOTE && m->t.n) b[k++] = (struct bub){ m->t.p, m->t.n, 2, 0, 0, 0 };
        else if (m->who == W_LOOK && (s = step_says(m))) {
            int j = i + 1;                                   /* "Done." once: not when the answer after it says so itself */
            while (j < nmsg && msgs[j].who == W_LOOK) j++;
            if (!strcmp(s, "Done.") && j < nmsg && msgs[j].who == W_CHAT && msgs[j].t.n >= 4 && !strncmp(msgs[j].t.p, "Done", 4)) continue;
            b[k++] = (struct bub){ s, (int)strlen(s), 1, 0, 0, 0 };
        }
    }
    int last_chat = k && b[k - 1].who == 1 && nmsg && msgs[nmsg - 1].who == W_CHAT && msgs[nmsg - 1].busy;
    if (talk_busy && !last_chat && k < max) b[k++] = (struct bub){ "One moment...", 13, 1, 0, 0, 0 };
    if (!k) b[k++] = (struct bub){ "Hello! Write here what you would like, in your own words. For example: make the text bigger, or the sound is too quiet. "
                                   "I ask you before I change anything.", -1, 1, 0, 0, 0 };
    if (b[k - 1].n < 0) b[k - 1].n = (int)strlen(b[k - 1].t);
    return k;
}

static void input(ui_gc *g)
{
    const struct font *f = big();
    int lh = f->line_h, w = in_r.w - 2 * BP;
    ui_fill_round(g, in_r.x, in_r.y, in_r.w, in_r.h, 14, view_col(VC_ELEM));
    ui_frame_round(g, in_r.x, in_r.y, in_r.w, in_r.h, 14, 2, win_focus_on ? view_col(VC_ACCENT) : view_col(VC_BORDER));
    if (!in.n) {
        ui_text(g, f, in_r.x + BP + 6, in_r.y + BP, "Write your message here", -1, view_col(VC_DIM));
        if (win_focus_on) ui_fill(g, in_r.x + BP, in_r.y + BP + 2, 2, lh - 4, view_col(VC_ACCENT));
        return;
    }
    int nl = wrap(f, in.p, in.n, w, st, ln, MAXL), cl = 0, rows = (in_r.h - 2 * BP) / lh;
    for (int i = 0; i < nl; i++) if (st[i] <= in_car) cl = i;
    int top = KMAX(cl - rows + 1, 0);
    for (int i = top; i < nl && i < top + rows; i++) ui_text(g, f, in_r.x + BP, in_r.y + BP + (i - top) * lh, in.p + st[i], ln[i], view_col(VC_TEXT));
    if (win_focus_on) {
        int cx = ui_text_width(f, in.p + st[cl], KMIN(in_car - st[cl], ln[cl]));
        ui_fill(g, in_r.x + BP + cx, in_r.y + BP + (cl - top) * lh + 2, 2, lh - 4, view_col(VC_ACCENT));
    }
}

void chat_draw(ui_gc *g)
{
    static struct bub b[MAXMSG + 2];
    const struct font *f = big(), *fb = ui_font(UI_FONT_HEADING);
    int W = win_w, H = win_h, lh = f->line_h;
    ui_fill(g, 0, 0, W, H, view_col(VC_BG));
    ui_fill(g, 0, 0, W, HEAD, view_col(VC_PANEL));
    ui_fill(g, 0, HEAD - 1, W, 1, view_col(VC_BORDER));
    int bx = PAD, by = (HEAD - 22) / 2;                      /* a speech bubble and the name */
    ui_fill_round(g, bx, by, 30, 20, 7, view_col(VC_ACCENT));
    for (int k = 0; k < 7; k++) ui_fill(g, bx + 7, by + 19 + k, 7 - k, 1, view_col(VC_ACCENT));
    ui_text(g, fb, bx + 44, (HEAD - fb->line_h) / 2, "Help chat", -1, view_col(VC_TEXT));
    /* the input and Send */
    int ih = 3 * lh + 2 * BP;
    in_r = (struct ui_rect){ PAD, H - PAD - ih, W - 3 * PAD - SENDW, ih };
    send_r = (struct ui_rect){ W - PAD - SENDW, H - PAD - ih, SENDW, ih };
    input(g);
    int can = in.n && (!talk_busy || talk_can_join());
    ui_fill_round(g, send_r.x, send_r.y, send_r.w, send_r.h, 14, can ? view_col(VC_FILL) : view_col(VC_ELEM));
    if (send_hot && can) ui_fill_round(g, send_r.x, send_r.y, send_r.w, send_r.h, 14, send_down ? UI_ARGB(40, 0, 0, 0) : UI_ARGB(30, 255, 255, 255));
    ui_text_box(g, fb, send_r, "Send", can ? view_col(VC_ONFILL) : view_col(VC_DIM), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    /* the talk, the newest at the bottom */
    int top = HEAD + 8, bottom = in_r.y - 12, maxw = KMAX((W - 2 * PAD) * 3 / 4, 200), n = gather(b, MAXMSG + 2), all = 0;
    for (int i = 0; i < n; i++) all += bubble(&b[i], b[i].who == 2 ? W - 2 * PAD : maxw) + 14;
    most = KMAX(all - (bottom - top), 0);
    off = KCLAMP(off, 0, most);
    ui_gc c = *g;
    gfx_gc_clip(&c, g->ox, g->oy + top, W, bottom - top);
    ask_r = (struct ui_rect){ 0, 0, 0, 0 };
    int y = bottom - all + off;
    if (all < bottom - top) y = top;                         /* a short talk starts at the top, as a letter does */
    for (int i = 0; i < n; i++) {
        struct bub *m = &b[i];
        bubble(m, m->who == 2 ? W - 2 * PAD : maxw);         /* st[], ln[] of this one */
        if (y + m->h >= top && y <= bottom) {
            int x = m->who == 0 ? W - PAD - m->w : m->who == 1 ? PAD : (W - m->w) / 2;
            ui_color bg = m->who == 0 ? view_col(VC_YOU) : m->who == 1 ? view_col(VC_ELEM) : view_col(VC_BG);
            ui_color tc = m->who == 2 ? view_col(VC_MUTED) : view_col(VC_TEXT);
            if (m->who != 2) ui_fill_round(&c, x, y, m->w, m->h, 16, bg);
            int ask = m->who == 1 && !strcmp(m->t, ASK_SAYS);
            if (m->who == 1) ui_frame_round(&c, x, y, m->w, m->h, 16, ask ? 3 : 1, ask ? view_col(VC_ACCENT) : view_col(VC_BORDER));
            if (ask) ask_r = (struct ui_rect){ x, KMAX(y, top), m->w, KMIN(y + m->h, bottom) - KMAX(y, top) };
            for (int k = 0; k < m->lines; k++) ui_text(&c, f, x + BP, y + BP + k * lh, m->t + st[k], ln[k], tc);
        }
        y += m->h + 14;
    }
}

static int in_(const struct ui_rect *r, int x, int y) { return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h; }
void chat_mouse(int kind, int x, int y)
{
    int was = send_hot, wd = send_down;
    send_hot = kind != 4 && in_(&send_r, x, y);
    if (kind == 1 && send_hot) send_down = 1;
    if (kind == 1 && in_(&in_r, x, y)) in_car = in_sel = in.n;                     /* a click in the box: on with writing at its end */
    if (kind == 2 && ask_r.w && in_(&ask_r, x, y)) ask_show(KS_CARD);              /* the question that waits, on top again (the keeper's window) */
    if (kind == 2) {
        if (send_down && send_hot) view_send();
        send_down = 0;
    }
    if (kind == 4) send_down = 0;
    if (was != send_hot || wd != send_down || kind != 3) view_dirty = 1;
}
void chat_wheel(int dy) { off = KCLAMP(off + dy * 60, 0, most); view_dirty = 1; }
