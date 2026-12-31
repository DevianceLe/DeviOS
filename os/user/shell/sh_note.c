/* sh_note.c -- the desktop's notifications: the toasts at the lower right (above the taskbar, stacked, newest at the foot), the
 * socket any program may send them on (NV_SOCK, user/include/dvnotify.h: dv-notify, devios-restart), and the list of the
 * last NV_HISTORY that a click on the clock opens.
 *
 * A toast comes from three places: the kernel's and the programs' ui_notify (SHE_NOTE, sh_wm.c), the shell's own ui_notify, and
 * the socket.  The socket's may say how long they stay (0: until closed), their level (info, warning, error: the stripe and the
 * picture) and up to two buttons; a second `show` with the same key changes the toast in place (devios-restart's countdown).
 * A toast with buttons is its connection's: it goes when the connection ends.  A click on a toast without buttons closes it. */
#include "sh.h"
#include "dvnotify.h"
#include "clock.h"

#define TOAST_MAX 4
#define TOAST_W   380
#define BTN_H     30
#define NV_CL     8

struct toast {
    struct ui_layer *L;
    uint64_t until;                          /* 0: until it is closed */
    int h;
    int cl;                                  /* the socket's client + 1 (0: none, or it went) */
    int bound;                               /* it has buttons: it goes with its client */
    char key[24];
    int level, icon, has_px;                 /* has_px: SHE_NOTE's own 32x32 picture (drawn once) */
    char title[64], body[256];
    int nb, hot, press;
    char btn[2][32];
    struct ui_rect br[2];
};
static struct toast toasts[TOAST_MAX];

struct ncl { int fd; uint32_t n; uint8_t in[NV_MAX + 4]; };
static struct ncl ncl[NV_CL];
static int nlfd = -1, nwho[NV_CL + 1], nnwho;
static uint64_t nl_retry;

struct nh { uint64_t at; int level; char title[64], body[160]; };
static struct nh hist[NV_HISTORY];
static int nhist, nhead;                     /* nhead: where the next one goes */

static void nh_add(const char *title, const char *body, int level);
static void nh_redraw(void);
static uint64_t nh_touch;

/* ------------------------------------------------------------------ drawing a toast */
static ui_color level_color(int level)
{
    if (level == NV_ERROR) return ui_color_of(UI_C_ERROR);
    if (level == NV_WARNING) return UI_ARGB(255, 0xF0, 0xA8, 0x30);
    return ui_cur_theme.accent;
}

static void toast_layout(void)
{
    int y = sh_work_h - 16, uh = sh_lceil(sh_tray.upd_toast_h);
    if (uh) y -= uh + 12;
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L) continue;
        y -= t->h;
        if (t->L->y != y) wm_layer_move(t->L, sh_scr_w - TOAST_W - 16, y);
        y -= 12;
    }
}

static int toast_height(const struct toast *t, int *bh_out)
{
    const struct font *fb = ui_font(UI_FONT_BOLD), *fs = ui_font(UI_FONT_BODY);
    int tx = t->icon || t->has_px ? 64 : 20, tw = TOAST_W - tx - 20;
    struct ui_rect m = { 0, 0, tw, 0 };
    int bh = t->body[0] ? ui_text_box(0, fs, m, t->body, 0, UI_TEXT_WRAP) : 0;
    if (bh > fs->line_h * 4) bh = fs->line_h * 4;
    int h = 16 + fb->line_h + (bh ? 4 + bh : 0) + 16;
    if (t->nb) h += BTN_H + 4;
    if (h < 72) h = 72;
    *bh_out = bh;
    return h;
}

static void toast_paint(struct toast *t, const uint32_t *icon32)
{
    const struct font *fb = ui_font(UI_FONT_BOLD), *fs = ui_font(UI_FONT_BODY);
    int bh, h = t->h, tx = t->icon || t->has_px ? 64 : 20, tw = TOAST_W - tx - 20;
    toast_height(t, &bh);
    ui_gc g;
    wm_layer_gc(t->L, &g);
    ui_fill(&g, 0, 0, TOAST_W, h, ui_tint(UI_T_TOAST));
    ui_fill(&g, 0, 0, 4, h, level_color(t->level));
    ui_frame_round(&g, 0, 0, TOAST_W, h, 12, 1, ui_color_of(UI_C_BORDER));
    int iy = (h - (t->nb ? BTN_H + 4 : 0) - 32) / 2;
    if (icon32) {
        struct image im = { 0 };
        im.px = (uint32_t *)icon32; im.w = im.h = im.stride = 32; im.has_alpha = 1;
        ui_image_scaled(&g, 20, iy, 32, 32, &im);
    } else if (t->icon) ui_icon(&g, t->icon, 32, 20, iy);
    ui_text(&g, fb, tx, 16, t->title, -1, ui_color_of(UI_C_TEXT));
    if (bh) {
        struct ui_rect b = { tx, 16 + fb->line_h + 4, tw, bh };
        ui_push(&g, 0, 0, TOAST_W, b.y + bh);
        ui_text_box(&g, fs, b, t->body, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        ui_pop(&g);
    }
    int x = TOAST_W - 16, y = h - 14 - BTN_H;
    for (int i = t->nb - 1; i >= 0; i--) {                /* right-aligned; the first is the main one (accent) */
        int def = i == 0, w = ui_text_width(def ? fb : fs, t->btn[i], -1) + 28;
        x -= w;
        t->br[i] = (struct ui_rect){ x, y, w, BTN_H };
        x -= 8;
        ui_color bg = def ? ui_cur_theme.accent : ui_color_of(UI_C_RAISED);
        if (t->press == i + 1 && t->hot == i + 1) bg = gfx_lerp(bg, 0xFF000000u, 40) | 0xFF000000u;
        else if (t->hot == i + 1) bg = gfx_lerp(bg, 0xFFFFFFFFu, ui_cur_theme.dark ? 22 : 60) | 0xFF000000u;
        ui_fill_round(&g, t->br[i].x, y, w, BTN_H, UI_CTRL_R, bg);
        if (!def) ui_frame_round(&g, t->br[i].x, y, w, BTN_H, UI_CTRL_R, 1, ui_color_of(UI_C_BORDER));
        struct ui_rect r = { t->br[i].x + 8, y, w - 16, BTN_H };
        ui_text_box(&g, def ? fb : fs, r, t->btn[i], def ? ui_color_of(UI_C_ACCENT_TEXT) : ui_color_of(UI_C_TEXT),
                    UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    }
}

static void toast_gone(struct ui_layer *l) { (void)l; }

static void ncl_send(int cl, const char *w0, const char *w1, const char *w2);

/* the toast goes (why: NV_*); its client hears it */
static void toast_drop(struct toast *t, int why, int animate)
{
    if (!t->L) return;
    if (t->cl) ncl_send(t->cl - 1, "closed", t->key, why == NV_EXPIRED ? "1" : why == NV_DISMISSED ? "2" : "3");
    struct ui_layer *l = t->L;
    if (animate) {
        struct ui_rect from = { l->x, l->y, l->w, l->h }, to = { l->x + 60, l->y, l->w, l->h };
        wm_layer_animate(l, AN_FADE_OUT, wm_anim_ms(200), from, to, 256, 0, toast_gone);
    } else wm_layer_free(l);
    memset(t, 0, sizeof *t);
}

static void toast_pack(void)                             /* close the gaps */
{
    struct toast c[TOAST_MAX];
    int k = 0;
    for (int i = 0; i < TOAST_MAX; i++) if (toasts[i].L) c[k++] = toasts[i];
    memset(toasts, 0, sizeof toasts);
    memcpy(toasts, c, sizeof c[0] * (size_t)k);
    toast_layout();
}

static struct toast *toast_find(int cl, const char *key)
{
    for (int i = 0; i < TOAST_MAX; i++)
        if (toasts[i].L && toasts[i].cl == cl + 1 && !strcmp(toasts[i].key, key)) return &toasts[i];
    return 0;
}

/* show one (or change the client's toast with that key in place); ms 0: until it is closed */
static void toast_put(int cl, const char *key, int level, uint32_t ms, const char *title, const char *body, int icon,
                      const uint32_t *icon32, const char *const *btn, int nb)
{
    struct toast *t = cl >= 0 && key ? toast_find(cl, key) : 0;
    int fresh = !t;
    if (!t) {
        for (int i = 0; i < TOAST_MAX && !t; i++) if (!toasts[i].L) t = &toasts[i];
        if (!t) {                                           /* full: the oldest that is nobody's goes, else the oldest */
            int v = 0;
            for (int i = 0; i < TOAST_MAX; i++) if (!toasts[i].bound) { v = i; break; }
            toast_drop(&toasts[v], NV_DISMISSED, 0);
            toast_pack();
            t = &toasts[TOAST_MAX - 1];
        }
        memset(t, 0, sizeof *t);
        if (cl >= 0 && key) { t->cl = cl + 1; strlcpy(t->key, key, sizeof t->key); }
        nh_add(title, body, level);
    }
    t->level = level;
    t->icon = icon > 0 && icon < UI_ICON_DYN ? icon : 0;
    t->has_px = icon32 != 0;
    strlcpy(t->title, title ? title : "", sizeof t->title);
    strlcpy(t->body, body ? body : "", sizeof t->body);
    t->nb = nb < 0 ? 0 : nb > 2 ? 2 : nb;
    for (int i = 0; i < t->nb; i++) strlcpy(t->btn[i], btn[i], sizeof t->btn[i]);
    t->bound = t->nb > 0;
    t->until = ms ? wm_now() + ms : 0;
    int bh, h = toast_height(t, &bh);
    if (!fresh && h == t->h) {                              /* in place */
        toast_paint(t, icon32);
        wm_layer_damage(t->L);
        return;
    }
    struct ui_layer *old = t->L;
    struct ui_layer *L = wm_layer_new(LK_TOAST, sh_scr_w - TOAST_W - 16, old ? old->y : 0, TOAST_W, h, 0);
    if (old) wm_layer_free(old);
    t->L = L;
    if (!L) { memset(t, 0, sizeof *t); toast_pack(); return; }
    t->h = h;
    toast_paint(t, icon32);
    L->radius = 12;
    L->shadow = GFX_SH_SMALL;
    toast_layout();
    L->visible = 1;
    if (fresh) {
        struct ui_rect to = { L->x, L->y, TOAST_W, h }, from = { L->x + 60, L->y, TOAST_W, h };
        wm_layer_animate(L, AN_SLIDE, wm_anim_ms(250), from, to, 0, 256, 0);
    } else wm_layer_damage(L);
}

/* SHE_NOTE and ui_notify: 5 s, no buttons, nobody's */
void note_show(const char *title, const char *body, const uint32_t *icon32, int icon)
{
    int level = icon == UI_ICON_ERROR ? NV_ERROR : icon == UI_ICON_WARNING ? NV_WARNING : NV_INFO;
    toast_put(-1, 0, level, 5000, title, body, icon, icon32, 0, 0);
}

void note_rescale(void)
{
    for (int i = 0; i < TOAST_MAX; i++) if (toasts[i].L) toast_drop(&toasts[i], NV_DISMISSED, 0);
    memset(toasts, 0, sizeof toasts);
}

/* ------------------------------------------------------------------ the pointer on a toast */
int note_mouse(uint32_t id, const struct input_event *ev, int sx, int sy, int left)
{
    struct toast *t = 0;
    for (int i = 0; i < TOAST_MAX && !t; i++) if (toasts[i].L && sh_layer_id(toasts[i].L) == id) t = &toasts[i];
    if (!t) return 0;
    int x = sx - t->L->x, y = sy - t->L->y, hot = 0;
    if (!left) for (int i = 0; i < t->nb; i++)
        if (x >= t->br[i].x && x < t->br[i].x + t->br[i].w && y >= t->br[i].y && y < t->br[i].y + t->br[i].h) hot = i + 1;
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT, up = ev->mouse.changed & ~ev->mouse.buttons & INPUT_BTN_LEFT;
    int was_hot = t->hot, was_press = t->press;
    t->hot = hot;
    if (down) t->press = hot ? hot : -1;
    if (up) {
        int p = t->press;
        t->press = 0;
        if (p > 0 && p == hot && t->cl) {
            char n[4] = { (char)('0' + p - 1), 0 };
            ui_mk("notify: button \"%s\"", t->btn[p - 1]);
            ncl_send(t->cl - 1, "click", t->key, n);
        } else if (p == -1 && !t->nb) {                     /* a click on a plain one closes it */
            toast_drop(t, NV_DISMISSED, 1);
            toast_pack();
            return 1;
        }
    }
    if (t->nb && (t->hot != was_hot || t->press != was_press)) { toast_paint(t, 0); wm_layer_damage(t->L); }
    return 1;
}

/* ------------------------------------------------------------------ the socket */
static void nl_open(void)
{
    if (nlfd >= 0 || wm_now() < nl_retry) return;
    nl_retry = wm_now() + 5000;
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, NV_SOCK, sizeof a.path);
    dv_unlink(NV_SOCK);
    long r = dv_syscall(49, fd, (long)&a, sizeof a, 0, 0, 0);          /* bind */
    if (r >= 0) { dv_syscall(90, (long)NV_SOCK, 0666, 0, 0, 0, 0); r = dv_syscall(50, fd, 8, 0, 0, 0, 0); }   /* chmod: anybody; listen */
    if (r < 0) { klog(KLOG_WARN, "dv-shell: no notifications socket: %s", kstrerror((int)r)); dv_close(fd); return; }
    nlfd = fd;
    for (int i = 0; i < NV_CL; i++) ncl[i].fd = -1;
    ui_mk("notify: socket up");
}

static void ncl_send(int cl, const char *w0, const char *w1, const char *w2)
{
    if (cl < 0 || cl >= NV_CL || ncl[cl].fd < 0) return;
    uint8_t b[128];
    uint32_t o = 4;
    const char *w[3] = { w0, w1, w2 };
    for (int i = 0; i < 3 && w[i]; i++) {
        size_t l = strlen(w[i]) + 1;
        if (o + l > sizeof b) return;
        memcpy(b + o, w[i], l);
        o += (uint32_t)l;
    }
    uint32_t len = o - 4;
    memcpy(b, &len, 4);
    dv_write(ncl[cl].fd, b, o);                              /* a client that does not read loses it */
}

static void ncl_end(int i)
{
    for (int k = 0; k < TOAST_MAX; k++) {
        struct toast *t = &toasts[k];
        if (!t->L || t->cl != i + 1) continue;
        t->cl = 0;
        if (t->bound) toast_drop(t, NV_CLOSED, 1);
    }
    toast_pack();
    dv_close(ncl[i].fd);
    ncl[i].fd = -1;
    ncl[i].n = 0;
}

static int level_of(const char *s)
{
    if (!strcmp(s, "error")) return NV_ERROR;
    if (!strcmp(s, "warning") || !strcmp(s, "warn")) return NV_WARNING;
    return NV_INFO;
}

static void ncl_record(int i, char **w, int n)
{
    if (n >= 6 && !strcmp(w[0], "show")) {
        int level = level_of(w[2]);
        long secs = kstrtol(w[3], 0, 10);
        if (secs < 0) secs = 0;
        if (secs > 86400) secs = 86400;
        static const int pic[3] = { UI_ICON_INFO, UI_ICON_WARNING, UI_ICON_ERROR };
        toast_put(i, w[1], level, (uint32_t)secs * 1000u, w[4], w[5], pic[level], 0, (const char *const *)w + 6, n - 6);
        ncl_send(i, "ok", w[1], 0);
    } else if (n >= 2 && !strcmp(w[0], "close")) {
        struct toast *t = toast_find(i, w[1]);
        if (t) { toast_drop(t, NV_CLOSED, 1); toast_pack(); }
    }
}

static void ncl_read(int i)
{
    struct ncl *c = &ncl[i];
    long r = dv_read(c->fd, c->in + c->n, sizeof c->in - c->n);
    if (r == -EAGAIN || r == -EINTR) return;
    if (r <= 0) { ncl_end(i); return; }
    c->n += (uint32_t)r;
    while (c->n >= 4) {
        uint32_t want;
        memcpy(&want, c->in, 4);
        if (want > NV_MAX) { ncl_end(i); return; }
        if (c->n < 4 + want) return;
        char *w[8], *s = (char *)c->in + 4, *end = s + want;
        int n = 0;
        if (want && end[-1] == 0)
            while (s < end && n < 8) { w[n++] = s; s += strlen(s) + 1; }
        ncl_record(i, w, n);
        if (c->fd < 0) return;
        memmove(c->in, c->in + 4 + want, c->n - 4 - want);
        c->n -= 4 + want;
    }
}

int note_fds(struct dv_pollfd *q, int cap)
{
    nl_open();
    nnwho = 0;
    if (nlfd < 0 || cap < 1) return 0;
    q[0].fd = nlfd; q[0].events = DV_POLLIN; q[0].revents = 0;
    nwho[nnwho++] = -1;
    for (int i = 0; i < NV_CL && nnwho < cap; i++) if (ncl[i].fd >= 0) {
        q[nnwho].fd = ncl[i].fd; q[nnwho].events = DV_POLLIN; q[nnwho].revents = 0;
        nwho[nnwho++] = i;
    }
    return nnwho;
}

void note_ready(const struct dv_pollfd *q, int n)
{
    for (int k = 0; k < n && k < nnwho; k++) {
        if (!q[k].revents) continue;
        int i = nwho[k];
        if (i >= 0) { if (ncl[i].fd == q[k].fd) ncl_read(i); continue; }
        int fd = (int)dv_syscall(288, nlfd, 0, 0, DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0);     /* accept4 */
        if (fd < 0) continue;
        int slot = -1;
        for (int j = 0; j < NV_CL && slot < 0; j++) if (ncl[j].fd < 0) slot = j;
        if (slot < 0) { dv_close(fd); continue; }
        ncl[slot].fd = fd;
        ncl[slot].n = 0;
    }
}

void note_tick(void)
{
    uint64_t now = wm_now();
    int any = 0;
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L || !t->until || now < t->until) continue;
        toast_drop(t, NV_EXPIRED, 1);
        any = 1;
    }
    if (any) toast_pack();
    if (nh_is_open() && now - nh_touch > 20000) nh_close();
    static int uh;
    if (uh != sh_tray.upd_toast_h) { uh = sh_tray.upd_toast_h; toast_layout(); }
}

/* ------------------------------------------------------------------ the list of past notifications (the clock opens it) */
#define NH_W     400
#define NH_HEAD  44
#define NH_ROW   52
static struct ui_layer *nh_l;
static int nh_top, nh_rows, nh_hot_clear;                /* nh_touch: the pointer was on it last; 20 s without: it closes */

static void nh_add(const char *title, const char *body, int level)
{
    struct nh *e = &hist[nhead];
    e->at = clock_time_ms();
    e->level = level;
    strlcpy(e->title, title ? title : "", sizeof e->title);
    strlcpy(e->body, body ? body : "", sizeof e->body);
    for (char *p = e->body; *p; p++) if (*p == '\n') *p = ' ';
    nhead = (nhead + 1) % NV_HISTORY;
    if (nhist < NV_HISTORY) nhist++;
    if (nh_l) nh_redraw();
}

static const struct nh *nh_at(int k)                    /* 0: the newest */
{
    return k < 0 || k >= nhist ? 0 : &hist[(nhead - 1 - k + NV_HISTORY) % NV_HISTORY];
}

static void nh_redraw(void)
{
    if (!nh_l) return;
    const struct font *fb = ui_font(UI_FONT_BOLD), *fs = ui_font(UI_FONT_SMALL);
    int h = nh_l->h;
    if (nh_top > nhist - nh_rows) nh_top = nhist - nh_rows;
    if (nh_top < 0) nh_top = 0;
    ui_gc g;
    wm_layer_gc(nh_l, &g);
    ui_fill(&g, 0, 0, NH_W, h, ui_tint(UI_T_TOAST));
    ui_frame_round(&g, 0, 0, NH_W, h, 12, 1, ui_color_of(UI_C_BORDER));
    ui_text(&g, fb, 20, (NH_HEAD - fb->line_h) / 2, "Notifications", -1, ui_color_of(UI_C_TEXT));
    if (nhist) {
        int cw = ui_text_width(fs, "Clear", -1);
        ui_text(&g, fs, NH_W - 20 - cw, (NH_HEAD - fs->line_h) / 2, "Clear", -1,
                nh_hot_clear ? ui_cur_theme.accent : ui_color_of(UI_C_TEXT_DIM));
    }
    ui_fill(&g, 12, NH_HEAD - 1, NH_W - 24, 1, ui_color_of(UI_C_BORDER));
    if (!nhist) {
        ui_text(&g, fs, 20, NH_HEAD + 16, "Nothing yet.", -1, ui_color_of(UI_C_TEXT_DIM));
    }
    for (int r = 0; r < nh_rows; r++) {
        const struct nh *e = nh_at(nh_top + r);
        if (!e) break;
        int y = NH_HEAD + r * NH_ROW;
        ui_fill_round(&g, 14, y + 10, 4, NH_ROW - 20, 2, level_color(e->level));
        struct clock_tm tm;
        char tb[8] = "";
        clock_localtime((int64_t)(e->at / 1000), &tm);
        if (tm.year >= 2000) ksnprintf(tb, sizeof tb, "%02d:%02d", tm.hour, tm.min);
        int tw = ui_text_width(fs, tb, -1);
        ui_text(&g, fs, NH_W - 20 - tw, y + 8, tb, -1, ui_color_of(UI_C_TEXT_DIM));
        struct ui_rect tr = { 28, y + 6, NH_W - 28 - 28 - tw, fb->line_h };
        ui_text_box(&g, fb, tr, e->title, ui_color_of(UI_C_TEXT), UI_TEXT_ELLIPSIS);
        struct ui_rect br = { 28, y + 6 + fb->line_h + 2, NH_W - 28 - 20, fs->line_h };
        ui_text_box(&g, fs, br, e->body, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_ELLIPSIS);
    }
    if (nhist > nh_rows) {                                  /* where in the list: a thin bar at the right */
        int area = h - NH_HEAD - 12, bh = area * nh_rows / nhist, by = NH_HEAD + 6 + area * nh_top / nhist;
        ui_fill_round(&g, NH_W - 6, by, 3, bh < 12 ? 12 : bh, 1, UI_TINT_A(UI_T_LIGHT, 120));
    }
    wm_layer_damage(nh_l);
}

int nh_is_open(void) { return nh_l != 0; }

void nh_close(void)
{
    if (!nh_l) return;
    wm_layer_free(nh_l);
    nh_l = 0;
    ui_mk("notify: list closed");
}

void nh_toggle(void)
{
    if (nh_l) { nh_close(); return; }
    struct sh_area a;                               /* multimon-taskbar: under the clock that was pressed */
    sh_pop_area(&a);
    int max_rows = (a.foot - a.y - 80 - NH_HEAD) / NH_ROW;
    if (max_rows > 8) max_rows = 8;
    if (max_rows < 1) max_rows = 1;
    nh_rows = nhist < max_rows ? (nhist ? nhist : 1) : max_rows;
    int h = NH_HEAD + nh_rows * NH_ROW + 8;
    nh_top = 0;
    nh_hot_clear = 0;
    nh_touch = wm_now();
    nh_l = wm_layer_new(LK_TIP, a.x + a.w - NH_W - 8, a.foot - h - 8, NH_W, h, 0);
    if (!nh_l) return;
    nh_l->radius = 12;
    nh_l->shadow = GFX_SH_SMALL;
    nh_redraw();
    nh_l->visible = 1;
    wm_layer_damage(nh_l);
    ui_mk("notify: list open (%d)", nhist);
}

/* the pointer: on the list (1), or a press anywhere else but the taskbar closes it */
int nh_mouse(uint32_t id, const struct input_event *ev, int sx, int sy, int left)
{
    if (!nh_l) return 0;
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT;
    if (id != sh_layer_id(nh_l)) {
        if (down || (ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_RIGHT)) nh_close();
        return 0;
    }
    nh_touch = wm_now();
    int x = sx - nh_l->x, y = sy - nh_l->y;
    int hc = !left && nhist && y < NH_HEAD && x > NH_W - 80;
    if (hc != nh_hot_clear) { nh_hot_clear = hc; nh_redraw(); }
    if (ev->mouse.wheel) { nh_top += ev->mouse.wheel > 0 ? -1 : 1; nh_redraw(); }
    if (down && hc) {
        nhist = nhead = 0;
        ui_mk("notify: list cleared");
        nh_close();
    }
    return 1;
}
