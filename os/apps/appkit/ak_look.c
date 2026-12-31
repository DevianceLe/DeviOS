/* ak_look.c -- `appkit look PROJECT [--step STEP]...`: the app starts behind the fence and out of sight,
 * plays the steps on itself (kit/app_ui.c) and sends what it has painted; here its pixels become a PNG and its lines
 * the output (docs/appkit.md).  A Python program gets the typed lines as its input.
 * Each look is a first start: the app's folder is a new, empty one in .builds/look/home, so nothing the owner has
 * put into the app is shown or changed.  The step `restart` starts the app again with what it has saved. */
#include "appkit.h"
#include "app_int.h"

#define QUIET_MS 4500                                    /* no word for so long: it hangs */
#define TOTAL_MS 20000                                   /* DeviBuilder waits 25 s, and what the steps wait */

#define WAS_MAX 32768

const char *look_as = "my-look";                          /* what it is called; a program of DeviOS by its own name (src_build.c) */
struct look {
    struct trial t;
    struct project *p;
    char dir[P_MAX];                                     /* .builds/look */
    char *const *steps;
    int n, no;                                           /* the steps, the one that is played (from 1) */
    int shots, done, failed;
    uint32_t *px;                                        /* a picture that is arriving */
    size_t have, want;
    int pw, ph;
    char held[420];                                      /* "step 3 click =", until it is known what it changed */
    char *was;                                           /* how the window stood before a restart, for the app that starts anew (kit/app_ui.c) */
    size_t nwas;
    char why[700];
};

static void held(struct look *k) { if (k->held[0]) say("%s", k->held); k->held[0] = 0; }

static const char *step_name(struct look *k) { return k->no > 0 && k->no <= k->n ? k->steps[k->no - 1] : ""; }

static void picture(struct look *k)
{
    char f[P_MAX];
    size_t len = 0;
    held(k);
    ksnprintf(f, sizeof f, "%s/%d.png", k->dir, ++k->shots);
    uint8_t *d = app_kit_png(k->px, k->pw, k->pw, k->ph, 0, &len);
    int e = d ? wr(f, d, len, 0644) : -ENOMEM;
    if (e) say("warning the picture could not be written: %s", kstrerror(e));
    else say("shot %s %dx%d", f, k->pw, k->ph);
    kmfree(d);
    kmfree(k->px);
    k->px = 0;
}

/* a line of the player */
static void player(struct look *k, char *l)
{
    char *e;
    if (!strncmp(l, "changed ", 8)) {                    /* changed NUMBER WHAT: behind its step, or on a line of its own */
        long no = kstrtol(l + 8, &e, 10);
        if (k->held[0]) say("%s: %s", k->held, *e ? e + 1 : e);
        else say("step %d: %s", (int)no, *e ? e + 1 : e);
        k->held[0] = 0;
        return;
    }
    if (!strncmp(l, "was ", 4)) {
        size_t n = strlen(l + 4);
        if (k->was && k->nwas + n + 2 < WAS_MAX) { memcpy(k->was + k->nwas, l + 4, n); k->nwas += n; k->was[k->nwas++] = '\n'; k->was[k->nwas] = 0; }
        return;
    }
    if (!strcmp(l, "done")) { k->done = 1; return; }
    held(k);
    if (!strncmp(l, "step ", 5)) { k->no = (int)kstrtol(l + 5, &e, 10); strlcpy(k->held, l, sizeof k->held); return; }
    if (!strncmp(l, "shot ", 5)) {
        long w = kstrtol(l + 5, &e, 10), h = kstrtol(e, 0, 10);
        if (w < 1 || h < 1 || w > 1000 || h > 4096 || k->shots >= 40) { k->failed = 1; strlcpy(k->why, "the picture is too large", sizeof k->why); return; }
        k->pw = (int)w;
        k->ph = (int)h;
        k->have = 0;
        k->want = (size_t)(w * h * 4);
        if (!(k->px = kmalloc(k->want))) k->want = 0;
        return;
    }
    if (!strncmp(l, "pict ", 5)) {                       /* the same, as a file in the app's folder */
        char f[P_MAX];
        size_t n = 0;
        long w = kstrtol(l + 5, &e, 10), h = kstrtol(e, 0, 10);
        if (w < 1 || h < 1 || w > 1000 || h > 4096 || k->shots >= 40) { k->failed = 1; strlcpy(k->why, "the picture is too large", sizeof k->why); return; }
        ksnprintf(f, sizeof f, "%s/.picture", k->t.env[2] + 7);
        k->px = is_file(f) ? (uint32_t *)rd(f, &n) : 0;
        dv_unlink(f);
        k->pw = (int)w;
        k->ph = (int)h;
        if (k->px && n == (size_t)(w * h * 4)) picture(k);
        else say("warning the picture could not be read");
        if (k->px) { kmfree(k->px); k->px = 0; }
        return;
    }
    if (!strncmp(l, "fail ", 5)) {
        kstrtol(l + 5, &e, 10);
        ksnprintf(k->why, sizeof k->why, "step %d \"%s\": %s", k->no, step_name(k), *e == ' ' ? e + 1 : e);
        k->failed = 1;
        return;
    }
    static const char *const kinds[] = { "window ", "widget ", "row ", "menu ", "entry ", "warning ", "note ", "sound ", "notify ", 0 };
    if (!strncmp(l, "window ", 7)) k->t.windows++;
    for (int i = 0; kinds[i]; i++) if (!strncmp(l, kinds[i], strlen(kinds[i]))) say("%s", l);      /* no other line: it is the app that speaks */
}

static void one(void *arg, char *l) { struct look *k = arg; if (!trial_mark(l) && strncmp(l, "ui: ", 4)) held(k); trial_line(&k->t, l); }

/* what the app sends: its own output, lines of the player (they begin with a 2) and the pixels after "shot W H" */
static void arrived(struct look *k, const char *b, size_t n)
{
    static char pl[1024];
    static size_t pn;
    static int in;
    while (n) {
        if (k->px) {
            size_t m = KMIN(n, k->want - k->have);
            memcpy((char *)k->px + k->have, b, m);
            k->have += m;
            b += m;
            n -= m;
            if (k->have == k->want) picture(k);
            continue;
        }
        char c = *b++;
        n--;
        if (in) {
            if (c == '\n') { pl[pn] = 0; in = 0; player(k, pl); }
            else if (pn < sizeof pl - 1) pl[pn++] = c;
        } else if (c == 2) { lines_end(&k->t.out, one, k); in = 1; pn = 0; }
        else lines_add(&k->t.out, &c, 1, one, k);
    }
}

/* waits for the child: until it ends, or `quiet` ms without a word; -1 stopped, 0 ended, 1 quiet */
static int listen(struct look *k, struct child *c, int *st, uint64_t quiet, uint64_t end)
{
    uint64_t last = clock_ms();
    int open = c->fd >= 0;
    for (;;) {
        struct dv_pollfd f[2] = { { c->fd, DV_POLLIN, 0 }, { c->rep, DV_POLLIN, 0 } };
        int r = dv_poll(f, 2, 50);
        uint64_t now = clock_ms();
        if (stop_asked) return -1;
        if (r > 0 && open && f[0].revents) {
            static char b[65536];
            long n = dv_read(c->fd, b, sizeof b);
            if (n > 0) { arrived(k, b, (size_t)n); last = now; }
            else if (n != -EINTR) { dv_close(c->fd); c->fd = -1; open = 0; }
        }
        if (r > 0 && f[1].revents) { if (f[1].revents & DV_POLLIN) held(k); child_reports(c, &k->t.rep); if (f[1].revents & ~DV_POLLIN) { dv_close(c->rep); c->rep = -1; } }
        if (!open && child_wait(c->pid, 1, st)) return 0;
        if (open && r <= 0 && child_wait(c->pid, 1, st)) { dv_close(c->fd); c->fd = -1; return 0; }
        if (now - last > quiet || now > end) return 1;
    }
}

static void finish(struct look *k, struct child *c, int *st)
{
    held(k);
    dv_kill(-c->pid, 9);
    if (c->pid > 0) child_wait(c->pid, 0, st);
    if (c->fd >= 0) dv_close(c->fd);
    child_reports(c, &k->t.rep);
    if (c->rep >= 0) dv_close(c->rep);
    lines_end(&k->t.out, one, k);
    kmfree(k->px);
    k->px = 0;
    c->pid = -1;
}

/* file NAME [TEXT]: a file in the app's own folder, \n for a new line */
static int put_file(struct look *k, const char *arg)
{
    char name[100], f[P_MAX], text[400];
    size_t l = 0;
    while (arg[l] && arg[l] != ' ') l++;
    if (!l || l >= sizeof name || memchr(arg, '/', l) || arg[0] == '.') { ksnprintf(k->why, sizeof k->why, "file needs a plain file name"); return 1; }
    memcpy(name, arg, l);
    name[l] = 0;
    char *o = text;
    for (const char *s = arg[l] ? arg + l + 1 : ""; *s && o < text + sizeof text - 1; s++) { if (s[0] == '\\' && s[1] == 'n') { *o++ = '\n'; s++; } else *o++ = *s; }
    ksnprintf(f, sizeof f, "%s/%s", k->t.env[2] + 7, name);
    return wr(f, text, (size_t)(o - text), 0644) ? (ksnprintf(k->why, sizeof k->why, "%s could not be written", name), 1) : 0;
}

static int is_step(const char *s, const char *word) { size_t n = strlen(word); while (*s == ' ') s++; return !strncmp(s, word, n) && (!s[n] || s[n] == ' '); }
static const char *rest(const char *s) { while (*s == ' ') s++; while (*s && *s != ' ') s++; while (*s == ' ') s++; return s; }

/* the C app: once for the steps up to each `restart` */
static int look_c(struct look *k, struct dvf_policy *f, uint64_t end)
{
    size_t cap = 24576;
    char *env = kmalloc(cap), *av[] = { k->t.prog, 0 }, **e = k->t.envp;
    if (!env) return fail("there is no memory"), 2;
    while (*e) e++;
    e[0] = env;
    e[1] = e[2] = 0;
    k->was = kmalloc(WAS_MAX);
    for (int at = 0, to; at <= k->n; at = to + 1) {
        struct child c;
        int st = 0, r;
        char h[sizeof k->held];
        size_t n = (size_t)ksnprintf(env, cap, "APPKIT_LOOK=%d\n", at), n0 = n;
        for (to = at; to < k->n; to++) {
            int again = is_step(k->steps[to], "restart");
            if (is_step(k->steps[to], "file")) { k->no = to + 1; if (put_file(k, rest(k->steps[to]))) return 1; }
            n += (size_t)ksnprintf(env + n, cap - n, "%.300s", k->steps[to]);
            for (; n0 < n; n0++) if ((unsigned char)env[n0] < 32) env[n0] = ' ';
            env[n++] = '\n';
            env[n] = 0;
            n0 = n;
            if (again) break;
        }
        k->no = at;
        k->done = 0;
        e[1] = at && k->was ? k->was : 0;                /* it tells what is not as it was before the restart */
        if (child_start(&c, av, k->t.envp, k->t.env[2] + 7, f, -1)) return 2;
        if (k->was) k->nwas = (size_t)ksnprintf(k->was, WAS_MAX, "APPKIT_LOOK_WAS=");
        r = listen(k, &c, &st, QUIET_MS, end);
        if (r == 1) {                                    /* where does it hang? */
            dv_kill(c.pid, 3);
            listen(k, &c, &st, 400, clock_ms() + 400);
        }
        strlcpy(h, k->held, sizeof h);
        if (k->done && to < k->n) k->held[0] = 0;        /* "step 8 restart": the app that starts anew says what it changed */
        finish(k, &c, r ? &st : 0);
        if (k->done && to < k->n) strlcpy(k->held, h, sizeof h);
        const char *w = k->no > at ? step_name(k) : 0;
        if (r < 0) strlcpy(k->why, "stopped", sizeof k->why);
        else if (k->failed) return 1;                    /* a step that cannot be done */
        else if (r == 1 && w) ksnprintf(k->why, sizeof k->why, "the app does not come back from step %d \"%s\": it hangs, or works for too long", k->no, w);
        else if (r == 1) strlcpy(k->why, "the app does not get to its window: it hangs, or works for too long before ui_run", sizeof k->why);
        else if (st & 127 && k->done) strlcpy(k->why, "the app crashed when its window was closed", sizeof k->why);
        else if (st & 127 && w) ksnprintf(k->why, sizeof k->why, "the app crashed in step %d \"%s\"", k->no, w);
        else if (st & 127) strlcpy(k->why, "the app crashed at its start", sizeof k->why);
        else if (st >> 8 & 255) ksnprintf(k->why, sizeof k->why, "the app ended with code %d", st >> 8 & 255);
        else if (!k->done && !k->no) strlcpy(k->why, "the app ended without a window: main opens it with app_window and ends with return ui_run();", sizeof k->why);
        else if (!k->done && k->no < to) ksnprintf(k->why, sizeof k->why, "the app ended in step %d \"%s\": the steps after it were not done", k->no, w ? w : "");
        else {
            if (!k->done) say("note the app closed its window in step %d", k->no);
            continue;
        }
        return 1;
    }
    return 0;
}

/* "key enter": the end of the line `type` has sent already, or an empty line */
static int is_enter(const char *s) { const char *a = rest(s); return is_step(s, "key") && (!strncasecmp(a, "enter", 5) || !strncasecmp(a, "return", 6)); }
/* a step that does nothing to a program that has ended */
static int is_idle(struct look *k, int i) { return is_step(k->steps[i], "shot") || is_step(k->steps[i], "wait") || (is_enter(k->steps[i]) && i && is_step(k->steps[i - 1], "type")); }

/* a Python program: `type` is a line of its input.  Real time: it is given a step when it has been quiet for a moment */
static int look_py(struct look *k, struct dvf_policy *f, char *py, uint64_t end)
{
    char *av[] = { py, k->t.prog, 0 };
    for (int at = 0, again = 1; again; ) {
        struct child c;
        int in[2], st = 0, r = 1, e;
        again = 0;
        for (; at < k->n && is_step(k->steps[at], "file"); at++) { say("step %d %.300s", k->no = at + 1, k->steps[at]); if (put_file(k, rest(k->steps[at]))) return 1; }
        if ((e = dv_pipe2(in, DV_O_CLOEXEC)) < 0) return fail("%s", kstrerror(e)), 2;
        if (child_start(&c, av, k->t.envp, k->t.env[2] + 7, f, in[0])) return 2;
        dv_close(in[0]);
        for (; at < k->n && !again && !k->failed; at++) {
            const char *s = k->steps[at], *a = rest(s);
            uint64_t now = clock_ms();
            if ((r = listen(k, &c, &st, 400, KMIN(end, now + 2000))) != 1) break;
            say("step %d %.300s", k->no = at + 1, s);
            if (is_enter(s) && at && is_step(k->steps[at - 1], "type")) continue;
            if (is_step(s, "type") || is_enter(s)) {
                size_t l = is_enter(s) ? 0 : strlen(a);
                if (l > 1 && (a[0] == '"' || a[0] == '\'') && a[l - 1] == a[0]) { a++; l -= 2; }
                lines_add(&k->t.out, a, l, one, k);      /* as in a terminal: the answer stands behind the question */
                lines_add(&k->t.out, "\n", 1, one, k);
                if (dv_write(in[1], a, l) < 0 || dv_write(in[1], "\n", 1) < 0) { at++; break; }
            } else if (is_step(s, "wait")) {
                uint64_t ms = (uint64_t)KCLAMP(kstrtol(a, 0, 10), 0, 20000);
                r = listen(k, &c, &st, ms, KMIN(end, now + ms));
                if (r != 1) { at++; break; }
            } else if (is_step(s, "file")) { if (put_file(k, a)) k->failed = 1; }
            else if (is_step(s, "restart")) again = 1;
            else if (!is_step(s, "shot")) {
                k->failed = 1;
                ksnprintf(k->why, sizeof k->why, "step %d \"%s\": a Python program has no window; its steps are type TEXT, wait MS, file NAME TEXT, restart", at + 1, s);
            }
        }
        if (r == 1 && !k->failed) r = listen(k, &c, &st, 1200, KMIN(end, clock_ms() + 3000));
        dv_close(in[1]);
        finish(k, &c, r ? &st : 0);
        if (r < 0) strlcpy(k->why, "stopped", sizeof k->why);
        if (r < 0 || k->failed) return 1;
        if (r == 1) say("note the program was still running after the last step (does it wait for more input?); it was ended");
        else if (st & 127 || (st >> 8 & 255 && k->t.pyat[0])) {
            if (k->t.pyat[0]) say("error %s: %s", k->t.pyat, k->t.pyerr);
            strlcpy(k->why, st & 127 ? "the program crashed" : "the program ended with an error", sizeof k->why);
            return 1;
        } else if (st >> 8 & 255) say("note the program ended itself with code %d", st >> 8 & 255);
        while (r == 0 && !again && at < k->n && is_idle(k, at)) at++;
        if (r == 0 && at < k->n && !again) {
            if (!is_step(k->steps[at], "restart")) { ksnprintf(k->why, sizeof k->why, "the program ended before step %d \"%s\" (the step restart starts it once more)", at + 1, k->steps[at]); return 1; }
            at++;
            again = 1;
        }
    }
    return 0;
}

int cmd_look(struct project *p, char *const *steps, int n, int net)
{
    struct look *k = kzalloc(sizeof *k);
    struct dvf_policy f;
    char home[P_MAX], *py = (char *)env_or("APPKIT_PYTHON", "/usr/bin/python3"), (*old)[64] = kmalloc(200 * 64), a[P_MAX];
    uint64_t t0 = clock_ms(), end = t0 + TOTAL_MS;
    if (!k || !old) return fail("there is no memory");
    k->p = p;
    k->steps = steps;
    k->n = n;
    ksnprintf(k->dir, sizeof k->dir, "%s/.builds/look", p->dir);
    ksnprintf(home, sizeof home, "%s/home", k->dir);
    vfs_mkdir_p(k->dir, 0755);
    if (!no_link(k->dir)) return fail("%s is a link to another place, and a look empties it: delete the link", k->dir);
    int no = list_dir(k->dir, old, 200);
    for (int i = 0; i < no; i++) { ksnprintf(a, sizeof a, "%s/%s", k->dir, old[i]); rm_tree(a); }       /* the look before */
    kmfree(old);
    char *kept[STEPS_MAX];                               /* the step `icon`: the app's icon as a picture (ak_icon.c), here and not in the app */
    int m = 0;
    for (int i = 0; i < n && i < STEPS_MAX; i++) {
        if (!is_step(steps[i], "icon")) { kept[m++] = steps[i]; continue; }
        ksnprintf(a, sizeof a, "%s/icon.png", k->dir);
        icon_check(p->dir);
        if (icon_file(p, p->dir, 128, a)) say("warning the icon could not be drawn");
        else say("shot %s 128x128", a);
        k->shots++;
    }
    k->steps = steps = kept;
    k->n = n = m;
    if (trial_open(&k->t, p, 0, home, look_as, 0)) return 1;
    k->t.most = 80;
    if (net && !net_allowed(p->dir)) return fail("nothing was started: this app may not use the internet. DeviBuilder asks for it with a card");
    fence_init(&f, DVFP_RO_PROJECT | (net ? DVFP_NET : 0), k->t.dir, k->t.env[2] + 7);
    if (p->python) {
        fence_program(&f, py);
        for (int i = 0; i < n; i++) if (is_step(steps[i], "wait")) end += (uint64_t)KCLAMP(kstrtol(rest(steps[i]), 0, 10), 0, 20000);
    }
    int r = p->python ? look_py(k, &f, py, end) : look_c(k, &f, end);
    rm_tree(home);
    if (r == 2) return 1;                                /* nothing was started, and it was said why */
    fence_note(p->python);
    if (r) return fail("%s", k->why);
    say("result ok shots=%d ms=%d", k->shots, (int)(clock_ms() - t0));
    return 0;
}
