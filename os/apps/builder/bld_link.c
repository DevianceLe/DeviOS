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

/* ------------------------------------------------------------ asking */
struct answer *ask_keeper(int type, struct kp_w *w, void (*end)(struct answer *a))
{
    struct answer *a = nwait < KP_OPEN_MAX ? kzalloc(sizeof *a) : 0;
    struct kp_w none = { 0 };
    long id = a ? kp_ask(&K, type, w ? w : &none) : -EBUSY;
    if (!a && w) { kmfree(w->p); memset(w, 0, sizeof *w); }
    if (id < 0) {
        klog(KLOG_WARN, "dv-builder: question %d could not be asked (%d)", type, (int)id);
        kmfree(a);
        return 0;
    }
    a->id = (uint32_t)id;
    a->end = end;
    wait_[nwait++] = a;
    return a;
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

static struct answer *take(uint32_t id)                      /* off the list */
{
    for (int i = 0; i < nwait; i++) if (wait_[i]->id == id) {
        struct answer *a = wait_[i];
        memmove(wait_ + i, wait_ + i + 1, sizeof wait_[0] * (size_t)(--nwait - i));
        return a;
    }
    return 0;
}

static struct answer *find(uint32_t id)
{
    for (int i = 0; i < nwait; i++) if (wait_[i]->id == id) return wait_[i];
    return 0;
}

static void answer_free(struct answer *a)
{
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
    if (!a || !take(a->id)) return;
    kp_u(&w, a->id);
    kp_send(&K, W_DROP, 0, &w);
    gone(a);
    answer_free(a);
}

void end_answer(struct answer *a)                            /* the keeper ends it, and its last word still comes: -ECANCELED */
{
    struct kp_w w = { 0 };
    kp_u(&w, a->id);
    kp_send(&K, W_DROP, 0, &w);
}

void drop_tools(void)
{
    for (int i = nwait - 1; i >= 0; i--) if (i < nwait && wait_[i]->tool) drop_answer(wait_[i]);
}

/* ------------------------------------------------------------ the answers */
static void one(struct kp_msg *m)
{
    struct answer *a = m->id ? find(m->id) : 0;
    struct kp_r r = kp_fields(m);
    uint32_t n;
    if (!m->id) { win_keeper(m); return; }
    if (!a) return;                                          /* dropped meanwhile */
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
        take(a->id);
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
