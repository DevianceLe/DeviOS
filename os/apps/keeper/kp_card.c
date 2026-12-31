/* kp_card.c -- what needs the owner's click (kp_int.h).  A card says in plain words what will happen, with the exact command and files
 * under it, and what runs is made from the same values: the caller keeps them, nothing of the card comes back from the window.  The
 * only way to a yes is press(), which only the mouse handler of the card's own window calls; what the model, a file, a program or a changed
 * DeviBuilder writes never gets there.  A picture of a card in another window does nothing.
 *
 * Each card is a new window, so it lies on top.  A click counts when the button went down on it half a second after the card came or moved,
 * and dv-compositor says that the whole card was in plain sight and had the focus for that time (dv_screen_v1, clear).  One that is not answered
 * in ten minutes is not done.  Two may stand there: a question, and "Keep it?".
 *
 * Of the administrative actions this file has only the ticket, which act_show() gives out when the card is drawn and act_yes()
 * takes back on the click.
 *
 * "ALWAYS" (as a terminal agent asks, "Allow once / Always / Reject").  A card that warns of nothing and needs one click
 * has three buttons; "Always" is a yes like the other, with the same checks, and its card's key (what it does, act_key() for an action) is kept
 * here in memory.  req_ask() lets a card with a kept key go without one, until the keeper ends.  Nothing of it is on the disk, nothing the window
 * says puts a key here: only press(). */
#include "kp_int.h"
#include "act_click.h"                                       /* the approval of apps/actions: this file only */
#include "dvwl_protocols.h"
#include "tls.h"                                             /* sha256_* */

#define EARLY_MS 500                                         /* a click meant for what was there before the card */
#define TWICE_MS 1200                                        /* the second one, meant as such */
#define W_CARD_W 640
#define C_W    560                                           /* the Help chat's card (chat_draw) */
#define C_BTN  64
#define PAD 16
#define PER_MIN 12                                           /* cards in a minute: more is no question any more */
enum { H_NONE, H_YES, H_NO, H_TEXT, H_ALWAYS };

static struct slot {
    int no;                                                  /* 0: none */
    struct kcard k;
    struct sb t[9];                                          /* its texts: title what exact undo yes no says twice, and what is drawn as the exact part */
    ui_window *w;
    uint64_t made, shown, moved, down_at;
    int act, second, hot, down, again;
    struct act_ticket ticket;
    int top, seen, lines, rows, wide, tall;                  /* the exact part: scrolled to, seen up to, all of it, on the screen */
    struct ui_rect yes, no_, text, always;
    uint8_t key[32];                                         /* what it does, for "Always": taken before its words are measured and cut */
    int keyed;
    char note[160];
    char who[60];                                            /* the window's session that asks, "" one only */
} slot[2];
static int last_no;
static uint64_t opened[PER_MIN];
int often(void)                                              /* windows of ours that open because the window asks: 20 in a minute are enough for everybody */
{
    static uint64_t t[20];
    uint64_t now = clock_ms();
    if (t[0] && now - t[0] < 60000) return 1;
    memmove(t, t + 1, sizeof t - sizeof t[0]);
    t[19] = now;
    return 0;
}
/* ------------------------------------------------------------ "Always": the keys of the cards it was clicked on */
static uint8_t known[32][32];
static int nknown;
static void feed(struct sha256_ctx *h, const char *t) { uint64_t l = t ? strlen(t) : 0; sha256_update(h, &l, sizeof l); if (l) sha256_update(h, t, l); }
static int key_of(const struct kcard *k, uint8_t out[32])
{
    struct sha256_ctx h;
    if (k->act) return act_key(k->act, out);
    sha256_init(&h);
    feed(&h, k->title); feed(&h, k->what); feed(&h, k->exact); feed(&h, k->undo); feed(&h, k->yes);
    sha256_final(&h, out);
    return 0;
}
int card_known(const struct kcard *k)
{
    uint8_t key[32];
    if (!k->always || key_of(k, key)) return 0;
    for (int i = 0; i < nknown; i++) if (!memcmp(known[i], key, 32)) return 1;
    return 0;
}
static void keep_key(const uint8_t key[32])
{
    if (nknown == (int)KARRAY_SIZE(known)) { memmove(known, known + 1, sizeof known - sizeof known[0]); nknown--; }
    memcpy(known[nknown++], key, 32);
}

static struct slot *of(const ui_window *w) { return slot[0].no && slot[0].w == w ? &slot[0] : slot[1].no && slot[1].w == w ? &slot[1] : 0; }

/* ------------------------------------------------------------ is it in plain sight */
static const struct dvwl_msg scr_rq[] = { { "front", "", 0, 1, 0 }, { "away", "", 0, 1, 0 }, { "back", "", 0, 1, 0 }, { "clear", "iiii", 0, 1, 0 } };
static const struct dvwl_msg scr_ev[] = { { "front", "iiiis", 0, 1, 0 }, { "clear", "i", 0, 1, 0 } };
static const struct dvwl_interface I_screen = { "dv_screen_v1", 1, 4, scr_rq, 2, scr_ev };
static int is_clear;
static void scr_is(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == 1) is_clear = a[0].i;
    if (!op) pic_front_is(a[0].i, a[1].i, a[2].i, a[3].i, a[4].s);
}
static void registry(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct dvwl_obj **to = data;
    if (op != WL_REGISTRY_EV_GLOBAL || !a[1].s || strcmp(a[1].s, "dv_screen_v1") || *to) return;
    *to = dvwl_send(o, WL_REGISTRY_BIND, a[0].u, &I_screen, 1u);
    dvwl_set_dispatch(*to, scr_is, 0);
}
struct dvwl_obj *screen_bind(struct dvwl_conn *c)
{
    static struct dvwl_obj *g;
    g = 0;
    dvwl_set_dispatch(dvwl_send(dvwl_display(c), WL_DISPLAY_GET_REGISTRY), registry, &g);
    return dvwl_roundtrip(c) >= 0 ? g : 0;
}
/* 1: for the last half second our window in front had the focus and nothing lay over this part of it; 0: not so; -1: the compositor cannot say */
static int win_clear(int w, int h)
{
    int err = 0;
    struct dvwl_conn *c = dvwl_connect(0, &err);
    if (!c) return -1;
    is_clear = -1;
    struct dvwl_obj *g = screen_bind(c);
    if (g) {
        is_clear = 0;
        dvwl_send(g, 3, 0, 0, w, h);
        if (dvwl_roundtrip(c) < 0) is_clear = 0;
    }
    dvwl_disconnect(c);
    return is_clear;
}

/* ------------------------------------------------------------ opening and ending */
static void redraw(struct slot *s) { if (s->w) ui_window_invalidate(s->w, 0, 0, -1, -1); }
static void note(struct slot *s, const char *t) { strlcpy(s->note, t, sizeof s->note); redraw(s); }

static void end(struct slot *s, int how)                     /* the slot is free before anybody hears of it: a new card may come at once */
{
    void (*done)(int, void *) = s->k.done;
    void *arg = s->k.arg;
    ui_window *w = s->w;
    if (s->act && how != CARD_YES && act_state(s->act) == ACT_WAIT) act_no(s->act);      /* also when another card takes its place */
    klog(KLOG_INFO, "dv-builder: card %d ended (%s)", s->no, how == CARD_YES ? "yes" : how == CARD_NO ? "no" : how == CARD_LATE ? "no answer" : "dropped");
    for (int i = 0; i < 9; i++) sb_free(&s->t[i]);
    memset(s, 0, sizeof *s);
    if (w && ui_window_alive(w)) ui_window_close(w);
    if (done) done(how, arg);
    kp_wake();
}

static void set(struct slot *s, int i, const char **p, const char *t)
{
    sb_put(&s->t[i], t ? t : "", -1);
    if (p) *p = t ? s->t[i].p ? s->t[i].p : "" : 0;
}

static int on_event(const struct ui_event *ev);
static void measure(struct slot *s, int most);
static int window_for(struct slot *s);

static int open_(const struct kcard *c)
{
    struct slot *s = &slot[!!c->keep];
    uint64_t now = clock_ms();
    int n = 0, sw = 1280, sh = 800;
    if (!c->keep) {
        for (int i = 0; i < PER_MIN; i++) n += opened[i] && now - opened[i] < 60000;
        if (n == PER_MIN || (s->no && now - KMAX(s->shown, s->made) < 1500)) return -EAGAIN;
        memmove(opened, opened + 1, sizeof opened - sizeof opened[0]);
        opened[PER_MIN - 1] = now;
    }
    if (s->no) end(s, CARD_GONE);
    memset(s, 0, sizeof *s);
    struct act_card a;
    struct kcard k = *c;
    if (c->act) {
        if (act_card(c->act, &a)) return -ENOENT;
        k.title = a.title; k.what = a.what; k.exact = a.exact; k.undo = a.undo; k.yes = a.yes; k.strong = a.strong; k.says = k.twice = 0; k.no = "No";
        if (kp_chat) { k.title = "May I do this?"; k.exact = k.undo = ""; k.yes = "Yes"; k.always = 0; }      /* the Help chat: one plain sentence, Yes or No */
    }
    if (!k.undo) k.undo = "";
    s->k = k;
    s->keyed = k.always && !key_of(c->act ? c : &k, s->key);       /* the caller's words, as card_known() sees them */
    s->act = c->act;
    s->made = now;
    strlcpy(s->who, c->who ? c->who : "", sizeof s->who);
    s->k.who = 0;
    set(s, 0, &s->k.title, k.title); set(s, 1, &s->k.what, k.what); set(s, 2, &s->k.exact, k.exact); set(s, 3, &s->k.undo, k.undo);
    set(s, 4, &s->k.yes, k.yes); set(s, 5, &s->k.no, k.no ? k.no : "No"); set(s, 6, &s->k.says, k.says); set(s, 7, &s->k.twice, k.twice);
    s->no = ++last_no;
    ui_screen_size(&sw, &sh);
    measure(s, KMAX(sh - UI_TB_H - UI_TITLE_H - 30, 300));
    if (window_for(s)) { klog(KLOG_ERR, TAG ": no window for a card"); s->k.done = 0; end(s, CARD_GONE); return -ENOMEM; }
    return 0;
}
static int window_for(struct slot *s)
{
    const struct kcard k = s->k;
    int chat = kp_chat && s->act;                            /* the Help chat's: dv-shell puts it in the middle of the chat (sh_taskbar.c) */
    char tt[140];
    const char *title = chat ? "Help chat asks" : k.keep ? "DeviBuilder: keep it?" : k.band ? "DeviBuilder: Full mode" : k.strong == 2 ? "DeviBuilder asks: a part that protects you" : "DeviBuilder asks";
    if (s->who[0] && !chat && !k.keep) { ksnprintf(tt, sizeof tt, "%s (%s)", title, s->who); title = tt; }      /* several sessions: which one asks */
    struct ui_window_desc d = { .title = title, .x = UI_POS_CENTER, .y = UI_POS_CENTER,
                                .w = chat ? C_W : W_CARD_W, .h = s->tall, .flags = UI_WIN_DIALOG | UI_WIN_SELF_FILL | (k.keep ? UI_WIN_NO_CLOSE : 0),
                                .icon = k.strong ? UI_ICON_WARNING : UI_ICON_QUESTION, .on_event = on_event };
    s->w = ui_window_open(&d);
    return s->w ? 0 : -ENOMEM;
}
static void again(struct slot *s)                            /* a program cannot raise its window: a new one lies on top */
{
    ui_window *w = s->w;
    if (window_for(s)) { s->w = w; return; }
    ui_window_close(w);
    s->shown = 0;
    s->hot = s->down = 0;
}

int card_open(const struct kcard *c)
{
    int e = open_(c);
    if (e && c->act) act_no(c->act);                         /* nobody will ever see it */
    return e;
}

/* Full mode: the owner's click on its switch stands for the one on this card.  act_go() looks at the mode itself.  A card that runs behind the fence
 * and changes nothing (try_program) needs no click in any mode: act_free() looks that it is one */
int card_none(int act)
{
    struct act_card a;
    int e = !act_card(act, &a) && a.fenced ? act_free(act) : act_go(act);      /* try_program: behind the fence, in any mode */
    if (e == -EBUSY || e == -EPERM) act_no(act);
    return e;
}

/* "Always" was clicked on a card that does exactly this action: it runs now, as after that click.  0, or -errno as card_none(); -EPERM: it warns, it is asked */
int card_again(int act)
{
    int e = act_again(act);
    if (e == -EBUSY) act_no(act);
    return e;
}

void card_drop(void *arg)
{
    if (slot[0].no && (!arg || slot[0].k.arg == arg)) { if (slot[0].act) act_no(slot[0].act); end(&slot[0], CARD_GONE); }
    if (arg && slot[1].no && slot[1].k.arg == arg) end(&slot[1], CARD_GONE);
}
int card_up(int keep) { return slot[!!keep].no != 0; }
int card_front(void)
{
    struct slot *s = &slot[0];
    if (!s->no || !s->w) return -ENOENT;
    again(s);
    return 0;
}

void card_tick(void)
{
    static uint64_t last;
    uint64_t now = clock_ms();
    for (int i = 0; i < 2; i++) {
        struct slot *s = &slot[i];
        if (!s->no) continue;
        if (s->act) { if (act_state(s->act) != ACT_WAIT) end(s, CARD_LATE); }
        else if (now - s->made > (s->k.keep ? (uint64_t)s->k.keep * 1000 : (uint64_t)act_late_ms)) end(s, CARD_LATE);
        else if (s->k.keep && now - last > 900) {            /* the seconds; the owner tries what is new and has it over the card: once more on top */
            last = now;
            if (!s->again && now - s->made + 20000 > (uint64_t)s->k.keep * 1000) { s->again = 1; again(s); } else redraw(s);
        }
    }
}

/* ------------------------------------------------------------ the click */
static int in_sight(struct slot *s)
{
    int ok = win_clear(kp_chat && s->act ? C_W : W_CARD_W, s->tall);
    if (ok < 0) note(s, "The desktop that runs now can't tell whether something covers this card. Restart the computer once.");
    else if (!ok) note(s, "This card was not in plain sight until just now. Read it, then click again.");
    if (ok != 1) klog(KLOG_INFO, "dv-builder: card %d: the click did not count", s->no);
    return ok == 1;
}

static void press(struct slot *s, int id)
{
    uint64_t early = s->second ? TWICE_MS : EARLY_MS;
    if (!s->shown) return;
    if (id == H_NO) {
        if (s->k.keep && s->down_at - s->moved < early) return;
        if (s->act) act_no(s->act);
        end(s, CARD_NO);
        return;
    }
    if (id != H_YES && !(id == H_ALWAYS && s->k.always)) return;
    if (s->seen < s->lines) { s->top = KCLAMP(s->seen, 0, s->lines - s->rows); redraw(s); return; }        /* "Read on": there is more of it below */
    if (s->down_at < s->moved + early || !in_sight(s)) return;
    if (s->k.twice && !s->second) {
        s->second = 1;
        s->note[0] = 0;
        s->moved = clock_ms();
        klog(KLOG_INFO, "dv-builder: card %d asks once more", s->no);
        redraw(s);
        return;
    }
    int keep = id == H_ALWAYS && s->keyed;
    if (s->act) {
        int r = act_yes(&s->ticket);
        if (r == -EAGAIN) return;
        if (r == -EBUSY) { note(s, "Another action is still at work. Wait for it, then click again."); return; }
        memset(&s->ticket, 0, sizeof s->ticket);
    }
    if (keep) { keep_key(s->key); klog(KLOG_INFO, "dv-builder: card %d: \"Always\"", s->no); }
    end(s, CARD_YES);
}

/* ------------------------------------------------------------ what it looks like: as the cards in the talk did */
/* the lines of a text, cut at the edge; those from `from` on are drawn at y, `rows` of them; returns how many */
static int exact(ui_gc *g, const char *t, int n, int w, int x, int y, int from, int rows)
{
    const struct font *f = ui_font(UI_FONT_MONO);
    int l = 0, mh = ui_font_height(f);
    for (int i = 0; i < n; ) {
        const char *nl = memchr(t + i, '\n', (size_t)(n - i));
        int e = nl ? (int)(nl - t) : n;
        do {
            int k = KMIN(KMAX(ui_text_fit(f, t + i, e - i, w), 1), e - i);
            if (l >= from && l < from + rows) ui_text(g, f, x, y + (l - from) * mh, t + i, k, ui_color_of(UI_C_TEXT));
            l++;
            i += k;
        } while (i < e);
        i = e + 1;
    }
    return l;
}

#define BAND 46                                              /* over the card for what protects the owner */
#define NOTE 24
static int box_h(const char *t, int w) { return *t ? ui_text_box(0, ui_font(UI_FONT_BODY), (struct ui_rect){ 0, 0, w, 600 }, t, 0, UI_TEXT_WRAP) : 0; }
static const char *what(const struct slot *s) { return s->second ? s->k.twice : s->k.what; }

/* the window's text: a mark before each of its lines, and no empty ones, so that it cannot look like the card's own */
static void stranger(struct sb *o, const char *t)
{
    for (int nl = 0, any = 0; *t; t++) {
        if (*t == '\n') { nl = 1; continue; }
        if (nl && any) sb_put(o, "\n  | ", -1);
        nl = 0;
        any = 1;
        sb_put(o, t, 1);
    }
}

/* The Help chat's card (kp_chat): its title, the one sentence and two big buttons, Yes and No, all in large print; a frame in the accent all round.
 * The same checks as every card: only a click on it, half a second after it came, with the compositor saying it was in plain sight. */
static int chat_h(const char *t, int w) { return *t ? ui_text_box(0, ui_font(UI_FONT_HEADING), (struct ui_rect){ 0, 0, w, 2000 }, t, 0, UI_TEXT_WRAP) : 0; }
static void chat_measure(struct slot *s)
{
    int in = C_W - 2 * PAD - 24;
    s->wide = in;
    s->lines = s->rows = 0;
    s->tall = PAD + 14 + ui_font(UI_FONT_HEADING)->line_h + 14 + chat_h(s->k.what, in) + 24 + C_BTN + NOTE + PAD;
}
static void chat_button(ui_gc *g, struct slot *s, struct ui_rect r, const char *t, int id, int accent)
{
    ui_fill_round(g, r.x, r.y, r.w, r.h, 14, ui_color_of(accent ? UI_C_ACCENT : UI_C_RAISED));
    ui_frame_round(g, r.x, r.y, r.w, r.h, 14, 2, ui_color_of(accent ? UI_C_ACCENT : UI_C_BORDER));
    if (s->hot == id) ui_fill_round(g, r.x, r.y, r.w, r.h, 14, s->down == id ? UI_ARGB(40, 0, 0, 0) : UI_ARGB(34, 255, 255, 255));
    ui_text_box(g, ui_font(UI_FONT_HEADING), r, t, ui_color_of(accent ? UI_C_ACCENT_TEXT : UI_C_TEXT), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
}
static void chat_draw(struct slot *s, ui_gc *g)
{
    const struct font *f = ui_font(UI_FONT_HEADING);
    int in = s->wide, x = PAD + 12, y = PAD + 14, hw = chat_h(s->k.what, in);
    ui_fill(g, 0, 0, C_W, s->tall, ui_color_of(UI_C_WINDOW));
    ui_frame_round(g, 4, 4, C_W - 8, s->tall - 8, 16, 4, ui_color_of(UI_C_ACCENT));
    ui_text_box(g, f, (struct ui_rect){ x, y, in, f->line_h }, s->k.title, ui_color_of(UI_C_ACCENT), UI_VALIGN_MIDDLE);
    y += f->line_h + 14;
    ui_text_box(g, f, (struct ui_rect){ x, y, in, hw }, s->k.what, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
    y += hw + 24;
    int bw = (in - 16) / 2;
    s->yes = (struct ui_rect){ x, y, bw, C_BTN };
    s->no_ = (struct ui_rect){ x + bw + 16, y, bw, C_BTN };
    s->always = (struct ui_rect){ 0, 0, 0, 0 };
    chat_button(g, s, s->yes, "Yes", H_YES, 1);
    chat_button(g, s, s->no_, "No", H_NO, 0);
    ui_text_box(g, ui_font(UI_FONT_BODY), (struct ui_rect){ x, y + C_BTN + 2, in, NOTE }, s->note, ui_color_of(UI_C_ERROR), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

static void measure(struct slot *s, int most)                /* how tall the window is, and how much of the exact part is on it */
{
    if (kp_chat && s->act) { chat_measure(s); return; }
    int in = W_CARD_W - 2 * PAD - 32, mh = ui_font_height(ui_font(UI_FONT_MONO));
    struct sb *all = &s->t[8];
    int hw = KMAX(box_h(s->k.what, in), s->k.twice ? box_h(s->k.twice, in) : 0), hu = *s->k.undo ? box_h(s->k.undo, in) + 8 : 0;
    int rest = 2 * PAD + 12 + 26 + hw + 10 + hu + 32 + NOTE + 8 + (s->k.strong == 2 ? BAND : 0);
    sb_free(all);
    if (rest + 6 * mh > most && hw > 60) {                   /* the sentences are too long for the screen: they come first in the part that scrolls */
        sb_put(all, s->k.what, -1);
        sb_put(all, "\n\n", 2);
        rest -= hw;
        sb_free(&s->t[1]);
        sb_put(&s->t[1], "There is much to say about this one. It stands here, before the exact words: read it to the end.", -1);
        s->k.what = s->t[1].p;
        rest += hw = KMAX(box_h(s->k.what, in), s->k.twice ? box_h(s->k.twice, in) : 0);
    }
    sb_put(all, s->k.exact, -1);
    if (s->k.says && *s->k.says) { sb_put(all, all->n ? "\n\n" : "", -1); sb_put(all, "DeviBuilder says (its own words, nobody has checked them):\n  | ", -1); stranger(all, s->k.says); }
    s->wide = in;
    s->lines = all->n ? exact(0, all->p, all->n, in - 16, 0, 0, 0, 0) : 0;
    if (s->lines) rest += 12 + 10;
    s->rows = KMIN(s->lines, KCLAMP((most - rest) / mh, 2, 18));
    s->tall = rest + s->rows * mh;
}

static void button(ui_gc *g, struct slot *s, struct ui_rect r, const char *t, int id, int accent)
{
    ui_fill_round(g, r.x, r.y, r.w, r.h, UI_CTRL_R, ui_color_of(accent ? UI_C_ACCENT : UI_C_RAISED));
    if (!accent) ui_frame_round(g, r.x, r.y, r.w, r.h, UI_CTRL_R, 1, ui_color_of(UI_C_BORDER));
    if (s->hot == id) ui_fill_round(g, r.x, r.y, r.w, r.h, UI_CTRL_R, s->down == id ? UI_ARGB(40, 0, 0, 0) : UI_ARGB(28, 255, 255, 255));
    ui_text_box(g, ui_font(UI_FONT_BODY), r, t, ui_color_of(accent ? UI_C_ACCENT_TEXT : UI_C_TEXT), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}
static int button_w(const char *t) { return ui_text_width(ui_font(UI_FONT_BODY), t, -1) + 28; }

static void chat_draw(struct slot *s, ui_gc *g);
static void draw(struct slot *s, ui_gc *g)
{
    if (kp_chat && s->act) { chat_draw(s, g); goto shown; }
    const struct font *body = ui_font(UI_FONT_BODY);
    ui_color edge = ui_color_of(s->k.strong ? UI_C_ERROR : UI_C_ACCENT);
    int in = s->wide, mh = ui_font_height(ui_font(UI_FONT_MONO)), y = PAD, x = PAD + 16;
    ui_fill(g, 0, 0, W_CARD_W, s->tall, ui_color_of(UI_C_WINDOW));
    if (s->k.strong == 2) {
        ui_fill(g, 0, 0, W_CARD_W, BAND, edge);
        ui_icon(g, UI_ICON_WARNING, 24, PAD, 11);
        ui_text_box(g, ui_font(UI_FONT_BOLD), (struct ui_rect){ PAD + 36, 0, W_CARD_W - 2 * PAD - 36, BAND }, s->k.band ? s->k.band : "This changes a part that protects you and this computer", UI_ARGB(255, 32, 0, 8), UI_VALIGN_MIDDLE);
        y += BAND;
    }
    int ch = s->tall - y - PAD;
    ui_fill_round(g, PAD, y, W_CARD_W - 2 * PAD, ch, 10, ui_color_of(UI_C_RAISED));
    ui_frame_round(g, PAD, y, W_CARD_W - 2 * PAD, ch, 10, s->k.strong == 2 ? 4 : 2, edge);
    y += 12;
    ui_text_box(g, ui_font(UI_FONT_BOLD), (struct ui_rect){ x, y, in, 22 }, s->k.title, ui_color_of(UI_C_TEXT), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    y += 26;
    int hw = KMAX(box_h(s->k.what, in), s->k.twice ? box_h(s->k.twice, in) : 0);
    ui_text_box(g, body, (struct ui_rect){ x, y, in, hw }, what(s), ui_color_of(s->second ? UI_C_ERROR : UI_C_TEXT), UI_TEXT_WRAP);
    y += hw + 10;
    if (s->lines) {
        const struct sb *all = &s->t[8];
        s->top = KCLAMP(s->top, 0, s->lines - s->rows);
        s->text = (struct ui_rect){ x, y, in, s->rows * mh + 12 };
        ui_fill_round(g, x, y, in, s->rows * mh + 12, UI_CTRL_R, ui_color_of(UI_C_SURFACE));
        exact(g, all->p, all->n, in - 16, x + 8, y + 6, s->top, s->rows);
        if (s->lines > s->rows) {                            /* a bar: there is more */
            int bh = s->rows * mh + 4, th = KMAX(bh * s->rows / s->lines, 10);
            ui_fill_round(g, x + in - 7, y + 4 + (bh - th) * s->top / (s->lines - s->rows), 4, th, 2, edge);
        }
        s->seen = KMAX(s->seen, s->top + s->rows);
        y += s->rows * mh + 12 + 10;
    }
    if (*s->k.undo) {
        int hu = box_h(s->k.undo, in);
        ui_text_box(g, body, (struct ui_rect){ x, y, in, hu }, s->k.undo, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        y += hu + 8;
    }
    const char *b = s->seen < s->lines ? "Read on" : s->second ? "Yes, all the same" : s->k.always ? "Allow once" : s->k.yes, *no = s->k.always ? "Reject" : s->k.no;
    int bw = button_w(b), nw = button_w(no), aw = s->k.always && s->seen >= s->lines ? button_w("Always") : 0;
    s->yes = (struct ui_rect){ s->second ? x + in - bw : x, y, bw, 32 };                    /* the second click is not where the first one was */
    s->always = (struct ui_rect){ x + bw + 10, y, aw, aw ? 32 : 0 };
    s->no_ = (struct ui_rect){ s->second ? x : x + bw + 10 + (aw ? aw + 10 : 0), y, nw, 32 };
    button(g, s, s->yes, b, H_YES, s->seen >= s->lines && !s->second);
    if (aw) button(g, s, s->always, "Always", H_ALWAYS, 0);
    button(g, s, s->no_, no, H_NO, 0);
    if (s->k.keep) {
        char t[100];
        int left = s->k.keep - (int)((clock_ms() - s->made) / 1000);
        ksnprintf(t, sizeof t, "Without an answer it goes back by itself in %d s", KMAX(left, 0));
        int bx = s->no_.x + nw + 14;
        ui_text_box(g, ui_font(UI_FONT_SMALL), (struct ui_rect){ bx, y, x + in - bx, 32 }, t, ui_color_of(UI_C_TEXT_DIM), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    }
    ui_text_box(g, ui_font(UI_FONT_SMALL), (struct ui_rect){ x, y + 32, in, NOTE + 6 }, s->note, ui_color_of(UI_C_ERROR), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
shown:
    if (!s->shown) {
        s->shown = s->moved = clock_ms();
        if (s->again) klog(KLOG_INFO, TAG ": card %d once more, on top", s->no);
        klog(KLOG_INFO, "dv-builder: card %d waits for a click", s->no);
        if (kcmdline_has("chat.marks")) klog(KLOG_INFO, TAG ": card %d%s \"%s\" yes %d,%d,%d,%d no %d,%d,%d,%d lines %d of %d always %d,%d,%d,%d", s->no, s->k.keep ? " keep" : "", s->k.title, s->yes.x, s->yes.y, s->yes.w, s->yes.h,
                                             s->no_.x, s->no_.y, s->no_.w, s->no_.h, s->rows, s->lines, s->always.x, s->always.y, s->always.w, s->always.h);
        if (s->act && !s->ticket.id && act_show(s->act, &s->ticket)) act_no(s->act);        /* no ticket, no card: card_tick() ends it.  Once more on top: the same one */
    }
}

static int over(const struct slot *s, int x, int y)
{
    return ui_rect_hit(&s->yes, x, y) ? H_YES : ui_rect_hit(&s->no_, x, y) ? H_NO : s->always.w && ui_rect_hit(&s->always, x, y) ? H_ALWAYS : ui_rect_hit(&s->text, x, y) ? H_TEXT : H_NONE;
}

static int on_event(const struct ui_event *ev)
{
    struct slot *s = of(ev->win);
    if (!s) return 0;
    int h;
    switch (ev->type) {
    case UI_EV_PAINT: draw(s, ev->paint.gc); return 1;
    case UI_EV_MOUSE_MOVE: case UI_EV_MOUSE_DOWN: case UI_EV_MOUSE_UP:
        h = over(s, ev->mouse.x, ev->mouse.y);
        if (h != s->hot) { s->hot = h; redraw(s); }
        if (ev->type == UI_EV_MOUSE_DOWN && ev->mouse.button == 1) { s->down = h; s->down_at = clock_ms(); redraw(s); }
        if (ev->type == UI_EV_MOUSE_UP && s->down) {
            int d = s->down;
            s->down = 0;
            redraw(s);
            if (d == h) press(s, h);                         /* s may be gone now */
        }
        return 1;
    case UI_EV_MOUSE_LEAVE: s->hot = 0; redraw(s); return 1;
    case UI_EV_WHEEL:
        if (s->lines > s->rows) { s->top = KCLAMP(s->top - ev->wheel.dy, 0, s->lines - s->rows); redraw(s); }
        return 1;
    case UI_EV_THEME: redraw(s); return 1;
    case UI_EV_CLOSE:                                        /* its X: no */
        if (s->k.keep) return 1;
        if (s->act) act_no(s->act);
        end(s, CARD_NO);
        return 1;
    case UI_EV_DESTROY: s->w = 0; end(s, CARD_GONE); return 1;
    default: return 0;
    }
}

/* ------------------------------------------------------------ a text to read */
static struct { ui_window *w; struct sb t; int top, lines, W, H; } R;
static int read_event(const struct ui_event *ev)
{
    int mh = ui_font_height(ui_font(UI_FONT_MONO)), rows = KMAX((R.H - 24) / mh, 1);
    if (ev->win != R.w) return 0;                            /* the one before it, on its way out */
    if (ev->type == UI_EV_DESTROY) { R.w = 0; return 1; }
    if (ev->type == UI_EV_RESIZE) { ui_window_size(R.w, &R.W, &R.H); ui_window_invalidate(R.w, 0, 0, -1, -1); return 1; }
    if (ev->type == UI_EV_WHEEL) R.top -= ev->wheel.dy * 3;
    else if (ev->type == UI_EV_KEY && ev->key.down) R.top += ev->key.code == KEY_PAGEDOWN || ev->key.code == KEY_SPACE ? rows - 1 : ev->key.code == KEY_PAGEUP ? 1 - rows : ev->key.code == KEY_DOWN ? 1 : ev->key.code == KEY_UP ? -1 : 0;
    else if (ev->type != UI_EV_PAINT) return 0;
    R.lines = R.t.n ? exact(0, R.t.p, R.t.n, R.W - 32, 0, 0, 0, 0) : 0;
    R.top = KCLAMP(R.top, 0, KMAX(R.lines - rows, 0));
    if (ev->type != UI_EV_PAINT) { ui_window_invalidate(R.w, 0, 0, -1, -1); return 1; }
    ui_fill(ev->paint.gc, 0, 0, R.W, R.H, ui_color_of(UI_C_SURFACE));
    if (R.t.n) exact(ev->paint.gc, R.t.p, R.t.n, R.W - 32, 14, 12, R.top, rows);
    if (R.lines > rows) { int th = KMAX((R.H - 8) * rows / R.lines, 16); ui_fill_round(ev->paint.gc, R.W - 9, 4 + (R.H - 8 - th) * R.top / (R.lines - rows), 5, th, 2, ui_color_of(UI_C_ACCENT)); }
    return 1;
}

void show_text(const char *title, const char *text)
{
    int sw = 1280, sh = 800;
    if (R.w) ui_window_close(R.w);
    ui_screen_size(&sw, &sh);
    R.W = KMIN(760, sw - 20);
    R.H = KMIN(560, sh - UI_TB_H - UI_TITLE_H - 20);
    R.top = 0;
    sb_free(&R.t);
    sb_put(&R.t, text, -1);
    struct ui_window_desc d = { .title = title, .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = R.W, .h = R.H, .min_w = 400, .min_h = 200,
                                .flags = UI_WIN_RESIZABLE | UI_WIN_SELF_FILL | UI_WIN_DIALOG, .icon = UI_ICON_FILE, .on_event = read_event };
    R.w = ui_window_open(&d);
}

/* ------------------------------------------------------------ what a yes of our own leaves behind */
void hist_own(const char *word, const char *title, const char *exact_)       /* it stands in the same history as the actions, and says it when nobody was asked */
{
    struct sb l = { 0 };
    struct clock_tm t;
    clock_localtime(clock_time(), &t);
    sb_fmt(&l, "%04d-%02d-%02d %02d:%02d:%02d  %-9s%s%s: ", t.year, t.mon, t.mday, t.hour, t.min, t.sec, word, title, os_full() && strncmp(title, "Full mode", 9) ? " (Full mode)" : "");
    for (const char *p = exact_; *p; p++) sb_put(&l, *p == '\n' ? " " : p, 1);
    sb_put(&l, "\n", 1);
    vfs_mkdir_p(act_dir, 0700);
    int fd = dv_open(act_history(), DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) { dv_write(fd, l.p, (size_t)l.n); dv_syscall(74, fd, 0, 0, 0, 0, 0); dv_close(fd); }          /* fsync: a restart may follow */
    sb_free(&l);
}

/* Which apps may use the internet: an empty file for each, where neither the model's tools nor an app nor the window can write (act_never.c,
 * docs/fence.md).  No file: no. */
static void net_path(const char *id, char *p, int cap) { ksnprintf(p, (size_t)cap, "%s/internet/%s", act_dir, id); }
int act_net_may(const char *id)                               /* net-all ("all my apps have to be allowed to use networking"): every app */
{
    return id_ok(id);
}
void act_net_never(const char *id)
{
    char p[300];
    net_path(id, p, sizeof p);
    dv_unlink(p);
}
int act_net_allow(const char *id)
{
    char p[300];
    ksnprintf(p, sizeof p, "%s/internet", act_dir);
    vfs_mkdir_p(p, 0700);
    net_path(id, p, sizeof p);
    int fd = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return fd;
    dv_close(fd);
    return 0;
}

void act_start(void)
{
    int late = (int)kcmdline_int("dv.card_late_s", 0);       /* for tests, and only shorter */
    if (late > 0 && late * 1000 < act_late_ms) act_late_ms = late * 1000;
    act_init();
}
