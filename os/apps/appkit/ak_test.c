/* ak_test.c -- app-gaps: a project's saved tests, tests.txt (appkit.h; the guide's "Saved tests").  After every build that works
 * the kit plays each test as `look` does and says how it went; a failed test is said, the build stands.  `appkit test PROJECT [N]`
 * plays them alone.
 *
 *   test NAME          a test begins
 *   STEP               the steps of look: click 7, type hello, key enter, wait 500, restart, file a.txt Hi ... (a Python program: type)
 *   see [KIND] TEXT    at the end the window shows TEXT: in a label, a button, a field, a row, what a canvas wrote (a Python program: printed it).
 *                      KIND (label, button, field, row, text, list ...): in those only.  "TEXT" in quotes: a whole text, not a part of one
 *   not [KIND] TEXT    ... and does not show it
 *
 * Each test is a first start in an empty folder, as every look.  The look runs here, in this process, with its lines going into a file
 * (.builds/test.out) and not to the owner: only what a test found is said. */
#include "appkit.h"

#define TESTS_MAX  12
#define CHECKS_MAX 8
#define TESTS_MS   60000                                 /* a build waits so long for its tests at most: DeviBuilder gives a build 120 s */

struct test { char name[80]; int line, n, nsee, nnot; char *steps[STEPS_MAX], *see[CHECKS_MAX], *not_[CHECKS_MAX]; };

static int is_word(const char *s, const char *w) { size_t n = strlen(w); return !strncmp(s, w, n) && (s[n] == ' ' || s[n] == '\t'); }
static char *after(char *s) { while (*s && *s != ' ' && *s != '\t') s++; while (*s == ' ' || *s == '\t') s++; return s; }

/* `appkit lookup tests`: for the model */
const char tests_help[] =
    "## tests.txt: tests that stay\n"
    "Every build that works plays the tests of tests.txt again, each as a look in an empty folder, and says \"test N ok\" or \"test N failed\" and why. "
    "A failed test does not take the build back: mend the app (or the test, when the owner changed what is right).\n"
    "```\n"
    "test Adds two numbers\n"
    "click 7\n"
    "click +\n"
    "click 8\n"
    "click =\n"
    "see label \"15\"\n"
    "\n"
    "test Clears\n"
    "click 9\n"
    "click C\n"
    "not label 9\n"
    "```\n"
    "A test: \"test NAME\", the steps of look_at_app, then what must be there at the end: see TEXT, not TEXT. Before TEXT a kind narrows it: label, button, field, row, "
    "text (what a canvas wrote), list, checkbox, window. \"TEXT\" in quotes is a whole text, without quotes a part of one. A Python program: type steps, and see what it printed. "
    "12 tests at most, a minute in all. Write one for each thing the owner said the app must do.\n";

/* the tests of text (changed in place); their count; a line that belongs to no test is said once */
static int parse(char *text, struct test *t, int max)
{
    int n = 0, said = 0, ln = 0;
    for (char *s = text; s && *s; ) {
        char *e = strchr(s, '\n'), *a = s;
        if (e) *e = 0;
        ln++;
        s = e ? e + 1 : 0;
        size_t l = strlen(a);
        while (l && (a[l - 1] == '\r' || a[l - 1] == ' ' || a[l - 1] == '\t')) a[--l] = 0;
        while (*a == ' ' || *a == '\t') a++;
        if (!*a || *a == '#') continue;
        if (is_word(a, "test") || !strcmp(a, "test")) {
            if (n == max) { say("warning tests.txt:%d: %d tests at most: the rest are not played", ln, max); break; }
            memset(&t[n], 0, sizeof t[n]);
            strlcpy(t[n].name, *after(a) ? after(a) : "(no name)", sizeof t[n].name);
            t[n].line = ln;
            n++;
            continue;
        }
        if (!n) { if (!said++) say("warning tests.txt:%d: a test begins with a line \"test NAME\"", ln); continue; }
        struct test *c = &t[n - 1];
        if (is_word(a, "see") || is_word(a, "not")) {
            int see = a[0] == 's';
            if ((see ? c->nsee : c->nnot) == CHECKS_MAX) { say("warning tests.txt:%d: %d of these a test at most", ln, CHECKS_MAX); continue; }
            if (see) c->see[c->nsee++] = after(a); else c->not_[c->nnot++] = after(a);
        } else if (c->n == STEPS_MAX) say("warning tests.txt:%d: %d steps a test at most", ln, STEPS_MAX);
        else c->steps[c->n++] = a;
    }
    return n;
}

/* what the window shows at the end: from the last "window" line on (the last picture's), else all; a Python program: all it printed */
static const char *shown(struct project *p, const char *out)
{
    const char *at = 0;
    if (p->python) return out;
    for (const char *s = out; s && *s; ) {
        if (!strncmp(s, "window ", 7)) at = s;
        s = strchr(s, '\n');
        if (s) s++;
    }
    return at ? at : out;
}

static int part_of(const char *h, size_t n, const char *w, size_t wl)    /* w in the n bytes at h */
{
    for (size_t i = 0; i + wl <= n; i++) if (!memcmp(h + i, w, wl)) return 1;
    return 0;
}

/* is chk to be seen in what the window shows: "[KIND] TEXT", KIND one of the look's (label, button, field, row, text: what a canvas wrote ...) for
 * those only; TEXT in quotes "..." is a whole text, else a part of one.  A Python program: a part of what it printed */
static int found(struct project *p, const char *end, const char *chk)
{
    static const char *const kinds[] = { "label", "button", "field", "checkbox", "slider", "dropdown", "list", "progress", "row", "text", "tab", "menu", "window", 0 };
    char kind[16] = "", want[300];
    const char *t = chk;
    for (int i = 0; kinds[i] && !p->python; i++) {
        size_t l = strlen(kinds[i]);
        if (!strncmp(t, kinds[i], l) && t[l] == ' ' && t[l + 1]) { strlcpy(kind, kinds[i], sizeof kind); t += l + 1; break; }
    }
    size_t wl = strlen(t);
    int exact = wl >= 2 && t[0] == '"' && t[wl - 1] == '"';
    if (exact) ksnprintf(want, sizeof want, "%.*s", (int)wl - 2, t + 1); else strlcpy(want, t, sizeof want);
    wl = strlen(want);
    if (p->python) return strstr(end, want) != 0;
    for (const char *l = end; l && *l; ) {
        const char *eol = strchr(l, '\n'), *lk = !strncmp(l, "widget ", 7) ? l + 7 : l;
        if (!eol) eol = l + strlen(l);
        size_t kl = strlen(kind);
        if (!kind[0] || (!strncmp(lk, kind, kl) && lk[kl] == ' '))
            for (const char *q = strchr(l, '"'); q && q < eol; ) {
                const char *e = strchr(q + 1, '"');
                if (!e || e > eol) break;
                size_t n = (size_t)(e - q - 1);
                if (exact ? n == wl && !memcmp(q + 1, want, n) : part_of(q + 1, n, want, wl)) return 1;
                q = strchr(e + 1, '"');
            }
        l = *eol ? eol + 1 : 0;
    }
    return 0;
}

/* the texts in quotes of the lines from s on: for the model, what is there instead */
static void quoted(const char *s, char *o, size_t cap)
{
    size_t k = 0;
    int in = 0;
    for (; s && *s && k + 8 < cap; s++) {
        if (*s == '"') { if (in) { o[k++] = '"'; o[k++] = ','; o[k++] = ' '; } else o[k++] = '"'; in = !in; continue; }
        if (in && (unsigned char)*s >= 32) o[k++] = *s;
    }
    while (k && (o[k - 1] == ' ' || o[k - 1] == ',')) k--;
    o[k] = 0;
}

/* one test; 1: it went as written */
static int play(struct project *p, struct test *t, int no)
{
    char f[P_MAX], why[600] = "";
    ksnprintf(f, sizeof f, "%s/.builds/test.out", p->dir);
    int fd = dv_open(f, 01 | 0100 | 01000 | DV_O_CLOEXEC, 0644);
    if (fd < 0) { say("test %d failed \"%s\": %s could not be written", no, t->name, f); return 0; }
    int keep = (int)dv_syscall(32, 1, 0, 0, 0, 0, 0);    /* the look's lines go into the file */
    dv_syscall(33, fd, 1, 0, 0, 0, 0);
    dv_close(fd);
    int r = cmd_look(p, t->steps, t->n, 0);
    dv_syscall(33, keep, 1, 0, 0, 0, 0);
    dv_close(keep);
    char *out = rd(f, 0);
    dv_unlink(f);
    const char *res = out ? strstr(out, "result failed ") : 0;
    if (r || !out) {
        const char *e = res ? strchr(res, '\n') : 0;
        ksnprintf(why, sizeof why, "the look did not get to the end: %.*s", res ? (int)(e ? e - res - 14 : (long)strlen(res + 14)) : 20, res ? res + 14 : "it said nothing");
    } else {
        const char *end = shown(p, out);
        for (int i = 0; i < t->nsee && !why[0]; i++) if (!found(p, end, t->see[i])) ksnprintf(why, sizeof why, "see %s: it is not to be seen", t->see[i]);
        for (int i = 0; i < t->nnot && !why[0]; i++) if (found(p, end, t->not_[i])) ksnprintf(why, sizeof why, "not %s: it is to be seen", t->not_[i]);
        if (why[0] && !p->python) {
            char q[400];
            quoted(end, q, sizeof q);
            size_t l = strlen(why);
            ksnprintf(why + l, sizeof why - l, "; the window shows %s", q[0] ? q : "no text");
        }
    }
    kmfree(out);
    if (why[0]) say("test %d failed \"%s\" (tests.txt:%d): %s", no, t->name, t->line, why);
    else say("test %d ok \"%s\"", no, t->name);
    return !why[0];
}

/* all tests, or test `only`; *failed: how many failed */
static int play_all(struct project *p, int only, int ms, int *failed)
{
    char f[P_MAX];
    struct test *t = kmalloc(sizeof *t * TESTS_MAX);
    ksnprintf(f, sizeof f, "%s/tests.txt", p->dir);
    char *text = is_file(f) ? rd(f, 0) : 0;
    int n = text && t ? parse(text, t, TESTS_MAX) : 0, ok = 0, run = 0;
    uint64_t end = clock_ms() + (uint64_t)ms;
    *failed = 0;
    if (only > n) { kmfree(text); kmfree(t); return -1; }
    for (int i = 0; i < n; i++) {
        if (only && i + 1 != only) continue;
        if (!t[i].nsee && !t[i].nnot) { say("warning tests.txt:%d: the test \"%s\" has no \"see TEXT\" or \"not TEXT\": it only shows that the steps can be done", t[i].line, t[i].name); }
        if (ms && clock_ms() > end) { say("test %d not played \"%s\": the tests took a minute already", i + 1, t[i].name); continue; }
        run++;
        if (play(p, &t[i], i + 1)) ok++; else (*failed)++;
        if (stop_asked) break;
    }
    kmfree(text);
    kmfree(t);
    if (run) say("tests ok=%d failed=%d", ok, *failed);
    return run;
}

int tests_after_build(struct project *p)
{
    char f[P_MAX];
    int failed = 0;
    ksnprintf(f, sizeof f, "%s/tests.txt", p->dir);
    if (!is_file(f)) return 0;
    play_all(p, 0, TESTS_MS, &failed);
    if (failed) say("note a test that failed does not take the build back: mend the app, or the test in tests.txt when the wish changed what is right");
    return failed;
}

int cmd_test(struct project *p, int only)
{
    char f[P_MAX];
    int failed = 0;
    ksnprintf(f, sizeof f, "%s/tests.txt", p->dir);
    if (!is_file(f)) return fail("the project has no tests.txt");
    int run = play_all(p, only, 0, &failed);
    if (run < 0) return fail("tests.txt has no test %d", only);
    if (!run) return fail("tests.txt has no test: each begins with a line \"test NAME\"");
    if (failed) return fail("tests=%d failed=%d", run, failed);
    say("result ok tests=%d failed=0", run);
    return 0;
}
