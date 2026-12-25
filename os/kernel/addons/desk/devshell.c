/* devshell.c -- /dev/shell and
 * shell=userspace.  The protocol and the fallback are in devshell.h.
 *
 * The client is the dv-shell process (one at a time).  Its requests are
 * parsed in its write(); the ones that act on the desktop (launch, focus,
 * menus, power ...) are queued and run from devshell_tick on the desktop's
 * task, like a click on the kernel taskbar would.  Layer requests run at
 * once (as /dev/dvsession's window requests do).  Events queue per client
 * (1 MiB) and read() hands out whole records.
 *
 * the window half (layers, title bars, the pointer and key
 * routing, Alt+Tab) is dv-compositor's now (user/comp/comp_shell.c).  The
 * kernel still allocates the shell's layer pixels (devwm.c buffers: the
 * shell maps them here at id << 24, the compositor through /dev/wm) and
 * relays the window requests to the compositor and its events back
 * (devwm.h), so dv-shell itself did not change.  The window list (SHE_WINS)
 * is built here from devwm.c's mirror of the compositor's windows, with the
 * kernel's app indices.
 *
 * Markers: "shell: starting dv-shell", "shell: hello pid N", "shell: desktop
 * up WxH pid N", "shell: no shell: <why>" (the rescue display shows it),
 * "shell: dv-shell pid N gone (<why>)". */
#include "ui_priv.h"
#include "devshell.h"
#include "input.h"
#include "net.h"
#include "netpanel.h"
#include "sound.h"
#include "clock_strftime.h"    /* clock_strftime comes with this file */
#include "vga.h"             /* backlight_get/set */
#include "update_progress.h"
#include "session.h"
#include "r3apps.h"
#include "proc.h"
#include "uproc.h"
#include "vfs.h"
#include "devwm.h"
#include "kdisp.h"
#include "desk_int.h"

#define SH_APP_ID  "dvshell"
#define SH_EVQ        (1024 * 1024)
#define SH_PAY_MAX    8192
#define NLAYER     32
#define SH_NACT       32
#define SH_UP_WAIT_MS 20000
#define BACK_MS    8000

void devfb_init(void);
void devin_init(void);
void power_request(int reboot);

struct shc {
    int pid;
    int hello;
    struct waitq q;
    uint8_t *ev;
    uint32_t evn;
    int dropped;
    uint8_t hdr[8];
    uint32_t hn, op, len, got;
    uint8_t pay[SH_PAY_MAX];
};

struct shl { int used; uint32_t id; int buf; uint8_t rec[44]; };   /* rec: its LAYER request, kept up to date by LSET */

static int fell_back, ready, booted, booted_ready;
static uint64_t boot_t, sh_gone_t;
static uint64_t sh_again_t, sh_starts_t;   /* it ended by itself: started again then; sh_starts since sh_starts_t */
static int sh_starts;
static struct shc *sh_cur;                /* the shell's connection (after HELLO) */
static int cur_pid;
static struct shl lys[NLAYER];
static uint32_t proto;                 /* the shell's HELLO version (2: the window policy is its) */
static uint8_t wins_last[4 + 32 * SH_WIN_REC];
static uint32_t wins_last_n = ~0u;
static uint8_t sh_wins_b[4 + 32 * SH_WIN_REC], sh_wins_t[4 + 32 * SH_WIN_REC];    /* built in send_windows, in devshell_tick */
static uint8_t sh_note_b[64 + 256 + 4];                                          /* devshell_notify's */
/* the title bars the shell draws: one buffer per compositor window slot (SH_DECO_MAP + slot) */
static int deco_buf[32];
static uint8_t last_btns[4 + 48 * 24];
static uint32_t last_btns_n;
static int win_dirty = 1, need_all;
static uint64_t tray_t, app_hash, theme_hash;
static struct sh_tray last_tray;

struct btn { uint32_t kind, key; int x, y, w, h; };
static struct btn btns[48];
static int nbtns;

/* desktop actions, run on the desktop's task */
struct sh_act { uint32_t op; uint32_t len; uint8_t *p; };
static struct sh_act sh_acts[SH_NACT];
static int sh_nacts;

int  taskbar_widget_info(int i, const char **app, const char **icon, const char **label);
int  taskbar_update_badge(void);

/* 1 while the shell runs and is up; Recovery takes over: the shell ends and stays away */
int devshell_up(void) { return ready && sh_cur; }
void devshell_stop(void) { booted = 0; session_kill(SH_APP_ID); }

int devshell_on(void) { return 1; }       /* the kernel shell is gone */

/* ------------------------------------------------------------------ events */
static void sh_ev_put(uint32_t op, const void *p, uint32_t len)
{
    struct shc *c = sh_cur;
    if (!c || !c->ev) return;
    if (c->evn + 8 + len > SH_EVQ) {
        if (!c->dropped++) klog(KLOG_WARN, "shell: dv-shell pid %d is not reading its events: dropping", c->pid);
        return;
    }
    wr32(c->ev + c->evn, op);
    wr32(c->ev + c->evn + 4, len);
    if (len) memcpy(c->ev + c->evn + 8, p, len);
    c->evn += 8 + len;
    waitq_wake_all(&c->q);
}

/* an event the compositor has for the shell (WMQ_SHEV) */
void devshell_event(uint32_t op, const void *p, uint32_t len)
{
    if (sh_cur && sh_cur->hello && ready + 1) sh_ev_put(op, p, len);
}

static void send_screen(void)
{
    uint8_t b[16];
    wr32(b, (uint32_t)wm_screen_w());
    wr32(b + 4, (uint32_t)vga_h);
    wr32(b + 8, (uint32_t)vga_h - UI_TB_H);
    wr32(b + 12, UI_TB_H);
    sh_ev_put(SHE_SCREEN, b, sizeof b);
}

static uint64_t theme_sum(void)
{
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = (const uint8_t *)&ui_cur_theme;
    for (size_t i = 0; i < sizeof ui_cur_theme; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static void send_theme(void)
{
    theme_hash = theme_sum();
    sh_ev_put(SHE_THEME, &ui_cur_theme, sizeof ui_cur_theme);
}

static uint32_t app_flags(const struct ui_app_rec *a)
{
    return (ui_app_listed(a) ? SH_APP_LISTED : 0) | (a->pinned ? SH_APP_PINNED : 0) |
           (a->start_pinned ? SH_APP_SPINNED : 0) | (a->manifest ? SH_APP_MANIFEST : 0) |
           (a->manifest && a->builtin.launch ? SH_APP_BUILTIN : 0);
}

static uint64_t apps_sum(void)
{
    uint64_t h = 1469598103934665603ull;
    int n = ui_app_count();
    h = (h ^ (uint64_t)n) * 1099511628211ull;
    for (int i = 0; i < n; i++) {
        const struct ui_app_rec *a = ui_app_get(i);
        uint64_t v = app_flags(a) ^ (uint64_t)(uintptr_t)a->app.name ^ (uint64_t)(uintptr_t)a->icon48.px << 8 ^
                     (uint64_t)(uintptr_t)a->icon24.px << 16 ^ (uint64_t)(uint32_t)a->app.icon << 40;
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}

/* the core decodes no pictures, so an app record carries no
 * icon pixels (the 48/24 sizes stay 0): a manifest's theme icon goes by name
 * (64 bytes after the header), which dv-shell looks up and draws itself; a
 * built-in icon is its UI_ICON_* number as before */
static void send_apps(void)
{
    app_hash = apps_sum();
    int n = ui_app_count();
    for (int i = 0; i < n; i++) {
        const struct ui_app_rec *a = ui_app_get(i);
        uint32_t len = 16 + 48 + 64 + 32 + 16 + 64;
        uint8_t *b = kzalloc(len);
        if (!b) return;
        wr32(b, (uint32_t)i);
        wr32(b + 4, (uint32_t)n);
        wr32(b + 8, app_flags(a));
        wr32(b + 12, (uint32_t)a->app.icon);
        strlcpy((char *)b + 16, a->app.id ? a->app.id : "", 48);
        strlcpy((char *)b + 64, a->app.name ? a->app.name : "", 64);
        strlcpy((char *)b + 128, a->app.category ? a->app.category : "", 32);
        strlcpy((char *)b + 176, ui_app_icon_name(i), 64);    /* 160..175: no pixels (sizes 0) */
        sh_ev_put(SHE_APP, b, len);
        kmfree(b);
    }
}

/* the window list (version 1: 84-byte entries; 2: SH_WIN_REC); 1 if it changed since the last one sent */
static int wins_build(uint8_t *b, uint32_t *len)
{
    uint32_t n = 0, rec = proto >= 2 ? SH_WIN_REC : 84;
    struct ui_window *f = wm_focused();
    for (int i = 0; n < 32; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        uint8_t *e = b + 4 + n * rec;
        memset(e, 0, rec);
        wr32(e, (uint32_t)(uintptr_t)wm_handle(w));
        wr32(e + 4, (uint32_t)w->app_tag);
        wr32(e + 8, w->flags);
        wr32(e + 12, (uint32_t)w->icon);
        wr32(e + 16, (w->minimized ? SH_WIN_MIN : 0) | (w == f ? SH_WIN_FOCUSED : 0) |
                     (w->ghost && w->ghost != WM_GHOST_PLACEHOLDER ? SH_WIN_GHOST : 0) |
                     (w->maximized ? SH_WIN_MAX : 0) | (devwm_hidden(w) && !w->minimized ? SH_WIN_HIDDEN : 0) |
                     (w->modal_count ? SH_WIN_MODAL : 0));
        strlcpy((char *)e + 20, w->title, 64);
        if (rec == SH_WIN_REC) {
            wr32(e + 84, (uint32_t)w->x);
            wr32(e + 88, (uint32_t)w->y);
            wr32(e + 92, (uint32_t)w->cw);
            wr32(e + 96, (uint32_t)w->ch);
            wr32(e + 100, (uint32_t)wm_content_top(w));
            wr32(e + 104, (uint32_t)wm_z_index(w));
            wr32(e + 108, (uint32_t)w->mb_h);
            wr32(e + 112, (uint32_t)(uintptr_t)w->owner);
            wr32(e + 116, (uint32_t)devwm_deco_rev(w));
            wr32(e + 120, (uint32_t)w->min_w);
            wr32(e + 124, (uint32_t)w->min_h);
        }
        n++;
    }
    wr32(b, n);
    *len = 4 + n * rec;
    int changed = *len != wins_last_n || memcmp(b, wins_last, *len);
    if (changed) { memcpy(wins_last, b, *len); wins_last_n = *len; }
    return changed;
}

static void send_windows(void)
{
    uint8_t *b = sh_wins_b;
    uint32_t len;
    wins_build(b, &len);
    sh_ev_put(SHE_WINS, b, len);
    /* the addon widgets (they change through the same taskbar_update) */
    uint8_t wb[4 + 8 * 112];
    uint32_t k = 0;
    for (int i = 0; k < 8; i++) {
        const char *app, *icon, *label;
        if (!taskbar_widget_info(i, &app, &icon, &label)) break;
        uint8_t *e = wb + 4 + k * 112;
        memset(e, 0, 112);
        strlcpy((char *)e, app, 48);
        strlcpy((char *)e + 48, icon, 16);
        strlcpy((char *)e + 64, label, 48);
        k++;
    }
    wr32(wb, k);
    sh_ev_put(SHE_WIDGETS, wb, 4 + k * 112);
}

static void tray_now(struct sh_tray *t)
{
    memset(t, 0, sizeof *t);
    struct net_ifinfo ni;
    for (int i = 0; i < 4; i++) {
        if (net_if_info(i, &ni)) break;
        int s = ni.link_up ? 2 : 1;
        if (s > t->net) t->net = s;
        if (i == 0) t->wired_up = ni.link_up && ni.name[0] != 'w';
    }
    t->wifi = netpanel_wifi_signal();
    t->sound_ready = sound_ready();
    t->muted = sound_muted();
    t->upd_badge = taskbar_update_badge();
    t->upd_toast_h = 0;          /* the kernel has no update toast any more */
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    clock_fmt_time(t->clock, sizeof t->clock, &tm, 0);
    clock_strftime(t->date, sizeof t->date, "%A, %e %B %Y", &tm);
}

static void send_tray(int force)
{
    struct sh_tray t;
    tray_now(&t);
    if (!force && !memcmp(&t, &last_tray, sizeof t)) return;
    last_tray = t;
    sh_ev_put(SHE_TRAY, &t, sizeof t);
}

/* ------------------------------------------------------------------ levels
 * The quick-settings popup's volume and brightness (protocol 3).  These are
 * the only calls into the mixer and the backlight: sound_volume/
 * sound_set_volume/sound_muted/sound_set_mute/sound_ready (sound.c keeps the
 * live volume and mute, whoever sets them: this, `mixer`,
 * dv-sound loading sound.conf; dv-sound saves them; send_levels polls, so
 * every change fires LEVELS) and backlight_get/backlight_set (vga.c, the amdgpu
 * module's gpu_backlight_*: the same pair Settings' Brightness slider calls). */
static int32_t last_lv[4] = { -2, -2, -2, -2 };
static volatile int vk_step, vk_mute;   /* volume keys, applied in devshell_tick (the filter may run in an IRQ) */

static void send_levels(int force)
{
    if (proto < 3) return;
    int32_t v[4] = { sound_volume(), sound_muted(), sound_ready(), backlight_get() };
    if (!force && !memcmp(v, last_lv, sizeof v)) return;
    memcpy(last_lv, v, sizeof v);
    sh_ev_put(SHE_LEVELS, v, sizeof v);
}

/* KEY_VOLUMEUP/DOWN/MUTE (ps2.c's E0 30/2E/20, the test laptop's Fn keys): 5% a press */
static int vol_keys(const struct input_event *ev, void *arg)
{
    (void)arg;
    if (ev->type != INPUT_KEY) return 0;
    int c = ev->key.code;
    if ((c != KEY_VOLUMEUP && c != KEY_VOLUMEDOWN && c != KEY_MUTE) || !sound_ready()) return 0;
    if (ev->key.down) { if (c == KEY_MUTE) { if (!ev->key.repeat) vk_mute = 1; } else vk_step += c == KEY_VOLUMEUP ? 5 : -5; }
    return 1;
}

static void vol_keys_run(void)
{
    int st = vk_step, m = vk_mute;
    if (!st && !m) return;
    vk_step -= st;
    vk_mute = 0;
    if (m) sound_set_mute(!sound_muted());
    if (st) { sound_set_volume(sound_volume() + st); if (st > 0 && sound_muted()) sound_set_mute(0); }
    klog(KLOG_INFO, "shell: volume key: %d%%%s", sound_volume(), sound_muted() ? " (muted)" : "");
}

/* ------------------------------------------------------------------ layers
 * The pixels are the kernel's (a devwm.c buffer: mmap here and in the
 * compositor); the layer itself is the compositor's. */
static struct shl *ly_of(uint32_t id) { return id && id < NLAYER && lys[id].used ? &lys[id] : 0; }

static void ly_free(struct shl *s)
{
    if (!s || !s->used) return;
    devwm_buf_free(s->buf);
    memset(s, 0, sizeof *s);
}

static void layers_free_all(void)
{
    for (int i = 1; i < NLAYER; i++) ly_free(&lys[i]);
}

static void rq_layer(const uint8_t *p, uint32_t len)
{
    if (len < 44) return;
    uint32_t id = rd32(p), kind = rd32(p + 4);
    int w = (int)rd32(p + 16), h = (int)rd32(p + 20);
    uint8_t r[16];
    wr32(r, id);
    memset(r + 4, 0, 12);
    if (!id || id >= NLAYER || w <= 0 || h <= 0 || w > 4096 || h > 4096 ||
        (kind != LK_TASKBAR && kind != LK_START && kind != LK_TIP && kind != LK_DESKTOP && kind != LK_MENU &&
         kind != LK_TOAST && kind != LK_ALTTAB)) {
        klog(KLOG_WARN, "shell: layer %u refused (kind %u %dx%d)", id, kind, w, h);
        sh_ev_put(SHE_LAYERED, r, sizeof r);
        return;
    }
    ly_free(&lys[id]);
    int buf = devwm_buf_new((uint64_t)w * (uint64_t)h * 4, 0);
    if (buf < 0) { klog(KLOG_WARN, "shell: layer %u: no memory for %dx%d", id, w, h); sh_ev_put(SHE_LAYERED, r, sizeof r); return; }
    struct shl *s = &lys[id];
    s->used = 1;
    s->id = id;
    s->buf = buf;
    memcpy(s->rec, p, 44);
    devwm_shell_req(SHQ_LAYER, p, 44, buf);
    wr32(r + 4, (uint32_t)w);
    wr32(r + 8, (uint32_t)h);
    wr32(r + 12, (uint32_t)w);
    sh_ev_put(SHE_LAYERED, r, sizeof r);
}

/* a title bar's buffer for the compositor's window slot (WMIO_BUF); bytes 0 frees it */
int devshell_deco_buf(int slot, uint64_t bytes)
{
    if (slot < 0 || slot >= 32) return -EINVAL;
    devwm_buf_free(deco_buf[slot]);
    deco_buf[slot] = 0;
    if (!bytes) return 0;
    int id = devwm_buf_new(bytes, 0);
    if (id > 0) deco_buf[slot] = id;
    return id;
}

/* a new compositor: dv-shell's state and layers again */
void devshell_relay_resend(void)
{
    if (!sh_cur || !sh_cur->hello) return;
    devwm_shell_state(1, proto);
    for (int i = 1; i < NLAYER; i++) if (lys[i].used) devwm_shell_req(SHQ_LAYER, lys[i].rec, 44, lys[i].buf);
    if (last_btns_n) devwm_shell_req(SHQ_BUTTONS, last_btns, last_btns_n, 0);
    if (ready) devwm_shell_state(2, proto);
}

/* ------------------------------------------------------------------ actions */
static void sh_act_run(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case SHQ_LAUNCH: {
        if (len < 308) break;
        char id[48], arg[256];
        cpy_str(id, sizeof id, p, 48);
        cpy_str(arg, sizeof arg, p + 48, 256);
        ui_app_launch(id, rd32(p + 304) ? arg : 0);
        break;
    }
    case SHQ_WIDGET: {
        char app[48];
        if (len < 48) break;
        cpy_str(app, sizeof app, p, 48);
        if (!dvsession_widget_click(app)) ui_app_launch(app, 0);
        break;
    }
    case SHQ_POWER: if (len >= 4) power_request(rd32(p) != 0); break;
    case SHQ_SETTINGS: {
        char pg[32];
        cpy_str(pg, sizeof pg, p, len < 32 ? len : 32);
        settings_launch(pg);
        break;
    }
    case SHQ_MUTE:
        if (!sound_ready()) { ui_notify("Sound", "No sound hardware was found.", UI_ICON_VOLUME); break; }
        sound_set_mute(!sound_muted());
        break;
    case SHQ_VOLUME:
        if (len < 4 || !sound_ready()) break;
        sound_set_volume((int)rd32(p));
        klog(KLOG_INFO, "shell: volume %d%%", sound_volume());
        break;
    case SHQ_BRIGHT: {
        int r = len >= 4 ? backlight_set((int)rd32(p)) : -EINVAL;
        klog(KLOG_INFO, "shell: brightness %d%% (%s)", len >= 4 ? (int)rd32(p) : -1, r ? kstrerror(r) : "set");
        break;
    }
    case SHQ_UPDATES: ui_app_launch("update", 0); break;
    case SHQ_DARK: {
        struct ui_theme t;
        if (len < 4) break;
        ui_theme_get(&t);
        t.dark = rd32(p) != 0;
        ui_theme_set(&t);
        break;
    }
    case SHQ_NOTIFY: {
        char t[64], b[160];
        if (len < 224) break;
        cpy_str(t, sizeof t, p, 64);
        cpy_str(b, sizeof b, p + 64, 160);
        ui_notify(t, b, UI_ICON_INFO);
        break;
    }
    }
}

static void sh_act_queue(uint32_t op, const uint8_t *p, uint32_t len)
{
    if (sh_nacts >= SH_NACT) { klog(KLOG_WARN, "shell: too many requests queued: dropped %u", op); return; }
    uint8_t *c = len ? kmalloc(len) : 0;
    if (len && !c) return;
    if (len) memcpy(c, p, len);
    sh_acts[sh_nacts].op = op;
    sh_acts[sh_nacts].len = len;
    sh_acts[sh_nacts].p = c;
    sh_nacts++;
}

/* the kernel's toolkit menus are the rescue display's own now */
int devshell_menu(int x, int y, const struct ui_menu_item *items, int n, const char *title, struct ui_window *win,
                  void (*cb)(void *, int, int), void *arg, int min_w, int above_y)
{
    (void)x; (void)y; (void)items; (void)n; (void)title; (void)win; (void)cb; (void)arg; (void)min_w; (void)above_y;
    return 0;
}

int devshell_notify(const char *title, const char *body, int icon)
{
    if (!sh_cur || !ready || proto < 2) return 0;
    uint8_t *b = sh_note_b;             /* no icon pixels: dv-shell draws UI_ICON_* itself */
    memset(b, 0, sizeof sh_note_b);
    strlcpy((char *)b, title ? title : "", 64);
    strlcpy((char *)b + 64, body ? body : "", 256);
    wr32(b + 320, (uint32_t)(icon > 0 ? icon : 0));
    sh_ev_put(SHE_NOTE, b, sizeof sh_note_b);
    return 1;
}

/* ------------------------------------------------------------------ the fallback */
int power_stopping(void);
static void fallback(const char *why)
{
    if (fell_back || power_stopping()) return;
    klog(KLOG_WARN, "shell: no shell: %s", why);
    fell_back = 1;
    kdisp_rescue(1, why);          /* the desktop's windows still run; the rescue screen says so */
}

/* ------------------------------------------------------------------ requests */
static void sh_rq_done(struct shc *c)
{
    const uint8_t *p = c->pay;
    uint32_t len = c->len < SH_PAY_MAX ? c->len : SH_PAY_MAX;
    if (c->op == SHQ_HELLO) {
        if (!devshell_on() || (sh_cur && sh_cur != c)) {
            klog(KLOG_WARN, "shell: hello from pid %d refused (%s)", c->pid, devshell_on() ? "a shell is connected" : "shell=kernel");
            return;
        }
        sh_cur = c;
        cur_pid = c->pid;
        c->hello = 1;
        proto = len >= 4 ? rd32(p) : 1;
        wins_last_n = ~0u;
        last_btns_n = 0;
        klog(KLOG_INFO, "shell: hello pid %d (protocol %u%s)", c->pid, proto, proto >= 2 ? ": the window policy is the shell's" : "");
        devwm_shell_state(1, proto);
        need_all = 1;
        send_screen();
        send_theme();
        send_apps();
        send_windows();
        send_tray(1);
        send_levels(1);
        win_dirty = 0;
        return;
    }
    if (c != sh_cur || !c->hello) return;
    switch (c->op) {
    case SHQ_LOG: {
        char t[256];
        cpy_str(t, sizeof t, p, len);
        klog(KLOG_INFO, "%s", t);
        break;
    }
    case SHQ_LAYER: rq_layer(p, len); break;
    case SHQ_LFREE:
        if (len >= 4 && ly_of(rd32(p))) { devwm_shell_req(c->op, p, len, 0); ly_free(ly_of(rd32(p))); }
        break;
    case SHQ_LSET: {
        struct shl *s = len >= 20 ? ly_of(rd32(p)) : 0;
        if (!s) break;
        memcpy(s->rec + 8, p + 4, 8);                  /* x, y */
        memcpy(s->rec + 36, p + 12, 4);                /* visible */
        if (len >= 28) memcpy(s->rec + 28, p + 20, 8); /* radius, shadow */
        devwm_shell_req(c->op, p, len, 0);
        break;
    }
    case SHQ_BUTTONS:
        last_btns_n = len < sizeof last_btns ? len : sizeof last_btns;
        memcpy(last_btns, p, last_btns_n);
        devwm_shell_req(c->op, p, len, 0);
        break;
    case SHQ_ANIM:                                     /* it fades and is then hidden or freed: a new compositor must not show it again */
        if (len >= 56 && rd32(p + 52) && ly_of(rd32(p))) wr32(ly_of(rd32(p))->rec + 36, 0);
        devwm_shell_req(c->op, p, len, 0);
        break;
    case SHQ_DAMAGE: case SHQ_ACTIVATE: case SHQ_STARTST: case SHQ_WALLPAPER: case SHQ_WOP:
    case SHQ_GRAB: case SHQ_DECO:                      /* the compositor's (comp_shell.c) */
        devwm_shell_req(c->op, p, len, 0);
        break;
    case SHQ_MENU: case SHQ_KPICK: break;              /* the kernel's menus are the rescue display's own */
    case SHQ_VOLUME: case SHQ_BRIGHT:               /* a drag's newest level replaces a queued one */
        for (int i = 0; i < sh_nacts && len >= 4; i++)
            if (sh_acts[i].op == c->op && sh_acts[i].len >= 4) { memcpy(sh_acts[i].p, p, 4); return; }
        sh_act_queue(c->op, p, len);
        break;
    case SHQ_READY:
        if (!ready) klog(KLOG_INFO, "shell: desktop up %dx%d pid %d", wm_screen_w(), vga_h, c->pid);
        ready = 1;
        devwm_shell_state(2, proto);
        if (fell_back) { fell_back = 0; kdisp_rescue(0, 0); }
        break;
    default:
        if (c->op >= SHQ_LAUNCH && c->op <= SHQ_NOTIFY) sh_act_queue(c->op, p, len);
        else klog(KLOG_WARN, "shell: unknown request %u", c->op);
    }
}

/* ------------------------------------------------------------------ the node */
static void sh_client_gone(struct shc *c, const char *why)
{
    if (c != sh_cur) return;
    klog(KLOG_INFO, "shell: dv-shell pid %d gone (%s)", c->pid, why);
    sh_cur = 0;
    devwm_shell_state(0, 0);                        /* the compositor drops its layers first */
    layers_free_all();
    last_btns_n = 0;
    sh_gone_t = clock_ms();
    ready = 0;
    if (!booted_ready) fallback("dv-shell ended before it was up");
}

static void *sh_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) { *err = -EPERM; return 0; }
    struct shc *c = kzalloc(sizeof *c);
    if (!c) { *err = -ENOMEM; return 0; }
    c->ev = kmalloc(SH_EVQ);
    if (!c->ev) { kmfree(c); *err = -ENOMEM; return 0; }
    c->pid = pid;
    return c;
}

static void sh_close(void *ctx)
{
    struct shc *c = ctx;
    if (!c) return;
    sh_client_gone(c, "closed");
    waitq_wake_all(&c->q);
    kmfree(c->ev);
    kmfree(c);
}

static ssize_t sh_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct shc *c = ctx;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i < n) {
        if (c->hn < 8) {
            c->hdr[c->hn++] = b[i++];
            if (c->hn == 8) {
                c->op = rd32(c->hdr);
                c->len = rd32(c->hdr + 4);
                c->got = 0;
                if (c->len > SH_PAY_MAX) {
                    klog(KLOG_WARN, "shell: request %u too long (%u)", c->op, c->len);
                    c->hn = 0;
                    return -EINVAL;
                }
                if (!c->len) { c->hn = 0; sh_rq_done(c); }
            }
            continue;
        }
        uint32_t want = c->len - c->got;
        uint32_t take = (uint32_t)(n - i) < want ? (uint32_t)(n - i) : want;
        memcpy(c->pay + c->got, b + i, take);
        c->got += take;
        i += take;
        if (c->got == c->len) { c->hn = 0; sh_rq_done(c); }
    }
    return (ssize_t)n;
}

static ssize_t sh_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct shc *c = ctx;
    if (!c->evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&c->q, 250);
        if (r == -EINTR) return -EINTR;
        if (!c->evn) return -EAGAIN;
    }
    uint32_t k = 0;
    while (k < c->evn) {
        uint32_t l = 8 + rd32(c->ev + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (!k) return -EINVAL;
    memcpy(buf, c->ev, k);
    memmove(c->ev, c->ev + k, c->evn - k);
    c->evn -= k;
    if (!c->evn) c->dropped = 0;
    return (ssize_t)k;
}

static int sh_poll(void *ctx)
{
    struct shc *c = ctx;
    return VFS_POLLOUT | (c->evn ? VFS_POLLIN : 0) | (c->hello && c != sh_cur ? VFS_POLLHUP : 0);
}

static int sh_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct shc *c = ctx;
    if (req != VFS_IOC_MMAP) return -ENOTTY;
    struct vfs_mmap *m = arg;
    uint32_t id = (uint32_t)(m->off >> SH_LAYER_SPAN_SHIFT);
    uint64_t n = (m->len + 4095) >> 12, pa, np;
    int buf = 0;
    if (id >= SH_DECO_MAP && id < SH_DECO_MAP + 32) buf = deco_buf[id - SH_DECO_MAP];   /* a title-bar buffer */
    else if (ly_of(id)) buf = ly_of(id)->buf;
    if (c != sh_cur || (m->off & ((1ull << SH_LAYER_SPAN_SHIFT) - 1)) || !n || devwm_buf_pages(buf, &pa, &np) || n > np) {
        m->err = -ENXIO;
        return 0;
    }
    m->pages = kmalloc((size_t)n * 8);
    if (!m->pages) { m->err = -ENOMEM; return 0; }
    for (uint64_t i = 0; i < n; i++) m->pages[i] = pa + (i << 12);
    return 0;
}

static const struct vfs_node_ops sh_ops = { .read = sh_read, .write = sh_write, .ioctl = sh_ioctl, .poll = sh_poll,
                                            .close = sh_close, .open_priv = sh_open };

void devshell_init(void)
{
    vfs_synth_node("/dev/shell", S_IFCHR | 0666, (10u << 8) | 200, &sh_ops, 0);
    devfb_init();
    devin_init();
    devwm_init();                                   /* /dev/wm */
    input_add_filter(vol_keys, 0);
}

/* ------------------------------------------------------------------ the kernel's calls */
static void sh_launch(void)
{
    klog(KLOG_INFO, "shell: starting dv-shell");
    int r = session_launch(SH_APP_ID, kcmdline_int("shell.fb", 0) == 1 ? "--fb" : 0);   /* --fb: /dev/fb's check */
    if (r < 0 && r != -EALREADY) {
        char b[96];
        ksnprintf(b, sizeof b, "dv-shell would not start: %s", kstrerror(r));
        fallback(b);
    }
}

void devshell_boot(void)
{
    booted = 1;
    boot_t = clock_ms();
    sh_launch();
}

void devshell_update(void) { win_dirty = 1; }
void taskbar_update(void) { win_dirty = 1; }

/* the dv-shell process ended, and nobody asked it to.  One that was up is started again a second later, 3
 * times in a minute (as dv-compositor is, kdisp.c); else the rescue screen has the display */
void devshell_ended(int code)
{
    uint64_t now = clock_ms();
    if (ready || !booted || power_stopping()) return;
    if (now - sh_starts_t > 60000) { sh_starts_t = now; sh_starts = 0; }
    if (booted_ready && sh_starts++ < 3) {
        klog(KLOG_WARN, "shell: dv-shell ended (status %d): it starts again", code);
        sh_again_t = now + 1000;
        return;
    }
    char b[80];
    ksnprintf(b, sizeof b, "dv-shell %s (status %d)", booted_ready ? "keeps stopping" : "ended before it was up", code);
    fallback(b);
}

void devshell_tick(void)
{
    uint64_t now = clock_ms();
    while (sh_nacts) {                                 /* in order; an action may queue none */
        struct sh_act a = sh_acts[0];
        for (int i = 1; i < sh_nacts; i++) sh_acts[i - 1] = sh_acts[i];
        sh_nacts--;
        sh_act_run(a.op, a.p, a.len);
        kmfree(a.p);
    }
    vol_keys_run();
    if (!booted) return;
    if (sh_again_t && now >= sh_again_t) {
        sh_again_t = 0;
        if (!sh_cur) sh_launch();
    }
    int st;
    if (sh_cur && (!proc_alive(cur_pid) || proc_exit_status(cur_pid, &st) == 1)) sh_client_gone(sh_cur, "process ended");
    if (ready) booted_ready = 1;
    if (!booted_ready && now - boot_t > SH_UP_WAIT_MS) { fallback("dv-shell was not up in 20 s"); return; }
    if (booted_ready && !sh_cur && sh_gone_t && now - sh_gone_t > BACK_MS) { fallback("dv-shell ended and did not come back"); return; }
    if (!sh_cur) return;
    uint8_t *wb = sh_wins_t;
    uint32_t wl;
    if (win_dirty || wins_build(wb, &wl)) { win_dirty = 0; send_windows(); }
    send_levels(0);
    if (now - tray_t >= 500) {
        tray_t = now;
        send_tray(0);
        if (theme_sum() != theme_hash) send_theme();
        if (apps_sum() != app_hash) send_apps();
    }
}

/* ------------------------------------------------------------------ what the kernel taskbar kept (taskbar.c is gone)
 * The update badge, the addon widgets (the chat bubble: sess_widget) and
 * the sensors' show= setting are dv-shell's tray now; the kernel keeps them
 * because the session, the updater and Settings set them. */
static int upd_badge;
void taskbar_set_update_badge(int badge)
{
    if (badge == upd_badge) return;
    upd_badge = badge;
    win_dirty = 1;
}
int taskbar_update_badge(void) { return upd_badge; }

struct tb_widget { char app[48]; char icon[16]; char label[48]; };
static struct tb_widget widgets[8];
static int nwidgets;

void taskbar_widget_add(const char *app, const char *icon, const char *label)
{
    if (!app || !app[0]) return;
    int i;
    for (i = 0; i < nwidgets && strcmp(widgets[i].app, app); i++) { }
    if (i == nwidgets) {
        if (nwidgets >= 8) return;
        nwidgets++;
    }
    strlcpy(widgets[i].app, app, sizeof widgets[i].app);
    strlcpy(widgets[i].icon, icon ? icon : "", sizeof widgets[i].icon);
    strlcpy(widgets[i].label, label ? label : "", sizeof widgets[i].label);
    win_dirty = 1;
}

int taskbar_widget_info(int i, const char **app, const char **icon, const char **label)
{
    if (i < 0 || i >= nwidgets) return 0;
    *app = widgets[i].app;
    *icon = widgets[i].icon;
    *label = widgets[i].label;
    return 1;
}

void taskbar_widget_remove(const char *app)
{
    if (!app) return;
    for (int i = 0; i < nwidgets; i++) {
        if (strcmp(widgets[i].app, app)) continue;
        for (int j = i; j + 1 < nwidgets; j++) widgets[j] = widgets[j + 1];
        nwidgets--;
        win_dirty = 1;
        return;
    }
}
