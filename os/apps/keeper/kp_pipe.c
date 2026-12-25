/* kp_pipe.c -- the pipe between DeviBuilder's keeper and its window (keeper.h), the same file in both.  Nothing here waits but kp_wait.
 * A message costs its reader no more memory than has really come: a length in a header is only a promise. */
#include "keeper.h"
#include "klib.h"
#include "clock.h"

#define PIECE 65536u

static const struct rule { uint16_t type; uint8_t window, ask; uint32_t max; } rules[] = {
#define ROW(n, v, m)  { n, 1, 0, m },
#define ROWR(n, v, m) { n, 1, 1, m },
    KP_FROM_WINDOW(ROW, ROWR)
#undef ROW
#define ROW(n, v, m)  { n, 0, 0, m },
    KP_FROM_KEEPER(ROW, ROW)
};

static const struct rule *rule(int type)
{
    for (int i = 0; i < (int)(sizeof rules / sizeof rules[0]); i++) if (rules[i].type == type) return &rules[i];
    return 0;
}

static void end(struct kp *k, int err) { if (!k->err) k->err = err; }

void kp_open(struct kp *k, int rfd, int wfd, int keeper)
{
    struct { void *fn; unsigned long flags; void *restorer; unsigned long mask; } ign = { (void *)1, 0, 0, 0 };
    memset(k, 0, sizeof *k);
    k->rfd = rfd;
    k->wfd = wfd;
    k->keeper = keeper;
    k->in_end = &k->in;
    k->out_end = &k->out;
    k->tm = KP_BURST_MSG;
    k->tb = KP_BURST_BYTE;
    k->t_fill = k->moved = clock_ms();
    dv_syscall(13, 13, (long)&ign, 0, 8, 0, 0);              /* a write to somebody who is gone says -EPIPE */
    dv_fcntl(rfd, DV_F_SETFL, dv_fcntl(rfd, DV_F_GETFL, 0) | DV_O_NONBLOCK);
    dv_fcntl(wfd, DV_F_SETFL, dv_fcntl(wfd, DV_F_GETFL, 0) | DV_O_NONBLOCK);
}

void kp_free(struct kp_msg *m) { if (m) { kmfree(m->d); kmfree(m); } }

void kp_close(struct kp *k)
{
    struct kp_msg *m;
    struct kp_out *o;
    while ((m = k->in)) { k->in = m->next; kp_free(m); }
    while ((o = k->out)) { k->out = o->next; kmfree(o); }
    kp_free(k->cur);
    if (k->rfd >= 0) dv_close(k->rfd);
    if (k->wfd >= 0) dv_close(k->wfd);
    memset(k, 0, sizeof *k);
    k->rfd = k->wfd = -1;
    k->in_end = &k->in;
    k->out_end = &k->out;
    k->err = KP_E_GONE;
}

/* ------------------------------------------------------------ writing */
static void out_run(struct kp *k)
{
    while (k->out && k->err != KP_E_GONE) {
        struct kp_out *o = k->out;
        uint32_t n = o->n - o->at;
        long w = dv_write(k->wfd, o->d + o->at, n > PIECE ? PIECE : n);
        if (w == -EINTR) continue;
        if (w == -EAGAIN || !w) return;
        if (w < 0) { end(k, KP_E_GONE); return; }
        k->moved = clock_ms();
        o->at += (uint32_t)w;
        k->bout -= (uint32_t)w;
        if (o->at < o->n) continue;
        if (!(k->out = o->next)) k->out_end = &k->out;
        kmfree(o);
    }
}

static int grow(char **p, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return 1;
    uint32_t c = *cap ? *cap : 256;
    while (c < need) c *= 2;
    char *q = krealloc(*p, c);
    if (!q) return 0;
    *p = q;
    *cap = c;
    return 1;
}

static void put(struct kp_w *w, const void *d, uint32_t n)
{
    if (w->bad || n > 64 * KP_MB || !grow(&w->p, &w->cap, w->n + n)) { w->bad = 1; return; }
    memcpy(w->p + w->n, d, n);
    w->n += n;
}
void kp_u(struct kp_w *w, uint32_t v) { put(w, &v, 4); }
void kp_t(struct kp_w *w, const char *s, long n)
{
    if (!s) s = "", n = 0;
    if (n < 0) n = (long)strlen(s);
    if (n > (long)(64 * KP_MB)) { w->bad = 1; return; }
    kp_u(w, (uint32_t)n);
    put(w, s, (uint32_t)n);
    put(w, "", 1);
}

int kp_send(struct kp *k, int type, uint32_t id, struct kp_w *w)
{
    const struct rule *u = rule(type);
    uint32_t n = w ? w->n : 0;
    int r = 0;
    struct kp_out *o = 0;
    if (w && w->bad) r = -ENOMEM;
    else if (!u || u->window == k->keeper) r = -EINVAL;
    else if (n > u->max) r = -EMSGSIZE;
    else if (k->err) r = -EPIPE;
    else if (k->bout + n + sizeof(struct kp_head) > KP_QUEUE) r = -ENOBUFS;
    else if (!(o = kmalloc(sizeof *o + sizeof(struct kp_head) + n))) r = -ENOMEM;
    if (o) {
        struct kp_head h = { KP_MAGIC, (uint16_t)type, 0, id, n };
        o->next = 0;
        o->at = 0;
        o->n = (uint32_t)sizeof h + n;
        memcpy(o->d, &h, sizeof h);
        if (n) memcpy(o->d + sizeof h, w->p, n);
        if (!k->out) k->moved = clock_ms();
        *k->out_end = o;
        k->out_end = &o->next;
        k->bout += o->n;
        out_run(k);
    }
    if (w) { kmfree(w->p); memset(w, 0, sizeof *w); }
    return r;
}

long kp_ask(struct kp *k, int type, struct kp_w *w)
{
    int r = kp_send(k, type, k->last_id + 1, w);
    return r ? r : (long)++k->last_id;
}

int kp_end(struct kp *k, uint32_t id, int rc, uint32_t more, const char *why)
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)rc);
    kp_u(&w, more);
    kp_t(&w, why ? why : "", -1);
    return kp_send(k, K_END, id, &w);
}

int kp_stuck(const struct kp *k) { return k->out ? (int)(clock_ms() - k->moved) : 0; }

/* ------------------------------------------------------------ reading */
/* 1: there is room and patience for more */
static int may_read(struct kp *k)
{
    if (k->nin >= KP_NPARKED || k->bin >= KP_PARKED) return 0;
    if (!k->keeper) return 1;
    uint64_t now = clock_ms(), dt = now - k->t_fill;
    if (dt >= 20) {
        if (dt > 60000) dt = 60000;
        k->t_fill = now;
        k->tm += (int64_t)dt * KP_RATE_MSG / 1000;
        k->tb += (int64_t)dt * (int64_t)(KP_RATE_BYTE / 1000);
        if (k->tm > KP_BURST_MSG) k->tm = KP_BURST_MSG;
        if (k->tb > (int64_t)KP_BURST_BYTE) k->tb = KP_BURST_BYTE;
    }
    if (k->tm >= KP_BURST_MSG / 4 && k->tb >= (int64_t)(KP_BURST_BYTE / 4)) k->t_low = 0;
    else if (!k->t_low) k->t_low = now;
    else if (now - k->t_low > KP_FLOOD_MS && (k->tm <= 0 || k->tb <= 0)) { end(k, KP_E_FLOOD); return 0; }
    return k->tm > 0 && k->tb > 0;
}

static void head_done(struct kp *k)
{
    const struct rule *u = rule(k->h.type);
    int asks = u && u->ask;
    if (k->h.magic != KP_MAGIC || k->h.zero) { end(k, KP_E_BAD); return; }
    if (u ? u->window != k->keeper : (k->h.type >= 64) == k->keeper) { end(k, KP_E_ORDER); return; }      /* 1 to 63 come from the window, also those of a later contract */
    if (k->h.len > (u ? u->max : 64 * KP_KB)) { end(k, KP_E_LONG); return; }
    if (k->keeper && (asks || (!u && k->h.id))) {
        if (k->h.id <= k->last_id) { end(k, KP_E_ORDER); return; }
        k->last_id = k->h.id;
    }
    if (!(k->cur = kzalloc(sizeof *k->cur))) { end(k, KP_E_MEM); return; }
    k->cur->type = k->h.type;
    k->cur->id = k->h.id;
    k->cur->len = k->h.len;
    k->got = k->cap = 0;
}

static void body_done(struct kp *k)
{
    struct kp_msg *m = k->cur;
    if (!grow(&m->d, &k->cap, k->got + 1)) { end(k, KP_E_MEM); return; }
    m->d[k->got] = 0;
    k->cur = 0;
    k->hn = 0;
    *k->in_end = m;
    k->in_end = &m->next;
    k->nin++;
    k->bin += m->len;
    k->tm--;
}

static void in_run(struct kp *k)
{
    for (uint32_t all = 0; !k->err && all < 4 * KP_MB && may_read(k); ) {      /* then let the window paint */
        char *to;
        uint32_t want;
        if (!k->cur) { to = (char *)&k->h + k->hn; want = (uint32_t)sizeof k->h - k->hn; }
        else {
            want = k->cur->len - k->got;
            if (want > PIECE) want = PIECE;
            if (!grow(&k->cur->d, &k->cap, k->got + want + 1)) { end(k, KP_E_MEM); return; }
            to = k->cur->d + k->got;
        }
        long r = want ? dv_read(k->rfd, to, want) : 0;
        if (r == -EINTR) continue;
        if (r == -EAGAIN) return;
        if (r < 0 || (want && !r)) { end(k, KP_E_GONE); return; }
        all += (uint32_t)r + 16;
        k->tb -= r;
        if (!k->cur) { if ((k->hn += (uint32_t)r) == sizeof k->h) head_done(k); if (k->cur && !k->cur->len) body_done(k); }
        else if ((k->got += (uint32_t)r) == k->cur->len) body_done(k);
    }
}

int kp_run(struct kp *k)
{
    if (k->rfd < 0) return k->err;
    out_run(k);
    in_run(k);
    return k->err;
}

int kp_poll(const struct kp *k, struct dv_pollfd p[2])
{
    int full = k->nin >= KP_NPARKED || k->bin >= KP_PARKED, slow = k->keeper && (k->tm <= 0 || k->tb <= 0);
    p[0] = (struct dv_pollfd){ k->err || full || slow ? -1 : k->rfd, DV_POLLIN, 0 };
    p[1] = (struct dv_pollfd){ k->out && k->err != KP_E_GONE ? k->wfd : -1, DV_POLLOUT, 0 };
    return slow && !k->err ? 50 : -1;
}

struct kp_msg *kp_next(struct kp *k)
{
    struct kp_msg *m = k->in;
    if (!m) return 0;
    if (!(k->in = m->next)) k->in_end = &k->in;
    k->nin--;
    k->bin -= m->len;
    m->next = 0;
    return m;
}

static struct kp_msg *take(struct kp *k, uint32_t id)
{
    for (struct kp_msg **p = &k->in, *m; (m = *p); p = &m->next) {
        if (m->id != id) continue;
        if (!(*p = m->next)) k->in_end = p;
        k->nin--;
        k->bin -= m->len;
        m->next = 0;
        return m;
    }
    return 0;
}

struct kp_msg *kp_wait(struct kp *k, uint32_t id, int ms)
{
    for (uint64_t t0 = clock_ms(); ; ) {
        kp_run(k);
        struct kp_msg *m = take(k, id);
        int left = ms - (int)(clock_ms() - t0);
        if (m || k->err || left <= 0) return m;
        struct dv_pollfd p[2];
        int n = kp_poll(k, p);
        dv_poll(p, 2, n >= 0 && n < left ? n : left);
    }
}

/* ------------------------------------------------------------ the fields */
struct kp_r kp_fields(const struct kp_msg *m) { return (struct kp_r){ m->d, m->d + m->len, 0 }; }

uint32_t kp_gu(struct kp_r *r)
{
    uint32_t v;
    if (r->p == r->e || r->bad) return 0;                    /* the end: a field of a later day, 0 here */
    if (r->e - r->p < 4) { r->bad = 1; return 0; }
    memcpy(&v, r->p, 4);
    r->p += 4;
    return v;
}

const char *kp_gt(struct kp_r *r, uint32_t max, uint32_t *len)
{
    if (len) *len = 0;
    if (r->p == r->e || r->bad) return "";
    uint32_t n = kp_gu(r);
    if (r->bad || (uint64_t)(r->e - r->p) < (uint64_t)n + 1 || n > max || r->p[n] || (!len && memchr(r->p, 0, n))) { r->bad = 1; return ""; }
    const char *s = r->p;
    r->p += n + 1;
    if (len) *len = n;
    return s;
}

/* ------------------------------------------------------------ words */
int kp_speaks(uint32_t c) { return c >= KP_OLDEST && c <= KP_CONTRACT; }
const char *kp_too_old(uint32_t c)
{
    return c > KP_CONTRACT ? "Your DeviBuilder was made on a newer DeviOS than this one, so the original is open now. Yours is kept and can be used again after an update." :
           "Your DeviBuilder was made for an older DeviOS and does not fit this one, so the original is open now. Yours is kept: ask here to bring its changes over.";
}
const char *kp_err(int e)
{
    static const char *const t[] = { "ok", "the other side is gone", "not a message", "a message is too long", "a message out of its place", "too many messages", "no memory" };
    return e >= 0 && e < (int)(sizeof t / sizeof t[0]) ? t[e] : "?";
}
