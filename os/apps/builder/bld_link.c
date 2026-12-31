/* bld_link.c -- the line to the keeper (builder.h): a question goes out with ask_keeper(), and later the keeper's answers come in here and
 * go to the functions the question named.  Nothing waits.  What the messages are: apps/keeper/keeper.h.
 *
 *     struct kp_w w = { 0 };
 *     kp_t(&w, "main.c", -1);                             the fields of W_READ, in their order: kp_t a text, kp_u a number
 *     struct answer *a = ask_keeper(W_READ, &w, read_end);        read_end(a) gets TEXT(a, 0), a->rc, a->why
 *     if (!a) view_say("...");                            it could not be asked: read_end is not called */
#include "builder.h"

int  ui_watch_fd(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg);

static struct kp K;
static struct answer *wait_[KP_OPEN_MAX];                    /* the questions that have no last word yet */
static int nwait;

int link_start(void)
{
    const char *e = dv_getenv("DV_KEEPER");
    int r, w;
    if (self_look(&r, &w)) { kp_open(&K, r, w, 0); return 0; }       /* off screen, to see how it looks */
    if (!e || strcmp(e, "1")) return -1;
    kp_open(&K, KP_FD_IN, KP_FD_OUT, 0);
    return 0;
}

/* ------------------------------------------------------------ asking
 * Several sessions (bld_sess.c) ask through the same line.  Each answer remembers its session, and is handled with that one loaded.  The keeper has
 * one open project: before a question about files or builds of another one than it heard last, W_USE names it (and the session, for the cards).
 * The keeper shows one card at a time, and a new one would end the one before: so a question that may bring a card waits here while one of another
 * session waits for its answer. */
static char kcur[40], kwho[60];
static int kcur_ok, no_use;
static int about_project(int type)                           /* W_ACT, W_FACT: run_command runs in the project's folder, a lookup's path may be one in it */
{
    return type == W_READ || type == W_WRITE || type == W_KIT || type == W_SEARCH || type == W_DELETE || type == W_ACT || type == W_FACT;
}
static int may_card(int type)
{
    if (FULL) return 0;
    return type == W_NEW || type == W_CARD || type == W_ACT || type == W_OFFER || type == W_BACK ||
           ((win_flags & KH_CHANGED) && (type == W_FACT || type == W_SCREEN || type == W_CLIP));
}
static int card_out(int but)                                 /* 1: a question of another session that may bring a card is at the keeper */
{
    for (int i = 0; i < nwait; i++) if (wait_[i]->cardy && !wait_[i]->held && wait_[i]->sess != but) return 1;
    return 0;
}
int link_held(int sess) { for (int i = 0; i < nwait; i++) if (wait_[i]->held && wait_[i]->sess == sess) return 1; return 0; }

static void used(struct answer *a) { if (a->rc == -ENOSYS) no_use = 1; }
static void use(int type)                                    /* W_USE when the keeper's project or the session's name is another now */
{
    if (win_chat) return;                                    /* the Help chat: one talk, no projects */
    const char *who = may_card(type) ? sess_label(sess_now) : kwho;
    if (!about_project(type) && !may_card(type)) return;
    if (kcur_ok && !strcmp(kcur, proj_open_id) && !strcmp(kwho, who)) return;
    struct kp_w w = { 0 };
    kp_t(&w, proj_open_id, -1);
    if (!no_use) kp_t(&w, who, -1);
    long id = kp_ask(&K, no_use ? W_OPEN : W_USE, &w);      /* an older keeper: W_OPEN does the same, and a little more */
    struct answer *a = id > 0 && nwait < KP_OPEN_MAX ? kzalloc(sizeof *a) : 0;
    if (a) { a->id = (uint32_t)id; a->end = used; a->sess = sess_now; wait_[nwait++] = a; }
    strlcpy(kcur, proj_open_id, sizeof kcur);
    strlcpy(kwho, who, sizeof kwho);
    kcur_ok = id > 0;
}

struct answer *ask_keeper(int type, struct kp_w *w, void (*end)(struct answer *a))
{
    struct answer *a = nwait < KP_OPEN_MAX - 1 ? kzalloc(sizeof *a) : 0;
    struct kp_w none = { 0 };
    int hold = a && may_card(type) && card_out(sess_now);
    if (a && !hold) use(type);
    if (type == W_OPEN) { strlcpy(kcur, proj_open_id, sizeof kcur); kcur_ok = 0; }        /* W_OPEN sets it too, when the project is there */
    long id = !a ? -EBUSY : hold ? 0 : kp_ask(&K, type, w ? w : &none);
    if (!a && w) { kmfree(w->p); memset(w, 0, sizeof *w); }
    if (id < 0) {
        klog(KLOG_WARN, "dv-builder: question %d could not be asked (%d)", type, (int)id);
        kmfree(a);
        return 0;
    }
    a->id = (uint32_t)id;
    a->end = end;
    a->sess = sess_now;
    a->cardy = may_card(type);
    if (hold) {                                              /* it waits for its turn: the fields stay here until then */
        a->held = 1;
        a->held_type = type;
        if (w) { a->held_w = *w; memset(w, 0, sizeof *w); }
        klog(KLOG_INFO, "dv-builder: session %d waits until another session's card has its answer", sess_now + 1);
        view_dirty = 1;
    }
    wait_[nwait++] = a;
    return a;
}

static void cards_go(void)                                   /* the card that held the others back has its answer: the oldest that waits goes */
{
    if (card_out(-1)) return;
    for (int i = 0; i < nwait; i++) {
        struct answer *a = wait_[i];
        if (!a->held) continue;
        int was = sess_now;
        sess_use(a->sess);
        use(a->held_type);
        long id = kp_ask(&K, a->held_type, &a->held_w);
        a->held = 0;
        if (id < 0) { a->rc = (int)id; strlcpy(a->why, "It could not be asked.", sizeof a->why); memmove(wait_ + i, wait_ + i + 1, sizeof wait_[0] * (size_t)(--nwait - i)); if (a->mine) *a->mine = 0; card_gone(a); a->end(a); kmfree(a); }
        else a->id = (uint32_t)id;
        sess_use(was);
        view_dirty = 1;
        return;
    }
}

struct answer *ask_tool(int type, struct kp_w *w, void (*end)(struct answer *a))
{
    struct answer *a = ask_keeper(type, w, end);
    if (a) a->tool = 1;
    return a;
}

int link_say(int type, const char *t)
{
    struct kp_w w = { 0 };
    if (t) kp_t(&w, t, -1);
    return kp_send(&K, type, 0, &w);
}

void link_hello(struct kp_w *w) { kp_send(&K, W_HELLO, 0, w); }
int  link_full(void) { return K.out != 0; }

static struct answer *take(struct answer *t)                 /* off the list */
{
    for (int i = 0; i < nwait; i++) if (wait_[i] == t) {
        struct answer *a = wait_[i];
        memmove(wait_ + i, wait_ + i + 1, sizeof wait_[0] * (size_t)(--nwait - i));
        return a;
    }
    return 0;
}

static struct answer *find(uint32_t id)
{
    for (int i = 0; i < nwait; i++) if (wait_[i]->id == id && id) return wait_[i];
    return 0;
}

static void answer_free(struct answer *a)
{
    kmfree(a->held_w.p);
    for (int i = 0; i < 3; i++) sb_free(&a->text[i]);
    sb_free(&a->lines);
    sb_free(&a->keep);
    kmfree(a);
}

static void gone(struct answer *a)
{
    if (a->mine) *a->mine = 0;
    card_gone(a);
}

void drop_answer(struct answer *a)
{
    struct kp_w w = { 0 };
    if (!a || !take(a)) return;
    if (a->id) { kp_u(&w, a->id); kp_send(&K, W_DROP, 0, &w); }        /* one that waited for its turn never went out */
    gone(a);
    answer_free(a);
}

void end_answer(struct answer *a)                            /* the keeper ends it, and its last word still comes: -ECANCELED */
{
    struct kp_w w = { 0 };
    if (a->held) {                                           /* not at the keeper yet: its last word comes from here */
        if (!take(a)) return;
        a->rc = -ECANCELED;
        strlcpy(a->why, "Not done.", sizeof a->why);
        gone(a);
        a->end(a);
        answer_free(a);
        return;
    }
    kp_u(&w, a->id);
    kp_send(&K, W_DROP, 0, &w);
}

void drop_tools(void)                                        /* the loaded session's */
{
    for (int i = nwait - 1; i >= 0; i--) if (i < nwait && wait_[i]->tool && wait_[i]->sess == sess_now) drop_answer(wait_[i]);
}

void link_drop_session(int sess)
{
    for (int i = nwait - 1; i >= 0; i--) if (i < nwait && wait_[i]->sess == sess && wait_[i]->end != used) drop_answer(wait_[i]);
}

/* ------------------------------------------------------------ the answers */
static void one(struct kp_msg *m)
{
    struct answer *a = m->id ? find(m->id) : 0;
    struct kp_r r = kp_fields(m);
    uint32_t n;
    if (!m->id) { sess_use(sess_shown); win_keeper(m); return; }
    if (!a) return;                                          /* dropped meanwhile */
    sess_use(a->sess);
    if (m->type == K_TEXT) {
        const char *t = kp_gt(&r, 2 * KP_MB, &n);
        sb_put(&a->text[KMIN(a->ntext, 2)], t, (int)n);
        a->ntext++;
    } else if (m->type == K_LINE) {
        const char *t = kp_gt(&r, 8 * KP_KB, 0);
        if (a->line) a->line(a, t);
        else if (a->lines.n < 512 * 1024) sb_fmt(&a->lines, "%s\n", t);
    } else if (m->type == K_CARD) {
        a->card = (int)kp_gu(&r);
        strlcpy(a->title, kp_gt(&r, 400, 0), sizeof a->title);
        a->card_flags = (int)kp_gu(&r);                      /* an older keeper has none: 0 */
        card_moved(a);
    } else if (m->type == K_END) {
        take(a);
        a->rc = (int)kp_gu(&r);
        a->more = kp_gu(&r);
        strlcpy(a->why, kp_gt(&r, 8 * KP_KB, 0), sizeof a->why);
        gone(a);
        a->end(a);
        answer_free(a);
    } else if (a->part) a->part(a, m);
}

int link_run(void)
{
    struct kp_msg *m;
    kp_run(&K);
    self_run();
    while ((m = kp_next(&K))) {                              /* until none is left: nothing wakes us for one that lies here already */
        one(m);
        kp_free(m);
        if (!K.in) kp_run(&K);                               /* what was asked meanwhile goes out at once */
    }
    cards_go();
    return !K.err;
}

/* ------------------------------------------------------------ the window's loop */
static void on_pipe(int fd, int re, void *arg) { (void)fd; (void)re; (void)arg; win_after(); }

void link_watch(void)
{
    static int in_ = -1, out = -1;
    struct dv_pollfd p[2];
    kp_poll(&K, p);
    if (p[0].fd != in_) { if (in_ >= 0) ui_unwatch_fd(in_); if ((in_ = p[0].fd) >= 0) ui_watch_fd(in_, DV_POLLIN, on_pipe, 0); }
    if (p[1].fd != out) { if (out >= 0) ui_unwatch_fd(out); if ((out = p[1].fd) >= 0) ui_watch_fd(out, DV_POLLOUT, on_pipe, 0); }
}

void link_wait(int ms)
{
    struct dv_pollfd p[2];
    kp_poll(&K, p);
    dv_poll(p, 2, ms);
}
