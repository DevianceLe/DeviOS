/* bld_calls.c -- what every call of the model's goes through (builder.h), whichever tool it is for:
 *   before  a call that lacks an argument is answered with what is missing and how it has to look, out of the tools' own
 *           list (tools_spec); one that was made already, with nothing done since, gets the answer it got then
 *   after   what brought nothing is marked (look.vain): such calls do not use up the answer's number (chat_talk.c).  After
 *           three in a row the model is told that it is not there, and what to do instead */
#include "builder.h"

#define ROW  3

static const char line_unclear[] = "A step was not complete, so nothing was done";

void call_no(struct look *k, const char *why)                /* the call brought nothing */
{
    sb_put(&k->res, why, -1);
    k->vain = 1;
}

/* ------------------------------------------------------------ is anything missing? */
static const char *ws(const char *p, const char *e) { while (p && p < e && k_isspace((uint8_t)*p)) p++; return p; }

/* an object's next member: its name into key, its value; p goes behind it.  0: there is none */
static const char *member(const char **p, const char *e, struct sb *key)
{
    const char *q = ws(*p, e), *v;
    sb_free(key);
    if (!q || q >= e) return 0;
    if (*q == '{' || *q == ',') q = ws(q + 1, e);
    if (q >= e || *q != '"' || js_str(q, e, key) || !(q = js_skip(q, e))) return 0;
    q = ws(q, e);
    if (q >= e || *q != ':') return 0;
    v = ws(q + 1, e);
    *p = js_skip(v, e);
    return *p ? v : 0;
}

static int in_list(const char *l, const char *e, const char *w)
{
    struct sb s = { 0 };
    const char *v;
    int hit = 0;
    for (int i = 0; l && !hit && (v = js_at(l, e, i)); i++) { s.n = 0; hit = !js_str(v, e, &s) && s.n && !strcmp(s.p, w); }
    sb_free(&s);
    return hit;
}

static int fits(const char *v, const char *e, char type)     /* the type's first letter in the list */
{
    if (type == 's') return *v == '"';
    if (type == 'i') return k_isdigit((uint8_t)*v) || *v == '-' || (*v == '"' && v + 1 < e && k_isdigit((uint8_t)v[1]));
    if (type == 'b') return *v == 't' || *v == 'f';
    return *v == '[' || *v == '"';                           /* one step alone is taken too */
}

static void name_it(struct sb *o, const char *key) { sb_fmt(o, "%s\"%.40s\"", o->n ? ", " : "", key); }

int call_unclear(struct msg *m)                              /* 1: it cannot be done as it stands, and res says why */
{
    struct look *k = m->lk;
    const char *l = tools_spec(), *e = l + strlen(l), *f = 0, *v, *t;
    const char *a = k->args.p, *z = a + k->args.n;
    struct sb key = { 0 }, ty = { 0 }, about = { 0 }, miss = { 0 }, wrong = { 0 }, other = { 0 }, form = { 0 };
    int known = 0;
    for (int i = 0; (t = js_at(l, e, i)); i++) {
        f = js_get(t, e, "function");
        key.n = 0;
        if (!js_str(js_get(f, e, "name"), e, &key) && key.n && !strcmp(key.p, k->name)) break;
    }
    if (!t || (act_known(k->name) && !k->broken)) { sb_free(&key); return 0; }      /* the actions look at theirs themselves */
    f = js_get(f, e, "parameters");
    const char *pr = js_get(f, e, "properties"), *rq = js_get(f, e, "required"), *p = pr;
    while (pr && (v = member(&p, e, &key))) {
        const char *g = js_get(a, z, key.p);
        int need = in_list(rq, e, key.p);
        ty.n = about.n = 0;
        js_str(js_get(v, e, "type"), e, &ty);
        js_str(js_get(v, e, "description"), e, &about);
        char c = ty.n ? ty.p[0] : 's';
        known += g != 0;
        if (!g || *g == 'n' || (need && g[0] == '"' && g[1] == '"' && strcmp(key.p, "new"))) { if (need) name_it(&miss, key.p); }      /* "new" may be empty: it takes the old text out */
        else if (!fits(g, z, c)) name_it(&wrong, key.p);
        sb_fmt(&form, "%s\"%s\": %s%s%s%s%s", form.n ? ", " : "", key.p, c == 's' ? "\"" : c == 'a' ? "[\"" : "", about.n ? about.p : "", need ? "" : " (may be left out)", c == 's' ? "\"" : c == 'a' ? "\"]" : "",
               c == 'b' ? " (true or false)" : "");
    }
    for (p = a; pr && (v = member(&p, z, &key)); ) if (!js_get(pr, e, key.p)) name_it(&other, key.p);
    if (!form.n) other.n = 0;                                /* it takes nothing: whatever came along does no harm */
    int bad = k->broken ? form.n > 0 : miss.n || wrong.n || (other.n && !known);
    if (bad) {
        struct sb *o = &k->res;
        sb_put(o, "Nothing was done. ", -1);
        if (k->broken) sb_put(o, "The arguments could not be read: they are not one whole JSON object, or they end in the middle. ", -1);
        else if (miss.n) sb_fmt(o, "Missing: %s. ", miss.p);
        if (wrong.n) sb_fmt(o, "Of the wrong kind: %s. ", wrong.p);
        if (other.n) sb_fmt(o, "It does not know: %s. ", other.p);
        sb_fmt(o, "Call it again, with everything in one call, like this:\n%s {%s}", k->name, form.p);
        k->vain = 2;                                         /* what to do is said already */
        sb_put(&m->t, line_unclear, -1);
        klog(KLOG_INFO, "dv-builder: a call of %s was not complete", k->name);
    }
    sb_free(&key); sb_free(&ty); sb_free(&about); sb_free(&miss); sb_free(&wrong); sb_free(&other); sb_free(&form);
    return bad;
}

/* ------------------------------------------------------------ was it asked already? */
/* SAME: always the same answer.  STILL: as long as nothing was done since.  LIVE: as STILL, but things move by themselves, so
 * only for a while.  LOOK: it is done, and what it gives is compared (a file that was changed is no repeat).
 * DOES: it does something; only a No of the owner's is repeated */
enum { DOES, SAME, STILL, LIVE, LOOK };
#define LIVE_MS 20000
static int kind_of(const char *name)
{
    static const struct { const char *n; int kind; } t[] = { { "kit_lookup", SAME }, { "find_program", STILL }, { "installed_packages", STILL }, { "largest_files", STILL }, { "system_log", LIVE },
        { "system_numbers", LIVE }, { "running_programs", LIVE }, { "disk_use", LIVE }, { "list_folder", LOOK }, { "read_text_file", LOOK }, { "read_source", LOOK }, { "search_source", STILL }, { "app_output", LOOK } };
    for (int i = 0; i < (int)KARRAY_SIZE(t); i++) if (!strcmp(t[i].n, name)) return t[i].kind;
    return DOES;
}

static int same_args(const struct sb *a, const struct sb *b)         /* but for the spaces between them */
{
    int i = 0, j = 0, in_ = 0;
    for (;;) {
        while (!in_ && i < a->n && k_isspace((uint8_t)a->p[i])) i++;
        while (!in_ && j < b->n && k_isspace((uint8_t)b->p[j])) j++;
        if (i >= a->n || j >= b->n) return i >= a->n && j >= b->n;
        if (a->p[i] != b->p[j]) return 0;
        if (in_ && a->p[i] == '\\' && i + 1 < a->n && j + 1 < b->n) { if (a->p[i + 1] != b->p[j + 1]) return 0; i++; j++; }
        else if (a->p[i] == '"') in_ = !in_;
        i++;
        j++;
    }
}

/* a search that brought all there is brings no more with another number of lines */
static int same_search(const struct look *q, const struct look *k)
{
    static const char *const f[] = { "word", "what", "folder" };
    int same = !(q->res.p && strstr(q->res.p, " shown: ")), all = q->res.p && strstr(q->res.p, "note it is not in ") != 0;      /* all: it was not in that folder, so it brought the places everywhere */
    for (int i = 0; i < (all ? 2 : 3) && same; i++) {
        struct sb a = { 0 }, b = { 0 };
        arg_text(q, f[i], &a);
        arg_text(k, f[i], &b);
        const char *x = a.n ? a.p : i == 1 ? "text" : "", *y = b.n ? b.p : i == 1 ? "text" : "";
        same = !strcmp(x, y);
        sb_free(&a);
        sb_free(&b);
    }
    return same;
}

/* the same call before this one in this answer, the first of them that was really done; *times: how often; *did: something was done since the last */
static struct look *before(const struct look *k, int *times, int *did)
{
    int i = nmsg - 1;
    struct look *first = 0;
    *times = *did = 0;
    while (i >= 0 && msgs[i].lk != k) i--;
    for (i--; i >= 0 && msgs[i].who != W_YOU; i--) {
        struct look *q = msgs[i].lk;
        if (!q || !q->round) continue;
        if (!strcmp(q->name, k->name) && (same_args(&q->args, &k->args) || (!strcmp(k->name, "search_source") && same_search(q, k)))) { ++*times; first = q; if (!q->again) break; }
        else if (!*times && kind_of(q->name) == DOES && !q->vain) *did = 1;
    }
    return first;
}

/* A small model can ask the same for ever, whatever it is told.  After the third time that tool is not on its list any more, until another
 * call has brought something: then it has to do something else, or answer. */
static char barred[40];
static int only_do;                                          /* it looked and looked: no lookup at all until it has done something */
#define LOOKED_MOST(os) ((os) ? 45 : 25)
int call_barred(const char *name) { return !strcmp(barred, name) || (only_do && kind_of(name) != DOES); }
int calls_barred(void) { return *barred || only_do; }
void calls_new_question(void) { barred[0] = 0; only_do = 0; }

static void was_asked(struct look *k, const struct look *q, int times)       /* res: what it gave then */
{
    struct sb o = { 0 };
    if (times > 1) {
        strlcpy(barred, k->name, sizeof barred);
        sb_fmt(&o, "You have made exactly this call %d times now. Its answer stands above and stays the same. You cannot call %s again before you have done something else. "
                   "Go on with the next step, with what you have found so far.", times + 1, k->name);
    }
    else {
        sb_put(&o, "You made exactly this call already in this answer, and it gives the same again. Do not repeat it. It gave:\n", -1);
        sb_put(&o, q->res.p ? q->res.p : "", KMIN(q->own, q->res.n));
    }
    sb_free(&k->res);
    k->res = o;
    k->vain = k->again = 1;
}

/* The same thing done by turns (a command, another one, the first again ...), and nothing else in between:
 * 1: since this call was made last, everything done had been done before too, and it gave the same the last two times.  A build after a change is no
 * circle: the change is new */
static int alike(const struct look *a, const struct look *b) { return a->own == b->own && a->res.n >= a->own && b->res.n >= b->own && (!a->own || !memcmp(a->res.p, b->res.p, (size_t)a->own)); }
static int same_call(const struct look *a, const struct look *b) { return !strcmp(a->name, b->name) && same_args(&a->args, &b->args); }
static struct look *last_same(int i, int *at)                /* the call like message i's that was really done last, in this answer */
{
    const struct look *k = msgs[i].lk;
    for (i--; i >= 0 && msgs[i].who != W_YOU; i--) {
        struct look *q = msgs[i].lk;
        if (q && q->round && !q->again && same_call(q, k)) { *at = i; return q; }
    }
    return 0;
}
static int in_circles(const struct look *k)
{
    int i = nmsg - 1, a, b, c;
    while (i >= 0 && msgs[i].lk != k) i--;
    struct look *q = i < 0 ? 0 : last_same(i, &a), *r = q ? last_same(a, &b) : 0;
    if (!r || !alike(q, r)) return 0;
    for (int j = i - 1; j > a; j--) if (msgs[j].lk && msgs[j].lk->round && !msgs[j].lk->again && !last_same(j, &c)) return 0;
    return 1;
}

int call_again(struct msg *m)                                /* 1: it is answered with what it gave before */
{
    struct look *k = m->lk;
    int times, did, kind = kind_of(k->name);
    k->at = clock_ms();
    if (kind != DOES && only_do) {
        sb_put(&k->res, "Not done: there are no more lookups until you have done something. Do the next step, or tell the owner what you found and what is missing.", -1);
        k->vain = 1;
        sb_put(&m->t, "Wanted to look once more, without doing anything", -1);
        return 1;
    }
    if (kind == DOES && in_circles(k)) {
        sb_put(&k->res, "Not done once more. You go round in circles: you made exactly this call before, it gave the same every time (that stands above), and nothing new was done since. "
                        "Now do something really different, or stop here and tell the owner in plain words what you reached, what does not work, and what you would need.", -1);
        k->vain = 1;
        k->again = 2;
        sb_put(&m->t, "Went round in circles: the same step was not done once more", -1);
        klog(KLOG_INFO, "dv-builder: the same %.24s again and nothing new since: not done", k->name);
        return 1;
    }
    if (kind == LOOK) return 0;                              /* calls_end() compares */
    struct look *q = before(k, &times, &did);
    if (!q) return 0;
    if (kind == DOES && !(q->res.p && strstr(q->res.p, "The owner said no"))) return 0;
    if ((kind == STILL || kind == LIVE) && did) return 0;
    if (kind == LIVE && k->at - q->at > LIVE_MS) return 0;
    was_asked(k, q, times);
    struct msg *was = 0;
    for (int i = 0; i < nmsg; i++) if (msgs[i].lk == q) was = &msgs[i];
    sb_fmt(&m->t, "%.300s, again", was && was->t.p ? was->t.p : "Asked");
    return 1;
}

/* There is always more to read, in the project DeviOS above all.  How many lookups it has made in this answer since it last did something */
static int only_looked(const struct look *k)
{
    int n = 0, i = nmsg - 1;
    if (kind_of(k->name) == DOES) return 0;
    while (i >= 0 && msgs[i].lk != k) i--;
    for (; i >= 0 && msgs[i].who != W_YOU; i--) {
        const struct look *q = msgs[i].lk;
        if (!q || !q->round) continue;
        if (kind_of(q->name) == DOES && strcmp(q->name, "name_change")) break;
        n++;
    }
    return n;
}

/* ------------------------------------------------------------ after it: k has its answer.  row: how many in a row have brought nothing, if this one has not */
void calls_end(struct look *k, int row)
{
    int times, did, kind = kind_of(k->name);
    struct msg *sm = talk_tool();
    if (sm && sm->lk == k) steps_end(sm);
    if (kind == LOOK && !k->vain && !k->again) {
        struct look *q = before(k, &times, &did);
        if (q && !q->vain && q->own == k->res.n && q->res.n >= q->own && k->res.n && !memcmp(q->res.p, k->res.p, (size_t)k->res.n)) was_asked(k, q, times);
    }
    if (!k->vain) barred[0] = 0;
    if (kind == DOES) only_do = 0;                           /* also one that failed: it may have to read again for it */
    k->own = k->res.n;
    if (kind == DOES && !k->again && !k->vain) {
        int i = nmsg - 1, a;
        while (i >= 0 && msgs[i].lk != k) i--;
        const struct look *q = i < 0 ? 0 : last_same(i, &a);
        if (q && alike(q, k)) sb_put(&k->res, "\n(This gave exactly the same as the last time.)", -1);
    }
    int looked = only_looked(k);
    if (looked >= LOOKED_MOST(proj_os())) {                  /* the hints did not help: 165 lookups in one answer, and nothing done */
        if (!only_do) klog(KLOG_INFO, "dv-builder: %d lookups and nothing done: no more of them", looked);
        only_do = 1;
        sb_fmt(&k->res, "\n(These were %d lookups in a row, and nothing was done. There are no more lookups now. With what you know: do the next step, or answer the owner in plain words: what you found, "
                        "what is missing, and what you would try next.)\n", looked);
    } else if (proj_os() && looked >= 15 && looked % 10 == 5)
        sb_fmt(&k->res, "\n(You have looked at %d places now without changing anything. When you know which line makes what the owner wants different, change it now: the build and a look show whether it was right, and every change can be taken back. "
                        "If you do not know it, tell the owner what you found and what is missing.)\n", looked);
    if (k->vain != 1 || row < ROW) return;
    klog(KLOG_INFO, "dv-builder: %d calls in a row brought nothing", row);
    if (k->res.n && k->res.p[k->res.n - 1] != '\n') sb_put(&k->res, "\n", 1);
    if (!strcmp(k->name, "kit_lookup"))
        sb_put(&k->res, "This is not there under any name. Do not look for it again. The kit has what its guide tells, and nothing more: write the app with that. Data from the internet comes with app_fetch and in no other "
                        "way. If a part of the wish cannot be done like that, tell the owner so and ask what they want instead.", -1);
    else if (kind != DOES)
        sb_put(&k->res, "This is not there under any name. Do not look for it again. Go on with what you know, or tell the owner in plain words that it is not there.", -1);
    else if (!strcmp(k->name, "edit_source") || !strcmp(k->name, "write_source"))
        sb_fmt(&k->res, proj_os() ? "The last %d calls changed nothing. Do not try it like that again: read_source the lines around the place, then copy a short piece of them exactly." :
                        "The last %d calls changed nothing. Do not try it like that again: read_source the file, then send the whole new file with write_source.", row);
    else sb_fmt(&k->res, "The last %d calls brought nothing. Do not try it like that again: do the next step of the work another way, or tell the owner in plain words what does not work.", row);
}

void calls_vars(varfn v) { SV(barred); SV(only_do); }                 /* what is each session's own (bld_sess.c) */
