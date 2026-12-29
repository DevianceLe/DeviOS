/* app_shell.c -- the taskbar, the Start menu and the desktop (dv-shell) off screen, for `appkit devios look dv-shell`.  dv-shell is no window of the
 * toolkit's: it talks to the kernel and the compositor through /dev/shell (devshell.h).  This file takes the place of user/libdvsys/dvsys_linux.c in
 * a look (it #includes it): /dev/shell is answered here, in the same process, by a small desktop of 1000 x 640 with a few programs and two open
 * windows, and a player does the steps.  Nothing real happens: what the shell asks for (start a program, switch off) is only told.
 * It is compiled from the source tree when somebody looks (src_build.c), so it follows the headers as they are there. */
#define dv_open  r_open
#define dv_read  r_read
#define dv_write r_write
#define dv_poll  r_poll
#define dv_mmap  r_mmap
#define dv_munmap r_munmap
#include DVSYS_LINUX
#undef dv_open
#undef dv_read
#undef dv_write
#undef dv_poll
#undef dv_mmap
#undef dv_munmap
int  dv_open(const char *path, int flags, int mode);
long dv_read(int fd, void *buf, size_t n);
long dv_write(int fd, const void *buf, size_t n);
int  dv_poll(struct dv_pollfd *fds, int n, int timeout_ms);
void *dv_mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int  dv_munmap(void *addr, size_t len);
#include "ui_priv.h"
#include "devshell.h"
#include "clock.h"

#define FD 900
#define SW 1000
#define SH 640
extern void (*app_kit_text)(ui_gc *g, int x, int y, int w, int h, const char *s, int n);     /* app_gfx.c */

static struct ly { int used, vis, kind, x, y, w, h, argb, radius, shadow, z; uint32_t *px; } ly[128];
static struct text { int id, x, y, w, h, old; char s[80]; } tx[600];
static int ntx, zz, nwas;
static char was[200][80];
static uint8_t *q, in[16384];
static size_t nq, cq, nin;
static int up, step_no, over_, mx = SW / 2, my = SH / 2, btn;
static const char *at;
static uint64_t next;
static char clock_text[64];

static void out(const char *fmt, ...)
{
    char b[600];
    __builtin_va_list ap;
    b[0] = 2;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b + 1, sizeof b - 3, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 4) n = (int)sizeof b - 4;
    for (int i = 1; i <= n; i++) if ((uint8_t)b[i] < 32) b[i] = ' ';
    b[n + 1] = '\n';
    r_write(1, b, (size_t)n + 2);
}
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void ev(uint32_t op, const void *p, uint32_t n)       /* the shell reads it next */
{
    if (nq + 8 + n > cq) { uint8_t *m = krealloc(q, cq = cq * 2 + 8 + n + 4096); if (!m) return; q = m; }
    memcpy(q + nq, &op, 4);
    memcpy(q + nq + 4, &n, 4);
    if (n) memcpy(q + nq + 8, p, n);
    nq += 8 + n;
}

static void seen(ui_gc *g, int x, int y, int w, int h, const char *s, int n)
{
    int id = 0;
    for (int i = 1; i < 128; i++) if (ly[i].used && g->px >= ly[i].px && g->px < ly[i].px + (size_t)ly[i].w * (size_t)ly[i].h) id = i;
    if (!id || n == 0 || ntx == 600) return;
    x += g->ox;
    y += g->oy;
    for (int i = 0; i < ntx; i++) if (tx[i].id == id && (tx[i].old || (tx[i].x == x && tx[i].y == y))) tx[i--] = tx[--ntx];      /* painted anew */
    struct text *t = &tx[ntx++];
    *t = (struct text){ .id = id, .x = x, .y = y, .w = w, .h = h };
    strlcpy(t->s, s, n > 0 ? KMIN((size_t)n + 1, sizeof t->s) : sizeof t->s);
}

#ifdef CLOCK_PART
#include ".kit/look/clock_fn.h"
#endif
static void clock_now(struct sh_tray *t)
{
#ifdef CLOCK_PART
#include ".kit/look/clock.h"                                 /* devshell.c's own lines */
#else
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    clock_fmt_time(t->clock, sizeof t->clock, &tm, 0);
    ksnprintf(t->date, sizeof t->date, "Tuesday, 15 December 2026");
#endif
}
static void tray(void)
{
    struct sh_tray t;
    memset(&t, 0, sizeof t);
    t.net = 2;
    t.wired_up = 1;
    t.sound_ready = 1;
    clock_now(&t);
    if (clock_text[0]) strlcpy(t.clock, clock_text, sizeof t.clock);
    ev(SHE_TRAY, &t, sizeof t);
}
static void hello(void)
{
    static const struct { const char *id, *name, *cat; uint32_t fl; } a[] = {
        { "files", "Files", "Accessories", SH_APP_LISTED | SH_APP_PINNED | SH_APP_SPINNED | SH_APP_MANIFEST }, { "term", "Terminal", "System", SH_APP_LISTED | SH_APP_PINNED | SH_APP_SPINNED | SH_APP_MANIFEST },
        { "chrome", "Google Chrome", "Internet", SH_APP_LISTED | SH_APP_SPINNED | SH_APP_MANIFEST }, { "editor", "Editor", "Accessories", SH_APP_LISTED | SH_APP_MANIFEST },
        { "settings", "Settings", "Settings", SH_APP_LISTED | SH_APP_SPINNED | SH_APP_MANIFEST }, { "devibuilder", "DeviBuilder", "Development", SH_APP_LISTED | SH_APP_MANIFEST } };
    int32_t s[4] = { SW, SH, SH - UI_TB_H, UI_TB_H }, lv[4] = { 60, 0, 1, 80 };
    uint32_t none = 0;
    ev(SHE_SCREEN, s, sizeof s);
    ev(SHE_THEME, &ui_cur_theme, sizeof ui_cur_theme);
    for (uint32_t i = 0; i < KARRAY_SIZE(a); i++) {
        uint8_t b[176];
        uint32_t h[4] = { i, KARRAY_SIZE(a), a[i].fl, UI_ICON_PROGRAM };
        memset(b, 0, sizeof b);
        memcpy(b, h, 16);
        strlcpy((char *)b + 16, a[i].id, 48);
        strlcpy((char *)b + 64, a[i].name, 64);
        strlcpy((char *)b + 128, a[i].cat, 32);
        ev(SHE_APP, b, sizeof b);
    }
    static uint8_t w[4 + 2 * SH_WIN_REC];
    static const char *const t[] = { "Files - Documents", "A letter to somebody.txt - Editor" };
    w[0] = 2;
    for (int i = 0; i < 2; i++) {
        uint8_t *r = w + 4 + i * SH_WIN_REC;
        int32_t v[5] = { i + 1, i ? 4 : 1, 0, UI_ICON_PROGRAM, i ? SH_WIN_FOCUSED : 0 }, g[7] = { 120 + i * 160, 70 + i * 60, 520, 330, UI_TITLE_H, i + 1, 0 };
        memcpy(r, v, 20);
        strlcpy((char *)r + 20, t[i], 64);
        memcpy(r + 84, g, sizeof g);
    }
    ev(SHE_WINS, w, sizeof w);
    ev(SHE_WIDGETS, &none, 4);
    ev(SHE_LEVELS, lv, sizeof lv);
    tray();
}

/* what the shell asks for */
static void request(uint32_t op, const uint8_t *p, uint32_t n)
{
    uint32_t id = n >= 4 ? g32(p) : 0;
    struct ly *l = id && id < 128 ? &ly[id] : 0;
    if (op == SHQ_HELLO) hello();
    else if (op == SHQ_LAYER && l && n >= 28) {
        int w = (int)g32(p + 16), h = (int)g32(p + 20);
        int32_t r[4] = { (int32_t)id, w, h, w };
        *l = (struct ly){ 1, 0, (int)g32(p + 4), (int)g32(p + 8), (int)g32(p + 12), w, h, (int)g32(p + 24), 0, 0, ++zz, r_mmap(0, ((size_t)w * (size_t)h * 4 + 4095) & ~4095ul, 3, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0) };
        ev(SHE_LAYERED, r, sizeof r);
    } else if (op == SHQ_LFREE && l) { l->used = 0; for (int i = 0; i < ntx; i++) if (tx[i].id == (int)id) tx[i--] = tx[--ntx]; }
    else if (op == SHQ_LSET && l && n >= 28) { l->x = (int)g32(p + 4); l->y = (int)g32(p + 8); l->vis = (int)g32(p + 12); if (g32(p + 16)) l->z = ++zz; l->radius = (int)g32(p + 20); l->shadow = (int)g32(p + 24); }
    else if (op == SHQ_DAMAGE && l && n >= 20 && !g32(p + 12)) { for (int i = 0; i < ntx; i++) if (tx[i].id == (int)id) tx[i].old = 1; }      /* what comes now is a new picture of it */
    else if (op == SHQ_ANIM && l && n >= 56) {               /* over at once */
        l->x = (int)g32(p + 28); l->y = (int)g32(p + 32);
        if (g32(p + 52) == 1) l->vis = 0;
        if (g32(p + 52) == 2) l->used = 0;
    } else if (op == SHQ_WALLPAPER) { uint32_t r[2] = { id, 0 }; ev(SHE_WALLPAPER, r, 8); }
    else if (op == SHQ_LAUNCH) out("note it would start the program \"%.47s\"%s%.80s", (const char *)p, p[48] ? " with " : "", (const char *)p + 48);
    else if (op == SHQ_POWER) out("note it would %s the computer", id ? "restart" : "switch off");
    else if (op == SHQ_SETTINGS) out("note it would open Settings, %.31s", (const char *)p);
    else if (op == SHQ_ACTIVATE) out("note it would bring window %u to the front, or minimise it", id);
    else if (op == SHQ_VOLUME || op == SHQ_BRIGHT) out("note it would set the %s to %u", op == SHQ_VOLUME ? "volume" : "brightness", id);
    else if (op == SHQ_MUTE) out("note it would mute the sound, or not");
    else if (op == SHQ_READY) up = 1;
    else if (op == SHQ_LOG && n && strncmp((const char *)p, "ui: menu", 8) == 0) out("note %.200s", (const char *)p + 4);
}

/* ------------------------------------------------------------ the picture */
static int above(const struct ly *a, const struct ly *b) { int x = a->kind == LK_DESKTOP ? 0 : a->kind == LK_TASKBAR ? 1 : 2, y = b->kind == LK_DESKTOP ? 0 : b->kind == LK_TASKBAR ? 1 : 2; return x != y ? x > y : a->z > b->z; }
static void shot(void)
{
    static uint32_t px[SW * SH];
    static struct ly *v[128];
    int n = 0, win = 0;
    for (int i = 1; i < 128; i++) if (ly[i].used && ly[i].vis && ly[i].px) {
        int k = n++;
        while (k && above(v[k - 1], &ly[i])) { v[k] = v[k - 1]; k--; }
        v[k] = &ly[i];
    }
    for (int i = 0; i < SW * SH; i++) px[i] = 0x0C2423;
    for (int i = 0; i <= n; i++) {
        if (!win && (i == n || v[i]->kind != LK_DESKTOP)) {  /* where two windows would lie */
            win = 1;
            for (int w = 0; w < 2; w++) for (int y = 70 + w * 60; y < 70 + w * 60 + 364; y++) for (int x = 120 + w * 160; x < 120 + w * 160 + 520; x++) px[y * SW + x] = y < 70 + w * 60 + UI_TITLE_H ? 0x1D4B48 : 0x16302F;
        }
        if (i == n) break;
        struct ly *l = v[i];
        for (int y = KMAX(0, -l->y); y < l->h && l->y + y < SH; y++) for (int x = KMAX(0, -l->x); x < l->w && l->x + x < SW; x++) {
            uint32_t s = l->px[y * l->w + x], *d = &px[(l->y + y) * SW + l->x + x], a = l->argb ? s >> 24 : 255, o = 0;
            if (l->radius && !l->argb) {
                int r = l->radius, cx = x < r ? r - x : x >= l->w - r ? x - (l->w - r - 1) : 0, cy = y < r ? r - y : y >= l->h - r ? y - (l->h - r - 1) : 0;
                if (cx && cy && cx * cx + cy * cy > r * r) a = 0;
            }
            for (int c = 0; c < 24; c += 8) o |= (((s >> c & 255) * a + (*d >> c & 255) * (255 - a)) / 255) << c;
            *d = o;
        }
    }
    for (int i = 0; i < SW * SH; i++) px[i] |= 0xFF000000u;
    int fd = r_open(".picture", DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (fd >= 0) { r_write(fd, px, sizeof px); dv_close(fd); }
    out("pict %d %d", SW, SH);
    out("window \"The desktop\" 0 0 %d %d", SW, SH);
    for (int i = 0; i < n; i++) {
        if (v[i]->kind != LK_DESKTOP) out("widget %s %d %d %d %d", v[i]->kind == LK_TASKBAR ? "taskbar" : v[i]->kind == LK_START ? "start-menu" : v[i]->kind == LK_MENU ? "menu" : "layer", v[i]->x, v[i]->y, v[i]->w, v[i]->h);
        for (int k = 0; k < ntx; k++) if (&ly[tx[k].id] == v[i]) out("widget text \"%s\" %d %d %d %d", tx[k].s, v[i]->x + tx[k].x, v[i]->y + tx[k].y, tx[k].w, tx[k].h);
    }
}

/* ------------------------------------------------------------ the steps */
static int shown(int i) { return ly[tx[i].id].used && ly[tx[i].id].vis; }
static void remember(void) { nwas = 0; for (int i = 0; i < ntx && nwas < 200; i++) if (shown(i)) strlcpy(was[nwas++], tx[i].s, 80); }
static void changed(void)
{
    char b[420] = "";
    int n = 0;
    for (int i = 0; i < ntx; i++) { int k = 0; if (!shown(i)) continue; while (k < nwas && strcmp(was[k], tx[i].s)) k++; if (k == nwas && n++ < 8) { strlcat(b, b[0] ? "; \"" : "the text \"", sizeof b); strlcat(b, tx[i].s, sizeof b); strlcat(b, "\" is drawn now", sizeof b); } }
    for (int k = 0; k < nwas; k++) { int i = 0; while (i < ntx && (!shown(i) || strcmp(was[k], tx[i].s))) i++; if (i == ntx && n++ < 12) { strlcat(b, b[0] ? "; \"" : "the text \"", sizeof b); strlcat(b, was[k], sizeof b); strlcat(b, "\" is gone", sizeof b); } }
    out("changed %d %s", step_no, n ? b : "nothing that is written there");
}
static void mouse(int change, int wheel)
{
    struct ly *t = 0;
    int32_t m[10];
    for (int i = 1; i < 128; i++) if (ly[i].used && ly[i].vis && mx >= ly[i].x && my >= ly[i].y && mx < ly[i].x + ly[i].w && my < ly[i].y + ly[i].h && (!t || above(&ly[i], t))) t = &ly[i];
    m[0] = t ? (int32_t)(t - ly) : 0;
    m[1] = t ? mx - t->x : -1; m[2] = t ? my - t->y : -1;
    m[3] = mx; m[4] = my; m[5] = btn; m[6] = change; m[7] = wheel; m[8] = change && btn ? 1 : 0; m[9] = 0;
    ev(SHE_MOUSE, m, sizeof m);
}
static void key(uint16_t code, uint32_t ch) { for (int d = 1; d >= 0; d--) { struct input_key k; memset(&k, 0, sizeof k); k.code = code; k.down = (uint8_t)d; k.ch = d ? ch : 0; ev(SHE_KEY, &k, sizeof k); } }

static int is(const char *s, const char *w, const char **rest) { size_t n = strlen(w); if (strncmp(s, w, n) || (s[n] && s[n] != ' ')) return 0; while (s[n] == ' ') n++; *rest = s + n; return 1; }
static int doing, right, nstart, start_x, start_y;           /* doing 2, 1: the button goes down, up in the next rounds */
static int doing_btn(void) { return right ? INPUT_BTN_RIGHT : INPUT_BTN_LEFT; }
static void step(void)
{
    char s[320];
    const char *a, *z;
    if (doing) { btn = doing == 2 ? doing_btn() : 0; mouse(doing_btn(), 0); doing--; next = clock_ms() + (doing ? 30 : 350); return; }
    if (step_no && !over_) changed();
    if (!*at || over_) { out("done"); dv_exit_group(0); }
    z = strchr(at, '\n');
    strlcpy(s, at, z ? KMIN((size_t)(z - at) + 1, sizeof s) : sizeof s);
    at = z ? z + 1 : at + strlen(at);
    out("step %d %s", ++step_no, s);
    remember();
    next = clock_ms() + 150;
    right = 0;
    if (is(s, "shot", &a)) shot();
    else if (is(s, "wait", &a)) next = clock_ms() + (uint64_t)KCLAMP(kstrtol(a, 0, 10), 0, 3000);
    else if (is(s, "clock", &a)) { strlcpy(clock_text, a, sizeof clock_text); tray(); }
    else if (is(s, "click", &a) || is(s, "rightclick", &a) || is(s, "hover", &a)) {
        char *e;
        long x = kstrtol(a, &e, 10), y = kstrtol(e, &e, 10);
        right = s[0] == 'r';
        if (k_isdigit((uint8_t)*a) && !*e) { mx = (int)x; my = (int)y; }
        else {
            int hit = -1;
            for (int i = 0; i < ntx; i++) if (shown(i) && (!strcasecmp(tx[i].s, a) || (hit < 0 && !strncasecmp(tx[i].s, a, strlen(a))))) hit = i;
            if (hit >= 0) { mx = ly[tx[hit].id].x + tx[hit].x + tx[hit].w / 2; my = ly[tx[hit].id].y + tx[hit].y + tx[hit].h / 2; }
            else if (!strcasecmp(a, "start") && nstart) { mx = start_x; my = start_y; }
            else { out("fail %d nothing with \"%s\" on it is shown: click X Y goes too", step_no, a); dv_exit_group(0); }
        }
        mouse(0, 0);
        if (s[0] != 'h') { doing = 2; next = clock_ms() + 30; }
    } else if (is(s, "type", &a)) for (; *a; a++) key(0, (uint8_t)*a);
    else if (is(s, "key", &a)) key(!strcasecmp(a, "enter") ? KEY_ENTER : !strcasecmp(a, "esc") || !strcasecmp(a, "escape") ? KEY_ESC : !strcasecmp(a, "down") ? KEY_DOWN : !strcasecmp(a, "up") ? KEY_UP : KEY_TAB, !strcasecmp(a, "enter") ? '\n' : 0);
    else { out("fail %d the desktop knows the steps click LABEL, click X Y, rightclick, hover, type, key, wait, shot and clock TEXT", step_no); dv_exit_group(0); }
}

/* ------------------------------------------------------------ in the place of the system calls */
int dv_open(const char *path, int flags, int mode)
{
    if (!strcmp(path, "/dev/shell")) {
        char *e;
        const char *s = dv_getenv("APPKIT_LOOK");
        at = s ? (kstrtol(s, &e, 10), *e ? e + 1 : e) : "";
        app_kit_text = seen;
        return FD;
    }
    if (!strncmp(path, "/dev/dvsession", 14) || !strcmp(path, "/tmp/.dv-shell-autostart")) return -2;
    return r_open(path, flags, mode);
}
long dv_read(int fd, void *buf, size_t n)
{
    if (fd != FD) return r_read(fd, buf, n);
    size_t k = 0;
    while (k + 8 <= nq) { uint32_t l = g32(q + k + 4); if (k + 8 + l > n) break; k += 8 + l; }
    memcpy(buf, q, k);
    memmove(q, q + k, nq - k);
    nq -= k;
    return k ? (long)k : -11;
}
long dv_write(int fd, const void *buf, size_t n)
{
    if (fd != FD) return r_write(fd, buf, n);
    for (size_t o = 0; o < n; ) {
        size_t k = KMIN(n - o, sizeof in - nin);
        memcpy(in + nin, (const uint8_t *)buf + o, k);
        nin += k;
        o += k;
        while (nin >= 8 && nin >= 8 + (size_t)g32(in + 4)) {
            uint32_t l = g32(in + 4);
            if (g32(in) == SHQ_BUTTONS && l >= 28 && g32(in + 12) == 1) { nstart = 1; start_x = (int)(g32(in + 20) + g32(in + 28) / 2); start_y = (int)(g32(in + 24) + g32(in + 32) / 2); }
            request(g32(in), in + 8, l);
            memmove(in, in + 8 + l, nin - 8 - l);
            nin -= 8 + l;
        }
    }
    return (long)n;
}
int dv_poll(struct dv_pollfd *f, int n, int ms)
{
    int me = -1;
    for (int i = 0; i < n; i++) if (f[i].fd == FD) me = i;
    if (me < 0) return r_poll(f, n, ms);
    if (!nq) {
        uint64_t t = clock_ms();
        if (up && !next) next = t + 500;
        if (up && t >= next) step();
        else dv_sleep_ms(10);
    }
    for (int i = 0; i < n; i++) f[i].revents = 0;
    if (nq) f[me].revents = DV_POLLIN;
    return nq != 0;
}
void *dv_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    if (fd != FD) return r_mmap(addr, len, prot, flags, fd, off);
    long id = off >> SH_LAYER_SPAN_SHIFT;
    return id > 0 && id < 128 && ly[id].px ? (void *)ly[id].px : (void *)-1;
}
int dv_munmap(void *addr, size_t len) { return r_munmap(addr, len); }
