/* chat_net.c -- HTTP requests to the model's server, several at once (NET_MAX), never blocking (chat.h): the main loop
 * polls net_fds() and calls net_run(), so Stop, typing and scrolling work while answers come in.  The keeper's: one for each
 * session of DeviBuilder that asks the model now (the engine serves them side by side, kp_ask.c says how many).
 * The answer is read as it arrives: with or without chunked encoding, as an event stream ("data: {...}"
 * lines, each handed over at once) or as one piece. */
#include "chat.h"

#define T_CONNECT 6000
#define T_SEND    30000
#define T_FIRST   600000        /* a long conversation or a picture takes the model a while */
#define T_NEXT    90000
#define LINE_MAX_ (4 << 20)

enum { S_OFF, S_CONNECT, S_SEND, S_HEAD, S_BODY };
struct conn {
    int st, fd, pos, http;
    struct sb out, in, line;        /* the request; the answer's head or an unfinished chunk size; a line or the body */
    int chunked, sse, chunk, ctail;  /* chunk: bytes left of this one, -1: its size comes next */
    long length, got;
    int ended;                      /* the answer is complete */
    uint64_t t;
    void *u;                        /* the caller's, given to both */
    void (*data)(void *u, const char *p, int n);
    void (*done)(void *u, int err, int http);
};
static struct conn C_[NET_MAX];
static struct conn *c_ = C_;        /* the one that is worked on: every function here keeps it as it found it */
static struct conn *running_;       /* the one net_run() is in: its slot is not given out again until run() has left it */
#define N (*c_)

struct sain { uint16_t family, port; uint8_t ip[4]; uint8_t pad[8]; };

static int parse_ip(const char *h, uint8_t ip[4])
{
    for (int k = 0; k < 4; k++) {
        int v = 0, d = 0;
        while (k_isdigit((uint8_t)*h) && d < 3) { v = v * 10 + *h++ - '0'; d++; }
        if (!d || v > 255 || *h != (k < 3 ? '.' : 0)) return -1;
        if (k < 3) h++;
        ip[k] = (uint8_t)v;
    }
    return 0;
}

static void stop(void)
{
    if (N.st != S_OFF && N.fd >= 0) dv_close(N.fd);
    N.fd = -1;
    N.st = S_OFF;
    sb_free(&N.out);
    sb_free(&N.in);
    sb_free(&N.line);
}

static void finish(int err)
{
    void (*done)(void *, int, int) = N.done;
    void *u = N.u;
    int http = N.http;
    if (!err && http != 200) err = NE_HTTP;
    if (N.st == S_BODY && (!N.sse || http != 200) && N.line.p) {     /* the whole answer, or what the server says is wrong */
        struct sb b = N.line;
        memset(&N.line, 0, sizeof N.line);
        N.data(N.u, b.p, b.n);
        sb_free(&b);
    }
    stop();
    done(u, err, http);
}

static int start(const char *host, int port, const char *path, struct sb *body, void *u,
                 void (*data)(void *u, const char *p, int n), void (*done)(void *u, int err, int http))
{
    struct sain sa;
    memset(&N, 0, sizeof N);
    N.fd = -1;
    memset(&sa, 0, sizeof sa);
    sa.family = 2;
    sa.port = k_htons((uint16_t)port);
    if (parse_ip(host, sa.ip)) { if (body) sb_free(body); return NE_HOST; }
    sb_fmt(&N.out, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: %s\r\nConnection: close\r\n",
           body ? "POST" : "GET", path, host, port, P.tag);
    if (body) {
        sb_fmt(&N.out, "Content-Type: application/json\r\nContent-Length: %d\r\n\r\n", body->n);
        sb_put(&N.out, body->p, body->n);
        int bad = body->bad;
        sb_free(body);
        if (bad) N.out.bad = 1;
    } else sb_put(&N.out, "\r\n", 2);
    if (N.out.bad) { stop(); return NE_MEM; }
    N.fd = dv_socket(2, DV_SOCK_STREAM | DV_SOCK_NONBLOCK | DV_SOCK_CLOEXEC, 0);
    if (N.fd < 0) { stop(); return NE_NONET; }
    N.pos = N.http = N.chunked = N.sse = N.ctail = N.ended = 0;
    N.chunk = -1;
    N.length = -1;
    N.got = 0;
    N.u = u;
    N.data = data;
    N.done = done;
    N.st = S_CONNECT;
    N.t = clock_ms();
    long r = dv_connect(N.fd, &sa, sizeof sa);
    if (r < 0 && r != -EINPROGRESS && r != -EAGAIN) {
        stop();
        return r == -ECONNREFUSED ? NE_REFUSED : r == -ENETUNREACH || r == -ENETDOWN ? NE_NONET : NE_NOPC;
    }
    return 0;
}

int net_go(const char *host, int port, const char *path, struct sb *body, void *u,
           void (*data)(void *u, const char *p, int n), void (*done)(void *u, int err, int http), int *h)
{
    struct conn *was = c_;
    int i = 0, e;
    while (i < NET_MAX && (C_[i].st != S_OFF || &C_[i] == running_)) i++;
    if (i == NET_MAX) { if (body) sb_free(body); return NE_MEM; }
    c_ = &C_[i];
    e = start(host, port, path, body, u, data, done);
    c_ = was;
    *h = i;
    return e;
}

void net_end(int h)
{
    struct conn *was = c_;
    if (h < 0 || h >= NET_MAX) return;
    c_ = &C_[h];
    stop();
    c_ = was;
}

int net_fds(struct dv_pollfd *p, int max)
{
    int n = 0;
    for (int i = 0; i < NET_MAX && n < max; i++) if (C_[i].st != S_OFF) {
        p[n].fd = C_[i].fd;
        p[n].events = C_[i].st == S_CONNECT || C_[i].st == S_SEND ? DV_POLLOUT : DV_POLLIN;
        p[n++].revents = 0;
    }
    return n;
}

/* ------------------------------------------------------------ the answer */
static void body_bytes(const char *p, int n)
{
    N.got += n;
    if (!N.sse || N.http != 200) {
        if (N.line.n < LINE_MAX_) sb_put(&N.line, p, n);
        return;
    }
    while (n > 0 && N.st == S_BODY) {
        const char *nl = memchr(p, '\n', (size_t)n);
        int k = nl ? (int)(nl - p) : n;
        if (N.line.n < LINE_MAX_) sb_put(&N.line, p, k);
        p += k; n -= k;
        if (!nl) break;
        p++; n--;
        struct sb l = N.line;
        memset(&N.line, 0, sizeof N.line);
        while (l.n && l.p[l.n - 1] == '\r') l.p[--l.n] = 0;
        if (l.n > 5 && !memcmp(l.p, "data:", 5)) {
            const char *d = l.p + 5;
            while (*d == ' ') d++;
            if (!strcmp(d, "[DONE]")) N.ended = 1;
            else N.data(N.u, d, l.n - (int)(d - l.p));   /* may end in net_end() */
        }
        sb_free(&l);
    }
}

static void chunk_bytes(const char *p, int n)
{
    while (n > 0 && N.st == S_BODY && !N.ended) {
        if (N.chunk > 0) {
            int k = n < N.chunk ? n : N.chunk;
            N.chunk -= k;
            body_bytes(p, k);
            p += k; n -= k;
            if (!N.chunk) N.chunk = -1, N.ctail = 1;
            continue;
        }
        char c = *p++;                                   /* "\r\n" after a chunk, then "SIZE[;ext]\r\n" */
        n--;
        if (c != '\n') { if (c != '\r' && N.in.n < 64) sb_put(&N.in, &c, 1); continue; }
        if (N.ctail && !N.in.n) { N.ctail = 0; continue; }
        N.ctail = 0;
        N.chunk = N.in.n ? (int)kstrtol(N.in.p, 0, 16) : 0;
        N.in.n = 0;
        if (N.chunk <= 0) N.ended = 1;
    }
}

static const char *header(const char *h, const char *name)
{
    size_t l = strlen(name);
    for (; h && *h; h = strchr(h, '\n'), h = h ? h + 1 : 0)
        if (!strncasecmp(h, name, l) && h[l] == ':') {
            h += l + 1;
            while (*h == ' ') h++;
            return h;
        }
    return 0;
}

static void head_bytes(const char *p, int n)
{
    sb_put(&N.in, p, n);
    if (N.in.bad || N.in.n > (1 << 20)) { finish(NE_LOST); return; }
    char *e = strstr(N.in.p, "\r\n\r\n");
    if (!e) return;
    struct sb h = N.in;
    memset(&N.in, 0, sizeof N.in);
    e[2] = 0;
    const char *sp = strchr(h.p, ' '), *v;
    N.http = sp && !strncmp(h.p, "HTTP/", 5) ? (int)kstrtol(sp + 1, 0, 10) : 599;
    if ((v = header(h.p, "transfer-encoding"))) N.chunked = !strncasecmp(v, "chunked", 7);
    if ((v = header(h.p, "content-type"))) N.sse = !strncasecmp(v, "text/event-stream", 17);
    if (!N.chunked && (v = header(h.p, "content-length"))) N.length = kstrtol(v, 0, 10);
    N.st = S_BODY;
    int o = (int)(e + 4 - h.p);
    if (o < h.n) { if (N.chunked) chunk_bytes(h.p + o, h.n - o); else body_bytes(h.p + o, h.n - o); }
    sb_free(&h);
}

static void run(void)
{
    if (N.st == S_OFF) return;
    uint64_t now = clock_ms();
    struct dv_pollfd pf = { N.fd, N.st <= S_SEND ? DV_POLLOUT : DV_POLLIN, 0 };
    int ready = dv_poll(&pf, 1, 0) > 0;
    if (N.st == S_CONNECT) {
        if (!ready) { if (now - N.t > T_CONNECT) finish(NE_NOPC); return; }
        int e = 0;
        uint32_t l = sizeof e;
        if (dv_syscall(55, N.fd, DV_SOL_SOCKET, 4, (long)&e, (long)&l, 0) < 0) e = 0;      /* SO_ERROR */
        if (e < 0) e = -e;
        if (e || (pf.revents & (DV_POLLERR | DV_POLLHUP))) {
            finish(e == ENETUNREACH || e == ENETDOWN ? NE_NONET : e == EHOSTUNREACH || e == ETIMEDOUT ? NE_NOPC : NE_REFUSED);
            return;
        }
        N.st = S_SEND;
        N.t = now;
    }
    if (N.st == S_SEND) {
        while (N.pos < N.out.n) {
            int k = N.out.n - N.pos;
            long w = dv_write(N.fd, N.out.p + N.pos, (size_t)(k > 65536 ? 65536 : k));
            if (w > 0) { N.pos += (int)w; N.t = now; continue; }
            if (w == -EINTR) continue;
            if (w == -EAGAIN) { if (now - N.t > T_SEND) finish(NE_LOST); return; }
            finish(w == -ECONNREFUSED ? NE_REFUSED : w == -EHOSTUNREACH || w == -ETIMEDOUT ? NE_NOPC : NE_LOST);
            return;
        }
        sb_free(&N.out);
        N.st = S_HEAD;
        N.t = now;
        return;
    }
    static char b[65536];
    for (int i = 0; i < 16; i++) {                       /* then let the window paint */
        long r = dv_read(N.fd, b, sizeof b);
        if (r == -EINTR) continue;
        if (r == -EAGAIN) {
            if (now - N.t > (N.got ? T_NEXT : T_FIRST)) finish(NE_SLOW);
            return;
        }
        if (r > 0) {
            N.t = now;
            if (N.st == S_HEAD) head_bytes(b, (int)r);
            else if (N.chunked) chunk_bytes(b, (int)r);
            else body_bytes(b, (int)r);
            if (N.st == S_OFF) return;                   /* a callback stopped it */
            if (N.length >= 0 && N.got >= N.length && N.st == S_BODY) N.ended = 1;
            if (N.ended) { finish(NE_NONE); return; }
            continue;
        }
        /* the end: fine only for an answer that says no length */
        finish(!r && N.st == S_BODY && !N.chunked && N.length < 0 && !N.sse ? NE_NONE : NE_LOST);
        return;
    }
}

void net_run(void)
{
    struct conn *was = c_;
    for (int i = 0; i < NET_MAX; i++) { c_ = running_ = &C_[i]; run(); }
    running_ = 0;
    c_ = was;
}
