/* ak_run.c -- starts a project's app as its own process behind the fence, passes on what it prints and
 * what it was refused, and says how it ended: the exit code, or the crash with the names of the functions it was in
 * (appkit.h).  Ending appkit (SIGTERM) ends the app; an app that hangs or crashes harms nobody else. */
#include "appkit.h"

/* ------------------------------------------------------------------ names for addresses */
struct sym { uint64_t a, n; const char *s; };
static char *img;
static size_t imgn;
static struct sym *sy;
static int nsy;
static uint64_t own_end;                                 /* the app's own code ends here, the kit's begins */

static void load_syms(const char *prog)
{
    img = rd(prog, &imgn);
    if (!img || imgn < 64 || memcmp(img, "\177ELF\2\1", 6)) return;
    uint64_t sh = get_le64(img + 40);
    int n = img[60] | img[61] << 8;
    for (int i = 0; i < n && sh + (uint64_t)(i + 1) * 64 <= imgn; i++) {
        const char *s = img + sh + i * 64;
        if (get_le32(s + 4) != 2) continue;
        uint32_t link = get_le32(s + 40);
        if (sh + (uint64_t)(link + 1) * 64 > imgn) return;
        const char *st = img + sh + link * 64;
        uint64_t off = get_le64(s + 24), size = get_le64(s + 32), so = get_le64(st + 24), sn = get_le64(st + 32);
        if (off + size > imgn || so + sn > imgn || !sn) return;
        sy = kmalloc((size / 24 + 1) * sizeof *sy);
        for (uint64_t k = 0; sy && k < size / 24; k++) {
            const char *e = img + off + k * 24;
            uint32_t nm = get_le32(e);
            if ((e[4] & 15) != 2 || nm >= sn) continue;  /* functions */
            sy[nsy].a = get_le64(e + 8);
            sy[nsy].n = get_le64(e + 16);
            sy[nsy].s = img + so + nm;
            if (!strcmp(sy[nsy].s, "app_kit_end")) own_end = sy[nsy].a;
            nsy++;
        }
    }
}
static const char *sym_at(uint64_t a)
{
    int best = -1;
    for (int i = 0; i < nsy; i++) if (sy[i].a <= a && a - sy[i].a < 65536 && (best < 0 || sy[i].a > sy[best].a)) best = i;
    return best < 0 ? "?" : sy[best].s;
}

/* "draw (main.c:40)": where one of the project's files defines fn */
static void where(const struct project *p, const char *fn, char *o, size_t cap)
{
    char (*names)[64] = kmalloc(SRC_MAX * 64), f[P_MAX];
    int n = names ? proj_files(p, names) : 0;
    size_t l = strlen(fn);
    if (!strcmp(fn, "app_main")) fn = "main", l = 4;
    strlcpy(o, fn, cap);
    for (int i = 0; i < n; i++) {
        ksnprintf(f, sizeof f, "%s/%s", p->dir, names[i]);
        char *t = strstr(names[i], ".c") ? rd(f, 0) : 0;
        int ln = 1;
        for (char *s = t; s && *s; ln++) {
            char *e = strchr(s, '\n'), *q = k_isalpha(*s) ? strstr(s, fn) : 0;
            if (q && (!e || q < e) && q > s && (q[-1] == ' ' || q[-1] == '*') && q[l] == '(' && !(e && e > s && e[-1] == ';')) {
                ksnprintf(o, cap, "%s (%s:%d)", fn, names[i], ln);
                kmfree(t);
                kmfree(names);
                return;
            }
            if (!e) break;
            s = e + 1;
        }
        kmfree(t);
    }
    kmfree(names);
}

/* "appkit: crash SIG ADDR RIP RET..." from app_rt.c */
static void crash_line(const struct project *p, const char *s)
{
    uint64_t v[16];
    int n = 0;
    char b[700], w[120], *e;
    while (n < 16 && *s) { v[n] = kstrtoull(s, &e, 16); if (e == s) break; s = e; n++; }
    if (n < 3) return;
    int sig = (int)v[0], own = 0, k = 0, same = 0;
    const char *why = sig == 3 ? "the app does not answer" : sig == 8 ? "a division by zero" : sig == 6 ? "abort() was called" : sig == 4 ? "an instruction that is not one" :
                      v[1] < 65536 ? "a pointer that is 0 was used" : "memory that is not the app's was used";
    for (int i = 4; i < n; i++) same += v[i] == v[i - 1];
    if (sig == 11 && same > 4) why = "a function calls itself without end (the stack is full)";
    if (sig == 3) ksnprintf(b, sizeof b, "warning busy: %s", why);           /* it was asked where it is */
    else ksnprintf(b, sizeof b, "crash signal=%d %s", sig, why);
    for (int i = 2; i < n && k < 5; i++) {
        const char *fn = sym_at(v[i]);
        int mine = v[i] < own_end;
        if (own && !mine) break;                         /* who called the app's code is the kit's business */
        if (!strcmp(fn, "main")) break;
        own |= mine;
        if (i > 3 && v[i] == v[i - 1]) continue;
        if (mine) where(p, fn, w, sizeof w);
        else ksnprintf(w, sizeof w, "%s", fn);
        strlcat(b, k++ ? ", called from " : ": in ", sizeof b);
        strlcat(b, w, sizeof b);
    }
    say("%s", b);
    const char *d = 0;
    for (int i = 2; i < n && sig == 11 && v[1] < 65536 && v[i] >= own_end && !(d && strstr(d, "(ui_gc *")); i++) d = idx_decl(sym_at(v[i]));
    if (d && strstr(d, "(ui_gc *")) say("hint the ui_gc is only there in UI_EV_PAINT: draw nowhere else, and begin the canvas's event function with if (ev->type != UI_EV_PAINT) return 0; or a switch (ev->type)");
}

/* the CPU time process pid has used, in 1/100 s; -1 when it cannot be read */
static long cpu_time(int pid)
{
    char f[40];
    size_t n;
    ksnprintf(f, sizeof f, "/proc/%d/stat", pid);
    char *t = rd(f, &n), *p = t ? strrchr(t, ')') : 0;
    long v = -1;
    if (p) {
        for (int i = 0; i < 12 && p; i++) p = strchr(p + 1, ' ');
        if (p) { char *e; v = kstrtol(p, &e, 10); v += kstrtol(e, 0, 10); }
    }
    kmfree(t);
    return v;
}

/* what the toolkit writes for tests */
int trial_mark(const char *l) { return !strncmp(l, "ui: ", 4) || !strncmp(l, "wm: ", 4) || !strncmp(l, "app: manifest ", 14) || !strncmp(l, "app: icon ", 10); }

void trial_line(struct trial *t, char *l)
{
    if (!strncmp(l, "appkit: crash", 13)) { crash_line(t->p, l + 13); return; }
    if (!strncmp(l, "ui: open \"", 10)) {
        char *e = strrchr(l, '"');
        if (e) *e = 0;
        if (!t->most) say("window \"%s\"", l + 10);
        t->windows++;
        return;
    }
    if (trial_mark(l)) return;
    if (t->p->python) {                                  /* a traceback: the last place in the project, the last line */
        char *f = strstr(l, "File \""), *q = f ? strchr(f + 6, '"') : 0, *ln = q ? strstr(q, "line ") : 0;
        if (ln && l[0] == ' ') { *q = 0; char *b = strrchr(f + 6, '/'); ksnprintf(t->pyat, sizeof t->pyat, "%s:%d", b ? b + 1 : f + 6, (int)kstrtol(ln + 5, 0, 10)); *q = '"'; }
        else if (l[0] != ' ' && l[0]) strlcpy(t->pyerr, l, sizeof t->pyerr);
    }
    if (t->most && ++t->said > t->most) { if (t->said == t->most + 1) say("note it printed more than %d lines: the rest is left out", t->most); return; }
    say("out %s", l);
}
static void a_line(void *arg, char *l) { trial_line(arg, l); }

/* the program of a build, its folder, its environment; home: where its data folder lies; id: what it is called;
 * desktop: it may open windows on it */
int trial_open(struct trial *t, struct project *p, int build, const char *home, const char *id, int desktop)
{
    int no = build ? build : p->last, n = 0;
    memset(t, 0, sizeof *t);
    t->p = p;
    if (!no) return fail("there is no build of this project that works: build it first");
    proj_prog(p, no, t->prog, sizeof t->prog);
    ksnprintf(t->dir, sizeof t->dir, "%s/.builds/%d", p->dir, no);
    if (!is_file(t->prog)) return fail("build %d is not there", no);
    if (!no_link(t->prog)) return fail("%s is reached over a link to another place: delete the link", t->prog);
    if (!p->python) load_syms(t->prog);
    ksnprintf(t->env[0], P_MAX, "HOME=%s", home);
    ksnprintf(t->env[1], P_MAX, "APPKIT_DIR=%s/src", t->dir);
    ksnprintf(t->env[2], P_MAX, "TMPDIR=%s/.local/share/my-%s", home, p->id);
    ksnprintf(t->env[3], P_MAX, "DV_APP_ID=%s", id);
    t->envp[n++] = "PATH=/usr/bin:/bin";
    t->envp[n++] = "USER=user";
    t->envp[n++] = "APPKIT=1";
    t->envp[n++] = "PYTHONUNBUFFERED=1";
    t->envp[n++] = "PYTHONDONTWRITEBYTECODE=1";
    t->envp[n++] = STATE_ENV;
    for (int i = 0; i < 4; i++) t->envp[n++] = t->env[i];
    if (desktop) {
        ksnprintf(t->env[4], P_MAX, "WAYLAND_DISPLAY=%s", env_or("WAYLAND_DISPLAY", "wayland-0"));
        ksnprintf(t->env[5], P_MAX, "XDG_RUNTIME_DIR=%s", env_or("XDG_RUNTIME_DIR", "/run/user/0"));
        t->envp[n++] = t->env[4];
        t->envp[n++] = t->env[5];
    }
    vfs_mkdir_p(t->env[2] + 7, 0755);                    /* it starts there: plain file names are the app's own */
    return is_dir(t->env[2] + 7) ? 0 : fail("the folder %s cannot be written", t->env[2] + 7);
}

int trial_end(struct trial *t, int st, int killed)       /* the last line; 0 when it ended well */
{
    int sig = st & 127, code = st >> 8 & 255;
    fence_note(t->p->python);
    if (killed) say("ended stopped");
    else if (sig) say("ended crash signal=%d", sig);
    else {
        if (code && t->p->python && t->pyat[0]) say("error %s: %s", t->pyat, t->pyerr);
        if (code && !strncmp(t->pyerr, "EOFError", 8)) say("note input() gets nothing here. Added to Start it runs in a Terminal; `look` types lines for it (type TEXT)");
        if (code) say("ended failed code=%d", code);
        else say("ended ok");
    }
    return !killed && (sig || code);
}

int cmd_run(struct project *p, int wait_ms, int build, int net)
{
    struct trial *t = kmalloc(sizeof *t);
    struct dvf_policy f;
    struct child c;
    char id[64], *py = (char *)env_or("APPKIT_PYTHON", "/usr/bin/python3");
    /* its own id, not the installed app's: the session manager must not take a trial run for that one */
    ksnprintf(id, sizeof id, "my-%s-trial", p->id);
    if (!t || trial_open(t, p, build, env_or("HOME", "/home/user"), id, 1)) return 1;
    if (net && !net_allowed(p->dir)) return fail("nothing was started: this app may not use the internet. DeviBuilder asks for it with a card");
    const char *data = t->env[2] + 7;
    int out = app_outside(p->id);                        /* the owner's switch: its own program runs as an ordinary one */
    fence_init(&f, DVFP_RO_PROJECT | (p->python ? 0 : DVFP_WAYLAND | DVFP_SOUND) | (net ? DVFP_NET : 0), t->dir, data);
    if (p->python) fence_program(&f, py);
    char *av[] = { p->python ? py : t->prog, p->python ? t->prog : 0, 0 };
    if (child_start(&c, av, t->envp, data, out ? 0 : &f, -1)) return 1;
    if (out) say("note outside the fence: the owner let this app do whatever their account can (DeviBuilder's keeper's card)");
    say("started pid=%d build=%d", c.pid, build ? build : p->last);
    uint64_t t0 = clock_ms(), busy0 = t0;
    long cpu0 = 0;
    int st = 0, ended = 0, open = 1, said_win = 0, said_busy = 0, killed = 0;
    uint64_t t_kill = 0;
    while (!ended || open) {
        struct dv_pollfd pf[2] = { { open ? c.fd : -1, DV_POLLIN, 0 }, { c.rep, DV_POLLIN, 0 } };
        int r = open ? dv_poll(pf, 2, 100) : (dv_sleep_ms(20), 0);
        if (open && r > 0 && pf[0].revents) {
            char b[4096];
            long k = dv_read(c.fd, b, sizeof b);
            if (k <= 0 && k != -EINTR) { open = 0; dv_close(c.fd); }
            if (k > 0) lines_add(&t->out, b, (size_t)k, a_line, t);
        }
        if (r > 0 && pf[1].revents) {
            child_reports(&c, &t->rep);
            if (pf[1].revents & ~DV_POLLIN) { dv_close(c.rep); c.rep = -1; }
        }
        uint64_t now = clock_ms();
        if (!ended && child_wait(c.pid, 1, &st)) { ended = 1; t_kill = now; }
        if (ended && open && r <= 0 && now - t_kill > 300) { open = 0; dv_close(c.fd); }    /* a child of the app holds it */
        if (ended) continue;
        if (stop_asked || (wait_ms && now - t0 >= (uint64_t)wait_ms)) {
            if (!killed) { killed = 1; t_kill = now; dv_kill(-c.pid, 15); }
            else if (now - t_kill > 1000) dv_kill(-c.pid, 9);
        }
        if (!p->python && !t->windows && !said_win && now - t0 > 5000) { said_win = 1; say("warning no window after 5 s"); }
        if (now - busy0 >= 5000) {                       /* one whole CPU for 5 s: it may hang in a loop */
            long cpu = cpu_time(c.pid);
            if (!said_busy && cpu >= 0 && cpu - cpu0 > (long)(now - busy0) / 10 * 9 / 10) {
                said_busy = 1;
                say("warning busy: the app has used the processor for %d s without a pause; it may hang in a loop", (int)(now - busy0) / 1000);
                if (!p->python) dv_kill(c.pid, 3);       /* it says where it is */
            }
            cpu0 = cpu < 0 ? 0 : cpu;
            busy0 = now;
        }
    }
    lines_end(&t->out, a_line, t);
    child_reports(&c, &t->rep);
    if (killed) dv_kill(-c.pid, 9);                      /* what the app started and SIGTERM did not end */
    return trial_end(t, st, killed);
}
