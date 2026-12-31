/* sh_vol.c -- the volume popup of dv-shell, and what the tray knows of the sound service.
 *
 * The output and its slider (the kernel's volume: the keys move the same one), which output, the programs that
 * have sound open with a volume and mute each, the input with its level, who records, and the way to the mixer.
 * It grows with its content; what does not fit scrolls (wheel beside the sliders, a drag of the content).
 * Everything but the first slider comes from dv-sound's /dev/snd/dvctl (docs/sound-control.md); without it the
 * popup is the first slider alone.  sounddevs: a chip of an output or input makes it the default (SCTL_SELECT, kept);
 * Settings > Sound has the order, the devices not connected and each program's own devices.
 * Markers: "volume: N rows", "volume: item K set N" (K: the kind, no names), "ui: quick \"<part>\" x,y,w,h". */
#include "sh.h"
#include "sndctl.h"

#define PAD    18
#define HEAD   44
#define FOOT   46
#define TX     68                       /* the tracks' left end */
#define MAXI   48
#define MAXP   160

/* ------------------------------------------------------------------ the sound service */
static int cfd = -1;
static uint64_t c_next;                 /* when to try it again */
static struct sctl_state cs;
static struct sctl_item it[MAXI];
static int nit;
static struct ui_layer *L;
static int btn_x;

int vp_fd(void) { return cfd; }
int vp_recording(void) { return cfd >= 0 ? cs.recording : 0; }

static void gone_service(void)
{
    if (cfd >= 0) dv_close(cfd);
    cfd = -1;
    c_next = wm_now() + 1000;
    nit = 0;
    if (cs.recording) tb_dirty();
    memset(&cs, 0, sizeof cs);
}

static int load(void)
{
    int was = cs.recording, n = nit;
    if (cfd < 0 || sctl_get_state(cfd, &cs) < 0) { gone_service(); return n != 0; }
    if (was != cs.recording) { tb_dirty(); ui_mk("volume: %d recording", cs.recording); }
    if (!L && !cs.recording) return 1;      /* nobody looks: the state is enough */
    if ((n = sctl_get_items(cfd, it, MAXI)) < 0) { gone_service(); return 1; }
    nit = n;
    return 1;
}

/* the programs that record: "Firefox", "Firefox and Discord", "Firefox and 2 more" */
void vp_recorders(char *b, size_t cap)
{
    const char *a[2] = { 0, 0 };
    int n = 0;
    b[0] = 0;
    for (int i = 0; i < nit; i++) if (it[i].kind == SCTL_APP && (it[i].flags & SCTLF_RECORDS)) { if (n < 2) a[n] = it[i].name; n++; }
    if (n == 1) strlcpy(b, a[0], cap);
    else if (n == 2) ksnprintf(b, cap, "%s and %s", a[0], a[1]);
    else if (n > 2) ksnprintf(b, cap, "%s and %d more", a[0], n - 1);
}

/* ------------------------------------------------------------------ the content: parts at y's from the top of the body */
enum { P_TRACK = 1, P_MUTE, P_CHIP, P_MIXER };
struct part { int kind, item, y, h, x, w; };       /* item: index in it[], -1: the first slider */
static struct part pt[MAXP];
static int npt, body_h, view_h, off, H;
static int hot = -1;
static int drag;                        /* P_*, or 100: the content */
static uint32_t drag_id;                /* 0: the first slider */
static int drag_v, sent_v, pan_y, pan_off;
static uint64_t sent_t;

static struct sctl_item *in_use(int kind) { for (int i = 0; i < nit; i++) if (it[i].kind == kind && (it[i].flags & SCTLF_IN_USE)) return &it[i]; return 0; }
static int count(int kind) { int n = 0; for (int i = 0; i < nit; i++) n += it[i].kind == kind; return n; }
static int listed(const struct sctl_item *t) { return t->kind == SCTL_APP && !(t->flags & SCTLF_ONLYREC) && (t->pid || (t->flags & SCTLF_PLAYS)); }
static uint32_t pid_of(const struct part *p) { return p->item < 0 ? 0 : it[p->item].id; }

static void add(int kind, int item, int x, int y, int w, int h) { if (npt < MAXP) pt[npt++] = (struct part){ kind, item, y, h, x, w }; }

/* the chips of a kind (outputs, inputs) from y: the new y */
static int chips(int kind, int y)
{
    const struct font *f = ui_font(UI_FONT_SMALL);
    int x = PAD;
    if (count(kind) < 2) return y;
    for (int i = 0; i < nit; i++) {
        if (it[i].kind != kind) continue;
        int w = ui_text_width(f, it[i].name, -1) + 24;
        if (w > QS_W - 2 * PAD) w = QS_W - 2 * PAD;
        if (x > PAD && x + w > QS_W - PAD) { x = PAD; y += 34; }
        add(P_CHIP, i, x, y, w, 28);
        x += w + 8;
    }
    return y + 38;
}

static void build(void)
{
    npt = 0;
    int y = chips(SCTL_OUTPUT, 4);
    add(P_MUTE, -1, PAD - 4, y + 22, 40, 36);
    add(P_TRACK, -1, TX, y + 22, QS_W - PAD - TX, 36);
    y += 70;
    int any = 0;
    for (int i = 0; i < nit; i++) {
        if (!listed(&it[i])) continue;
        if (!any++) y += 28;
        add(P_TRACK, i, TX, y + 18, QS_W - PAD - TX - 44, 30);
        add(P_MUTE, i, QS_W - PAD - 32, y + 16, 32, 32);
        y += 54;
    }
    struct sctl_item *in = in_use(SCTL_INPUT);
    if (count(SCTL_INPUT)) {
        y = chips(SCTL_INPUT, y + 30);
        if (in) {
            add(P_MUTE, (int)(in - it), PAD - 4, y + 22, 40, 36);
            add(P_TRACK, (int)(in - it), TX, y + 22, QS_W - PAD - TX, 36);
            y += 66;
        }
        if (cs.recording) y += 24;
    }
    body_h = y;
    struct sh_area a;                               /* multimon-taskbar: the monitor of the taskbar pressed */
    sh_pop_area(&a);
    int max = a.foot - a.y - 16 - HEAD - FOOT;
    view_h = body_h < max ? body_h : max;
    H = HEAD + view_h + FOOT;
    if (off > body_h - view_h) off = body_h - view_h;
    if (off < 0) off = 0;
    add(P_MIXER, -1, QS_W - PAD - 100, H - 38, 100, 28);
}

/* a part's rectangle in the popup; 0 when it is scrolled away */
static int rect(const struct part *p, struct ui_rect *r)
{
    *r = (struct ui_rect){ p->x, p->kind == P_MIXER ? p->y : HEAD + p->y - off, p->w, p->h };
    return p->kind == P_MIXER || (r->y >= HEAD - p->h / 2 && r->y + r->h <= HEAD + view_h + p->h / 2);
}

static void log_parts(void)
{
    static const char *const nm[5] = { "", "Volume", "Mute", "", "Mixer" };
    char b[64];
    for (int i = 0; i < npt; i++) {
        struct ui_rect r;
        if (!rect(&pt[i], &r)) continue;
        const struct sctl_item *t = pt[i].item < 0 ? 0 : &it[pt[i].item];
        const char *k = !t ? "" : t->kind == SCTL_APP ? strrchr(t->key, '/') : t->key;
        if (!t) strlcpy(b, nm[pt[i].kind], sizeof b);
        else ksnprintf(b, sizeof b, "%s %s", pt[i].kind == P_CHIP ? "Use" : nm[pt[i].kind], k ? k + (*k == '/') : t->key);
        ui_mk("ui: quick \"%s\" %d,%d,%d,%d", b, L->x + r.x, L->y + r.y, r.w, r.h);
    }
}

/* ------------------------------------------------------------------ paint */
static void app_icon(ui_gc *g, const struct sctl_item *t, int x, int y)
{
    for (int i = 0; i < sh_napps; i++)
        if (t->icon[0] && !strcmp(sh_apps[i].id, t->icon)) { sh_app_icon(g, &sh_apps[i], 24, x, y); return; }
    int ic = ui_app_theme_icon(t->icon);
    ui_icon(g, ic > 0 ? ic : UI_ICON_PROGRAM, 24, x, y);
}

void qs_mic(ui_gc *g, int x, int y, ui_color c, int muted)          /* 24x24 */
{
    ui_fill_round(g, x + 9, y + 3, 6, 11, 3, c);
    for (int i = 0; i < 3; i++) { ui_fill(g, x + 5 + i / 2, y + 10 + i * 2, 2, 3, c); ui_fill(g, x + 17 - i / 2, y + 10 + i * 2, 2, 3, c); }
    ui_fill_round(g, x + 7, y + 15, 10, 2, 1, c);
    ui_fill(g, x + 11, y + 17, 2, 3, c);
    ui_fill_round(g, x + 8, y + 20, 8, 2, 1, c);
    if (muted) for (int i = 0; i < 18; i++) ui_fill(g, x + 3 + i, y + 3 + i, 2, 2, UI_HEX(0xF0506E));
}

static int shown_v(const struct sctl_item *t)
{
    if (drag == P_TRACK && drag_id == (t ? t->id : 0)) return drag_v;
    return t ? t->volume : qs_volume();
}

static void paint(void)
{
    if (!L) return;
    ui_gc g;
    wm_layer_gc(L, &g);
    const struct font *f = ui_font(UI_FONT_BODY), *fs = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_cur_theme.accent, off_c = ui_color_of(UI_C_TEXT_DISABLED),
             red = UI_HEX(0xF0506E);
    int ready = sh_lv.known && sh_lv.ready;
    char b[96];
    qs_frame(&g, H, "Volume");
    struct ui_rect all = g.clip;
    gfx_gc_clip_l(&g, 0, HEAD, QS_W, view_h);
    int first_app = 1;
    for (int i = 0; i < npt; i++) {
        const struct part *p = &pt[i];
        struct ui_rect r;
        rect(p, &r);
        const struct sctl_item *t = p->item < 0 ? 0 : &it[p->item];
        int h = hot == i;
        if (p->kind == P_MIXER || r.y + r.h < HEAD - 40 || r.y > HEAD + view_h + 40) continue;
        if (p->kind == P_CHIP) {
            int use = (t->flags & SCTLF_IN_USE) != 0;
            ui_fill_round(&g, r.x, r.y, r.w, r.h, 8, use ? gfx_alpha(acc, 110) : h ? gfx_alpha(text, 34) : ui_color_of(UI_C_RAISED));
            if (use) ui_frame_round(&g, r.x, r.y, r.w, r.h, 8, 1, acc);
            struct ui_rect tr = { r.x + 10, r.y, r.w - 20, r.h };
            ui_text_box(&g, fs, tr, t->name, use ? text : dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        } else if (p->kind == P_MUTE) {
            int m = t ? t->muted : sh_lv.muted, on = t ? 1 : ready;
            ui_fill_round(&g, r.x, r.y, r.w, r.h, 10, h ? gfx_alpha(text, 34) : ui_color_of(UI_C_RAISED));
            if (m) ui_frame_round(&g, r.x, r.y, r.w, r.h, 10, 1, red);
            if (t && t->kind == SCTL_INPUT) qs_mic(&g, r.x + 8, r.y + 6, text, m);
            else qs_speaker(&g, r.x + (r.w - 24) / 2, r.y + (r.h - 24) / 2, on ? text : off_c, shown_v(t), m);
        } else {
            int app = t && t->kind == SCTL_APP, m = t ? t->muted : sh_lv.muted, on = t ? 1 : ready, v = shown_v(t), y = r.y - 18;
            if (app && first_app) { first_app = 0; ui_text(&g, fs, PAD, y - 24, "Programs", -1, dim); ui_fill(&g, PAD + 74, y - 16, QS_W - 2 * PAD - 74, 1, ui_color_of(UI_C_BORDER)); }
            if (app) app_icon(&g, t, PAD + 4, y + 18);
            const struct sctl_item *o = in_use(SCTL_OUTPUT);
            const char *nm = t ? t->name : o ? o->name : "Everything";
            if (!on) strlcpy(b, "No sound device", sizeof b);
            else if (m) strlcpy(b, "Muted", sizeof b);
            else ksnprintf(b, sizeof b, "%d%%", v);
            int bw = ui_text_width(fs, b, -1), right = r.x + r.w;
            struct ui_rect tr = { TX, y - 2, right - bw - 10 - TX, 20 };
            ui_text_box(&g, fs, tr, nm, app ? text : dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            ui_text(&g, fs, right - bw, y, b, -1, m ? red : text);
            qs_track(&g, r.x, r.w, r.y + r.h / 2, v, on, h, drag == P_TRACK && drag_id == (t ? t->id : 0), m, !app);
        }
    }
    if (count(SCTL_INPUT)) {                /* above the inputs: a line and the word; under them who records */
        int y = 0;
        for (int i = 0; i < npt && !y; i++) if (pt[i].item >= 0 && it[pt[i].item].kind == SCTL_INPUT) y = HEAD + pt[i].y - off - (pt[i].kind == P_CHIP ? 26 : 48);
        if (y) { ui_text(&g, fs, PAD, y, "Microphone", -1, dim); ui_fill(&g, PAD + 86, y + 8, QS_W - 2 * PAD - 86, 1, ui_color_of(UI_C_BORDER)); }
        if (cs.recording) {
            char who[80];
            vp_recorders(who, sizeof who);
            ksnprintf(b, sizeof b, "In use by %s", who);
            ui_fill_round(&g, PAD, HEAD + body_h - off - 18, 8, 8, 4, red);
            struct ui_rect tr = { PAD + 16, HEAD + body_h - off - 24, QS_W - 2 * PAD - 16, 20 };
            ui_text_box(&g, fs, tr, b, text, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        }
    }
    g.clip = all;
    if (body_h > view_h) {
        int th = view_h * view_h / body_h;
        ui_fill_round(&g, QS_W - 8, HEAD + (view_h - th) * off / (body_h - view_h), 4, th, 2, gfx_alpha(text, 90));
    }
    ui_fill(&g, 0, H - FOOT, QS_W, 1, ui_color_of(UI_C_BORDER));
    const struct part *mx = &pt[npt - 1];
    if (hot == npt - 1) ui_fill_round(&g, mx->x, mx->y, mx->w, mx->h, 8, gfx_alpha(text, 26));
    ui_text(&g, f, mx->x + mx->w - 12 - ui_text_width(f, "Mixer", -1), mx->y + (mx->h - f->line_h) / 2, "Mixer", -1, acc);
    if (cfd < 0) ui_text(&g, fs, PAD, H - 32, "The sound service is starting", -1, dim);
    wm_layer_damage(L);
}

/* ------------------------------------------------------------------ open, close, new content */
static struct ui_layer *layer(void)
{
    struct sh_area a;                               /* multimon-taskbar: on the monitor of the taskbar pressed */
    sh_pop_area(&a);
    int x = btn_x - QS_W / 2;
    if (x > a.x + a.w - 8 - QS_W) x = a.x + a.w - 8 - QS_W;
    if (x < a.x + 8) x = a.x + 8;
    struct ui_layer *l = wm_layer_new(LK_START, x, a.foot - 8 - H, QS_W, H, 0);
    if (l) { l->radius = UI_START_R; l->shadow = GFX_SH_ACTIVE; l->visible = 1; }
    return l;
}

/* the content changed: another height is another layer */
static void renew(void)
{
    if (!L) return;
    int h = H, n = npt;
    build();
    if (hot >= npt) hot = -1;
    if (H != h) {
        struct ui_layer *old = L, *l = layer();
        if (l) { L = l; paint(); wm_layer_free(old); }
        else H = h;
    } else paint();
    if (H != h || npt != n) { ui_mk("volume: %d rows", npt); log_parts(); }
}

int vp_is_open(void) { return L != 0; }

void vp_open(int cx)
{
    if (L) return;
    btn_x = cx;
    off = 0;
    hot = -1;
    drag = 0;
    if (cfd >= 0) { int n = sctl_get_state(cfd, &cs) < 0 ? -1 : sctl_get_items(cfd, it, MAXI); if (n < 0) gone_service(); else nit = n; }
    build();
    if (!(L = layer())) return;
    paint();
    struct ui_rect to = { L->x, L->y, L->w, L->h }, from = { L->x, L->y + 16, L->w, L->h };
    wm_layer_animate(L, AN_FADE_IN, wm_anim_ms(120), from, to, 0, 256, 0);
    ui_mk("quick: open volume (%d%s)", sh_lv.vol, sh_lv.muted ? " muted" : "");
    log_parts();
}

static void freed(struct ui_layer *l) { wm_layer_free(l); }

void vp_close(void)
{
    if (!L) return;
    struct ui_layer *l = L;
    L = 0;
    drag = 0;
    struct ui_rect from = { l->x, l->y, l->w, l->h }, to = { l->x, l->y + 16, l->w, l->h };
    wm_layer_animate(l, AN_FADE_OUT, wm_anim_ms(100), from, to, 256, 0, freed);
    ui_mk("quick: closed");
}

void vp_repaint(void) { paint(); }

/* each turn of the shell's loop; events: what poll said about vp_fd() */
void vp_tick(int events)
{
    if (cfd < 0) {
        if (wm_now() < c_next) return;
        c_next = wm_now() + 1000;
        if ((cfd = sctl_open()) < 0) return;
        load();
        renew();
        return;
    }
    if (events & (DV_POLLERR | DV_POLLHUP)) { gone_service(); renew(); }
    else if ((events & DV_POLLIN) && load() && L) renew();
}

/* ------------------------------------------------------------------ input */
static int track_v(const struct part *p, int lx)
{
    int v = (lx - p->x - 4) * 100 / (p->w - 8);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

static void put(const struct sctl_item *t, int what, int v)
{
    if (cfd >= 0 && sctl_put(cfd, t->id, what, v) == -ENODEV) gone_service();
}

/* a slider at v: at most 25 a second, the last one at the release */
static void slide(struct sctl_item *t, int v, int last)
{
    if (!t) { qs_set_volume(v, last); return; }
    uint64_t now = wm_now();
    t->volume = v;
    if (v != sent_v && (last || now - sent_t >= 40)) { put(t, SCTL_VOLUME, v); sent_v = v; sent_t = now; }
}

static struct sctl_item *by_id(uint32_t id) { for (int i = 0; i < nit; i++) if (it[i].id == id) return &it[i]; return 0; }

static int over(int lx, int ly)
{
    for (int i = 0; i < npt; i++) {
        struct ui_rect r;
        if (!rect(&pt[i], &r) || (pt[i].kind != P_MIXER && (ly < HEAD || ly >= HEAD + view_h))) continue;
        if (pt[i].kind == P_TRACK) { r.x -= 8; r.w += 16; }
        if (ui_rect_hit(&r, lx, ly) && (pt[i].item >= 0 || pt[i].kind == P_MIXER || (sh_lv.known && sh_lv.ready))) return i;
    }
    return -1;
}

int vp_inside(int x, int y) { return L && x >= L->x && y >= L->y && x < L->x + L->w && y < L->y + L->h; }
int vp_dragging(void) { return L && drag; }

/* a pointer event while the popup is open, inside it or during a drag */
void vp_mouse(const struct input_event *ev, int x, int y)
{
    int lx = x - L->x, ly = y - L->y;
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT, up = ev->mouse.changed & ~ev->mouse.buttons & INPUT_BTN_LEFT;
    if (drag) {
        struct sctl_item *t = drag_id ? by_id(drag_id) : 0;
        if (drag == 100) { int o = pan_off + pan_y - ly; off = o < 0 ? 0 : o > body_h - view_h ? body_h - view_h : o; }
        else if (drag == P_TRACK && (t || !drag_id)) {
            for (int i = 0; i < npt; i++) if (pt[i].kind == P_TRACK && pid_of(&pt[i]) == drag_id) drag_v = track_v(&pt[i], lx);
            slide(t, drag_v, up != 0);
            if (up) { if (t) ui_mk("volume: item %d set %d", t->kind, drag_v); else ui_mk("quick: volume %d", drag_v); }
        }
        if (up) {
            int d = drag, i = over(lx, ly);
            drag = 0;
            if (d != P_TRACK && d != 100 && i >= 0 && pt[i].kind == d && pid_of(&pt[i]) == drag_id) {
                if (d == P_MIXER) { qs_close(); sh_launch("dvmixer", 0); ui_mk("volume: mixer"); return; }
                if (d == P_MUTE && !t) qs_mute();
                else if (d == P_MUTE) { t->muted = !t->muted; ui_mk("volume: item %d mute %d", t->kind, t->muted); put(t, SCTL_MUTE, t->muted); }
                else if (d == P_CHIP && t) { ui_mk("volume: item %d chosen", t->kind); put(t, SCTL_SELECT, 0); }
            }
        }
        paint();
        return;
    }
    int h = over(lx, ly);
    if (h != hot) { hot = h; paint(); }
    if (ev->mouse.wheel) {
        if (h >= 0 && pt[h].kind != P_CHIP && pt[h].kind != P_MIXER && pt[h].item >= 0) {
            struct sctl_item *t = &it[pt[h].item];
            int v = t->volume + 5 * ev->mouse.wheel;
            sent_v = -1;
            slide(t, v < 0 ? 0 : v > 100 ? 100 : v, 1);
            ui_mk("volume: item %d set %d", t->kind, t->volume);
            paint();
        } else if (h >= 0 && pt[h].item < 0 && pt[h].kind != P_MIXER) qs_wheel_volume(ev->mouse.wheel);
        else if (body_h > view_h) {
            off -= 40 * ev->mouse.wheel;
            off = off < 0 ? 0 : off > body_h - view_h ? body_h - view_h : off;
            paint();
        } else qs_wheel_volume(ev->mouse.wheel);
    }
    if (!down) return;
    if (h < 0) {
        if (ly >= HEAD && ly < HEAD + view_h && body_h > view_h) { drag = 100; pan_y = ly; pan_off = off; }
        return;
    }
    drag = pt[h].kind;
    drag_id = pid_of(&pt[h]);
    if (drag == P_TRACK) {
        struct sctl_item *t = pt[h].item < 0 ? 0 : &it[pt[h].item];
        if (t ? t->muted : sh_lv.muted) { if (t) { t->muted = 0; put(t, SCTL_MUTE, 0); } else qs_mute(); }     /* moving it means: let me hear it */
        sent_v = -1;
        drag_v = track_v(&pt[h], lx);
        slide(t, drag_v, 1);
    }
    paint();
}
