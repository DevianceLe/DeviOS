/* dv_login.c -- /usr/bin/dv-login (docs/accounts.md).
 *   dv-login --screen W H    the sign-in screen's painter: dv-compositor starts it, with its socket as fd 0 and the
 *                            picture's memory as fd 3 (lock_proto.h).  It decides nothing and is never told a key.
 *   dv-login --lock | --signout | --switch    asks the compositor (user/comp/lock.c) to lock, to sign the account on
 *                            the screen out, or to show the accounts (Switch account)
 *   dv-login --check         the password code's own check (RFC 7914's examples) and its speed
 * The scene is always the Purple look's dusk, whatever the computer's or the account's look: the boot animation's
 * horizon and grid under a violet night sky that moves slowly (login_bg.c).  The widgets are drawn on two pictures, on
 * black and on white, and the sky shows through them by what the two say, so the sky moves without them being drawn
 * again.  After 30 s without input the web page of login.idle_url is drawn full screen by DeviOS's own browser engine
 * (user/browser) until a key or a click; the sky stands still meanwhile, and while the screen is off. */
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "ui_priv.h"
#include "dvsys.h"
#include "browser.h"
#include "login_auth.h"
#include "login_pic.h"
#include "accounts.h"
#include "lock_proto.h"
#include "ui_palette.h"     /* Purple: the letters' discs turned to its hue */
#include "login_bg.h"
#include "machcolor.h"       /* machine-color: the computer's own colour, by its name */
#include "devsnd.h"          /* startup-sound: SND_EV_LATE */

/* lib/ui's scale for every face (the scaling branch): without it the faces are swapped for larger ones here */
void ui_set_scale(int pct) __attribute__((weak));

/* ------------------------------------------------------------------ the scene */
static int W, H, hy;
static uint32_t *cv, *out, *lay[2];     /* the widgets' picture at hand; what the compositor shows; on black, on white */
static int plane;                        /* which of lay[] cv is */
static ui_gc g;
static struct lock_view v;
static struct la_conf conf;
static struct acct ac[ACCT_MAX];
static int nac;
static uint32_t ac_gen = ~0u;
static uint32_t *pics[ACCT_MAX];
static int pic_s;
static char host[64];
static int dark = 1, sc = 100;
static uint32_t accent = UI_PAL_PURPLE;
static uint32_t machine = MC_TEAL;      /* machine-color: the computer's own colour (its name's dot and band) */

/* the colours: the Purple look's dusk (kernel/ui_palette.h), the text a little brighter for reading over the sky;
 * the first eight are the scene's (login_bg.c draws it) */
struct pal { uint32_t sky0, sky1, glow, star, ground, ground_near, grid, horizon, text, text2, dim, warn, bad, field, field_off,
             frame, btn, btn_hot, shadow; };
static const struct pal P_DUSK = { 0x0B0618, 0x261248, 0xA060F0, 0xF2E8FF, 0x0E071C, 0x3C1760, 0xA855D9, 0xE6C4FF, 0xF7F2FF,
                                   0xDCD0F2, 0xAE9FD0, 0xF2D9A6, 0xFFB59A, 0x1E1430, 0x1E1430, 0xD9B8FF, 0x2A1F40, 0x46306E, 0x0A0614 };
static const struct pal *pl = &P_DUSK;
static int turn_dh, turn_k = 256;                                    /* Purple: the letters' discs turned to its hue */

static int S(int x) { return x * sc / 100; }
static const struct font *face(int role)
{
    if (ui_set_scale || sc < 150) return ui_font(role);
    return ui_font(role == UI_FONT_BODY || role == UI_FONT_SMALL ? UI_FONT_HEADING : role == UI_FONT_BOLD ? UI_FONT_HEADING :
                   role == UI_FONT_HEADING ? UI_FONT_TITLE : role);
}

/* ------------------------------------------------------------------ drawing */
static struct ui_rect dirty;
static void back(struct ui_rect r)          /* nothing drawn in r (the sky shows there again); r goes out with the next flush */
{
    struct ui_rect all = { 0, 0, W, H };
    if (!ui_rect_isect(&r, &r, &all)) return;
    for (int y = r.y; y < r.y + r.h; y++) memset(cv + (size_t)y * (size_t)W + (size_t)r.x, plane ? 0xFF : 0, (size_t)r.w * 4);
    if (dirty.w) ui_rect_union(&dirty, &r);
    else dirty = r;
}

static void say(const void *m, size_t n)
{
    const uint8_t *b = m;
    while (n) {
        long r = dv_write(0, b, n);
        if (r == -4 || r == -11) { if (r == -11) dv_sleep_ms(2); continue; }
        if (r <= 0) dv_exit_group(0);                                /* the compositor went: nothing to draw for */
        b += r;
        n -= (size_t)r;
    }
}

/* what changed, the widgets' (dirty) and the sky's (moved), into the compositor's picture.  One LM_DAMAGE: r[0] all of it
 * (a compositor before the moving sky takes only that), r[1..] each part (lock.c takes those when there are any) */
static struct lbg_list moved;
static void flush(void)
{
    struct lock_msg m;
    memset(&m, 0, sizeof m);
    m.type = LM_DAMAGE;
    m.seq = v.seq;
    if (v.idle) {                                                    /* the web page: lay[0] as it is */
        if (dirty.w) gfx_copy_rect(out, W, cv, W, &dirty);
        m.r[0] = (struct lock_rect){ dirty.x, dirty.y, dirty.w, dirty.h };
    } else {
        struct ui_rect u = { 0, 0, 0, 0 };
        if (dirty.w) lbg_add(&moved, dirty);
        for (int i = 0; i < moved.n; i++) {
            struct ui_rect *r = &moved.r[i];
            lbg_compose(out, lay[0], lay[1], r);
            if (u.w) ui_rect_union(&u, r);
            else u = *r;
            m.r[1 + i] = (struct lock_rect){ r->x, r->y, r->w, r->h };
        }
        m.r[0] = (struct lock_rect){ u.x, u.y, u.w, u.h };
    }
    moved.n = 0;
    say(&m, sizeof m);
    dirty.w = 0;
}

static void plane_set(int k)                                         /* draw on the picture on black (0) or on white (1) */
{
    plane = k;
    cv = lay[k];
    gfx_gc_init(&g, cv, W, W, H, 0);
}

/* text grown num/den times, with sharp edges: the clock is larger than the largest face */
static void big_text(int cx, int y, const char *s, int num, int den, uint32_t rgb)
{
    const struct font *f = ui_font(UI_FONT_TITLE);
    int w = ui_text_width(f, s, -1) + 4, h = f->line_h + 2;
    uint32_t *t = kcalloc((size_t)w * (size_t)h, 4);
    if (!t) return;
    ui_gc tg;
    gfx_gc_init(&tg, t, w, w, h, 1);
    ui_text(&tg, f, 2, 1, s, -1, 0xFFFFFFFFu);
    int ow = w * num / den, oh = h * num / den, x0 = cx - ow / 2;
    for (int j = 0; j < oh; j++) {
        int gy = j * 256 * den / num, iy = gy >> 8, ay = gy & 255;
        if (y + j < 0 || y + j >= H || iy >= h - 1) continue;
        for (int i = 0; i < ow; i++) {
            int gx = i * 256 * den / num, ix = gx >> 8, ax = gx & 255;
            if (x0 + i < 0 || x0 + i >= W || ix >= w - 1) continue;
            const uint32_t *p = t + iy * w + ix;
            int a = ((int)(p[0] >> 24) * (256 - ax) + (int)(p[1] >> 24) * ax) * (256 - ay) +
                    ((int)(p[w] >> 24) * (256 - ax) + (int)(p[w + 1] >> 24) * ax) * ay;
            a = ((a >> 16) - 128) * num / den + 128;
            if (a <= 0) continue;
            uint32_t *d = &cv[(size_t)(y + j) * (size_t)W + (size_t)(x0 + i)];
            *d = gfx_mix(*d, rgb, a > 255 ? 256 : a);
        }
    }
    kmfree(t);
}

static void text_c(int cx, int y, const struct font *f, const char *s, ui_color c)
{
    int w = ui_text_width(f, s, -1);
    if (dark) ui_text(&g, f, cx - w / 2, y + 1, s, -1, UI_ARGB(150, 2, 14, 16));
    ui_text(&g, f, cx - w / 2, y, s, -1, c);
}

static int clock_shown = -1, clock_bottom;
static void draw_clock(int force)
{
    struct clock_tm tm;
    char t[24], d[64];
    clock_localtime(clock_time(), &tm);
    int now = tm.hour * 60 + tm.min;
    if (!force && now == clock_shown) return;
    clock_shown = now;
    int num = (H >= 900 ? 5 : 3) * sc / 100, y = H * 7 / 100, h = (ui_font(UI_FONT_TITLE)->line_h + 2) * num / 2;
    struct ui_rect r = { W / 2 - S(420), y - 4, S(840), h + face(UI_FONT_HEADING)->line_h + 16 };
    clock_bottom = r.y + r.h;
    back(r);
    clock_fmt_time(t, sizeof t, &tm, 0);
    clock_strftime(d, sizeof d, "%A, %e %B %Y", &tm);
    big_text(W / 2, y, t, num, 2, pl->text);
    text_c(W / 2, y + h + 2, face(UI_FONT_HEADING), d, UI_HEX(pl->text2));
}

/* the computer's name, as /etc/hostname has it; its dot and a band under it in the computer's own colour (machine-color:
 * the scene stays Purple's, the band tells the machines apart) */
static void draw_host(void)
{
    const struct font *f = face(UI_FONT_HEADING);
    struct ui_rect r = { 24, 20, S(600), f->line_h + 12 + S(8) };
    back(r);
    int tw = ui_text_width(f, host, -1), ty = 28 + S(5) - f->line_h / 2;
    if (tw > S(560)) tw = S(560);
    ui_fill_round(&g, 32, 28, S(10), S(10), S(5), UI_HEX(machine));
    if (dark) ui_text(&g, f, 32 + S(22), ty + 1, host, -1, UI_ARGB(150, 2, 14, 16));
    ui_text(&g, f, 32 + S(22), ty, host, -1, UI_HEX(pl->text));
    ui_fill_round(&g, 32, ty + f->line_h + S(3), S(22) + tw, S(4), S(2), UI_HEX(machine));
}

static char net_shown[64];
static void draw_net(int force)
{
    void *d = 0;
    size_t n = 0;
    const char *s = "Not connected";
    if (!vfs_read_all("/proc/net/route", &d, &n, 16384) && d)
        for (char *l = strchr(d, '\n'); l && l[1]; l = strchr(l + 1, '\n')) {
            char *t = strchr(l + 1, '\t');
            if (t && !strncmp(t + 1, "00000000", 8)) s = l[1] == 'w' ? "Connected by Wi-Fi" : "Connected by cable";
        }
    kmfree(d);
    if (!force && !strcmp(s, net_shown)) return;
    strlcpy(net_shown, s, sizeof net_shown);
    const struct font *f = face(UI_FONT_BODY);
    int x = 32, y = H - 32 - S(20);
    struct ui_rect r = { x - 4, y - S(14), S(360), S(48) };
    back(r);
    int on = s[0] == 'C';
    for (int i = 0; i < 3; i++)                                      /* three bars, or their outlines */
        if (on) ui_fill_round(&g, x + S(i * 9), y + S(12 - i * 5), S(6), S(6 + i * 5), 2, UI_HEX(pl->frame));
        else ui_frame_round(&g, x + S(i * 9), y + S(12 - i * 5), S(6), S(6 + i * 5), 2, 1, UI_HEX(pl->dim));
    ui_text(&g, f, x + S(38), y + S(9) - f->line_h / 2, s, -1, UI_HEX(pl->text2));
}

static struct lock_rect place[LP_N], place_sent[LP_N];

static void button(int id, int x, int y, int w, int h, const char *label, int strong)
{
    int hot = v.hover == id, foc = v.focus == id, arm = v.armed == id;
    ui_color c = arm ? UI_ARGB(235, 0xB9, 0x5B, 0x3E) : strong ? (hot ? gfx_mix(accent, 0xFFFFFF, 50) : UI_HEX(accent)) :
                 hot ? UI_ARGB(225, (pl->btn_hot >> 16) & 255, (pl->btn_hot >> 8) & 255, pl->btn_hot & 255) :
                       UI_ARGB(dark ? 170 : 220, (pl->btn >> 16) & 255, (pl->btn >> 8) & 255, pl->btn & 255);
    const struct font *f = face(strong ? UI_FONT_BOLD : UI_FONT_BODY);
    ui_fill_round(&g, x, y, w, h, S(10), c);
    if (foc) ui_frame_round(&g, x - 3, y - 3, w + 6, h + 6, S(12), 2, UI_HEX(pl->frame));
    int tw = ui_text_width(f, label, -1);
    ui_text(&g, f, x + (w - tw) / 2, y + (h - f->line_h) / 2, label, -1, strong || arm ? UI_HEX(0xFFFFFF) : UI_HEX(pl->text));
    place[id] = (struct lock_rect){ x, y, w, h };
}

static void pic_draw(int i, int cx, int y0, int s)                   /* the account's disc, s x s, scaled from pics[i] */
{
    if (i < 0 || i >= nac || !pics[i]) return;
    for (int y = 0; y < s; y++)
        for (int x = 0; x < s; x++) {
            int sx0 = x * pic_s / s, sx1 = (x + 1) * pic_s / s, sy0 = y * pic_s / s, sy1 = (y + 1) * pic_s / s;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sy1 <= sy0) sy1 = sy0 + 1;
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0, nn = 0;          /* the mean of what it covers: a photo stays smooth */
            for (int j = sy0; j < sy1 && j < pic_s; j++)
                for (int k = sx0; k < sx1 && k < pic_s; k++) {
                    uint32_t q = pics[i][j * pic_s + k], qa = q >> 24;
                    sa += qa; sr += (q >> 16 & 255) * qa; sg += (q >> 8 & 255) * qa; sb += (q & 255) * qa; nn++;
                }
            if (!nn || !sa) continue;
            uint32_t a = sa / nn, p = (sr / sa) << 16 | (sg / sa) << 8 | (sb / sa);
            int px = cx - s / 2 + x, py = y0 + y;
            if (!a || px < 0 || py < 0 || px >= W || py >= H) continue;
            uint32_t *d = &cv[(size_t)py * (size_t)W + (size_t)px];
            *d = gfx_mix(*d, p & 0xFFFFFF, (int)a + (a > 127));
        }
}

static void accts_read(void)
{
    if (ac_gen == v.gen) return;
    ac_gen = v.gen;
    nac = acct_load(ac, ACCT_MAX);
    for (int i = 0; i < nac; i++) {
        if (!pics[i]) pics[i] = kmalloc((size_t)pic_s * (size_t)pic_s * 4);
        char pb[96];
        const char *pic = acct_picture(&ac[i], "letter", pb, sizeof pb);   /* its photo (a circle), or a drawn one */
        if (pics[i]) login_pic_render(pics[i], pic_s, pic, ac[i].name);
        if (pics[i] && pic[0] != '/' && (turn_dh || turn_k < 256))   /* Purple: the drawn discs too, never a photo */
            for (int k = 0; k < pic_s * pic_s; k++) pics[i][k] = (pics[i][k] & 0xFF000000u) | ui_pal_turn(pics[i][k], turn_dh, turn_k);
    }
}

static void say_lines(int cx, int y, const char *m, const char *m2, ui_color c)
{
    const struct font *f = face(UI_FONT_BODY);
    if (*m) text_c(cx, y, f, m, c);
    if (*m2) text_c(cx, y + f->line_h + 4, f, m2, c);
}

static void draw_pick(int top)
{
    const struct font *fh = face(UI_FONT_HEADING), *f = face(UI_FONT_BODY);
    int ts = S(H >= 900 ? 120 : 96), tw = ts + S(70), gap = S(28), n = nac > LOCK_ACCTS ? LOCK_ACCTS : nac;
    int x0 = W / 2 - (n * tw + (n - 1) * gap) / 2;
    text_c(W / 2, top, fh, "Who is signing in?", UI_HEX(pl->text));
    int y = top + fh->line_h + S(28);
    for (int i = 0; i < n; i++) {
        int x = x0 + i * (tw + gap), cx = x + tw / 2, hot = v.hover == LP_ACCT + i, foc = v.focus == LP_ACCT + i;
        int th = ts + S(24) + fh->line_h + f->line_h + S(14);
        if (hot || foc) ui_fill_round(&g, x, y - S(10), tw, th, S(16), UI_ARGB(dark ? 120 : 160, (pl->btn_hot >> 16) & 255, (pl->btn_hot >> 8) & 255, pl->btn_hot & 255));
        if (foc) ui_frame_round(&g, x - 2, y - S(12), tw + 4, th + 4, S(18), 2, UI_HEX(pl->frame));
        pic_draw(i, cx, y, ts);
        gfx_ring(&g, cx * 2, (y + ts / 2) * 2, ts + 6, 4, UI_ARGB(200, (accent >> 16) & 255, (accent >> 8) & 255, accent & 255));
        text_c(cx, y + ts + S(12), fh, ac[i].name, UI_HEX(pl->text));
        if (v.signed_in & (1u << i)) text_c(cx, y + ts + S(14) + fh->line_h, f, "signed in", UI_HEX(pl->dim));
        place[LP_ACCT + i] = (struct lock_rect){ x, y - S(10), tw, th };
    }
}

static void draw_middle(void)
{
    const struct font *f = face(UI_FONT_BODY), *fh = face(UI_FONT_HEADING);
    int cx = W / 2, fw = S(360), fhh = S(46), ps = S(H >= 900 ? 128 : 96);
    int top = KMAX(H * 30 / 100, clock_bottom + S(24));
    struct ui_rect r = { cx - S(560), top - S(20), S(1120), H - S(110) - (top - S(20)) };
    char b[160], b2[160];
    back(r);
    memset(place, 0, sizeof place);
    if (v.mode == LV_PICK) draw_pick(top);
    else {
        int y0 = top, yn = y0 + ps + S(14), yf = yn + fh->line_h + S(18), ym = yf + fhh + S(14);
        pic_draw(v.sel, cx, y0, ps);
        gfx_ring(&g, cx * 2, (y0 + ps / 2) * 2, ps + 6, 4, UI_ARGB(200, (accent >> 16) & 255, (accent >> 8) & 255, accent & 255));
        text_c(cx, yn, fh, v.sel >= 0 && v.sel < nac ? ac[v.sel].name : "", UI_HEX(pl->text));
        const char *m = "", *m2 = "";
        ui_color mc = UI_HEX(pl->text2);
        int typed = v.mode == LV_PASS || v.mode == LV_NEW1 || v.mode == LV_NEW2;
        if (typed) {
            int off = v.state == LS_WAIT || v.state == LS_CHECKING || v.state == LS_SAVING;
            const char *hint = v.mode == LV_NEW1 ? "New password" : v.mode == LV_NEW2 ? "The same again" : "Password";
            place[LP_FIELD] = (struct lock_rect){ cx - fw / 2, yf, fw - fhh, fhh };
            ui_fill_round(&g, cx - fw / 2, yf, fw, fhh, S(12), UI_ARGB(off ? 150 : 225, (pl->field >> 16) & 255, (pl->field >> 8) & 255, pl->field & 255));
            int bad = v.state == LS_WRONG || v.state == LS_DIFFER || v.state == LS_SHORT || v.state == LS_FAILED;
            ui_frame_round(&g, cx - fw / 2, yf, fw, fhh, S(12), v.focus == LP_FIELD ? 2 : 1,
                           bad ? UI_HEX(pl->bad) : v.focus == LP_FIELD ? UI_HEX(pl->frame) : UI_HEX(pl->dim));
            int n = v.dots > 20 ? 20 : v.dots, x = cx - fw / 2 + S(20), dot = S(13);
            if (!n && !off) ui_text(&g, f, x - 4, yf + (fhh - f->line_h) / 2, hint, -1, UI_HEX(pl->dim));
            if (v.state == LS_CHECKING || v.state == LS_SAVING) ui_text(&g, f, x - 4, yf + (fhh - f->line_h) / 2, "One moment...", -1, UI_HEX(pl->text2));
            for (int i = 0; i < n; i++) gfx_circle(&g, (x + 4 + i * dot) * 2, (yf + fhh / 2) * 2, S(9), UI_HEX(pl->text));
            if (v.focus == LP_FIELD && !off) ui_fill(&g, n ? x + 4 + n * dot - 4 : x - 7, yf + S(12), 2, fhh - S(24), UI_HEX(pl->frame));
            int ax = cx + fw / 2 - fhh;                              /* the arrow */
            ui_fill_round(&g, ax + 5, yf + 5, fhh - 10, fhh - 10, S(9), off || !v.dots ? gfx_mix(accent, pl->field, 150) : v.hover == LP_GO ? gfx_mix(accent, 0xFFFFFF, 50) : UI_HEX(accent));
            if (v.focus == LP_GO) ui_frame_round(&g, ax + 2, yf + 2, fhh - 4, fhh - 4, S(11), 2, UI_HEX(pl->frame));
            gfx_chevron(&g, ax + fhh / 2, yf + fhh / 2, S(12), 2, UI_HEX(0xFFFFFF));
            place[LP_GO] = (struct lock_rect){ ax, yf, fhh, fhh };
        } else if (v.mode == LV_NONE) button(LP_GO, cx - S(110), yf, S(220), fhh, v.first ? "Sign in" : "Unlock", 1);
        if (v.mode == LV_DAMAGED) {
            m = "The password file of this account is damaged, so it cannot sign in.";
            m2 = "Sign in with another administrator account.";
            mc = UI_HEX(pl->warn);
        } else if (v.armed) {
            if (v.others == 1 && v.other >= 0 && v.other < nac) ksnprintf(b, sizeof b, "%s is still signed in; their unsaved work may be lost.", ac[v.other].name);
            else if (v.others > 1) ksnprintf(b, sizeof b, "%d accounts are still signed in; their unsaved work may be lost.", v.others);
            else ksnprintf(b, sizeof b, v.busy == 1 ? "One program is open." : "%d programs are open.", v.busy);
            m = b;
            m2 = v.armed == LP_RESTART ? "Press again to restart." : "Press again to shut down.";
            mc = UI_HEX(pl->warn);
        } else if (v.state == LS_WAIT) {
            if (v.wait_s >= 120) ksnprintf(b, sizeof b, "Too many wrong tries. Try again in %d minutes.", (v.wait_s + 59) / 60);
            else ksnprintf(b, sizeof b, "Too many wrong tries. Try again in %d seconds.", v.wait_s);
            m = b;
            mc = UI_HEX(pl->warn);
        } else if (v.state == LS_WRONG) { m = "That is not the password."; mc = UI_HEX(pl->bad); }
        else if (v.state == LS_SHORT) { m = "That is too short. Use at least 4 characters."; mc = UI_HEX(pl->bad); }
        else if (v.state == LS_DIFFER) { m = "The two passwords were not the same."; m2 = "Choose one again."; mc = UI_HEX(pl->bad); }
        else if (v.state == LS_FAILED) { m = "The password could not be kept. Try again."; mc = UI_HEX(pl->bad); }
        else if (v.state == LS_SAVING) m = "Keeping your password...";
        else if (v.state == LS_RENEW) { m = "That was right. Now choose a new password."; m2 = "It is asked for at every sign-in from now on."; }
        else if (v.mode == LV_NEW1) {
            m = v.first ? "Welcome. Choose a password for this account." : "Choose a new password.";
            m2 = "It is asked for at every sign-in. At least 4 characters.";
        } else if (v.mode == LV_NEW2) m = "Type the same password again, to be sure.";
        else if (v.mode == LV_PASS && v.caps) m = "Caps Lock is on.";
        (void)b2;
        say_lines(cx, ym, m, m2, mc);
        if (v.back) {
            const char *t = "Other account";
            int bw = ui_text_width(f, t, -1) + S(36);
            button(LP_BACK, cx - bw / 2, ym + 2 * (f->line_h + 4) + S(12), bw, S(36), t, 0);
        }
    }
    int bw = S(132), bh = S(40), by = H - 32 - bh, bx = W - 32 - 3 * bw - 2 * S(14);
    back((struct ui_rect){ bx - 8, by - 8, 3 * bw + 2 * S(14) + 16, bh + 16 });
    button(LP_LARGER, bx, by, bw, bh, v.scale > 100 ? "Normal text" : "Larger text", 0);
    button(LP_RESTART, bx + bw + S(14), by, bw, bh, "Restart", 0);
    button(LP_OFF, bx + 2 * (bw + S(14)), by, bw, bh, "Shut down", 0);
}

static void places(void)
{
    struct lock_msg m;
    if (!memcmp(place, place_sent, sizeof place)) return;
    memcpy(place_sent, place, sizeof place);
    memset(&m, 0, sizeof m);
    m.type = LM_PLACES;
    m.seq = v.seq;
    memcpy(m.r, place, sizeof place);
    say(&m, sizeof m);
}

/* ------------------------------------------------------------------ the web page while nobody signs in */
static struct br_page *web;
static volatile int web_state;                                       /* 0 none, 1 loading, 2 ready, 3 failed */
static uint64_t web_t;

static void web_load(void *arg)
{
    (void)arg;
    struct br_page *p = br_page_load(conf.idle_url, W, 0);
    if (p && br_page_layout(p, W)) { br_page_free(p); p = 0; }
    if (p) for (struct br_img *im = p->imgs; im; im = im->next) br_page_load_image(p, im);
    if (p && p->lay) br_layout_scale_images(p->lay);
    if (web) br_page_free(web);
    web = p;
    __asm__ volatile("" ::: "memory");
    web_state = p ? 2 : 3;
}

static void web_draw(void)
{
    struct ui_rect all = { 0, 0, W, H };
    ui_fill(&g, 0, 0, W, H, UI_HEX(0xFFFFFF));
    if (web_state == 2 && web && web->lay) br_paint(web->lay, &g, 0, 0, W, H);
    else {
        const struct font *f = face(UI_FONT_HEADING);
        text_c(W / 2, H / 2 - f->line_h, f, web_state == 3 ? "The page could not be loaded." : "Loading the page...", UI_HEX(0x355A5A));
    }
    dirty = all;
}

/* the look: always Purple's dusk ("login screen needs to be purple"), whatever the computer's
 * or the chosen account's look; sel is kept for the callers.  The toolkit's own theme is still read (fonts, sizes). */
static void look_of(int sel)
{
    int dh, k;
    (void)sel;
    ui_theme_init();
    dark = 1;
    accent = UI_PAL_PURPLE;
    machine = mc_machine(0);
    pl = &P_DUSK;
    ui_pal_shift(0xA855D8, &dh, &k);
    turn_dh = dh;
    turn_k = k;
}

static void draw_all(void)
{
    struct ui_rect all = { 0, 0, W, H };
    back(all);
    draw_host();
    draw_clock(1);
    draw_net(1);
    draw_middle();
}

/* the power daemon turned the screen off: "bl N N 2" in /dev/dvpower (kernel/addons/power/powerd.c); looked at once a
 * second.  Without the file the screen counts as on. */
static int screen_off(uint64_t now)
{
    static uint64_t t;
    static int off;
    if (t && now - t < 1000) return off;
    t = now;
    char b[128];
    int f = dv_open("/dev/dvpower", DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
    long n = f < 0 ? f : dv_read(f, b, sizeof b - 1);
    if (f >= 0) dv_close(f);
    off = 0;
    if (n > 0) {
        b[n] = 0;
        char *s = strstr(b, "\nbl ");
        if (s) {
            int k = 0;
            for (s += 4; *s && *s != '\n'; s++) if (*s == ' ') k++; else if (k == 2) { off = *s == '2'; break; }
        }
    }
    return off;
}

/* the widgets, on both pictures: everything (full), the clock and the network line when they changed (looked at once a
 * second: tick), the middle when a new view came (mid) */
static void widgets(int full, int tick, int mid)
{
    char ns[64], n0[64];
    int cs = clock_shown, c0;
    strlcpy(ns, net_shown, sizeof ns);
    plane_set(0);
    if (full) draw_all();
    else {
        if (tick) { draw_clock(0); draw_net(0); }
        if (mid) draw_middle();
    }
    c0 = clock_shown;
    strlcpy(n0, net_shown, sizeof n0);
    plane_set(1);
    if (full) draw_all();
    else {
        if (clock_shown != cs) draw_clock(1);
        if (strcmp(net_shown, ns)) draw_net(1);
        if (mid) draw_middle();
    }
    plane_set(0);
    if (clock_shown != c0) draw_clock(1);                           /* the minute turned between the two */
    if (strcmp(net_shown, n0)) draw_net(1);
}

/* ------------------------------------------------------------------ machine-color: the panel rises out of the sea
 * At the start of the machine the boot intro hands over to this screen with its wave of the sun's light; the panel
 * (the accounts, the password, the buttons) then rises from below and fades in, the clock and the rest fade in with
 * it (RISE_MS).  It waits for the wave as dv-shell's arrival does (/proc/intro, user/shell/sh_arrive.c); any new view
 * (a key, a click) ends it; animations=0 or a later lock: none.
 * startup-sound: the startup sound starts with the rise (or at once with animations=0), as with dv-shell's arrival
 * (user/shell/sh_arrive.c: the cue, tried for CUE_TRY_MS, with how late it is). */
#define RISE_MS 800
static int rise_st;                     /* 0 none, 1 waiting for the wave, 2 rising */
static uint64_t rise_t0, rise_w0;

#define CUE_TRY_MS 2000
static int cue;                         /* 0 none, 1 to send, 2 sent or given up */
static uint64_t cue_t0;

static void cue_try(void)
{
    if (cue != 1) return;
    uint64_t late = clock_ms() - cue_t0;
    if (late > CUE_TRY_MS) { cue = 2; klog(KLOG_INFO, "login: startup sound: no dv-sound to cue"); return; }
    if (!sound_ready()) return;
    sound_play_event(SND_EV_LATE(SOUND_EV_BOOT, late));
    cue = 2;
    klog(KLOG_INFO, "login: startup sound cued (%u ms late)", (unsigned)late);
}

static void cue_arm(void)
{
    if (cue) return;
    cue = 1;
    cue_t0 = clock_ms();
    cue_try();
}

static int intro_state(int *since, int *fade)       /* /proc/intro: 0 rest, 1 wave, 2 done, -1 no file */
{
    void *d = 0;
    size_t n = 0;
    int s = -1;
    *since = 0;
    *fade = 800;
    if (vfs_read_all("/proc/intro", &d, &n, 512) || !d) return -1;
    for (char *l = d; l && *l; ) {
        if (!strncmp(l, "state ", 6)) s = !strncmp(l + 6, "rest", 4) ? 0 : !strncmp(l + 6, "wave", 4) ? 1 : 2;
        else if (!strncmp(l, "since ", 6)) *since = (int)kstrtol(l + 6, 0, 10);
        else if (!strncmp(l, "fade ", 5)) *fade = (int)kstrtol(l + 5, 0, 10);
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    return s;
}

static void rise_band(int *y0, int *y1)
{
    int top = KMAX(H * 30 / 100, clock_bottom + S(24));
    *y0 = top - S(20);
    *y1 = H - S(110);
}

static void rise_decide(void)
{
    int since, fade, s = intro_state(&since, &fade);
    if ((s == 2 && since > fade + 4000) || (s < 0 && clock_ms() > 90000)) return;     /* not a start of the machine */
    if (!ui_cur_theme.animations) { cue_arm(); return; }
    rise_st = 1;
    rise_w0 = clock_ms();
    int y0, y1;
    rise_band(&y0, &y1);
    lbg_rise(H, 0, y0, y1, 0);                                       /* under the sea until the wave */
}

static void rise_end(void)
{
    int y0, y1;
    rise_band(&y0, &y1);
    rise_st = 0;
    lbg_rise(0, 256, y0, y1, 256);
}

/* one step; 1: the whole screen is to be composed again */
static int rise_step(uint64_t now)
{
    int y0, y1;
    if (!rise_st) return 0;
    rise_band(&y0, &y1);
    if (rise_st == 1) {
        int since, fade, s = intro_state(&since, &fade);
        if (!(s < 0 || s == 2 || (s == 1 && since * 100 >= fade * 30) || (s == 0 && now - rise_w0 > 6000))) return 0;
        rise_st = 2;
        rise_t0 = now;
        cue_arm();
    }
    int t = (int)(now - rise_t0);
    if (t >= RISE_MS) { rise_end(); return 1; }
    int u = 1024 - t * 1024 / RISE_MS, e = 1024 - u * u / 1024 * u / 1024;
    lbg_rise((int)((int64_t)H * 16 / 100 * (1024 - e) / 1024), e / 4, y0, y1, KMIN(256, t * 256 / 500));
    return 1;
}

static int screen(int w, int h)
{
    size_t bytes = (size_t)w * (size_t)h * 4;
    if (w < 320 || h < 200 || w > 8192 || h > 8192) return 2;
    W = w;
    H = h;
    hy = H * 64 / 100;
    out = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, 3, 0);
    if (out == DV_MAP_FAILED || ((long)out < 0 && (long)out > -4096)) return 2;
    lay[0] = kmalloc(bytes);
    lay[1] = kmalloc(bytes);
    if (!lay[0] || !lay[1] || lbg_init(W, H, hy)) return 2;
    look_of(-1);                                                     /* Purple's dusk */
    ui_fonts_load();
    for (int r = 1; r <= 24; r++) gfx_corner(r);
    la_conf_load(&conf);
    la_hostname(host, sizeof host);
    pic_s = 192;
    plane_set(0);
    /* the first view decides what there is to draw */
    int have = 0, n = 0, shown = 0, was_idle = 0;
    uint64_t next = 0, tick_t = 0;
    static uint8_t in[sizeof(struct lock_view)];
    for (;;) {
        uint64_t now = clock_ms();
        int moving = shown && !v.idle && !screen_off(now);
        int wait = v.idle && web_state == 1 ? 200 : 1000;
        if (moving) wait = next > now ? (int)KMIN(next - now, (uint64_t)LBG_FRAME_MS) : 0;
        if ((rise_st && shown) || cue == 1) wait = 16;
        struct dv_pollfd p = { 0, DV_POLLIN, 0 };
        int r = dv_poll(&p, 1, wait);
        while (r > 0) {
            long k = dv_syscall(45, 0, (long)(in + n), (long)sizeof in - n, DV_MSG_DONTWAIT, 0, 0);     /* recvfrom */
            if (k == -11 || k == -4) break;
            if (k <= 0) return 0;                                    /* signed in, or the compositor went */
            n += (int)k;
            if (n < (int)sizeof in) continue;
            memcpy(&v, in, sizeof v);
            n = 0;
            have = 1;
            if (shown && rise_st) { rise_end(); struct ui_rect all = { 0, 0, W, H }; lbg_add(&moved, all); }   /* a key or a click: all at once */
        }
        if (!have) continue;
        int full = !shown;
        if (!shown && v.sel >= 0) {                                  /* an account chosen already: its discs */
            accts_read();
            look_of(v.sel);
            ac_gen = ~0u;
            accts_read();
        }
        if (v.scale != sc) {                                         /* Larger text: everything again, at the new size */
            sc = v.scale >= 100 && v.scale <= 200 ? v.scale : 100;
            if (ui_set_scale) ui_set_scale(sc);
            full = 1;
        }
        if (ac_gen != v.gen) { accts_read(); full = 1; }
        if (v.idle) {
            now = clock_ms();
            if (web_state != 1 && (!web_t || now - web_t > 60000)) {     /* again every minute while it is shown */
                web_t = now;
                web_state = 1;
                if (dv_thread_spawn(web_load, 0, 256 * 1024) < 0) web_state = 3;
            }
            static int drawn_state = -1;
            if (!was_idle || drawn_state != web_state) { drawn_state = web_state; plane_set(0); web_draw(); flush(); }
            was_idle = 1;
            places();
            continue;
        }
        if (was_idle) { was_idle = 0; full = 1; }
        now = clock_ms();
        int tick = full || now - tick_t >= 1000;
        if (tick) tick_t = now;
        widgets(full, tick, r > 0);
        places();
        if (!shown) {
            struct lock_msg m;
            struct ui_rect all = { 0, 0, W, H };
            rise_decide();
            lbg_compose(out, lay[0], lay[1], &all);
            dirty.w = 0;
            memset(&m, 0, sizeof m);
            m.type = LM_READY;
            m.seq = v.seq;
            say(&m, sizeof m);
            shown = 1;
            next = clock_ms() + LBG_FRAME_MS;
            continue;
        }
        if (moving && now >= next) {                                 /* the sky, one frame on */
            lbg_step(now, &moved);
            next = next + LBG_FRAME_MS > now ? next + LBG_FRAME_MS : now + LBG_FRAME_MS;
        }
        if (rise_step(clock_ms())) { struct ui_rect all = { 0, 0, W, H }; lbg_add(&moved, all); }
        cue_try();
        if (dirty.w || moved.n || r > 0) flush();
    }
}

/* ------------------------------------------------------------------ --check */
static int check(void)
{
    static const struct { const char *pw, *salt; uint32_t logn, r, p; uint8_t want[16]; } t[] = {      /* RFC 7914, 12 */
        { "", "", 4, 1, 1, { 0x77, 0xd6, 0x57, 0x62, 0x38, 0x65, 0x7b, 0x20, 0x3b, 0x19, 0xca, 0x42, 0xc1, 0x8a, 0x04, 0x97 } },
        { "password", "NaCl", 10, 8, 16, { 0xfd, 0xba, 0xbe, 0x1c, 0x9d, 0x34, 0x72, 0x00, 0x78, 0x56, 0xe7, 0x19, 0x0d, 0x01, 0xe9, 0xfe } },
        { "pleaseletmein", "SodiumChloride", 14, 8, 1, { 0x70, 0x23, 0xbd, 0xcb, 0x3a, 0xfd, 0x73, 0x48, 0x46, 0x1c, 0x06, 0xcd, 0x81, 0xfd, 0x38, 0xeb } } };
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        uint8_t o[64];
        uint64_t t0 = clock_ms();
        int rc = la_scrypt(t[i].pw, strlen(t[i].pw), t[i].salt, strlen(t[i].salt), t[i].logn, t[i].r, t[i].p, o, 64);
        int ok = !rc && la_equal(o, t[i].want, 16);
        klog(KLOG_INFO, "login: check %d %s %u ms", i + 1, ok ? "ok" : "WRONG", (unsigned)(clock_ms() - t0));
        bad |= !ok;
    }
    return bad;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--screen")) return screen((int)kstrtol(argv[2], 0, 10), (int)kstrtol(argv[3], 0, 10));
    if (argc > 1 && !strcmp(argv[1], "--check")) return check();
    static const char *const ask[][2] = { { "--lock", "lock" }, { "--signout", "signout" }, { "--switch", "switch" } };
    for (int i = 0; argc > 1 && i < 3; i++)
        if (!strcmp(argv[1], ask[i][0])) {
            int r = la_ask(ask[i][1]);
            if (r) klog(KLOG_ERR, "dv-login: the compositor could not be asked (%s): %s", ask[i][1], kstrerror(r));
            return r != 0;
        }
    klog(KLOG_INFO, "dv-login: --lock, --signout, --switch, --check (the accounts are in Settings > Accounts)");
    return 2;
}
