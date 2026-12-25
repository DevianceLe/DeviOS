/* app_net.c -- app_fetch, a text from the internet.  The fetcher and TLS are the browser's (lib/net/http.c, tls.c ...) on
 * user/libdvsys/dvsys_net.c.  Nothing else in libapp.a names this file, so an app that does not fetch gets none of it.
 * Each fetch is a thread; its end comes back on the window's own thread as a UI_EV_COMMAND.  GET only, http and https, public addresses
 * only (the fence says so too), certificates always checked, redirects followed by hand: http.c would follow one to file:. */
#include "app.h"
#include "ui_priv.h"
#include "browser.h"
#include "net.h"
#include "tls.h"
#include "x509.h"
#include "task.h"
#include "clock.h"
#include "dvsys.h"
#include "app_int.h"

enum { AT_ONCE = 3, BYTES = 2 * 1024 * 1024, TIME_MS = 15000, A_MINUTE = 60, A_LOOK = 12, HOPS = 5 };
struct job { struct job *next; ui_window *win; int id, old, again, value; char *text; char why[200], url[BR_URL_MAX]; };
static struct job *line_, *running;                      /* waiting for a thread; on their way.  The window's thread only */
static char *last_text, last_why[200];

void app_kit_quiet(int level, const char *fmt, ...) { (void)level; (void)fmt; }        /* klog of the files in here (-Dklog=) */

/* ------------------------------------------------------------------ the way to the server, in place of http.c's own */
struct br_conn { net_sock s; tls_conn *t; };

static int is_public(uint32_t a)
{
    uint32_t b = a >> 24, c = a >> 16 & 255;
    return !(b == 0 || b == 10 || b == 127 || b >= 224 || (b == 100 && c >= 64 && c < 128) || (b == 169 && c == 254) || (b == 172 && c >= 16 && c < 32) ||
             (b == 192 && c == 168) || (b == 192 && !c && !(a >> 8 & 255)) || (b == 198 && (c == 18 || c == 19)));
}

static int to_server(struct br_conn **out, const char *host, int port, int tls, int verify, uint32_t ms, char *why, size_t cap)
{
    static struct dv_mutex roots;
    uint32_t ip[4];
    (void)verify; (void)why; (void)cap;
    net_sock s = net_socket(NET_TCP);                    /* behind the fence, without the owner's yes: -EACCES */
    if (s < 0) return s;
    int n = net_resolve(host, ip, 4, 8000), e = 0, i = 0;
    if (n <= 0) { net_close(s); return !n || n == -ENOENT ? -ENOENT : n == -EINVAL ? n : -ENETUNREACH; }
    for (; i < n; i++) {
        if (!is_public(ip[i])) { e = -EPERM; continue; }
        if (i && (net_close(s), s = net_socket(NET_TCP)) < 0) return s;
        if (!(e = net_connect(s, ip[i], (uint16_t)port, KMIN(ms, 6000u)))) break;
    }
    struct br_conn *c = e ? 0 : kzalloc(sizeof *c);
    if (!c) { net_close(s); return e ? e : -ENOMEM; }
    c->s = s;
    if (tls) {
        dv_mutex_lock(&roots);                           /* two threads must not read them at the same time */
        x509_store_load();
        dv_mutex_unlock(&roots);
        if (!(c->t = tls_connect(s, host, TLS_VERIFY_PEER, ms, &e))) { net_close(s); kmfree(c); return e ? e : TLS_E_HANDSHAKE; }
    }
    *out = c;
    return 0;
}
static long from_server(struct br_conn *c, void *b, size_t n, uint32_t ms) { return c->t ? tls_read(c->t, b, n, ms) : net_recv(c->s, b, n, 0, ms); }
static long put(struct br_conn *c, const void *b, size_t n) { return c->t ? tls_write(c->t, b, n) : net_send(c->s, b, n, 0); }
static long ask_server(struct br_conn *c, const void *b, size_t n)      /* the first two lines are http.c's (GET, Host); the others say nothing about this computer */
{
    static const char more[] = "User-Agent: Mozilla/5.0 (compatible)\r\nAccept: */*\r\nAccept-Encoding: gzip, deflate\r\nConnection: close\r\n\r\n";
    const char *s = b;
    size_t l = 0;
    for (int lines = 0; l < n && lines < 2; l++) lines += s[l] == '\n';
    char *q = kmalloc(l + sizeof more);
    if (!q) return -ENOMEM;
    memcpy(q, s, l);
    memcpy(q + l, more, sizeof more - 1);
    long r = put(c, q, l + sizeof more - 1);
    kmfree(q);
    return r < 0 ? r : (long)n;
}
static void leave(struct br_conn *c) { if (!c) return; if (c->t) tls_close(c->t); net_close(c->s); kmfree(c); }
static const struct br_net_ops ops = { to_server, from_server, ask_server, leave };

/* ------------------------------------------------------------------ one fetch, in its thread */
static void say_why(struct job *j, int e, const char *host)
{
    const char *w = 0;
    switch (e) {
    case -EACCES: w = "The internet is not allowed for this app"; break;
    case -EPERM: w = "Apps reach only public addresses on the internet"; break;
    case -ENETUNREACH: case -EHOSTUNREACH: case -ENOBUFS: w = "No connection to the internet"; break;
    case -ETIMEDOUT: case -EINTR: w = "The server took too long to answer"; break;
    case -ECONNREFUSED: case -ECONNRESET: w = "The server does not answer"; break;
    case -EFBIG: w = "The answer is too large"; break;
    case -EINVAL: w = "That is no address of the internet"; break;
    case -EPROTONOSUPPORT: w = "Only addresses with https:// or http:// can be fetched"; break;
    case -EAGAIN: w = "Too many requests in one minute"; break;
    case -ENOENT: ksnprintf(j->why, sizeof j->why, "There is no server with the name %.100s", host); break;
    default: strlcpy(j->why, br_strerror(e), sizeof j->why); j->why[0] = (char)k_toupper(j->why[0]);
    }
    if (w) strlcpy(j->why, w, sizeof j->why);
}

static int web(const char *u) { return !strncasecmp(u, "https://", 8) ? 2 : !strncasecmp(u, "http://", 7); }

static char *leads_to(const struct br_resp *r)           /* the Location of a redirect */
{
    if (r->status < 301 || r->status > 308 || (r->status > 303 && r->status < 307)) return 0;
    for (const char *s = r->headers; s; s = strchr(s, '\n')) {
        if (*s == '\n') s++;
        if (strncasecmp(s, "location:", 9)) { if (!*s) break; continue; }
        for (s += 9; *s == ' '; s++);
        return kstrndup(s, strcspn(s, "\r\n"));
    }
    return 0;
}

/* the bytes as UTF-8: as they are, or from Latin-1 when they are not */
static char *as_text(const uint8_t *b, size_t len)
{
    size_t i = 0, n = 0;
    while (i < len) {
        int more = b[i] < 0x80 ? 0 : b[i] >= 0xC2 && b[i] < 0xE0 ? 1 : (b[i] & 0xF0) == 0xE0 ? 2 : b[i] >= 0xF0 && b[i] < 0xF5 ? 3 : -1;
        if (more < 0 || i + (size_t)more >= len) break;
        for (i++; more > 0 && (b[i] & 0xC0) == 0x80; more--) i++;
        if (more) break;
    }
    if (i >= len) return kstrndup((const char *)b, len);
    char *t = kmalloc(2 * len + 1);
    for (i = 0; t && i < len && b[i]; i++) { if (b[i] < 0x80) t[n++] = (char)b[i]; else { t[n++] = (char)(0xC0 | b[i] >> 6); t[n++] = (char)(0x80 | (b[i] & 63)); } }
    if (t) t[n] = 0;
    return t;
}

static void fetch(struct job *j)
{
    struct br_fetch_opts o = { BR_FETCH_NOREDIR, 0, 0, BYTES };
    struct br_resp *r = kzalloc(sizeof *r);
    char *at = kstrdup(j->url), *next = kmalloc(BR_URL_MAX), *l, host[100] = "";
    int e = r && at && next ? 0 : -ENOMEM;
    for (int hop = 0; !e; hop++) {
        const char *h = strstr(at, "://");
        if (!web(at)) { e = -EPROTONOSUPPORT; break; }
        strlcpy(host, h + 3, KMIN(sizeof host, strcspn(h + 3, "/?#:") + 1));
        if ((e = br_fetch(at, &o, r)) || !(l = leads_to(r))) break;
        if (hop == HOPS) e = -ELOOP;
        else if (br_url_resolve(at, l, next, BR_URL_MAX)) e = -EINVAL;
        else if (web(next) < web(at)) { e = -EPROTO; strlcpy(j->why, "The server leads on to an address that is not secure", sizeof j->why); }
        kmfree(l);
        if (e) break;
        br_resp_free(r);
        kmfree(at);
        if (!(at = kstrdup(next))) e = -ENOMEM;
    }
    if (e) { j->value = e; if (!j->why[0]) say_why(j, e, host); }
    else {
        j->text = as_text(r->body, r->len);
        if (r->status < 200 || r->status > 299) {
            j->value = -r->status;
            ksnprintf(j->why, sizeof j->why, "The server said %d%s%.60s%s", r->status, r->reason[0] ? " (" : "", r->reason, r->reason[0] ? ")" : "");
        } else if (!j->text) say_why(j, j->value = -ENOMEM, host);
    }
    if (r) br_resp_free(r);
    kmfree(r);
    kmfree(at);
    kmfree(next);
}

/* ------------------------------------------------------------------ the window's thread */
static struct seen { struct seen *next; char *url, *text; } *seen;       /* in a look a server is asked once for the same thing: its time jumps */
static int trial(void) { return dv_getenv("APPKIT") != 0; }

static void tell(const struct job *j)                    /* for the developer, in a trial: what came */
{
    char b[260];
    size_t n = 0;
    for (const char *s = j->text; s && *s && n < sizeof b - 1; s++) if (!(k_isspace(*s) && n && b[n - 1] == ' ')) b[n++] = (unsigned char)*s < 32 ? ' ' : *s;
    b[n] = 0;
    if (j->value) fprintf(stderr, "app_fetch %.300s: %s%s%s\n", j->url, j->why, n ? ": " : j->value == -EACCES ? " (ask_internet asks the owner)" : "", b);
    else fprintf(stderr, "app_fetch %.300s: %d bytes: %s%s\n", j->url, (int)strlen(j->text), b, strlen(j->text) > n ? " ..." : "");
}

static void start(void);
static void arrived(void *arg)
{
    struct job *j = arg, **p = &running;
    struct ui_window *w;
    while (*p && *p != j) p = &(*p)->next;
    if (*p) *p = j->next;
    if (!j->old && (w = wm_win(j->win))) {
        struct ui_event ev = { .type = UI_EV_COMMAND };
        if (trial() && !j->again) tell(j);
        if (app_kit_looking && !j->value && !j->again) {
            struct seen *s = calloc(1, sizeof *s);
            if (s && (s->url = strdup(j->url)) && (s->text = strdup(j->text))) { s->next = seen; seen = s; }
        }
        free(last_text);
        last_text = j->value ? 0 : j->text;
        if (!j->value) j->text = 0;
        strlcpy(last_why, j->why, sizeof last_why);
        ev.command.id = j->id;
        ev.command.value = j->value;
        ev.command.text = last_text ? last_text : "";
        wm_send(w, &ev);
    }
    kmfree(j->text);
    kmfree(j);
    start();
}

static void thread(void *arg)
{
    struct job *j = arg;
    task_limit(clock_ms() + (app_kit_looking ? 8000 : TIME_MS), 0);
    fetch(j);
    task_limit(0, 0);
    ui_post(arrived, j);
}

static void start(void)
{
    int n = 0;
    for (struct job *j = running; j; j = j->next) n++;
    while (line_ && n++ < AT_ONCE) {
        struct job *j = line_;
        int e;
        line_ = j->next;
        j->next = running;
        running = j;
        if ((e = task_spawn("fetch", thread, j, 512 * 1024)) < 0) { say_why(j, j->value = e == -EAGAIN ? -ENOMEM : e, ""); ui_post(arrived, j); }
    }
}

static int busy(void) { int n = 0; for (struct job *j = running; j; j = j->next) n += !j->old; for (struct job *j = line_; j; j = j->next) n += !j->old; return n; }

static int too_many(void)                                /* an app that asks again and again, at once after each answer */
{
    static uint64_t since;
    static int n;
    if (app_kit_looking) return ++n > A_LOOK;
    uint64_t now = clock_ms();
    if (now - since > 60000) { since = now; n = 0; }
    return ++n > A_MINUTE;
}

void app_fetch(ui_window *win, const char *url, int id)
{
    static const char H[] = "0123456789ABCDEF";
    struct job *j = kzalloc(sizeof *j), **p = &line_;
    size_t n = 0;
    int e = 0;
    if (!j) return;
    br_net = &ops;
    app_kit_busy = busy;
    j->win = win;
    j->id = id;
    for (const char *s = url ? url : ""; *s; s++) {      /* what an address cannot have (a space, an accent) is written as %20 */
        unsigned char c = (unsigned char)*s;
        if (n + 4 > sizeof j->url) { e = -EINVAL; break; }
        if (c <= 32 || c >= 127 || strchr("\"<>\\^`{|}", c)) { j->url[n++] = '%'; j->url[n++] = H[c >> 4]; j->url[n++] = H[c & 15]; }
        else j->url[n++] = (char)c;
    }
    for (struct job *o = running; o; o = o->next) if (o->win == win && o->id == id) o->old = 1;
    for (struct job *o = line_; o; o = o->next) if (o->win == win && o->id == id) o->old = 1;
    if (!e && !web(j->url)) e = -EPROTONOSUPPORT;
    struct seen *s = app_kit_looking ? seen : 0;
    while (s && strcmp(s->url, j->url)) s = s->next;
    if (s) { j->text = kstrdup(s->text); j->again = 1; }
    else if (!e && too_many()) e = -EAGAIN;
    if (e || j->text) {                                  /* the answer comes later all the same, never from in here */
        if (e) say_why(j, j->value = e, "");
        ui_post(arrived, j);
        return;
    }
    while (*p) p = &(*p)->next;
    *p = j;
    start();
}
const char *app_fetched(void) { return last_text ? last_text : ""; }
const char *app_fetch_why(void) { return last_why; }
