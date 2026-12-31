/* chat_talk.c -- the conversation (chat.h): what was said, the requests to the model on the owner's PC,
 * the answer as it comes in, and the state kept across updates and restarts.
 *
 * Where the model is: /etc/devios/chat.conf (host=, port=, model=), then $DV_CHAT_HOST/PORT/MODEL, then
 * port 8000.  With no model named, its name is what GET /v1/models says.  Read again for every
 * question, so a change needs no restart.
 *
 * What is said here never goes into the system log: only counts do. */
#include "chat.h"

#define STATE_MAX  (900 << 10)                 /* the talk is kept whole ("DeviBuilder isn't remembering our convos"): its newest part in
                                                   <talk>.state, at most this (DeviBuilders built before read 1 MiB at most), the older part appended to
                                                   <talk>.older, never thrown away */
#define OUT_KEEP   3000                         /* of a step's output, its end, in the state */
#define RES_KEEP   32768                        /* of what a call gave the model, in the state: its start and its end (res=) */
#define SEND_MAX   600000                       /* the oldest messages stay behind when there is more, or more than the model's context takes */
#define SEND_PICS  4                            /* ... and all but the newest pictures */

static struct msg msgs0[MAXMSG];                /* the first session's; another session has an array of its own (talk_vars) */
struct msg *msgs = msgs0;
int nmsg, talk_busy, talk_quiet, talk_eyes = -1, think_shown = 1, talk_agent, talk_ctx, talk_ctx_max;
int talk_sent;                                  /* the messages the last request took: the owner's words after them wait for the next (Queued) */
struct sb talk_summary;
char talk_model[96];
static int compacting;                                       /* the answer that comes is /compact's summary */
static const char compact_ask[] = "Sum up our talk so far for yourself, so that you can go on from the summary alone: what the owner wants, what was done "
    "(files, builds, what works and what does not), what was decided, and what is left to do. Plain sentences, at most 300 words. Call no tools.";
static void begin(void);
struct sb thought;
static uint64_t think_t0;                       /* when this thought began */
uint64_t talk_since;
int want_w, want_h;

static char host[64], model[96], found[96];
static int port;
static int ans = -1;                            /* the message the answer goes into, -1: none yet */
#define MAXCALL  16                             /* in one message */
#define ARGS_MAX (400 * 1024)
static struct { char name[40]; struct sb args; } call[MAXCALL];     /* the calls it asks for, as they come in */
static int ncall, at_call, looks, rounds;       /* of this message, the next one to do; of this answer so far: those that brought something */
static int empty, row;                          /* those that brought nothing: all of this answer, the last ones in a row */
static struct look *going;                      /* the call that goes on */
static struct sb now;                           /* chatprog.now, of this answer */
static int eyes_asked;                          /* GET /props, once for each question: the owner may run another model by now */
char talk_file[64] = "main";
static struct sb oops;                          /* the server's own words about an error */
static int asked_again;                         /* since something came: an empty answer is asked for once more */
static void call_off(void);
static void calls_drop(void);
static void msg_drop(int from, int n);

/* ------------------------------------------------------------ messages */
struct att pend[MAXATT];
int npend;

/* Several talks side by side (DeviBuilder's sessions, apps/builder/bld_sess.c): everything of one talk is in these variables while it is the
 * loaded one, and the program keeps a copy of them for each of the others.  What belongs to the model or the window stays one */
void talk_vars(void (*var)(void *p, size_t n))
{
#define V(x) var(&(x), sizeof (x))
    V(msgs); V(nmsg); V(talk_busy); V(talk_quiet); V(talk_agent); V(talk_ctx); V(talk_sent); V(talk_summary); V(talk_model); V(compacting);
    V(thought); V(think_t0); V(talk_since); V(ans); V(call); V(ncall); V(at_call); V(looks); V(rounds); V(empty); V(row); V(going); V(now);
    V(eyes_asked); V(talk_file); V(oops); V(pend); V(npend); V(asked_again);
#undef V
}

void talk_close(void)                           /* the session closes: its talk was saved; nothing of it stays in memory */
{
    talk_stop();
    call_off();
    calls_drop();
    msg_drop(0, nmsg);
    while (npend) pend_drop(npend - 1);
    sb_free(&talk_summary);
    sb_free(&thought);
    sb_free(&now);
    sb_free(&oops);
}

void att_free(struct att *a)
{
    sb_free(&a->data);
    image_free(&a->pic);
    memset(a, 0, sizeof *a);
}

struct att *pend_add(const char *name)
{
    if (npend == MAXATT) return 0;
    struct att *a = &pend[npend++];
    memset(a, 0, sizeof *a);
    strlcpy(a->name, name, sizeof a->name);
    view_dirty = 1;
    return a;
}

void pend_drop(int i)
{
    if (i < 0 || i >= npend) return;
    if (pend[i].screen && P.forget) P.forget();
    att_free(&pend[i]);
    memmove(pend + i, pend + i + 1, sizeof pend[0] * (size_t)(npend - i - 1));
    memset(&pend[--npend], 0, sizeof pend[0]);
    view_dirty = 1;
}

static void msg_free(struct msg *m)
{
    for (int i = 0; i < m->natt; i++) att_free(&m->att[i]);
    kmfree(m->att);
    if (m->lk) {
        if (m->lk == going) { if (P.tools_stop) P.tools_stop(); going = 0; }
        sb_free(&m->lk->args); sb_free(&m->lk->res); sb_free(&m->lk->show);
        for (int i = 0; i < m->lk->npic; i++) {
            if (view_over_is() == &m->lk->pic[i].pic) view_over(0, 0, 0);
            att_free(&m->lk->pic[i]);
        }
        kmfree(m->lk->pic);
    }
    kmfree(m->lk);
    if (m->th) { sb_free(&m->th->t); kmfree(m->th->runs); kmfree(m->th); }
    sb_free(&m->t);
    sb_free(&m->cmd);
    sb_free(&m->tail);
    kmfree(m->runs);
    memset(m, 0, sizeof *m);
}

static void msg_drop(int from, int n)
{
    for (int i = from; i < from + n; i++) msg_free(&msgs[i]);
    memmove(msgs + from, msgs + from + n, sizeof msgs[0] * (size_t)(nmsg - from - n));
    nmsg -= n;
    memset(msgs + nmsg, 0, sizeof msgs[0] * (size_t)n);
    if (ans >= from + n) ans -= n;
    else if (ans >= from) ans = -1;
}

static void msg_lines(struct sb *b, int i);
/* Memory is full (MAXMSG): the oldest messages are written to <talk>.older (the same lines as the state, appended) before they leave memory, so
 * that nothing said is ever lost; the request leaves them out by its rule anyway (request_body) */
static void msg_archive(int n)
{
    struct sb b = { 0 };
    char path[160];
    for (int i = 0; i < n && i < nmsg; i++) msg_lines(&b, i);
    ksnprintf(path, sizeof path, "%s/%s.older", P.dir, talk_file);
    int fd = b.n && !b.bad ? dv_open(path, DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC, 0600) : -1;
    if (fd >= 0) {
        for (int o = 0; o < b.n; ) { long w = dv_write(fd, b.p + o, (size_t)(b.n - o)); if (w == -EINTR) continue; if (w <= 0) break; o += (int)w; }
        dv_close(fd);
    }
    klog(KLOG_INFO, "%s: %d oldest messages moved to the older part of the talk (%d bytes)", P.tag, n, b.n);
    sb_free(&b);
    msg_drop(0, n);
    talk_sent = KMAX(talk_sent - n, 0);
}

int talk_take(int from, struct msg *out, int max)
{
    int n = KMIN(nmsg - from, max);
    if (n <= 0 || talk_busy) return 0;
    memcpy(out, msgs + from, sizeof msgs[0] * (size_t)n);
    memmove(msgs + from, msgs + from + n, sizeof msgs[0] * (size_t)(nmsg - from - n));
    nmsg -= n;
    memset(msgs + nmsg, 0, sizeof msgs[0] * (size_t)n);
    view_dirty = 1;
    return n;
}
void talk_give(struct msg *m, int n)
{
    if (nmsg + n > MAXMSG) msg_archive(nmsg + n - MAXMSG);
    memcpy(msgs + nmsg, m, sizeof msgs[0] * (size_t)n);
    for (int i = nmsg; i < nmsg + n; i++) msgs[i].lay_n = -1;      /* laid out anew */
    nmsg += n;
    memset(m, 0, sizeof m[0] * (size_t)n);
    view_dirty = 1;
}
void talk_free(struct msg *m, int n) { for (int i = 0; i < n; i++) msg_free(&m[i]); }

struct msg *msg_add(int who, const char *text, int n)
{
    if (nmsg == MAXMSG) msg_archive(1);                      /* in the middle of an answer: one, as few moves as can be (talk_send makes room before) */
    struct msg *m = &msgs[nmsg++];
    memset(m, 0, sizeof *m);
    m->who = who;
    m->ms = -1;
    m->code = CODE_NONE;
    sb_put(&m->t, text, n);
    view_dirty = 1;
    return m;
}

/* ------------------------------------------------------------ what it thinks
 * It comes before the answer or the calls, as "reasoning_content".  While it comes it is `thought`; then it belongs to the message that followed from it */
#define THINK_MAX 65536
int talk_steps(void) { return looks + empty; }

static void think_add(const char *p, const char *e)
{
    struct sb s = { 0 };
    if (!js_str(p, e, &s) && s.n && thought.n < THINK_MAX) {
        int o = 0;
        if (!thought.n) { think_t0 = clock_ms(); while (o < s.n && k_isspace((uint8_t)s.p[o])) o++; }
        sb_put(&thought, s.p + o, s.n - o);
        view_dirty = 1;
    }
    sb_free(&s);
}

static void think_to(struct msg *m)
{
    while (thought.n && k_isspace((uint8_t)thought.p[thought.n - 1])) thought.p[--thought.n] = 0;
    if (!thought.n || m->th || !(m->th = kcalloc(1, sizeof *m->th))) return;
    m->th->who = W_NOTE;
    m->th->t = thought;
    m->th_s = (int)((clock_ms() - think_t0) / 1000);
    memset(&thought, 0, sizeof thought);
}

/* ------------------------------------------------------------ where the model is */
static void conf_line(const char *k, const char *v)
{
    long p = kstrtol(v, 0, 10);
    if (!*v) return;
    if (!strcmp(k, "host")) strlcpy(host, v, sizeof host);
    else if (!strcmp(k, "model")) strlcpy(model, v, sizeof model);
    else if (!strcmp(k, "port") && p > 0 && p < 65536) port = (int)p;
}

static void conf_load(void)
{
    static const char *const env[3][2] = { { "host", "DV_CHAT_HOST" }, { "port", "DV_CHAT_PORT" }, { "model", "DV_CHAT_MODEL" } };
    char *d = 0;
    size_t n = 0;
    if (P.model) { strlcpy(model, P.model(), sizeof model); return; }
    host[0] = 0;
    port = 8000;
    model[0] = 0;
    for (int i = 0; i < 3; i++) { const char *v = dv_getenv(env[i][1]); if (v) conf_line(env[i][0], v); }
    if (vfs_read_all("/etc/devios/chat.conf", (void **)&d, &n, 8192) || !d) return;
    for (char *l = d, *e; l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *eq = strchr(l, '='), *z = l + strlen(l);
        if (*l == '#' || !eq) continue;
        while (z > eq + 1 && k_isspace((uint8_t)z[-1])) *--z = 0;
        *eq++ = 0;
        while (*eq == ' ' || *eq == '\t') eq++;
        conf_line(l, eq);
    }
    kmfree(d);
}

/* ------------------------------------------------------------ the request */
static void put_text(struct sb *b, const char *role, const char *t, int n)
{
    sb_fmt(b, ",{\"role\":\"%s\",\"content\":\"", role);
    sb_json(b, t ? t : "", n);
    sb_put(b, "\"}", 2);
}

/* a question: its words, then the texts that go along, how things stand (the newest one), then the pictures.
 * pics: how many are still wanted */
static void put_question(struct sb *b, const struct msg *m, int pics, int newest)
{
    int np = 0;
    for (int i = 0; i < m->natt; i++) np += m->att[i].kind == A_PIC;
    sb_put(b, ",{\"role\":\"user\",\"content\":", -1);
    sb_put(b, np && pics > 0 ? "[{\"type\":\"text\",\"text\":\"" : "\"", -1);
    sb_json(b, m->t.p ? m->t.p : "", m->t.n);
    for (int i = 0; i < m->natt; i++) {
        struct att *a = &m->att[i];
        if (a->kind == A_TEXT) {
            sb_put(b, "\\n\\n[Attached: ", -1);
            sb_json(b, a->name, -1);
            sb_put(b, "]\\n", -1);
            sb_json(b, a->data.p ? a->data.p : "", a->data.n);
            sb_put(b, "\\n[End of: ", -1);
            sb_json(b, a->name, -1);
            sb_put(b, "]", 1);
        } else {
            sb_put(b, a->kind != A_PIC ? "\\n[Was attached, not here any more: " : pics > 0 ? "\\n[Attached picture: " :
                   !talk_eyes ? "\\n[A picture that you cannot see, because this model takes no pictures; say so: " : "\\n[An older picture, left out: ", -1);
            sb_json(b, a->name, -1);
            sb_put(b, "]", 1);
        }
    }
    if (newest && now.n) { sb_put(b, "\\n\\n", -1); sb_json(b, now.p, now.n); }
    sb_put(b, "\"", 1);
    if (np && pics > 0) {
        sb_put(b, "}", 1);
        for (int i = 0; i < m->natt; i++) if (m->att[i].kind == A_PIC) {
            sb_put(b, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"", -1);
            sb_put(b, m->att[i].data.p, m->att[i].data.n);
            sb_put(b, "\"}}", 3);
        }
        sb_put(b, "]", 1);
    }
    sb_put(b, "}", 1);
}

/* the pictures a call brought: in a question's form, because servers take none in a tool's answer */
static void put_pics(struct sb *b, const struct look *k)
{
    int n = 0;
    for (int i = 0; i < k->npic; i++) if (k->pic[i].data.n) {
        sb_put(b, n++ ? ", " : ",{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[From the tool, not from the owner: ", -1);
        sb_json(b, k->pic[i].name, -1);
    }
    if (!n) return;
    sb_put(b, "]\"}", -1);
    for (int i = 0; i < k->npic; i++) if (k->pic[i].data.n) {
        sb_put(b, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"", -1);
        sb_put(b, k->pic[i].data.p, k->pic[i].data.n);
        sb_put(b, "\"}}", 3);
    }
    sb_put(b, "]}", 2);
}

#define ROUND(m) ((m)->lk ? (m)->lk->round : 0)      /* 0: not a call of the model's (chat.h) */
static int msg_size(const struct msg *m)
{
    int n = m->who == W_NOTE || m->who == W_LOOK ? 0 : m->t.n;
    for (int i = 0; i < m->natt; i++) if (m->att[i].kind == A_TEXT) n += m->att[i].data.n;
    return (ROUND(m) ? n + m->lk->args.n + m->lk->res.n : n) + 48;       /* and what JSON puts round it */
}

/* An answer makes so many calls that bring something (P.most), and far fewer that bring nothing.  Then it gets no more
 * tools, says how far it came, and the owner can let it go on. */
#define ROW_MOST   12
#define EMPTY_MOST 40
static int spent(void) { return looks >= P.most() || row >= ROW_MOST || empty >= EMPTY_MOST; }

/* What of the talk goes with each request: all of it, every time, newest last; nothing relies on the model server keeping anything between requests
 * (its prompt cache is only a speed-up, and it starts empty after each restart).  THE RULE when the talk is longer than the model can take: the
 * oldest messages stay out, as many as needed, from an owner's message on; the system message says how many, and what /compact summed up stands
 * there too.  The budget: about 3 bytes a token of the model's context (the server says it: talk_ctx_max), less room for the system message, the
 * tools and the answer; SEND_MAX when the server does not say. */
static int send_max(void)
{
    if (talk_ctx_max <= 0) return SEND_MAX;
    long b = (long)talk_ctx_max * 3 - 90000;
    return (int)KCLAMP(b, 32000L, 8L << 20);
}

static void request_body(struct sb *b)
{
    int first = nmsg, total = 0, q = nmsg - 1, pics[MAXMSG], np = 0, most = send_max();
    struct clock_tm tm;
    while (q > 0 && msgs[q].who != W_YOU) q--;           /* the question itself always goes */
    while (first > 0 && (first > q || total + msg_size(&msgs[first - 1]) <= most)) total += msg_size(&msgs[--first]);
    while (first < q && msgs[first].who != W_YOU) first++;
    for (int i = nmsg - 1; i >= first; i--) {                /* pictures: from the newest question back */
        pics[i] = talk_eyes ? SEND_PICS - np : 0;
        for (int k = 0; k < msgs[i].natt; k++) np += msgs[i].att[k].kind == A_PIC;
    }
    clock_localtime(clock_time(), &tm);
    sb_put(b, "{\"model\":\"", -1);
    sb_json(b, talk_model[0] ? talk_model : model[0] ? model : found, -1);
    sb_put(b, "\",\"stream\":true,\"stream_options\":{\"include_usage\":true},\"messages\":[{\"role\":\"system\",\"content\":\"", -1);
    struct sb ab = { 0 };
    P.about(&ab);
    sb_json(b, ab.p ? ab.p : "", ab.n);
    sb_free(&ab);
    if (talk_summary.n) {                                    /* what /compact left of the talk before */
        sb_put(b, "\\n\\nThe talk with the owner so far, summed up by you before:\\n", -1);
        sb_json(b, talk_summary.p, talk_summary.n);
    }
    int out = 0;
    for (int i = 0; i < first; i++) out += msgs[i].who == W_YOU || msgs[i].who == W_CHAT || ROUND(&msgs[i]);
    if (out) sb_fmt(b, "\\n\\nThis talk is longer than you can take at once: its first %d messages are not here (they are kept, and the owner sees them). "
                   "If something from them is needed, ask the owner.", out);
    sb_fmt(b, "\\nToday is %04d-%02d-%02d.\"}", tm.year, tm.mon, tm.mday);
    for (int i = first; i < nmsg; i++) {
        struct msg *m = &msgs[i];
        if (m->who == W_YOU && compacting && i == q) put_text(b, "user", compact_ask, (int)sizeof compact_ask - 1);
        else if (m->who == W_YOU) put_question(b, m, pics[i], i == q);
        else if (m->who == W_CHAT && m->t.n && !(i + 1 < nmsg && ROUND(&msgs[i + 1]))) put_text(b, "assistant", m->t.p, m->t.n);
        else if (ROUND(m)) {                                 /* the lookups of one round: the calls, then what they gave */
            int e = i;
            while (e < nmsg && ROUND(&msgs[e]) == ROUND(m)) e++;
            sb_put(b, ",{\"role\":\"assistant\",\"content\":\"", -1);
            const struct msg *say = i > first && msgs[i - 1].who == W_CHAT ? &msgs[i - 1] : 0, *t = say && say->th ? say : m;
            if (say) sb_json(b, say->t.p ? say->t.p : "", say->t.n);
            if (i > q && t->th) {                            /* what it thought when it made them: without that it forgets why, and does it once more */
                sb_put(b, "\",\"reasoning_content\":\"", -1);
                sb_json(b, t->th->t.p, t->th->t.n);
            }
            sb_put(b, "\",\"tool_calls\":[", -1);
            for (int k = i; k < e; k++) {
                sb_fmt(b, "%s{\"id\":\"look%d\",\"type\":\"function\",\"function\":{\"name\":\"", k > i ? "," : "", k);
                sb_json(b, msgs[k].lk->name, -1);
                sb_put(b, "\",\"arguments\":\"", -1);
                sb_json(b, msgs[k].lk->args.n ? msgs[k].lk->args.p : "{}", -1);
                sb_put(b, "\"}}", 3);
            }
            sb_put(b, "]}", 2);
            for (int k = i; k < e; k++) {
                sb_fmt(b, ",{\"role\":\"tool\",\"tool_call_id\":\"look%d\",\"content\":\"", k);
                sb_json(b, msgs[k].lk->res.p ? msgs[k].lk->res.p : "", msgs[k].lk->res.n);
                sb_put(b, "\"}", 2);
            }
            for (int k = i; talk_eyes && k < e; k++) put_pics(b, msgs[k].lk);
            i = e - 1;
        }
    }
    sb_put(b, "]", 1);
    if (P.tools && !spent() && !compacting) { sb_put(b, ",\"tools\":", -1); sb_put(b, P.tools(), -1); }
    sb_put(b, "}", 1);
    talk_ctx = b->n / 4;                                     /* a guess, until the server counts it (usage) */
    klog(KLOG_INFO, "%s: asks with %d messages, %d bytes%s", P.tag, nmsg - first, b->n, out ? ", the oldest left out (too long for the model)" : "");
}

static void fail(int err, int http)
{
    char t[400];
    const char *more = oops.n ? oops.p : "", *own = P.net_why ? P.net_why(err) : 0;
    ans = -1;
    talk_busy = 0;
    if (own) strlcpy(t, own, sizeof t);
    else if (err == NE_HOST) ksnprintf(t, sizeof t, "The address of your PC in /etc/devios/chat.conf is not usable: \"%s\". It must be four numbers, like 192.168.1.20.", host);
    else if (err == NE_NONET) strlcpy(t, "This computer has no network connection, so the model on your PC can't be reached.", sizeof t);
    else if (err == NE_NOPC) ksnprintf(t, sizeof t, "Your PC (%s) can't be reached. Is it switched on, and on the same network as this computer?", host);
    else if (err == NE_REFUSED) ksnprintf(t, sizeof t, "Your PC (%s) is there, but the language model is not running on it. Start it there, then try again.", host);
    else if (err == NE_LOST) strlcpy(t, "The connection to your PC broke off before the answer was complete.", sizeof t);
    else if (err == NE_EMPTY) strlcpy(t, "The model thought about it but gave no answer. Ask it once more, perhaps in other words.", sizeof t);
    else if (err == NE_SLOW) strlcpy(t, "The model has not answered for a long time. It may be busy with something else.", sizeof t);
    else if (err == NE_MEM) strlcpy(t, "There is not enough free memory to send this.", sizeof t);
    else if (strstr(more, "context") || strstr(more, "too long") || http == 413)
        strlcpy(t, "This is more than the model can read at once. Start a new chat, or send less.", sizeof t);
    else if (http == 503) strlcpy(t, "The model on your PC is still starting. Try again in a minute.", sizeof t);
    else ksnprintf(t, sizeof t, "The model on your PC could not answer this (its server reported error %d).", http);
    sb_free(&oops);
    compacting = 0;
    klog(KLOG_INFO, "%s: no answer (reason %d, http %d)", P.tag, err, http);
    msg_add(W_NOTE, t, -1);
    talk_save(0);
}

/* ------------------------------------------------------------ the answer */
/* Signs the letters on the screen do not have would be empty boxes: ones they have in their place, never longer */
static void plain_signs(char *d, int *n)
{
    static const struct { uint32_t cp; char as[3]; } t[] = { { 0x2212, "-" }, { 0x2264, "<=" }, { 0x2265, ">=" }, { 0x2260, "!=" }, { 0x2248, "~" }, { 0x2032, "'" }, { 0x2033, "\"" },
        { 0x2713, "+" }, { 0x2714, "+" }, { 0x2705, "+" }, { 0x2717, "x" }, { 0x2718, "x" }, { 0x274C, "x" } };
    int o = 0;
    for (int i = 0, l; i < *n; i += l) {
        uint32_t cp;
        const char *as = 0;
        l = KMAX(utf8_decode(d + i, (size_t)(*n - i), &cp), 1);
        if (l > 1) {
            for (int k = 0; k < (int)KARRAY_SIZE(t); k++) if (cp == t[k].cp) as = t[k].as;
            if ((cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F) as = " ";      /* spaces of all widths */
            else if (cp == 0xAD || (cp >= 0x200B && cp <= 0x200F) || cp == 0x2060 || (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF) as = "";
            else if (!as && ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF))) {        /* little pictures, and the space behind one */
                as = "";
                if (i + l < *n && d[i + l] == ' ') l++;
            }
        }
        if (as) while (*as) d[o++] = *as++;
        else { memmove(d + o, d + i, (size_t)l); o += l; }
    }
    *n = o;
}

static void answer_text(const char *p, const char *e)
{
    struct sb s = { 0 };
    if (!js_str(p, e, &s) && s.n) {
        int o = 0;
        plain_signs(s.p, &s.n);
        if (ans < 0) {                                   /* models start with empty lines */
            while (o < s.n && k_isspace((uint8_t)s.p[o])) o++;
            if (o < s.n) {
                struct msg *m = msg_add(W_CHAT, "", 0);
                m->busy = 1;
                think_to(m);
                ans = nmsg - 1;
            }
        }
        if (o < s.n) {
            sb_put(&msgs[ans].t, s.p + o, s.n - o);
            talk_quiet = 0;
            view_dirty = 1;
        }
    }
    sb_free(&s);
}

static void on_data(const char *p, int n)
{
    const char *e = p + n, *er = js_get(p, e, "error");
    if (er && *er != 'n') {                              /* an error object (or its text), also inside a stream */
        if (js_str(js_get(er, e, "message"), e, &oops)) js_str(er, e, &oops);
        if (!oops.n) sb_put(&oops, "error", -1);
        return;
    }
    const char *u = js_get(p, e, "usage");
    if (u && *u == '{') {                                    /* the last piece: how many tokens it read and wrote */
        long t = js_int(js_get(u, e, "total_tokens"), e, 0);
        if (!t) t = js_int(js_get(u, e, "prompt_tokens"), e, 0) + js_int(js_get(u, e, "completion_tokens"), e, 0);
        if (t > 0) talk_ctx = (int)t;
    }
    const char *c = js_at(js_get(p, e, "choices"), e, 0), *d = js_get(c, e, "delta");
    if (!d) d = js_get(c, e, "message");
    const char *th = js_get(d, e, "reasoning_content");
    if (!th) th = js_get(d, e, "reasoning");
    if (th && *th == '"') think_add(th, e);
    if (d) answer_text(js_get(d, e, "content"), e);
    const char *l = js_get(d, e, "tool_calls"), *t;
    for (int i = 0; l && *l == '[' && (t = js_at(l, e, i)); i++) {       /* in pieces: the name first, then the arguments */
        int k = (int)js_int(js_get(t, e, "index"), e, i);
        const char *f = js_get(t, e, "function"), *a = js_get(f, e, "arguments");
        struct sb nm = { 0 };
        if (k < 0 || k >= MAXCALL) continue;                 /* more than there may be: not done */
        if (k >= ncall) ncall = k + 1;
        if (!js_str(js_get(f, e, "name"), e, &nm) && nm.n) strlcpy(call[k].name, nm.p, sizeof call[k].name);
        sb_free(&nm);
        if (a && *a == '{') { const char *z = js_skip(a, e); if (z) sb_put(&call[k].args, a, (int)(z - a)); }
        else if (a && call[k].args.n < ARGS_MAX) js_str(a, e, &call[k].args);
        view_dirty = 1;
    }
}

static void ask(void);
static void call_off(void);
static void calls_drop(void)
{
    for (int i = 0; i < MAXCALL; i++) { sb_free(&call[i].args); call[i].name[0] = 0; }
    ncall = at_call = 0;
}

static void call_end(struct look *k)            /* k has its answer: it is counted, and the model hears when few are left */
{
    if (P.tools_end) P.tools_end(k, row + 1);
    if (k->vain) { empty++; row += k->again == 2 ? 4 : 1; }        /* again 2: it goes round in circles */
    else { looks++; row = 0; }
    int left = P.most() - looks;
    const char *nl = k->res.n && k->res.p[k->res.n - 1] != '\n' ? "\n" : "";
    if (spent()) sb_fmt(&k->res, "%s(That was the last call of this answer. Now tell the owner in a few plain sentences what is done and what is still open. They have a button that lets you go on.)", nl);
    else if (!k->vain && (left == 5 || left == 2 || left == 1))
        sb_fmt(&k->res, "%s(%d call%s left in this answer. Bring what you are at to a state that works.)", nl, left, left == 1 ? " is" : "s are");
}

/* does the calls the model asked for, one after the other, and asks again with what they gave.  One may take its
 * time (a build, a card that waits for the owner's click): talk_tool_done() goes on from there. */
static void calls_run(void)
{
    while (at_call < ncall) {
        int i = at_call++;
        struct look *k = kmalloc(sizeof *k);
        if (!k) break;
        memset(k, 0, sizeof *k);
        strlcpy(k->name, call[i].name, sizeof k->name);
        k->args = call[i].args;
        memset(&call[i].args, 0, sizeof call[i].args);
        const char *a = k->args.p, *z = a ? js_skip(a, a + k->args.n) : 0;
        if (!z || *a != '{') { k->broken = a && k->args.n; sb_free(&k->args); sb_put(&k->args, "{}", 2); }     /* no object: as if nothing was given */
        k->round = rounds;
        struct msg *m = msg_add(W_LOOK, "", 0);
        m->lk = k;
        m->t0 = clock_ms();                                  /* an action that waits for a click begins again with the yes (bld_ask.c) */
        think_to(m);                                         /* the first call of the round, when no words came before it */
        if (!spent()) {
            going = k;
            if (P.tools_run(m)) return;
            call_end(k);
            going = 0;
        } else {
            sb_put(&k->res, "Not done: there are no more calls in this answer.", -1);
            k->vain = 1;
            sb_put(&m->t, "Not done any more in this answer", -1);
        }
    }
    char did[160] = "";                                      /* which, and how long the call and its answer were; not what was asked */
    for (int i = nmsg - 1, o = 0; i >= 0 && msgs[i].lk && msgs[i].lk->round == rounds && o < 120; i--) {
        const struct look *k = msgs[i].lk;
        int plain = *k->name != 0;
        for (const char *p = k->name; *p; p++) plain &= *p == '_' || (*p >= 'a' && *p <= 'z');
        o += ksnprintf(did + o, sizeof did - (size_t)o, "%s%.24s %d>%d", o ? ", " : ": ", plain ? k->name : "?", k->args.n, k->res.n);
    }
    klog(KLOG_INFO, "%s: %d lookups, %d in this answer, %d brought nothing%s", P.tag, ncall, looks + empty, empty, did);
    calls_drop();
    talk_quiet = 1;
    talk_save(0);
    ask();
}

static void do_calls(void)
{
    if (ans >= 0) msgs[ans].busy = 0;
    ans = -1;
    rounds++;
    at_call = 0;
    calls_run();
}

struct msg *talk_tool(void)
{
    for (int i = nmsg - 1; going && i >= 0; i--) if (msgs[i].lk == going) return &msgs[i];
    return 0;
}

void talk_tool_done(void)
{
    if (!going) return;
    call_end(going);
    going = 0;
    view_dirty = 1;
    calls_run();
}

static void call_off(void)                      /* Stop, New: the call that goes on ends without its answer */
{
    struct look *k = going;
    if (!k) return;
    if (P.tools_stop) P.tools_stop();
    going = 0;
    sb_put(&k->res, "\nThe owner pressed Stop.", -1);
}

int talk_doing(char *out, int cap)              /* what goes on now, in words of the program's */
{
    struct msg *m = talk_tool();
    if (!P.doing) return 0;
    if (m) return P.doing(m->lk->name, m->lk->args.p, m->lk->args.n, out, cap);
    return ncall && P.doing(call[ncall - 1].name, call[ncall - 1].args.p ? call[ncall - 1].args.p : "", call[ncall - 1].args.n, out, cap);
}

static const char stopped_at[] = "Stopped here";  /* how the line begins, in the state too */
static void stop_line(void)                     /* the owner reads why it ended, and has "Go on" under it */
{
    char t[200];
    if (looks >= P.most()) ksnprintf(t, sizeof t, "%s after %d steps, so that it does not go on for ever without you. Everything so far is kept.", stopped_at, looks);
    else {
        int c = nmsg - 1;
        while (c > 0 && !msgs[c].lk) c--;
        ksnprintf(t, sizeof t, "%s, because %s. Everything so far is kept.", stopped_at, msgs[c].lk && msgs[c].lk->again == 2 ? "it went round in circles" : "the last steps brought nothing");
    }
    msg_add(W_NOTE, t, -1);
    klog(KLOG_INFO, "%s: stopped after %d calls, %d brought nothing", P.tag, looks + empty, empty);
}

/* Late in a long talk a call of a small model's sometimes comes as text: "<parameter=new> ... </tool_call>".  Nobody wants to read that: it is taken out.
 * 1: there was some */
static int call_in_text(struct sb *t)
{
    static const char *const mark[] = { "<tool_call>", "<function=", "<parameter=", "</parameter>", "</function>", "</tool_call>" };
    char *first = 0;
    if (!t->p || (!strstr(t->p, "</tool_call>") && !strstr(t->p, "</function>") && !strstr(t->p, "<tool_call>\n") && !strstr(t->p, "<function="))) return 0;
    for (int i = 0; i < 6; i++) { char *a = strstr(t->p, mark[i]); if (a && (!first || a < first)) first = a; }
    if (first) { t->n = (int)(first - t->p); *first = 0; }
    return first != 0;
}

/* /compact: the summary stands for the talk from now on, in the system message; the talk itself goes */
static void compacted(struct msg *m)
{
    struct sb s = { 0 }, t = { 0 };
    int n = nmsg;
    compacting = 0;
    if (!m->t.n) return;
    sb_put(&s, m->t.p, m->t.n);
    msg_drop(0, n);
    sb_free(&talk_summary);
    talk_summary = s;
    sb_fmt(&t, "The talk before this was summed up with /compact (%d messages); the model goes on from this:\n\n%s", n, s.p);
    msg_add(W_NOTE, t.p ? t.p : "", t.n);
    sb_free(&t);
    talk_ctx = 0;
    view_bottom();
}

void talk_compact(void)
{
    int you = 0;
    for (int i = 0; i < nmsg; i++) you += msgs[i].who == W_YOU;
    if (talk_busy) { view_say("Wait until the answer is complete, or stop it."); return; }
    if (!you) { view_say("There is nothing to sum up yet."); return; }
    compacting = 1;
    msg_add(W_YOU, "/compact", -1);
    talk_save(0);
    begin();
}

static void on_done(int err, int http)
{
    if (!err && !oops.n && P.tools && ncall && !spent()) { asked_again = 0; do_calls(); return; }
    calls_drop();
    if (err || oops.n) { if (ans >= 0) msgs[ans].busy = 0; fail(err ? err : NE_HTTP, http); return; }
    if (P.tools && ans >= 0 && call_in_text(&msgs[ans].t) && !asked_again && !spent()) {
        asked_again = 1;
        klog(KLOG_INFO, "%s: a call came as text, asks again", P.tag);
        msgs[ans].busy = 0;
        while (msgs[ans].t.n && k_isspace((uint8_t)msgs[ans].t.p[msgs[ans].t.n - 1])) msgs[ans].t.p[--msgs[ans].t.n] = 0;
        if (!msgs[ans].t.n && ans == nmsg - 1) { sb_free(&msgs[ans].t); nmsg--; }
        ans = -1;
        talk_quiet = 1;
        view_dirty = 1;
        ask();
        return;
    }
    if (P.tools && ans == nmsg - 1 && ans >= 0 && !msgs[ans].t.n) { sb_free(&msgs[ans].t); nmsg--; ans = -1; }       /* nothing was left of it */
    if (ans < 0 && !asked_again) {              /* it only thought, and said nothing (sometimes its call is lost in there): once more */
        asked_again = 1;
        klog(KLOG_INFO, "%s: an empty answer, asks again", P.tag);
        talk_quiet = 1;
        ask();
        return;
    }
    int full = P.tools && spent();
    if (ans < 0 && full) { talk_busy = 0; stop_line(); talk_save(0); return; }
    if (ans < 0) { sb_free(&oops); fail(NE_EMPTY, http); return; }
    struct msg *m = &msgs[ans];
    while (m->t.n && k_isspace((uint8_t)m->t.p[m->t.n - 1])) m->t.p[--m->t.n] = 0;
    m->busy = 0;
    ans = -1;
    talk_busy = 0;
    view_dirty = 1;
    klog(KLOG_INFO, "%s: answered with %d bytes in %u ms", P.tag, m->t.n, (unsigned)(clock_ms() - talk_since));
    if (full) stop_line();
    if (compacting) compacted(m);
    talk_save(0);
}

static void on_models(const char *p, int n)
{
    const char *e = p + n;
    struct sb s = { 0 };
    const char *m0 = js_at(js_get(p, e, "data"), e, 0);
    long mx = js_int(js_get(m0, e, "max_model_len"), e, 0);  /* vLLM; llama.cpp: meta.n_ctx_train */
    if (!mx) mx = js_int(js_get(js_get(m0, e, "meta"), e, "n_ctx_train"), e, 0);
    if (mx > 0 && !talk_ctx_max) talk_ctx_max = (int)mx;
    if (!js_str(js_get(m0, e, "id"), e, &s) && s.n) strlcpy(found, s.p, sizeof found);
    sb_free(&s);
}

/* No model named anywhere (no /etc/devios/chat.conf, none picked in the talk; a new install): the model the server runs, asked for when the
 * window comes, so that its name stands there before the first question.  A question asked meanwhile simply takes the line over (net_start). */
static void found_done(int err, int http) { (void)err; (void)http; if (found[0]) klog(KLOG_INFO, "%s: the server's model is used (none named)", P.tag); view_dirty = 1; }
void talk_find_model(void)
{
    if (talk_busy || model[0] || found[0] || talk_model[0]) return;
    net_start(host, port, "/v1/models", 0, on_models, found_done);
}
const char *talk_found(void) { return found; }

static void on_models_done(int err, int http)
{
    if (err && err != NE_HTTP) { fail(err, http); return; }
    if (!found[0]) strlcpy(found, "default", sizeof found);
    ask();
}

/* llama.cpp's /props says what the model takes; another server may have no such page */
static void on_props(const char *p, int n)
{
    const char *e = p + n, *v = js_get(js_get(p, e, "modalities"), e, "vision");
    long c = js_int(js_get(js_get(p, e, "default_generation_settings"), e, "n_ctx"), e, 0);
    if (!c) c = js_int(js_get(p, e, "n_ctx"), e, 0);
    if (c > 0) talk_ctx_max = (int)c;                        /* what the server was started with */
    if (v) talk_eyes = *v == 't';
}

static void on_props_done(int err, int http)
{
    if (err && err != NE_HTTP) { fail(err, http); return; }
    for (int i = nmsg - 1; !talk_eyes && i >= 0; i--) if (msgs[i].who == W_YOU) {
        int np = 0;
        for (int k = 0; k < msgs[i].natt; k++) np += msgs[i].att[k].kind == A_PIC;
        if (np) msg_add(W_NOTE, "The model that runs on your PC now can't see pictures. It is told only that there is one.", -1);
        break;
    }
    ask();
}

static void ask(void)
{
    struct sb b = { 0 };
    int r;
    talk_sent = nmsg;
    sb_free(&thought);
    if (P.tools && !eyes_asked) {
        eyes_asked = 1;
        talk_eyes = -1;
        r = net_start(host, port, "/props", 0, on_props, on_props_done);
    } else if (!model[0] && !found[0]) r = net_start(host, port, "/v1/models", 0, on_models, on_models_done);
    else {
        request_body(&b);
        r = net_start(host, port, "/v1/chat/completions", &b, on_data, on_done);
    }
    if (r) fail(r, 0);
}

static void begin(void)
{
    conf_load();
    sb_free(&oops);
    calls_drop();
    sb_free(&now);
    if (P.now) P.now(&now);
    looks = empty = row = asked_again = 0;
    eyes_asked = 0;
    ans = -1;
    talk_busy = talk_quiet = 1;
    talk_since = clock_ms();
    view_bottom();
    ask();
}

/* The owner writes while it works.  A call that goes on is not disturbed: the words stand behind it, and go along with the next request.  An answer
 * that is coming in stops where it is, and the model answers with these words before it.  Everything is counted anew, as after any question */
int talk_can_join(void) { return talk_busy && P.tools != 0; }
static void join(void)
{
    sb_free(&now);
    if (P.now) P.now(&now);
    looks = empty = row = asked_again = 0;
    view_bottom();
    if (going) return;
    net_stop();
    calls_drop();
    talk_quiet = 1;
    ask();
}

void talk_send(const char *text, int n)
{
    if (talk_busy && !talk_can_join()) return;
    while (n && k_isspace((uint8_t)text[n - 1])) n--;
    if (!n && !npend) return;
    if (!n) {                                                /* only Send: the question that fits */
        text = P.question ? P.question(&pend[0]) : "";
        n = (int)strlen(text);
    }
    if (talk_busy && !going && ans >= 0) { msgs[ans].busy = 0; ans = -1; }
    if (!talk_busy && nmsg > MAXMSG - MAXMSG / 10) msg_archive(MAXMSG / 10);       /* room before an answer begins: nothing moves while it runs */
    struct msg *m = msg_add(W_YOU, text, n);
    if (npend && (m->att = kmalloc(sizeof pend[0] * (size_t)npend))) {
        memcpy(m->att, pend, sizeof pend[0] * (size_t)npend);
        m->natt = npend;
        for (int i = 0; i < npend; i++) image_free(&m->att[i].pic);
        memset(pend, 0, sizeof pend);
        npend = 0;
    }
    if (P.forget) P.forget();
    talk_save(0);
    if (talk_busy) { klog(KLOG_INFO, "%s: the owner writes while it works", P.tag); join(); return; }
    begin();
}

void talk_stop(void)
{
    if (!talk_busy) return;
    net_stop();
    call_off();
    calls_drop();
    if (ans >= 0) msgs[ans].busy = 0;
    ans = -1;
    talk_busy = 0;
    sb_free(&thought);
    msg_add(W_NOTE, "Stopped.", -1);
    compacting = 0;
    klog(KLOG_INFO, "%s: stopped", P.tag);
    talk_save(0);
}

int talk_can_go_on(void)
{
    return P.tools && !talk_busy && nmsg && msgs[nmsg - 1].who == W_NOTE && msgs[nmsg - 1].t.p && !strncmp(msgs[nmsg - 1].t.p, stopped_at, sizeof stopped_at - 1);
}

void talk_go_on(void)                           /* as if the owner had written it: what was done stands before it */
{
    static const char go[] = "Go on where you stopped.";
    if (talk_can_go_on()) talk_send(go, (int)sizeof go - 1);
}

int talk_can_again(void)
{
    if (talk_busy || !nmsg || msgs[nmsg - 1].who != W_NOTE || talk_can_go_on()) return 0;
    for (int i = nmsg - 1; i >= 0; i--) if (msgs[i].who == W_YOU) return 1;
    return 0;
}

void talk_again(void)
{
    if (!talk_can_again()) return;
    int q = nmsg - 1;
    while (msgs[q].who != W_YOU) q--;
    msg_drop(q + 1, nmsg - q - 1);
    begin();
}

void talk_new(void)
{
    if (talk_busy) net_stop();
    call_off();
    calls_drop();
    talk_busy = 0;
    ans = -1;
    msg_drop(0, nmsg);
    talk_ctx = 0;
    sb_free(&talk_summary);
    view_bottom();
    talk_save(0);
}

void talk_switch(const char *file)
{
    talk_stop();
    talk_save(0);
    strlcpy(talk_file, file, sizeof talk_file);
    talk_reload();
}

void talk_reload(void)
{
    int w = want_w, h = want_h;
    talk_stop();
    call_off();
    calls_drop();
    sb_free(&in);
    in_car = in_sel = 0;
    while (npend) pend_drop(npend - 1);
    msg_drop(0, nmsg);
    talk_agent = talk_ctx = 0;
    sb_free(&talk_summary);
    talk_model[0] = 0;
    talk_load();
    want_w = w;
    want_h = h;
    view_bottom();
}

/* ------------------------------------------------------------ the state
 * Lines "KEY=VALUE" with \\ \n \r \t escaped: input=, msg=WHO:TEXT (as, so either version
 * reads the other's), att=NAME (went along with the message before), size=W H, shown=1 (the panel was up when an update came). */
static void esc(struct sb *s, const char *t, int n)
{
    for (int i = 0; i < n; i++) {
        char c = t[i];
        if (c == '\\' || c == '\n' || c == '\r' || c == '\t') {
            char e[2] = { '\\', c == '\n' ? 'n' : c == '\r' ? 'r' : c == '\t' ? 't' : '\\' };
            sb_put(s, e, 2);
        } else sb_put(s, &c, 1);
    }
}

static void unesc(struct sb *s, const char *t, int n)
{
    for (int i = 0; i < n; i++) {
        char c = t[i];
        if (c == '\\' && i + 1 < n) { c = t[++i]; c = c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c; }
        sb_put(s, &c, 1);
    }
}

/* one message as state lines: msg=, then what a step ran (cmd= ran= out=), what a call of the model's was and gave (call= args= res=, so that after a
 * restart the model still knows what its tools did), the names of what went along (att=) */
static void msg_lines(struct sb *b, int i)
{
    const struct msg *m = &msgs[i];
    sb_fmt(b, "msg=%d:", m->who);
    esc(b, m->t.p, m->t.n);
    sb_put(b, "\n", 1);
    if (m->cmd.n) {                                          /* what a step ran, how it went and the end of what it wrote: shown again after a restart */
        const struct sb *o = m->lk ? &m->lk->show : 0;
        sb_put(b, m->did ? "did=" : "cmd=", 4);
        esc(b, m->cmd.p, KMIN(m->cmd.n, 16384));
        sb_fmt(b, "\nran=%d %d\n", m->code, m->ms);
        if (o && o->n) {
            int from = KMAX(o->n - OUT_KEEP, 0);
            while (from < o->n && ((uint8_t)o->p[from] & 0xC0) == 0x80) from++;
            sb_put(b, "out=", 4);
            esc(b, o->p + from, o->n - from);
            sb_put(b, "\n", 1);
        }
    }
    if (m->lk && m->lk->round && m->lk->name[0]) {           /* older versions skip these lines */
        const struct look *k = m->lk;
        sb_fmt(b, "call=%d ", k->round);
        esc(b, k->name, (int)strlen(k->name));
        sb_put(b, "\nargs=", -1);
        esc(b, k->args.p, KMIN(k->args.n, 65536));
        sb_put(b, "\nres=", -1);
        if (k->res.n <= RES_KEEP) esc(b, k->res.p, k->res.n);
        else {                                               /* a long one: its start and its end, and how much is left out between */
            int h = RES_KEEP * 3 / 4, t = k->res.n - (RES_KEEP - h);
            while (h > 0 && ((uint8_t)k->res.p[h] & 0xC0) == 0x80) h--;
            while (t < k->res.n && ((uint8_t)k->res.p[t] & 0xC0) == 0x80) t++;
            char mid[80];
            int ml = ksnprintf(mid, sizeof mid, "\n[... %d bytes left out here when the talk was saved ...]\n", t - h);
            esc(b, k->res.p, h);
            esc(b, mid, ml);
            esc(b, k->res.p + t, k->res.n - t);
        }
        sb_put(b, "\n", 1);
    }
    for (int k = 0; k < m->natt; k++) {                      /* the name only, never what was in it */
        sb_put(b, "att=", 4);
        esc(b, m->att[k].name, (int)strlen(m->att[k].name));
        sb_put(b, "\n", 1);
    }
}

void talk_save(int shown)
{
    struct sb b = { 0 };
    int first = 0;
    sb_put(&b, "input=", 6);
    esc(&b, in.p, in.n < 32768 ? in.n : 0);
    sb_fmt(&b, "\nsize=%d %d\n", want_w, want_h);
    if (shown) sb_put(&b, "shown=1\n", -1);
    if (!think_shown) sb_put(&b, "think=0\n", -1);
    if (talk_agent) sb_put(&b, "agent=1\n", -1);           /* Plan; older versions skip lines they do not know */
    if (talk_ctx) sb_fmt(&b, "ctx=%d %d\n", talk_ctx, talk_ctx_max);
    if (talk_model[0]) sb_fmt(&b, "model=%s\n", talk_model);
    if (talk_summary.n) { sb_put(&b, "summary=", -1); esc(&b, talk_summary.p, talk_summary.n); sb_put(&b, "\n", 1); }
    if (P.save) P.save(&b);
    int head = b.n;
    for (int i = first; i < nmsg; i++) msg_lines(&b, i);
    if (b.n > STATE_MAX && !b.bad && !talk_busy) {          /* too long: the oldest go to <talk>.older (down to two thirds), then it is written again */
        int n = 0;
        for (int i = 0, o = b.n - head; i < nmsg - 1 && o > STATE_MAX * 2 / 3; i++, n++) { struct sb t = { 0 }; msg_lines(&t, i); o -= t.n; sb_free(&t); }
        sb_free(&b);
        msg_archive(KMAX(n, 1));
        talk_save(shown);
        return;
    }
    char path[160], tmp[168];
    ksnprintf(path, sizeof path, "%s/%s.state", P.dir, talk_file);
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    struct vfs_stat st;
    if (vfs_stat(P.dir, &st)) vfs_mkdir_p(P.dir, 0755);      /* behind the fence even a try at the folders above it is refused */
    int fd = b.bad ? -1 : dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (fd >= 0) {
        int o = 0;
        while (o < b.n) { long w = dv_write(fd, b.p + o, (size_t)(b.n - o)); if (w == -EINTR) continue; if (w <= 0) break; o += (int)w; }
        dv_close(fd);
        if (o == b.n) dv_rename(tmp, path);
        else dv_unlink(tmp);
    }
    sb_free(&b);
}

int talk_load(void)
{
    char *d = 0;
    size_t len = 0;
    int shown = 0;
    char path[128];
    ksnprintf(path, sizeof path, "%s/%s.state", P.dir, talk_file);
    if (P.load) P.load(0, 0);                                /* a state begins: what the program keeps of the one before goes */
    if (vfs_read_all(path, (void **)&d, &len, STATE_MAX + (1 << 20)) || !d) return 0;
    int top = 0;
    for (char *l = d, *e; l && l < d + len; l = e ? e + 1 : 0) {
        e = memchr(l, '\n', (size_t)(d + len - l));
        int n = (int)((e ? e : d + len) - l);
        if (n > 6 && !memcmp(l, "input=", 6)) {
            unesc(&in, l + 6, n - 6);
            in_car = in_sel = in.n;
        } else if (n > 5 && !memcmp(l, "size=", 5)) {
            char *q;
            want_w = (int)kstrtol(l + 5, &q, 10);
            want_h = (int)kstrtol(q, 0, 10);
        } else if (n == 7 && !memcmp(l, "shown=1", 7)) shown = 1;
        else if (n == 7 && !memcmp(l, "think=0", 7)) think_shown = 0;
        else if (n == 7 && !memcmp(l, "agent=1", 7)) talk_agent = 1;
        else if (n > 4 && !memcmp(l, "ctx=", 4)) { char *q; talk_ctx = (int)kstrtol(l + 4, &q, 10); talk_ctx_max = (int)kstrtol(q, 0, 10); }
        else if (n > 6 && !memcmp(l, "model=", 6)) strlcpy(talk_model, l + 6, KMIN((size_t)(n - 6) + 1, sizeof talk_model));
        else if (n > 8 && !memcmp(l, "summary=", 8)) { sb_free(&talk_summary); unesc(&talk_summary, l + 8, n - 8); }
        else if (P.load && P.load(l, n)) { }
        else if (n > 6 && !memcmp(l, "msg=", 4) && l[5] == ':') {
            struct msg *m = msg_add(l[4] == '0' ? W_YOU : l[4] == '1' ? W_CHAT : l[4] == '3' ? W_LOOK : W_NOTE, "", 0);
            unesc(&m->t, l + 6, n - 6);
            static const char *const asks[] = { "Asks: ", "A new app: " };      /* DeviBuilder's cards: this one was still open */
            for (int k = 0; k < 2 && m->who == W_LOOK && m->t.p; k++)
                if (!strncmp(m->t.p, asks[k], strlen(asks[k]))) {
                    struct sb t = { 0 };
                    sb_fmt(&t, "Not done: %s. DeviBuilder ended before you answered", m->t.p + (k ? 0 : 6));
                    if (t.bad) { sb_free(&t); break; }
                    sb_free(&m->t);
                    m->t = t;
                    break;
                }
        } else if (n > 4 && (!memcmp(l, "cmd=", 4) || !memcmp(l, "did=", 4)) && nmsg) {
            msgs[nmsg - 1].did = l[0] == 'd';
            sb_free(&msgs[nmsg - 1].cmd);
            unesc(&msgs[nmsg - 1].cmd, l + 4, n - 4);
        } else if (n > 4 && !memcmp(l, "ran=", 4) && nmsg) {
            char *q;
            msgs[nmsg - 1].code = (int)kstrtol(l + 4, &q, 10);
            msgs[nmsg - 1].ms = (int)kstrtol(q, 0, 10);
        } else if (n > 4 && !memcmp(l, "out=", 4) && nmsg) {
            struct msg *m = &msgs[nmsg - 1];
            if (!m->lk && !(m->lk = kzalloc(sizeof *m->lk))) continue;           /* like line_add's: the model does not get it */
            strlcpy(m->lk->title, "Output", sizeof m->lk->title);
            sb_free(&m->lk->show);
            unesc(&m->lk->show, l + 4, n - 4);
        } else if (n > 5 && !memcmp(l, "call=", 5) && nmsg) {      /* a call of the model's: the request has it again after a restart */
            struct msg *m = &msgs[nmsg - 1];
            char *q;
            int r = (int)kstrtol(l + 5, &q, 10);
            if (r <= 0 || !q || *q != ' ' || (!m->lk && !(m->lk = kzalloc(sizeof *m->lk)))) continue;
            struct sb nm = { 0 };
            unesc(&nm, q + 1, (int)(l + n - q - 1));
            strlcpy(m->lk->name, nm.p ? nm.p : "", sizeof m->lk->name);
            sb_free(&nm);
            m->lk->round = r;
            top = KMAX(top, r);
        } else if (n >= 5 && !memcmp(l, "args=", 5) && nmsg && msgs[nmsg - 1].lk) {
            sb_free(&msgs[nmsg - 1].lk->args);
            unesc(&msgs[nmsg - 1].lk->args, l + 5, n - 5);
        } else if (n >= 4 && !memcmp(l, "res=", 4) && nmsg && msgs[nmsg - 1].lk) {
            sb_free(&msgs[nmsg - 1].lk->res);
            unesc(&msgs[nmsg - 1].lk->res, l + 4, n - 4);
        } else if (n > 4 && !memcmp(l, "att=", 4) && nmsg) {
            struct msg *m = &msgs[nmsg - 1];
            struct att *a = m->natt < MAXATT ? krealloc(m->att, sizeof *a * (size_t)(m->natt + 1)) : 0;
            struct sb t = { 0 };
            if (!a) continue;
            m->att = a;
            a += m->natt++;
            memset(a, 0, sizeof *a);
            unesc(&t, l + 4, n - 4);
            strlcpy(a->name, t.p ? t.p : "", sizeof a->name);
            sb_free(&t);
        }
    }
    kmfree(d);
    if (top > rounds) rounds = top;                          /* the next round of calls gets a number of its own */
    for (int i = 0; i < nmsg; i++)                           /* a call whose line said it waited for a click: its result says so too */
        if (msgs[i].lk && msgs[i].lk->round && !msgs[i].lk->res.n) sb_put(&msgs[i].lk->res, "Not done: DeviBuilder ended before this was answered.", -1);
    int calls = 0;
    for (int i = 0; i < nmsg; i++) calls += msgs[i].lk && msgs[i].lk->round;
    klog(KLOG_INFO, "%s: restored %d messages (%d calls), %d bytes", P.tag, nmsg, calls, (int)len);
    return shown;
}
