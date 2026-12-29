/* kp_ver.c -- which DeviBuilder runs (kp_int.h; the rules: keeper.h, WHICH VERSION RUNS).  Version 0 is DeviOS's own one and cannot go
 * away.  A changed one lies in VERSIONS/N with what it was made of, goes on trial once with a copy of the talks beside it, and stays only after
 * the owner's Keep in the keeper's window.  Everything else, also a power cut at any point, ends with the one before and its talks. */
#include "kp_int.h"

int file_sha(const char *path, uint64_t max, uint8_t out[32]);                /* apps/actions */
char ver_say[400];
static int next_try, once;                                   /* goes on trial when the window has ended; the original this once */
static int bad_ver = -1;
static uint64_t bad_at;
static char due[120];                                        /* why the one on trial is given up as soon as it has ended and saved its talk */

/* ------------------------------------------------------------ small files */
static int whole(const char *path, const char *d, size_t n, int mode)         /* whole or not at all, and on the disk */
{
    char t[300];
    ksnprintf(t, sizeof t, "%s.new", path);
    dv_unlink(t);
    int fd = dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, mode), r = 0;
    if (fd < 0) return fd;
    for (size_t o = 0; o < n && !r; ) { long w = dv_write(fd, d + o, n - o); if (w > 0) o += (size_t)w; else if (w != -EINTR) r = w ? (int)w : -EIO; }
    long s = dv_syscall(74, fd, 0, 0, 0, 0, 0);              /* fsync */
    dv_close(fd);
    if (!r && s < 0) r = (int)s;
    if (!r) r = dv_rename(t, path);
    if (r) dv_unlink(t);
    return r;
}
static int copy(const char *from, const char *to, int mode)
{
    char *d = 0;
    size_t n = 0;
    struct vfs_stat st;
    if (vfs_lstat(from, &st) || !S_ISREG(st.mode)) return -EINVAL;
    int r = vfs_read_all(from, (void **)&d, &n, 64u << 20);
    if (!r) r = whole(to, d ? d : "", n, mode);
    kmfree(d);
    return r;
}
static int sha_hex(const char *path, char o[65])
{
    uint8_t h[32];
    int r = file_sha(path, 64u << 20, h);
    o[0] = 0;
    for (int i = 0; !r && i < 32; i++) ksnprintf(o + 2 * i, 3, "%02x", h[i]);
    return r;
}
static int word_of(int n, const char *name, char *o, int cap)                 /* the first line of VERSIONS/N/name */
{
    char p[200], *d = 0;
    size_t l = 0;
    ksnprintf(p, sizeof p, KP_VERSIONS "/%d/%s", n, name);
    o[0] = 0;
    if (vfs_read_all(p, (void **)&d, &l, 4096) || !d) return -ENOENT;
    strlcpy(o, d, KMIN(l + 1, (size_t)cap));
    char *z = strchr(o, '\n');
    if (z) *z = 0;
    kmfree(d);
    return 0;
}
static int word_put(int n, const char *name, const char *t)
{
    char p[200];
    ksnprintf(p, sizeof p, KP_VERSIONS "/%d/%s", n, name);
    return whole(p, t, strlen(t), 0600);
}

/* ------------------------------------------------------------ which */
void which_read(struct which *w)
{
    char *d = 0;
    size_t n = 0;
    memset(w, 0, sizeof *w);
    if (vfs_read_all(KP_WHICH, (void **)&d, &n, 1000) || !d) return;
    char t[200];
    strlcpy(t, d, KMIN(n + 1, sizeof t));
    kmfree(d);
    static const char *const k[] = { "run=", "before=", "trying=" };
    int *v[] = { &w->run, &w->before, &w->trying };
    for (char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        for (int i = 0; i < 3; i++) if (!strncmp(l, k[i], strlen(k[i]))) *v[i] = (int)KCLAMP(kstrtol(l + strlen(k[i]), 0, 10), 0, 1000000);
}
int which_write(const struct which *w)
{
    char t[100];
    int n = ksnprintf(t, sizeof t, "run=%d\nbefore=%d\ntrying=%d\n", w->run, w->before, w->trying);
    vfs_mkdir_p(KP_DIR, 0700);
    int r = whole(KP_WHICH, t, (size_t)n, 0600);
    if (r) klog(KLOG_ERR, TAG ": which DeviBuilder runs could not be written down (%s)", kstrerror(-r));
    return r;
}

/* ------------------------------------------------------------ the talks */
#define NTALK 400
static int talks(const char *from, const char *to, int clear)                 /* every file of `from` into `to`; clear: what else is in `to` goes */
{
    char a[400], b[400];
    struct vfs_dirent de;
    int err = 0, r = 0;
    vfs_mkdir_p(to, 0700);
    if (clear) {
        vfs_file *d = vfs_open(to, 0200000, 0, &err);
        while (d && vfs_readdir(d, &de) > 0) {
            struct vfs_stat st;
            ksnprintf(a, sizeof a, "%s/%s", from, de.name);
            ksnprintf(b, sizeof b, "%s/%s", to, de.name);
            if (de.name[0] != '.' && vfs_lstat(a, &st) && !vfs_lstat(b, &st) && !S_ISDIR(st.mode)) dv_unlink(b);
        }
        if (d) vfs_close(d);
    }
    vfs_file *d = vfs_open(from, 0200000, 0, &err);
    for (int n = 0; d && n < NTALK && vfs_readdir(d, &de) > 0; ) {
        struct vfs_stat st;
        ksnprintf(a, sizeof a, "%s/%s", from, de.name);
        ksnprintf(b, sizeof b, "%s/%s", to, de.name);
        if (de.name[0] == '.' || strlen(de.name) > 120 || vfs_lstat(a, &st) || !S_ISREG(st.mode)) continue;
        int e = copy(a, b, 0600);
        if (e) r = e;
        n++;
    }
    if (d) vfs_close(d);
    return r;
}
static void talks_at(int n, const char *what, char *o, int cap) { ksnprintf(o, (size_t)cap, KP_DIR "/talks-%d%s", n, what); }
static void talks_gone(int n)
{
    char p[200], f[400];
    struct vfs_dirent de;
    int err = 0;
    talks_at(n, "", p, sizeof p);
    for (int i = 0; i < 2; i++) {
        vfs_file *d = vfs_open(p, 0200000, 0, &err);
        while (d && vfs_readdir(d, &de) > 0) if (strcmp(de.name, ".") && strcmp(de.name, "..")) { ksnprintf(f, sizeof f, "%s/%s", p, de.name); dv_unlink(f); }
        if (d) vfs_close(d);
    }
    dv_syscall(84, (long)p, 0, 0, 0, 0, 0);                  /* rmdir */
}

/* ------------------------------------------------------------ a version */
static int sound(int n, char *prog, int cap, const char **why)                /* 1: it is there, whole, and speaks with this keeper */
{
    char s[80], h[65], c[16];
    ksnprintf(prog, (size_t)cap, KP_VERSIONS "/%d/dv-builder", n);
    *why = "is damaged";
    if (word_of(n, "sha256", s, sizeof s) || sha_hex(prog, h) || strcmp(s, h)) return 0;
    *why = "";
    if (word_of(n, "contract", c, sizeof c)) return 0;
    uint32_t k = (uint32_t)kstrtol(c, 0, 10);
    if (kp_speaks(k)) return 1;
    *why = kp_too_old(k);
    return 0;
}

int ver_newer(int n)
{
    char was[80], now[65];
    return n && !word_of(n, "original", was, sizeof was) && !sha_hex(KP_ORIGINAL, now) && strcmp(was, now) != 0;
}

int ver_new(const char *from, const char *words, int set)
{
    struct vfs_dirent de;
    char p[200], h[65], t[24];
    int n = 0, err = 0;
    vfs_mkdir_p(KP_VERSIONS, 0700);
    vfs_file *d = vfs_open(KP_VERSIONS, 0200000, 0, &err);
    while (d && vfs_readdir(d, &de) > 0) if (k_isdigit((uint8_t)de.name[0])) n = KMAX(n, (int)kstrtol(de.name, 0, 10));
    if (d) vfs_close(d);
    n++;                                                     /* never used again: the owner reads the numbers */
    ksnprintf(p, sizeof p, KP_VERSIONS "/%d", n);
    int r = vfs_mkdir_p(p, 0700);
    ksnprintf(p, sizeof p, KP_VERSIONS "/%d/dv-builder", n);
    if (!r) r = copy(from, p, 0755);
    if (!r) r = sha_hex(p, h);
    if (!r) r = word_put(n, "sha256", h);
    ksnprintf(t, sizeof t, "%d", KP_CONTRACT);
    if (!r) r = word_put(n, "contract", t);
    ksnprintf(t, sizeof t, "%d", set);
    if (!r) r = word_put(n, "set", t);
    if (!r) r = word_put(n, "words", words);
    if (!r && !sha_hex(KP_ORIGINAL, h)) r = word_put(n, "original", h);
    return r ? r : n;
}

int ver_try(int n)
{
    char prog[200];
    const char *why;
    if (V.trial || next_try) return -EBUSY;
    if (!sound(n, prog, sizeof prog, &why)) return -EINVAL;
    next_try = n;
    window_end("another DeviBuilder comes");
    return 0;
}

static void begin_try(void)                                  /* the window has ended and saved its talk */
{
    struct which w;
    char p[200];
    int n = next_try;
    next_try = 0;
    which_read(&w);
    talks_at(n, "", p, sizeof p);
    w.trying = n;
    if (talks(KP_TALKS, p, 1) || which_write(&w)) {
        strlcpy(ver_say, "The changed DeviBuilder was not started: your talks could not be copied first. Is the disk full?", sizeof ver_say);
        talks_gone(n);
        os_window_kept(0);
        return;
    }
    klog(KLOG_INFO, TAG ": version %d goes on trial", n);
}

/* The way back.  The talks go on as they are; copies of them from before the trial and from its end are kept beside. */
void ver_give_up(const char *why)
{
    struct which w;
    char a[200], b[200];
    which_read(&w);
    int n = w.trying;
    if (!n) return;
    talks_at(n, "-given-up", b, sizeof b);
    talks(KP_TALKS, b, 1);
    (void)a;                                                 /* the talks stay as they are ("DeviBuilder isn't remembering our convos"): what
                                                              * was said while the changed one was tried is the owner's talk too.  The copy from before the
                                                              * trial stays in talks-N, the trial's in talks-N-given-up */
    w.trying = 0;
    which_write(&w);
    ksnprintf(ver_say, sizeof ver_say, "The DeviBuilder from before is back: %s The changed one is kept as number %d and can be tried again.", why, n);
    klog(KLOG_INFO, TAG ": version %d given up: %s", n, why);
    os_window_kept(0);
}

void ver_keep(void)
{
    struct which w;
    which_read(&w);
    if (!w.trying) return;
    int n = w.trying;
    w.before = w.run;
    w.run = n;
    w.trying = 0;
    if (which_write(&w)) { say("It could not be written down, so the DeviBuilder from before comes back at the next start."); return; }
    V.trial = 0;
    talks_gone(n);
    klog(KLOG_INFO, TAG ": version %d is kept", n);
    os_window_kept(1);
}

static void keep_answer(int how, void *arg)
{
    (void)arg;
    if (!V.trial) return;
    if (how == CARD_YES) { ver_keep(); say("This DeviBuilder stays. \"DeviBuilder (original)\" in Start always opens the one DeviOS came with."); return; }
    strlcpy(due, how == CARD_NO ? "you went back." : "nobody said that the changed one should stay.", sizeof due);
    window_end("it is given up");
}

#define FULL_MS 5000                                         /* Full mode: so long it has to run after its window came */
static uint64_t full_at;
void ver_tick(void)
{
    if (!full_at || clock_ms() < full_at) return;
    full_at = 0;
    if (V.trial && V.pid && !V.asked) keep_answer(CARD_YES, 0);
}
void ver_asks(void) { if (full_at) { full_at = 0; ver_up(); } }

void ver_up(void)
{
    char t[120], b[500];
    if (!V.trial) return;
    if (os_full()) { full_at = clock_ms() + FULL_MS; return; }        /* nobody is asked: when it still runs then, it stays */
    word_of(V.ver, "words", t, sizeof t);
    ksnprintf(b, sizeof b, "This is the changed DeviBuilder%s%s. Try it: write something, open a project. If you keep it, it opens from now on.", *t ? ": " : "", t);
    struct kcard k = { .title = "Keep this DeviBuilder?", .what = b, .exact = "", .yes = "Keep", .no = "Go back", .keep = KMIN(os_keep_left(), KP_KEEP_MS / 1000), .done = keep_answer, .arg = (void *)(uintptr_t)1,
                       .undo = "Later too \"DeviBuilder (original)\" in Start opens the one DeviOS came with." };
    if (card_open(&k)) { strlcpy(due, "the question whether it should stay could not be asked.", sizeof due); window_end("no card"); }
}

static void again(int how, void *arg) { (void)arg; if (how == CARD_YES) { bad_ver = -1; kp_start(); } }

void ver_back(const char *why)                               /* the change it belongs to went */
{
    if (!V.trial) return;
    strlcpy(due, why, sizeof due);
    card_drop((void *)(uintptr_t)1);
    window_end("it is given up");
}

/* bad: it crashed, hung or said something it may not */
void ver_ended(const char *why, int bad)
{
    struct which w;
    int was = V.ver;
    uint64_t now = clock_ms();
    full_at = 0;
    if (V.trial) {
        card_drop((void *)(uintptr_t)1);
        which_read(&w);
        if (w.trying) {                                      /* not given up yet */
            char t[160];
            ksnprintf(t, sizeof t, "the changed one %s.", bad ? why : "was closed before you said that it should stay");
            ver_give_up(due[0] ? due : t);
            if (!due[0] && !bad && V.bye) { V.trial = 0; return; }      /* the owner closed the window: no new one */
        }
        due[0] = 0;
        V.trial = 0;
        kp_start();
        return;
    }
    if (next_try) { begin_try(); kp_start(); return; }
    if (!bad) { if (V.asked && !V.bye) kp_start(); return; } /* we wanted another one: which, says ver_due() */
    if (bad_ver != was || now - bad_at > KP_BAD_MS) {        /* once more */
        bad_ver = was;
        bad_at = now;
        ksnprintf(ver_say, sizeof ver_say, "DeviBuilder %s and was started again.", why);
        kp_start();
        return;
    }
    bad_ver = -1;
    if (was) {
        which_read(&w);
        w.run = w.before != was ? w.before : 0;
        w.before = 0;
        which_write(&w);
        ksnprintf(ver_say, sizeof ver_say, "Your changed DeviBuilder (number %d) %s twice, so %s runs now. Nothing of yours is lost.", was, why, w.run ? "the one before it" : "DeviOS's own one");
        kp_start();
        return;
    }
    struct kcard k = { .title = "DeviBuilder does not run", .what = "It ended twice in a minute. Your talks and projects are all there. If it goes on like this, open Software and let it check DeviOS's files.",
                       .exact = why, .yes = "Try again", .no = "Close", .done = again };
    card_open(&k);
}

void ver_none(void)                                          /* the change of the window was taken back: DeviOS's own one runs, from now on */
{
    struct which w;
    which_read(&w);
    if (!w.run || w.trying) return;
    w.before = w.run;
    w.run = 0;
    if (which_write(&w)) { say("It could not be written down that DeviOS's own DeviBuilder runs again. Is the disk full?"); return; }
    klog(KLOG_INFO, TAG ": version %d is taken back", w.before);
    if (V.pid && V.ver) window_end("DeviOS's own DeviBuilder comes back");
}

void ver_original(void)
{
    if (V.trial) strlcpy(due, "you opened the original.", sizeof due);
    once = 1;
    if (V.pid) { if (V.ver || V.trial) window_end("the original was asked for"); else { once = 0; window_hide(0); } }
    else kp_start();
}

int ver_due(char *prog, int cap, char *dir, int dcap)
{
    struct which w;
    const char *why;
    static int first = 1;
    which_read(&w);
    if (first && w.trying) ver_give_up("the computer or DeviBuilder was ended while the changed one was tried.");
    first = 0;
    which_read(&w);
    int n = w.trying ? w.trying : once ? 0 : w.run;
    if (!w.trying) once = 0;
    for (int i = 0; n && i < 2; i++) {
        if (sound(n, prog, cap, &why)) { ksnprintf(dir, (size_t)dcap, KP_VERSIONS "/%d", n); return n; }
        klog(KLOG_WARN, TAG ": version %d is not started: %s", n, why);
        if (n == w.trying) { ver_give_up(*why ? why : "the changed one cannot be read."); which_read(&w); n = w.run; continue; }
        ksnprintf(ver_say, sizeof ver_say, strlen(why) > 20 ? "%s DeviOS's own DeviBuilder runs now; yours is still there." : "Your changed DeviBuilder %s, so DeviOS's own one runs now.", *why ? why : "cannot be read");
        n = 0;
    }
    strlcpy(prog, KP_ORIGINAL, (size_t)cap);
    dir[0] = 0;
    return 0;
}

/* ------------------------------------------------------------ the list of them */
static ui_window *lw;
static ui_widget *ll;
static int lno[60], nl;
static int list_event(const struct ui_event *ev)
{
    if (ev->win != lw) return 0;
    if (ev->type == UI_EV_DESTROY) { lw = 0; return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    int i = ui_list_selected(ll);
    if (ev->command.id == 2) ui_window_close(lw);
    if ((ev->command.id == 1 || ev->command.id == 3) && i >= 0 && i < nl) {
        int n = lno[i];
        struct which w;
        ui_window_close(lw);
        which_read(&w);
        if (V.trial) { say("Answer first whether the DeviBuilder that is tried now should stay."); return 1; }
        if (n == w.run) return 1;
        if (n) { if (ver_try(n)) say("That one cannot be used any more."); return 1; }
        w.before = w.run;
        w.run = 0;
        if (!which_write(&w)) window_end("the original comes back");
        kp_start();
    }
    return 1;
}

void ver_list(void)
{
    struct vfs_dirent de;
    struct which w;
    int err = 0;
    if (lw) { ui_window_focus(lw); return; }
    struct ui_window_desc d = { .title = "The DeviBuilders on this computer", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 520, .h = 340, .flags = UI_WIN_DIALOG, .icon = UI_ICON_PROGRAM, .on_event = list_event };
    if (!(lw = ui_window_open(&d))) return;
    ll = ui_list(lw, 16, 16, 488, 260, 3);
    which_read(&w);
    nl = 0;
    lno[nl++] = 0;
    ui_list_add(ll, w.run ? "DeviOS's own DeviBuilder" : "DeviOS's own DeviBuilder (runs now)", UI_ICON_PROGRAM);
    vfs_file *f = vfs_open(KP_VERSIONS, 0200000, 0, &err);
    while (f && nl < (int)KARRAY_SIZE(lno) && vfs_readdir(f, &de) > 0) if (k_isdigit((uint8_t)de.name[0])) lno[nl++] = (int)kstrtol(de.name, 0, 10);
    if (f) vfs_close(f);
    for (int i = 2; i < nl; i++) for (int j = i; j > 1 && lno[j] > lno[j - 1]; j--) { int t = lno[j]; lno[j] = lno[j - 1]; lno[j - 1] = t; }
    for (int i = 1; i < nl; i++) {
        char t[160], b[220];
        word_of(lno[i], "words", t, sizeof t);
        ksnprintf(b, sizeof b, "Number %d: %.120s%s", lno[i], *t ? t : "a changed one", lno[i] == w.run ? " (runs now)" : "");
        ui_list_add(ll, b, UI_ICON_PROGRAM);
    }
    ui_button(lw, 16, 292, 150, 32, "Use this one", 1);
    ui_button(lw, 404, 292, 100, 32, "Close", 2);
}
