/* lock.c -- the sign-in screen and the lock, in dv-compositor (docs/accounts.md).
 *
 * This file decides whether the desktop is open, and for which account.  While lock_is_on, wm.c composes lock_layer()
 * alone and wm_route hands every event here; with a linux.ko that has /dev/dvlock the keys come from there, which gives
 * them to nobody else (not to the rescue screen either).  dv-login, our child, draws the picture
 * (user/login/lock_proto.h); if it is missing or keeps ending, plain_draw() draws a plain field.
 * The typed password is in pw[] (and new1[] while a new one is typed twice) and in a copy the checking thread wipes;
 * it, its length, the keys and the accounts' names are never logged ("account 2" is its place in the file).
 *
 * Markers: "lock: on (why)", "lock: open, account N (why)", "lock: picture ready", "lock: dv-login ended (N)",
 * "lock: plain field (why)", "lock: wrong password", "lock: wait N s", "lock: signed out, account N",
 * "lock: new password for account N", "lock: another account from a viewer: refused". */
#include "ui_priv.h"
#include "input.h"
#include "clock.h"
#include "comp.h"
#include "../login/simple.h"
#include "lock.h"
#include "dvseat.h"
#include "../login/login_auth.h"
#include "../login/lock_proto.h"
#include "../login/accounts.h"
#include "comp_sess.h"
#include "comp_out.h"
#include "fence.h"

#define FIRST_MS   15000                /* dv-login must show something within this (a slow disk) ... */
#define PAINT_MS   4000                 /* ... and answer a new view within this */
#define KDF_STACK  (128 * 1024)
#define IDLE_MS    30000                /* the web page of login.idle_url after so long without input */

int lock_is_on;
static struct ui_layer *L;
static uint32_t *plain_px;
static int W, H;

static char pw[LA_PW_MAX + 1], new1[LA_PW_MAX + 1];
static int pw_n, new1_n;
static uint64_t pw_t;                   /* the last key of it: forgotten after a minute */
static struct la_rec rec;
static int tries;
static uint64_t wait_end;
static struct lock_view v;
static int first_boot, suspended_on, first_pic;
static uint64_t back_t, seat_t, active_t, arm_t, wrong_t, lock_t, input_t;
static struct la_conf conf;
static int sock = -1, have_seat = 1;

/* the accounts */
static struct acct ac[ACCT_MAX];
static int nac;
static int cur = -1;                    /* the account whose desktop is (or was last) on the screen; -1 nobody */
static int ins[ACCT_MAX], nins;         /* the uids signed in, the one on the screen first */
static int step;                        /* 0 as the account says, 1 a new password, 2 the new one again */

/* the painter */
static int pid, fd = -1, ready, plain, ends;
static uint64_t start_t, ends_t, sent_t, reap_t;
static uint32_t *shm;
static uint32_t acked;
static struct lock_rect place[LP_N];
static uint8_t in_buf[sizeof(struct lock_msg)];
static int in_n, view_due;

struct ui_layer *lock_layer(void) { return L; }

static int remote_refused(int i) { (void)i; return 0; }     /* every key here is this computer's own */

/* ------------------------------------------------------------------ the keys' way here */
static int seat_say(const char *c)
{
    int f = dv_open(DVLOCK_DEV, DV_O_WRONLY | DV_O_CLOEXEC, 0);
    long r = f < 0 ? f : dv_write(f, c, strlen(c));
    if (f >= 0) dv_close(f);
    if (r < 0 && have_seat) klog(KLOG_WARN, "lock: %s: %s (a linux.ko without it: the rescue key still works)", DVLOCK_DEV, kstrerror((int)r));
    have_seat = r >= 0;
    return r < 0 ? (int)r : 0;
}

static int seat_state(void)
{
    char b[32];
    int f = dv_open(DVSEAT_DEV, DV_O_CLOEXEC, 0);
    long n = f < 0 ? f : dv_read(f, b, sizeof b - 1);
    if (f >= 0) dv_close(f);
    if (n <= 0) return DVLOCK_UNKNOWN;
    b[n] = 0;
    return !strncmp(b, "locked", 6) ? DVLOCK_LOCKED : !strncmp(b, "open", 4) ? DVLOCK_OPEN : DVLOCK_UNKNOWN;
}

/* ------------------------------------------------------------------ accounts and sessions */
static int ac_file;                               /* /etc/devios/accounts exists: its "none" is no password at all */
static void accts_read(void)
{
    int had = cur >= 0 ? ac[cur].uid : 0;
    nac = acct_load(ac, ACCT_MAX);
    ac_file = acct_has_file();
    cur = had ? acct_find_uid(ac, nac, had) : -1;
    v.gen++;
}

static int is_in(int uid)
{
    for (int i = 0; i < nins; i++) if (ins[i] == uid) return 1;
    return 0;
}

/* /run/devios/sessions: the uids signed in, the one on the screen first (dv-session and dv-shell read it) */
static void ins_write(void)
{
    char b[16 * ACCT_MAX];
    int k = 0;
    for (int i = 0; i < nins; i++) k += ksnprintf(b + k, sizeof b - (size_t)k, "%d\n", ins[i]);
    vfs_mkdir_p(ACCT_RUNDIR, 0755);
    vfs_write_all(ACCT_RUNDIR "/sessions", b, (size_t)k);
}

static void ins_add(int uid)                          /* to the front */
{
    int j = 0;
    for (int i = 0; i < nins; i++) if (ins[i] != uid) ins[j++] = ins[i];
    nins = j;
    if (nins >= ACCT_MAX) nins = ACCT_MAX - 1;
    for (int i = nins; i > 0; i--) ins[i] = ins[i - 1];
    ins[0] = uid;
    nins++;
    ins_write();
}

static void ins_drop(int uid)
{
    int j = 0;
    for (int i = 0; i < nins; i++) if (ins[i] != uid) ins[j++] = ins[i];
    nins = j;
    ins_write();
}

static void ins_read(void)                            /* a compositor that started again */
{
    void *d = 0;
    size_t n = 0;
    nins = 0;
    if (vfs_read_all(ACCT_RUNDIR "/sessions", &d, &n, 4096) || !d) return;
    for (char *s = d; *s && nins < ACCT_MAX; ) {
        char *e;
        long u = kstrtol(s, &e, 10);
        if (e == s) break;
        if (u > 0 && !is_in((int)u)) ins[nins++] = (int)u;
        s = e;
        while (*s == '\n' || *s == ' ') s++;
    }
    kmfree(d);
}

static int multi(void) { return conf.multi && nac > 1; }

static void view_accounts(void)
{
    v.signed_in = 0;
    v.others = 0;
    v.other = -1;
    for (int i = 0; i < nac && i < 32; i++) {
        if (!is_in(ac[i].uid)) continue;
        v.signed_in |= 1u << i;
        if (!v.first && i == cur) continue;           /* the lock of one: its own programs are v.busy */
        if (v.other < 0) v.other = i;
        v.others++;
    }
    v.back = nac > 1 && (v.first || multi());
}

/* ------------------------------------------------------------------ the look of each account
 * The look (ui.conf) and the programs at sign-in (autostart.conf) are the system's files of the account on the screen:
 * they go to HOME/.config/devios/ when it leaves the screen, and its own come back when it signs in. */
static const char *const own_files[] = { "ui.conf", "autostart.conf", 0 };

static void copy_file(const char *from, const char *to)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(from, &d, &n, 1 << 16) || !d) return;
    vfs_write_all(to, d, n);
    kmfree(d);
}

static void look_keep(const struct acct *a)
{
    char p[ACCT_HOME + 64], s[64];
    for (int i = 0; own_files[i]; i++) {
        ksnprintf(s, sizeof s, "/etc/devios/%s", own_files[i]);
        acct_conf_path(a, own_files[i], p, sizeof p);
        copy_file(s, p);
    }
}

/* The kernel (desktop.ko) keeps the look: at each compositor start it sends its own, and dv-shell takes it from
 * there.  So an account's look goes to the kernel too (WMQ_THEME: it sets, saves and sends it back), at once when
 * the kernel has said hello, else at its hello (lock_suspend), after the look it sends then. */
static struct ui_theme look_want;
static int look_due, kernel_hello;
static void look_push(void)
{
    if (!look_due || !kernel_hello) return;
    look_due = 0;
    comp_theme_request(&look_want);
}
static void look_take(const struct acct *a)
{
    char p[ACCT_HOME + 64], s[64];
    struct vfs_stat st;
    int look = 0;
    for (int i = 0; own_files[i]; i++) {
        acct_conf_path(a, own_files[i], p, sizeof p);
        if (vfs_stat(p, &st)) continue;               /* its first sign-in: it starts with the look there is */
        ksnprintf(s, sizeof s, "/etc/devios/%s", own_files[i]);
        copy_file(p, s);
        look |= i == 0;
    }
    if (look) {
        struct ui_theme was = ui_cur_theme, n;
        ui_theme_init();                              /* reads /etc/devios/ui.conf */
        n = ui_cur_theme;
        ui_cur_theme = was;
        ui_theme_set(&n);                             /* the wallpaper too, and every program hears of it */
        look_want = n;
        look_due = 1;
        look_push();
    }
}

/* ------------------------------------------------------------------ the picture */
static void changed(void) { view_due = 1; }

static void layer_set(uint32_t *px)
{
    if (L) wm_layer_free(L);
    L = wm_layer_new_ext(LK_LOCK, 0, 0, W, H, 0, px);
    if (L) L->visible = 1;
    wm_lock_damage(0, 0, W, H);
}

static const char *plain_line(char *b, size_t cap)
{
    if (v.mode == LV_PICK) return "Choose an account with the arrow keys and press Enter.";
    if (v.mode == LV_DAMAGED) return "The password file of this account is damaged. Sign in with another administrator account.";
    if (v.state == LS_CHECKING || v.state == LS_SAVING) return "One moment...";
    if (v.state == LS_WAIT) { ksnprintf(b, cap, "Too many wrong tries. Wait %d seconds.", v.wait_s); return b; }
    if (v.state == LS_WRONG) return "That is not the password.";
    if (v.state == LS_SHORT) return "That is too short: at least 4 characters.";
    if (v.state == LS_DIFFER) return "The two were not the same. Choose a password again.";
    if (v.mode == LV_NEW1) return "Choose a password for this account and press Enter.";
    if (v.mode == LV_NEW2) return "Type the same password again.";
    if (v.caps && v.mode == LV_PASS) return "Caps Lock is on.";
    return v.mode == LV_PASS ? "Type your password and press Enter." : "Press Enter to sign in.";
}

/* field: 0 for the moment before dv-login's picture is there */
static void plain_draw(int field)
{
    static const char *const nm[] = { 0, 0, "Sign in", "Restart", "Shut down" };
    ui_gc g;
    char b[120];
    if (!plain_px || !L || L->px != plain_px) return;
    wm_layer_gc(L, &g);
    ui_gradient(&g, 0, 0, W, H, UI_HEX(0x030D0F), UI_HEX(0x0A3236));
    if (field) {
        const struct font *f = ui_font(UI_FONT_BODY), *fh = ui_font(UI_FONT_HEADING);
        int cx = W / 2, y = H * 2 / 5, bw = 150;
        struct ui_rect t = { 0, y - 70, W, fh->line_h + 4 };
        ui_text_box(&g, fh, t, v.mode == LV_PICK ? "Choose an account" : v.sel >= 0 && v.sel < nac ? ac[v.sel].name : "DeviOS",
                    UI_HEX(0xE6FFFB), UI_ALIGN_CENTER);
        memset(place, 0, sizeof place);
        if (v.mode == LV_PICK) {
            int tw = 160, x0 = cx - (nac * (tw + 12) - 12) / 2;
            for (int i = 0; i < nac && i < LOCK_ACCTS; i++) {
                place[LP_ACCT + i] = (struct lock_rect){ x0 + i * (tw + 12), y, tw, 40 };
                ui_fill_round(&g, x0 + i * (tw + 12), y, tw, 40, 8, v.hover == LP_ACCT + i ? UI_HEX(0x1C5C5A) : UI_HEX(0x12403F));
                if (v.focus == LP_ACCT + i) ui_frame_round(&g, x0 + i * (tw + 12), y, tw, 40, 8, 2, UI_HEX(0x5FE3D0));
                struct ui_rect r = { x0 + i * (tw + 12), y + (40 - f->line_h) / 2, tw, f->line_h + 2 };
                ui_text_box(&g, f, r, ac[i].name, UI_HEX(0xE6FFFB), UI_ALIGN_CENTER);
            }
        } else if (v.mode == LV_PASS || v.mode == LV_NEW1 || v.mode == LV_NEW2) {
            place[LP_FIELD] = (struct lock_rect){ cx - 160, y, 320, 40 };
            ui_fill_round(&g, cx - 160, y, 320, 40, 8, UI_HEX(0x0E3B3C));
            ui_frame_round(&g, cx - 160, y, 320, 40, 8, 2, v.focus == LP_FIELD ? UI_HEX(0x5FE3D0) : UI_HEX(0x2B6B69));
            for (int i = 0; i < v.dots && i < 24; i++) gfx_circle(&g, (cx - 144 + i * 12) * 2, (y + 20) * 2, 8, UI_HEX(0xE6FFFB));
        }
        struct ui_rect m = { 20, y + 54, W - 40, f->line_h + 4 };
        ui_text_box(&g, f, m, plain_line(b, sizeof b), UI_HEX(0xC4ECE8), UI_ALIGN_CENTER);
        for (int i = LP_GO; i <= LP_OFF; i++) {
            if (i == LP_GO && (v.mode == LV_DAMAGED || v.mode == LV_PICK)) continue;
            int x = cx - (3 * bw + 24) / 2 + (i - LP_GO) * (bw + 12), by = y + 100;
            place[i] = (struct lock_rect){ x, by, bw, 36 };
            ui_fill_round(&g, x, by, bw, 36, 8, v.hover == i ? UI_HEX(0x1C5C5A) : UI_HEX(0x12403F));
            if (v.focus == i) ui_frame_round(&g, x, by, bw, 36, 8, 2, UI_HEX(0x5FE3D0));
            struct ui_rect r = { x, by + (36 - f->line_h) / 2, bw, f->line_h + 2 };
            ui_text_box(&g, f, r, v.armed == i ? "Press again" : nm[i], UI_HEX(0xE6FFFB), UI_ALIGN_CENTER);
        }
    }
    wm_lock_damage(0, 0, W, H);
}

static void go_plain(const char *why)
{
    if (plain) return;
    plain = 1;
    klog(KLOG_WARN, "lock: plain field (%s)", why);
    if (plain_px) layer_set(plain_px);
    changed();
}
/* ------------------------------------------------------------------ dv-login, our child */
static void child_drop(void)
{
    if (fd >= 0) dv_close(fd);
    fd = -1;
    if (pid > 0) { dv_kill(pid, 9); reap_t = clock_ms() + 2000; }
    in_n = 0;
    ready = 0;
    if (L && shm && L->px == shm) {               /* its last picture must not go stale on the screen */
        if (!lock_is_on) { wm_layer_free(L); L = 0; }
        else if (plain_px) { layer_set(plain_px); plain_draw(plain); }
        else { wm_layer_free(L); L = 0; }
    }
    if (shm) { wm_worker_wait(); dv_munmap(shm, (size_t)W * (size_t)H * 4); }
    shm = 0;
}

static void child_start(void)
{
    static char ws[12], hs[12];
    static char *av[] = { "dv-login", "--screen", ws, hs, 0 };
    int sv[2] = { -1, -1 };
    size_t bytes = (size_t)W * (size_t)H * 4;
    start_t = clock_ms();
    struct vfs_stat st;
    if (vfs_stat(LA_PROGRAM, &st)) { go_plain("no dv-login"); return; }
    int m = dv_shm_create("dv-login", bytes);
    if (m < 0) { go_plain("no memory for its picture"); return; }
    shm = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, m, 0);
    if (shm == DV_MAP_FAILED || ((long)shm < 0 && (long)shm > -4096)) shm = 0;
    long r = dv_syscall(53, DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0, (long)sv, 0, 0);      /* socketpair */
    if (!shm || r < 0) { dv_close(m); child_drop(); go_plain("no channel to dv-login"); return; }
    ksnprintf(ws, sizeof ws, "%d", W);
    ksnprintf(hs, sizeof hs, "%d", H);
    r = dv_syscall(57, 0, 0, 0, 0, 0, 0);         /* fork */
    if (r == 0) {
        long a = dv_syscall(72, sv[1], 0, 10, 0, 0, 0), b = dv_syscall(72, m, 0, 10, 0, 0, 0);     /* out of the way first */
        dv_syscall(33, a, 0, 0, 0, 0, 0);         /* dup2 */
        dv_syscall(33, b, 3, 0, 0, 0, 0);
        dv_syscall(33, 2, 1, 0, 0, 0, 0);
        for (int i = 4; i < 1024; i++) dv_close(i);
        dv_syscall(59, (long)LA_PROGRAM, (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(sv[1]);
    dv_close(m);
    if (r < 0) { dv_close(sv[0]); child_drop(); go_plain("dv-login could not start"); return; }
    pid = (int)r;
    fd = sv[0];
    dv_fcntl(fd, DV_F_SETFL, DV_O_NONBLOCK);
    acked = v.seq;
    sent_t = 0;
    memset(place, 0, sizeof place);
    changed();
}

static void child_failed(const char *why)
{
    uint64_t now = clock_ms();
    if (!lock_is_on) { child_drop(); return; }
    if (now - ends_t > 30000) ends = 0;
    ends_t = now;
    ends++;
    klog(KLOG_WARN, "lock: dv-login %s (%d); still locked", why, ends);
    child_drop();
    if (ends >= 3) go_plain("dv-login keeps ending");
}

static void child_msg(const struct lock_msg *m)
{
    acked = m->seq;
    if (m->type == LM_PLACES) {
        for (int i = 0; i < LP_N; i++) place[i] = m->r[i];
    } else if (m->type == LM_READY) {
        if (!ready) klog(KLOG_INFO, "lock: picture ready in %u ms", (unsigned)(clock_ms() - start_t));
        ready = 1;
        layer_set(shm);
    } else if (m->type == LM_DAMAGE && ready) {     /* r[1..]: the parts, when it sends them (the moving sky); else r[0] */
        int k = 0;
        for (int i = 1; i < LP_N; i++)
            if (m->r[i].w > 0 && m->r[i].h > 0) { wm_lock_damage(m->r[i].x, m->r[i].y, m->r[i].w, m->r[i].h); k++; }
        if (!k) wm_lock_damage(m->r[0].x, m->r[0].y, m->r[0].w, m->r[0].h);
    }
}

static void child_read(void)
{
    while (fd >= 0) {
        long n = dv_read(fd, in_buf + in_n, sizeof in_buf - (size_t)in_n);
        if (n == -11 || n == -4) return;
        if (n <= 0) { child_failed("ended"); return; }
        in_n += (int)n;
        if (in_n < (int)sizeof in_buf) continue;
        struct lock_msg m;
        memcpy(&m, in_buf, sizeof m);
        in_n = 0;
        child_msg(&m);
    }
}

static void view_send(void)
{
    if (!view_due) return;
    view_due = 0;
    v.seq++;
    if (plain) { plain_draw(1); return; }
    if (fd < 0) return;
    struct dv_iovec io = { &v, sizeof v };
    struct dv_msghdr h = { 0, 0, &io, 1, 0, 0, 0 };
    if (dv_sendmsg(fd, &h, DV_MSG_NOSIGNAL | DV_MSG_DONTWAIT) != (long)sizeof v) { child_failed("does not listen"); return; }
    if (!sent_t) sent_t = clock_ms();
}

static void child_tick(uint64_t now)
{
    if (pid > 0) {
        int st = 0;
        long r = dv_syscall(61, pid, (long)&st, 1, 0, 0, 0);          /* wait4, WNOHANG */
        if (r == pid || r == -10) {
            pid = 0;
            if (fd >= 0) child_failed("ended");
        } else if (fd < 0 && now > reap_t) { dv_kill(pid, 9); reap_t = now + 2000; }
    }
    if (!lock_is_on || plain) return;
    if (fd < 0) {
        if (pid <= 0 && now - ends_t > (ends ? 300u : 0u)) child_start();
        return;
    }
    if (acked == v.seq) sent_t = 0;
    if ((!ready && now - start_t > FIRST_MS) || (ready && sent_t && now - sent_t > PAINT_MS)) child_failed("does not draw");
}

/* a time taken after `now` was read is no time at all (unsigned: it would count as for ever) */
static uint64_t since(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }

/* ------------------------------------------------------------------ the password */
enum { KDF_CHECK, KDF_SET };
static volatile int kdf_state;                    /* 0 none, 1 runs, 2 done */
static int kdf_mode, kdf_uid;
static char kdf_pw[LA_PW_MAX + 1];
static int kdf_n, kdf_rc;
static struct la_rec kdf_rec;

static void kdf_run(void *arg)
{
    uint8_t h[32];
    (void)arg;
    if (kdf_mode == KDF_SET) kdf_rc = la_set_account(kdf_uid, kdf_pw, (size_t)kdf_n);
    else {
        int rc = la_hash(kdf_pw, (size_t)kdf_n, &kdf_rec, h);
        kdf_rc = rc ? rc : la_equal(h, kdf_rec.hash, sizeof h) ? 1 : 0;
    }
    la_wipe(h, sizeof h);
    la_wipe(kdf_pw, sizeof kdf_pw);
    la_wipe(&kdf_rec, sizeof kdf_rec);
    __asm__ volatile("" ::: "memory");
    kdf_state = 2;
}

static void kdf_start(int mode, const char *p, int n)
{
    memcpy(kdf_pw, p, sizeof kdf_pw);
    kdf_n = n;
    kdf_mode = mode;
    kdf_uid = ac[v.sel].uid;
    kdf_rec = rec;
    kdf_state = 1;
    int rc = dv_thread_spawn(kdf_run, 0, KDF_STACK);
    if (rc < 0) { klog(KLOG_WARN, "lock: worked without a thread (%d)", rc); kdf_run(0); }
}

static void pw_clear(void)
{
    la_wipe(pw, sizeof pw);
    pw_n = 0;
    v.dots = 0;
}

static void new_clear(void)
{
    la_wipe(new1, sizeof new1);
    new1_n = 0;
}

static int sel_ok(void) { return v.sel >= 0 && v.sel < nac; }
/* no password: "none" in the accounts file, whatever an old password file says */
static int no_pw(int i) { return i >= 0 && i < nac && ac_file && ac[i].pw == AP_NONE; }
static int has_pw(int i)
{
    return i >= 0 && i < nac && !no_pw(i) && (ac[i].pw == AP_SET || ac[i].pw == AP_RENEW || la_load(ac[i].uid, 0, 0) == LA_SET);
}

static void mode_read(void)
{
    if (!sel_ok()) { v.mode = LV_PICK; if (v.focus < LP_ACCT) v.focus = LP_ACCT; return; }
    const struct acct *a = &ac[v.sel];
    int should = a->pw == AP_SET || a->pw == AP_RENEW;
    if (step == 2) v.mode = LV_NEW2;
    else if (step == 1 || a->pw == AP_FIRST) v.mode = LV_NEW1;
    else if (no_pw(v.sel)) v.mode = LV_NONE;
    else {
        int m = la_load(a->uid, should, &rec);
        v.mode = m == LA_SET ? LV_PASS : m == LA_NONE ? LV_NONE : LV_DAMAGED;
    }
    if (v.mode == LV_NONE && (v.focus < LP_GO || v.focus >= LP_ACCT)) v.focus = LP_GO;
    if (v.mode == LV_DAMAGED && (v.focus <= LP_GO || v.focus >= LP_ACCT)) v.focus = 0;   /* Enter looks again: no button by accident */
    if ((v.mode == LV_PASS || v.mode == LV_NEW1 || v.mode == LV_NEW2) && (!v.focus || v.focus >= LP_ACCT)) v.focus = LP_FIELD;
}

static void pick(int i)                           /* an account is chosen (-1: back to the list) */
{
    if (remote_refused(i)) { changed(); return; }
    pw_clear();
    new_clear();
    step = 0;
    v.sel = i;
    v.state = LS_IDLE;
    v.armed = 0;
    v.focus = i < 0 ? LP_ACCT + (cur >= 0 ? cur : 0) : 0;
    if (i >= 0) {
        tries = la_tries(ac[i].uid);
        mode_read();
        if (v.mode == LV_PASS && tries >= LA_FREE) { int s = la_wait_s(tries); wait_end = clock_ms() + (uint64_t)s * 1000; v.state = LS_WAIT; v.wait_s = s; }
    } else mode_read();
    changed();
}

static void wait_begin(void)
{
    int s = la_wait_s(tries);
    if (!s) return;
    wait_end = clock_ms() + (uint64_t)s * 1000;
    v.state = LS_WAIT;
    v.wait_s = s;
    klog(KLOG_WARN, "lock: wait %d s", s);
}

static void fade_done(struct ui_layer *l)
{
    if (l == L) L = 0;
    wm_layer_free(l);
    child_drop();
}

/* the account v.sel signs in, or comes back to its session */
static void open_up(const char *why)
{
    const struct acct *a = &ac[v.sel];
    int back_in = is_in(a->uid), was = cur;
    pw_clear();
    new_clear();
    la_wipe(&rec, sizeof rec);
    if (seat_say("open") && seat_state() == DVLOCK_LOCKED) klog(KLOG_WARN, "lock: the seat keeps the keys");
    la_mark(LA_LOCKED, 0);
    dv_unlink(LA_WAIT);
    if (was >= 0 && was != v.sel && is_in(ac[was].uid)) look_keep(&ac[was]);
    if (acct_home_make(a)) klog(KLOG_WARN, "lock: the home of account %d could not be made", v.sel + 1);
    acct_etc_sync();                              /* id and the prompt say its name (an update's /etc/passwd is put right) */
    cur = v.sel;
    ins_add(a->uid);
    acct_signed_in(a);                            /* /run/devios/account and the scale of the session on the screen */
    csess_show(a->uid);                           /* its windows, and nobody else's */
    if (was != cur) look_take(a);
    first_boot = 0;
    step = 0;
    v.state = LS_IDLE;
    v.idle = 0;
    first_pic = 0;
    lock_is_on = 0;
    active_t = clock_ms();
    klog(KLOG_NOTICE, "lock: open, account %d (%s%s)", cur + 1, why, back_in ? ", its session goes on" : "");
    wm_lock(0);
    wm_damage_all();
    wm_cursor_update();                           /* the account's own pointer at once (comp_ptr.c) */
    if (L) {
        struct ui_rect r = { 0, 0, W, H };
        wm_layer_raise(L);
        wm_layer_animate(L, AN_FADE_OUT, wm_anim_ms(260), r, r, 256, 0, fade_done);
    } else child_drop();
}

static void submit(void)
{
    if (v.state == LS_WAIT || v.state == LS_CHECKING || v.state == LS_SAVING) return;
    changed();
    if (v.mode == LV_PICK) {
        if (v.focus >= LP_ACCT && v.focus - LP_ACCT < nac) pick(v.focus - LP_ACCT);
        if (v.mode == LV_NONE && v.state == LS_IDLE) open_up("no password is set");     /* one click on its tile */
        return;
    }
    if (remote_refused(v.sel)) { pw_clear(); return; }
    mode_read();
    if (v.mode == LV_NONE) { open_up("no password is set"); return; }
    if (v.mode == LV_NEW1) {
        if (pw_n < LA_PW_MIN) { v.state = pw_n ? LS_SHORT : LS_IDLE; pw_clear(); return; }
        memcpy(new1, pw, sizeof new1);
        new1_n = pw_n;
        pw_clear();
        step = 2;
        v.state = LS_IDLE;
        mode_read();
        return;
    }
    if (v.mode == LV_NEW2) {
        int same = pw_n == new1_n && la_equal((const uint8_t *)pw, (const uint8_t *)new1, (size_t)pw_n);
        if (!same) { pw_clear(); new_clear(); step = 1; v.state = LS_DIFFER; mode_read(); return; }
        kdf_start(KDF_SET, pw, pw_n);
        pw_clear();
        new_clear();
        v.state = LS_SAVING;
        return;
    }
    if (v.mode != LV_PASS || !pw_n) return;
    int uid = ac[v.sel].uid, t = la_tries(uid);
    if (t > tries) tries = t;
    tries++;
    int rc = la_tries_put(uid, tries);            /* counted before it is checked: pulling the plug does not help */
    if (rc) klog(KLOG_WARN, "lock: the count of wrong tries cannot be kept: %s", kstrerror(rc));
    kdf_start(KDF_CHECK, pw, pw_n);
    pw_clear();
    v.state = LS_CHECKING;
}

static void kdf_end(void)
{
    if (kdf_state != 2) return;
    kdf_state = 0;
    changed();
    if (!sel_ok()) return;
    if (kdf_mode == KDF_SET) {
        if (kdf_rc) {
            klog(KLOG_ERR, "lock: the new password of account %d could not be kept: %s", v.sel + 1, kstrerror(kdf_rc));
            v.state = LS_FAILED;
            step = 1;
            wrong_t = clock_ms();
            mode_read();
            return;
        }
        klog(KLOG_NOTICE, "lock: new password for account %d", v.sel + 1);
        accts_read();
        open_up("a new password");
        return;
    }
    if (kdf_rc == 1) {
        tries = 0;
        la_tries_put(ac[v.sel].uid, 0);
        if (ac[v.sel].pw == AP_RENEW) {           /* the right one; now a new one, twice */
            step = 1;
            v.state = LS_RENEW;
            mode_read();
            return;
        }
        open_up("the right password");
        return;
    }
    if (kdf_rc < 0) klog(KLOG_ERR, "lock: the password could not be checked: %s", kstrerror(kdf_rc));
    else klog(KLOG_NOTICE, "lock: wrong password");
    v.state = LS_WRONG;
    wrong_t = clock_ms();
    wait_begin();
}

/* ------------------------------------------------------------------ keys and the pointer */
static void power(int p)
{
    klog(KLOG_NOTICE, "lock: %s", p == LP_RESTART ? "restart" : "shut down");
    dv_syscall(169, 0xfee1dead, 672274793, p == LP_RESTART ? 0x01234567 : 0x4321FEDC, 0, 0, 0);
}

static void larger(void)
{
    v.scale = v.scale > 100 ? 100 : (conf.scale > 100 ? conf.scale : 150);
    klog(KLOG_INFO, "lock: the sign-in screen at %d%%", v.scale);
}

static void press(int p)
{
    if (p == LP_LARGER) { larger(); changed(); return; }
    if (p == LP_BACK) { if (v.back) pick(-1); return; }
    if (p >= LP_ACCT) { v.focus = p; submit(); return; }
    if (!p || p == LP_FIELD || p == LP_GO) { submit(); return; }
    if (p != LP_RESTART && p != LP_OFF) return;
    changed();
    view_accounts();
    if ((v.busy || v.others) && v.armed != p) {   /* twice: programs are open, or another account is signed in */
        v.armed = p;
        arm_t = clock_ms();
        if (v.others) klog(KLOG_NOTICE, "lock: %d other account%s signed in: asked first", v.others, v.others > 1 ? "s are" : " is");
        return;
    }
    v.armed = 0;
    power(p);
}

static void focus_move(int d)
{
    if (v.mode == LV_PICK) {
        int i = v.focus >= LP_ACCT ? v.focus - LP_ACCT : 0;
        i = (i + d + nac) % nac;
        v.focus = LP_ACCT + i;
        v.armed = 0;
        return;
    }
    for (int i = 0; i < LP_ACCT; i++) {
        v.focus += d;
        if (v.focus >= LP_ACCT) v.focus = LP_FIELD;
        if (v.focus < LP_FIELD) v.focus = LP_ACCT - 1;
        int typed = v.mode == LV_PASS || v.mode == LV_NEW1 || v.mode == LV_NEW2;
        if (v.focus == LP_FIELD && !typed) continue;
        if (v.focus == LP_GO && v.mode == LV_DAMAGED) continue;
        if (v.focus == LP_BACK && !v.back) continue;
        break;
    }
    v.armed = 0;
}

static void lock_key(const struct input_key *k)
{
    int caps = (k->mods & MOD_CAPS) != 0;
    if (caps != v.caps) { v.caps = caps; changed(); }
    if (!k->down) return;
    if (v.idle) { v.idle = 0; changed(); return; }    /* a key takes the web page away, and does nothing else */
    if (v.state == LS_WAIT && clock_ms() >= wait_end) { v.state = LS_IDLE; v.wait_s = 0; changed(); }     /* before the tick sees it */
    int typing = (v.mode == LV_PASS || v.mode == LV_NEW1 || v.mode == LV_NEW2) &&
                 v.state != LS_WAIT && v.state != LS_CHECKING && v.state != LS_SAVING;
    switch (k->code) {
    case KEY_ENTER: case KEY_KPENTER: if (!k->repeat) press(v.focus); return;
    case KEY_TAB:                                 /* Alt+Tab is the desktop's: not a step to Restart */
        if (k->mods & (MOD_CTRL | MOD_LALT | MOD_GUI)) return;
        focus_move((k->mods & MOD_SHIFT) ? -1 : 1); changed(); return;
    case KEY_ESC:
        if (v.mode != LV_PICK && v.back && !pw_n) { pick(-1); return; }
        pw_clear(); v.armed = 0; v.focus = 0; mode_read(); changed(); return;
    case KEY_LEFT: case KEY_UP:
        if (v.mode == LV_PICK || v.focus > LP_GO) { focus_move(-1); changed(); }
        return;
    case KEY_RIGHT: case KEY_DOWN:
        if (v.mode == LV_PICK || v.focus >= LP_GO) { focus_move(1); changed(); }
        return;
    case KEY_BACKSPACE:
        if (!typing || !pw_n) return;
        if (k->mods & MOD_CTRL) pw_clear();
        else { pw[--pw_n] = 0; v.dots = pw_n; }
        pw_t = clock_ms();
        changed();
        return;
    }
    if (k->ch < 32 || k->ch > 126 || (k->mods & (MOD_CTRL | MOD_LALT | MOD_GUI))) return;
    if ((v.focus >= LP_GO || v.mode == LV_PICK) && k->ch == ' ' && !pw_n) { if (!k->repeat) press(v.focus); return; }
    if (!typing) return;
    if (pw_n < LA_PW_MAX) pw[pw_n++] = (char)k->ch;
    v.focus = LP_FIELD;                           /* typing always goes to the field */
    if (v.state != LS_RENEW || pw_n > 1) v.state = LS_IDLE;
    v.dots = pw_n;
    pw_t = clock_ms();
    changed();
}

static void lock_input_one(const struct input_event *ev);
void lock_input(const struct input_event *ev)
{
    lock_input_one(ev);
}

static void lock_input_one(const struct input_event *ev)
{
    input_t = clock_ms();
    if (ev->type == INPUT_KEY) { lock_key(&ev->key); return; }
    if (ev->type != INPUT_MOUSE) return;
    int x = ev->mouse.x, y = ev->mouse.y, h = 0;
    wm_pointer_warp(x, y);
    if (v.idle) {
        if (ev->mouse.changed & ev->mouse.buttons) { v.idle = 0; changed(); }
        return;
    }
    for (int i = 1; i < LP_N; i++)
        if (place[i].w > 0 && x >= place[i].x && y >= place[i].y && x < place[i].x + place[i].w && y < place[i].y + place[i].h) h = i;
    if (h != v.hover) { v.hover = h; changed(); }
    if ((ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT) && h) {
        v.focus = h;
        changed();
        if (h != LP_FIELD) press(h);
    }
}

void lock_keys(void)
{
    struct input_event ev[32];
    int f = dv_open(DVLOCK_DEV, DV_O_CLOEXEC, 0);
    if (f < 0) return;
    for (;;) {
        long n = dv_read(f, ev, sizeof ev);
        if (n <= 0) break;
        for (int i = 0; i < (int)(n / (long)sizeof ev[0]); i++) {
            if (ev[i].type != INPUT_KEY) continue;
            comp_input_key_mods(ev[i].key.mods);
            if (lock_is_on) lock_input(&ev[i]);
        }
        comp_active();                            /* the kernel did not see them: the screen does not dim meanwhile */
    }
    la_wipe(ev, sizeof ev);
    dv_close(f);
}

/* ------------------------------------------------------------------ on */
/* signin: the sign-in screen (the accounts to choose); else the lock of the account on the screen */
static void turn_on(const char *why, int signin)
{
    if (L) { struct ui_layer *l = L; L = 0; wm_layer_free(l); child_drop(); }       /* a fade that still ran */
    lock_is_on = 1;
    lock_t = seat_t = input_t = clock_ms();
    seat_say("lock");
    la_mark(LA_LOCKED, 1);
    klog(KLOG_NOTICE, "lock: on (%s)", why);
    pw_clear();
    new_clear();
    accts_read();
    uint32_t seq = v.seq, gen = v.gen;
    int scale = v.scale;
    memset(&v, 0, sizeof v);
    v.seq = seq;
    v.gen = gen;
    v.scale = scale ? scale : conf.scale;
    v.first = signin || cur < 0;
    v.caps = (input_mods() & MOD_CAPS) != 0;
    v.busy = wm_lock_busy();
    plain = 0;
    ends = 0;
    ends_t = 0;
    wm_lock(1);
    view_accounts();
    int pre = v.first ? la_conf_pick(&conf, ac, nac) : -1;    /* login.default (else login.auto): chosen already */
    if (pre >= 0 && pre == cur && !strcmp(why, "switch account")) pre = -1;   /* Switch is for another account */
    int t = pre >= 0 ? pre : v.first ? (nac > 1 ? -1 : 0) : cur;
    if (t >= 0 && nac > 1 && no_pw(t)) {          /* no password: the tiles, its own marked; one click signs in */
        pick(-1);
        v.focus = LP_ACCT + t;
        changed();
    } else pick(t);
    if (!plain_px) plain_px = kmalloc((size_t)W * (size_t)H * 4);
    if (plain_px) layer_set(plain_px);
    plain_draw(0);
    wm_damage_all();
    if (pid <= 0) child_start();
    wm_cursor_update();
}

int lock_wanted(void)
{
    if (!nac) accts_read();
    return has_pw(cur) || (multi() && (conf.at_start || conf.autoname[0]));
}

void lock_now(const char *why)
{
    if (lock_is_on || !lock_wanted()) return;
    la_conf_load(&conf);
    turn_on(why, 0);
    if (suspended_on) back_t = clock_ms();
}

/* Sign out: the session of the account on the screen ends (dv-session ends its programs, its windows close) */
static void sign_out(void)
{
    if (lock_is_on || cur < 0) return;
    la_conf_load(&conf);
    int uid = ac[cur].uid;
    klog(KLOG_NOTICE, "lock: signed out, account %d", cur + 1);
    look_keep(&ac[cur]);
    ins_drop(uid);
    acct_signed_out();
    csess_end(uid);
    cur = -1;
    turn_on("signed out", 1);
}

/* Switch account: with several sessions at once the session stays behind the sign-in screen; else it is a sign-out
 * (dv-session keeps the account's windows in its record and brings them back at its next sign-in) */
static void switch_account(void)
{
    if (lock_is_on) return;
    la_conf_load(&conf);
    accts_read();
    if (!multi()) { sign_out(); return; }
    if (cur >= 0) look_keep(&ac[cur]);
    turn_on("switch account", 1);
}

/* the kernel's own count: while the rescue screen has the display we see no input */
static uint64_t idle_ms(void)
{
    char b[64];
    int f = dv_open("/dev/dvpower", DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
    long n = f < 0 ? f : dv_read(f, b, sizeof b - 1);
    if (f >= 0) dv_close(f);
    if (n <= 5 || strncmp(b, "idle ", 5)) return 0;
    b[n] = 0;
    return (uint64_t)kstrtol(b + 5, 0, 10);
}

void lock_activity(void) { active_t = clock_ms(); }

/* ------------------------------------------------------------------ the socket: "lock", "outputs", "reload", "signout", "switch", "blank", "unblank",
 * "shot" ["screen" | "window"]: not from a program inside the fence (fence.h: it may connect to every socket of ours), nor from
 * one that is gone before it is read (it may be such a one: linux.ko cannot tell) */
static void sock_open(void)
{
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, LA_SOCK, sizeof a.path);
    vfs_mkdir_p("/run", 0755);
    dv_unlink(LA_SOCK);
    sock = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (sock < 0) return;
    long r = dv_syscall(49, sock, (long)&a, sizeof a, 0, 0, 0);       /* bind */
    if (!r) r = dv_syscall(50, sock, 4, 0, 0, 0, 0);                 /* listen */
    if (r) { klog(KLOG_WARN, "lock: %s: %s", LA_SOCK, kstrerror((int)r)); dv_close(sock); sock = -1; }
}

static void sock_read(void)
{
    static int cl = -1;                           /* one at a time, half a second at most */
    static uint64_t cl_t;
    char b[16];
    if (sock < 0) return;
    if (cl < 0) {
        cl = (int)dv_syscall(288, sock, 0, 0, DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0, 0);      /* accept4 */
        if (cl < 0) return;
        cl_t = clock_ms();
    }
    long n = dv_read(cl, b, sizeof b - 1);
    if (n == -11 && clock_ms() - cl_t < 500) return;
    struct { int pid, uid, gid; } cr = { 0, 0, 0 };
    uint32_t crl = sizeof cr;
    long f = 0;                                   /* 1: fenced or gone; asked before the close: our senders wait for it (la_ask) */
    if (n > 0) {
        dv_syscall(55, cl, 1, 17, (long)&cr, (long)&crl, 0);      /* SO_PEERCRED: who asked */
        f = dv_fence(DVF_ASK, cr.pid);
        if (f == -ENOSYS) f = 0;                  /* a linux.ko without the fence: nobody is fenced */
    }
    dv_close(cl);
    cl = -1;
    if (n <= 0) return;
    b[n] = 0;
    /* A fenced app (Discord, Chrome, with Wayland) may connect here.  It never locks, signs out, switches or takes a shot,
     * nor does a sender that is gone (it may have been such an app); the harmless words are refused only while it lives fenced */
    int strong = !strncmp(b, "lock", 4) || !strncmp(b, "signout", 7) || !strncmp(b, "switch", 6) || !strncmp(b, "shot", 4);
    if (f && (strong || !dv_kill(cr.pid, 0))) {
        static uint64_t said;
        if (clock_ms() - said > 10000) { said = clock_ms(); klog(KLOG_WARN, "lock: a word from pid %d refused: it is fenced or gone", cr.pid); }
        return;
    }
    if (!strncmp(b, "unblank", 7)) wm_blank(0, "asked");
    else if (!strncmp(b, "blank", 5)) wm_blank(1, "asked");
    else if (!strncmp(b, "outputs", 7)) comp_outputs_reload("asked (Settings > Displays)");   /* multimon: outputs.conf is new */
    else if (!strncmp(b, "shot", 4))                                                           /* screenshots (comp_shot.c) */
        comp_shot_take(!strncmp(b + 4, " window", 7) ? SHOT_WINDOW : !strncmp(b + 4, " screen", 7) ? SHOT_SCREEN : SHOT_DESKTOP);
    else if (!strncmp(b, "lock", 4)) lock_now("asked");
    else if (!strncmp(b, "signout", 7)) sign_out();
    else if (!strncmp(b, "switch", 6)) switch_account();
    else if (!strncmp(b, "reload", 6)) {
        la_conf_load(&conf);
        if (!lock_is_on) accts_read();            /* behind the lock nobody changes the accounts */
        if (!lock_is_on && cur >= 0) acct_scale_put(ac[cur].scale);
        acct_etc_sync();
    }
}

/* ------------------------------------------------------------------ the loop */
int lock_poll_fds(struct dv_pollfd *p, int max)
{
    int n = 0;
    if (sock >= 0 && n < max) { p[n].fd = sock; p[n].events = DV_POLLIN; p[n].revents = 0; n++; }
    if (fd >= 0 && n < max) { p[n].fd = fd; p[n].events = DV_POLLIN; p[n].revents = 0; n++; }
    return n;
}

int lock_wait_ms(void) { return !lock_is_on ? 1000 : kdf_state ? 10 : (fd < 0 && !plain) || !ready ? 50 : 250; }

void lock_suspend(int on)
{
    suspended_on = on;
    kernel_hello = 1;
    look_push();
    if (on && lock_is_on) back_t = clock_ms() + (clock_ms() - lock_t < 2000 ? 1500 : 0);
    if (!on && lock_is_on) wm_lock_damage(0, 0, W, H);
}

/* the kernel had a compositor before this one (a crash, an update): it wants a frame now.  Without one it takes the
 * desktop for stuck, and Recovery comes (kdisp.c comp_watch); only the start of the computer may wait for the picture. */
void lock_restarted(void) { first_pic = 0; }

int lock_drawn(void) { return !lock_is_on || ready || plain; }

int lock_ready(void) { return !lock_is_on || !first_pic || ready || plain || clock_ms() - start_t > 2500; }

/* the lock after so long unused: the account's own (desktop.conf lock_after_min, 0 never; docs/accounts.md), else the
 * computer's login.conf */
static int lock_minutes(void)
{
    if (cur >= 0 && cur < nac) {
        struct sd_conf c;
        if (!sd_load_home(ac[cur].home, &c) && c.lock_min >= 0) return c.lock_min;
    }
    return conf.lock_min;
}

void lock_tick(void)
{
    static uint64_t conf_t;
    uint64_t now = clock_ms();
    sock_read();
    child_read();
    child_tick(now);
    kdf_end();
    csess_tick();
    now = clock_ms();
    if (lock_is_on) {
        if (since(now, seat_t) >= 1000) { seat_t = now; seat_say("lock"); }
        if (suspended_on && now >= back_t) {
            /* the rescue screen came before our first frame: the kernel waits for one, then takes the screen away itself;
             * after that the key does it (before, it would only pin the rescue screen) */
            static int n;
            back_t = now + 1000;
            if (n++ & 1) seat_say("back");
            else vga_present_rect(0, 0, W, H);
        }
        if (v.state == LS_WAIT) {
            int s = now >= wait_end ? 0 : (int)((wait_end - now + 999) / 1000);
            if (s != v.wait_s) { v.wait_s = s; changed(); }
            if (!s) v.state = LS_IDLE;
        }
        if ((v.state == LS_WRONG || v.state == LS_SHORT || v.state == LS_DIFFER || v.state == LS_FAILED) && since(now, wrong_t) > 6000 && wrong_t) {
            v.state = LS_IDLE; changed();
        }
        if (v.armed && since(now, arm_t) > 5000) { v.armed = 0; changed(); }
        if (pw_n && since(now, pw_t) > 60000) { pw_clear(); changed(); }
        if (!v.idle && conf.idle_url[0] && v.first && !pw_n && !new1_n && !kdf_state && since(now, input_t) > IDLE_MS) {
            v.idle = 1;
            changed();
        }
        view_send();
    } else {
        int lm = now - conf_t > 2000 ? lock_minutes() : 0;
        if (lm) {
            conf_t = now;
            uint64_t ms = (uint64_t)lm * 60000;
            if (has_pw(cur) && since(now, active_t) > ms && (!suspended_on || idle_ms() > ms)) lock_now("nobody was here");
        }
    }
}

/* multimon: the canvas has a new size (comp_outputs_reload, e.g. the monitors' add-on came after us at a start): the lock's
 * picture is the canvas's size, so dv-login starts again with the new one (child_tick) and the plain field shows meanwhile */
void lock_relayout(void)
{
    if (W == vga_w && H == vga_h) return;
    int on = lock_is_on;
    if (on) child_drop();                         /* unmaps its picture at the old size */
    if (L) { wm_layer_free(L); L = 0; }
    if (plain_px) { kmfree(plain_px); plain_px = 0; }
    W = vga_w;
    H = vga_h;
    if (on) {
        plain_px = kmalloc((size_t)W * (size_t)H * 4);
        if (plain_px) layer_set(plain_px);
        plain_draw(plain);
        ends_t = 0;
        klog(KLOG_INFO, "lock: the screens changed: the sign-in picture again at %dx%d", W, H);
    }
    wm_damage_all();
}

void lock_start(void)
{
    struct vfs_stat st;
    W = vga_w;
    H = vga_h;
    active_t = clock_ms();
    la_conf_load(&conf);
    accts_read();
    ins_read();
    if (acct_etc_sync()) klog(KLOG_WARN, "lock: /etc/passwd could not name the accounts");
    v.scale = conf.scale;
    int was = seat_state(), marked = vfs_lstat(LA_LOCKED, &st) != -ENOENT;
    int boot = vfs_lstat("/tmp/.dv-shell-autostart", &st) != 0;      /* the kernel's mark of a desktop of this start */
    struct acct now;
    int on_screen = !acct_current(&now) ? acct_find_uid(ac, nac, now.uid) : -1;
    sock_open();
    if (!boot) {
        /* a compositor that starts again: the account that was on the screen is on it again, unless it was locked */
        if (on_screen >= 0 && !marked && was != DVLOCK_LOCKED) {
            cur = on_screen;
            csess_show(ac[cur].uid);
            seat_say("open");
            klog(KLOG_INFO, "lock: the desktop was open, account %d", cur + 1);
            return;
        }
        if (on_screen >= 0) cur = on_screen;
        if (marked || was == DVLOCK_LOCKED || (la_conf_auto(&conf, ac, nac) < 0 && on_screen < 0)) {
            first_pic = 1;
            memset(vga_backbuf_rw(), 0, (size_t)vga_w * (size_t)vga_h * 4);
            turn_on("it was locked", cur < 0);
            return;
        }
    } else {
        if (marked) la_mark(LA_LOCKED, 0);
        /* a new start of the computer: nobody is signed in.  /run is on the drive of an installed system, so the
         * last start's account and sessions are still there; dv-session must not see them as signed in */
        acct_signed_out();
        nins = 0;
        ins_write();
    }
    int au = kcmdline_int("login.skip", 0) == 1 ? 0 : la_conf_auto(&conf, ac, nac);
    if (au >= 0) {
        /* login.auto=, or as every DeviOS before: account 1 signs in by itself (the test laptop, the test PC,
         * the second test PC).  No password here: a first password is asked when the sign-in screen first
         * shows for it */
        cur = -1;
        v.sel = au;
        seat_say("lock");                         /* it is ours to open, whoever locked before */
        nins = 0;
        open_up(conf.autoname[0] ? "signs in by itself, login.auto" : "signs in by itself");
        return;
    }
    first_boot = 1;
    la_mark(LA_WAIT, 1);
    nins = 0;
    ins_write();
    acct_signed_out();
    first_pic = 1;                                /* nothing is on the screen yet: the sign-in picture is the first */
    memset(vga_backbuf_rw(), 0, (size_t)vga_w * (size_t)vga_h * 4);        /* ... and no old frame of the desktop */
    turn_on("the sign-in screen", 1);
}
