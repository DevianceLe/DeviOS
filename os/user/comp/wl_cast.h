/* wl_cast.h -- a fenced program may show a screen to others (a call in Discord), when the owner says so here
 * (docs/screen-sharing.md).  Included by wl_server.c.
 *
 * dv_cast_v1, a global for fenced clients only (DeviOS's own programs read /dev/fb when they must):
 *   destroy (0)
 *   ask (1: new_id dv_cast_grant_v1)          only a package's own (fence_known: the starter behind the fence, dv-discord);
 *       we show the picker: which screen, or none.  Events of the grant:
 *         granted (0: uint node, int x, int y, int w, int h, string name)    the screen it may show, and the number to open it by
 *         refused (1)                          Cancel, Esc, the window closed, two minutes, the screen locked, another asks already
 *         ended (2)                            the owner pressed Stop sharing, or that screen is gone: it opens nothing more
 *       its destroy (0) ends the share and every stream of it
 *   share (event 0: uint node, uint w, uint h)   right after the bind, once for each share this fence may open now
 *   open (2: new_id dv_cast_stream_v1, uint node)   pictures of a granted screen, for any client of the same fence (DVF_WHO)
 *       events of the stream:
 *         buffers (0: fd pool, uint w, uint h, uint stride, uint count, uint size)   the pool holds count pictures, XRGB8888,
 *                                              picture i at i*size (a multiple of 4096), stride*h bytes of it used
 *         frame (1: uint index, uint ms)       picture index is the client's from now on, until its release
 *         ended (2)                            no grant of that number for this fence, the share ended, the screen's size changed
 *       requests: destroy (0), release (1: uint index)
 *
 * WHAT A FENCED PROGRAM CANNOT DO.  It sees no screen until the owner picked one in a window of ours, which it cannot click (no
 * program here makes input for another) nor cover: our windows come to the front, its windows open behind (fence_ahead).  The
 * picker's buttons wake 0.7 s after it opened, so a click meant for the program behind does not land on Share.  It sees only the
 * screen picked, only while the share lasts, and never what the lock shows.  While a share runs, a window of ours says so and
 * has the Stop button; closing it stops too.  The number of a share is random and works only in the fence that asked for it.
 *
 * WHAT IT COSTS US: a copy of the screen into the pool after a frame that changed something, at most 30 a second (20 above
 * 1920x1080), and once a second when nothing changes: about 8 MB a copy at 1920x1080.  The copy is read from the canvas
 * (vga_backbuf, ordinary memory: the frame just composed, the picture multi_flush gives the screens), never from the screen's
 * own picture. */

#define CAST_GRANTS   4                                   /* shares, of all programs together */
#define CAST_STREAMS  4                                   /* streams of all together */
#define CAST_BUFS     3                                   /* pictures in a stream's pool */
#define CAST_WAKE_MS  700                                 /* the picker's buttons wait so long */
#define CAST_ASK_MS   120000                              /* no answer: refused */
enum { CAST_CMD_CANCEL = 1, CAST_CMD_STOP = 2, CAST_CMD_OUT0 = 16, CAST_T_WAKE = 1, CAST_T_LATE = 2 };

struct cgrant {
    int used;
    uint32_t node;                                        /* its number: PipeWire's node id on the program's side */
    int fence;                                            /* DVF_WHO of the asker; its clients may open it */
    int out;                                              /* the screen, an index of comp_outs; -1 still asking, -2 over */
    char oname[16];                                       /* that screen's name, to find it again when the screens change */
    struct wlo *o;                                        /* its dv_cast_grant_v1; 0: the asker destroyed it */
    ui_window *ask, *sign;                                /* the picker; the window that says it runs */
    ui_widget *btn[COMP_OUT_MAX + 1];
    int nbtn;
    char who[64];                                         /* the package's name (its entry's Name=) */
};
struct cstream {
    int used;
    struct cgrant *g;
    struct wlo *o;
    struct pfile *f;
    uint8_t *map;
    size_t one, bytes;                                    /* a picture, the pool */
    int w, h, stride;                                     /* stride: bytes */
    int held[CAST_BUFS];                                  /* the client has it */
    uint64_t seen, last_ms;                               /* comp_presents and the time at the last copy */
    int sent;                                             /* pictures sent */
};
static struct cgrant cgrants[CAST_GRANTS];
static struct cstream cstreams[CAST_STREAMS];
uint64_t comp_presents;                                   /* comp_sys.c counts the frames presented */

static const struct wli I_cgrant, I_cstream;

static int cast_fence(struct wlc *c)                      /* the fence a client is of: who walked in with it */
{
    long w = FENCE_CALL(DVF_WHO, c->pid);
    return w > 0 ? (int)w : -c->pid;                      /* an older linux.ko: its own process only */
}
static uint32_t cast_node(void)                           /* a number nobody guesses, and not one in use */
{
    for (;;) {
        uint32_t v = 0;
        if (dv_syscall(318, (long)&v, sizeof v, 0, 0, 0, 0) != (long)sizeof v) v = (uint32_t)clock_us() * 2654435761u;   /* getrandom */
        v &= 0x7FFFFFFFu;
        int dup = v < 64;                                 /* PipeWire's small ids are its own objects' */
        for (int i = 0; i < CAST_GRANTS; i++) dup |= cgrants[i].used && cgrants[i].node == v;
        if (!dup) return v;
    }
}
static void cast_wins_open(void) { wm_open_behind = 0; }  /* ours come to the front, whoever asked */

/* ------------------------------------------------------------ streams */
static void cs_free(struct cstream *s)
{
    if (s->map) dv_munmap(s->map, s->bytes);
    if (s->f) proc_pfile_put(s->f);
    if (s->o) s->o->data = 0;
    memset(s, 0, sizeof *s);
}
static void cs_end(struct cstream *s, const char *why)     /* the client hears it; the object stays until it destroys it */
{
    klog(KLOG_INFO, "cast: stream of %s ended (%s)", s->g ? s->g->who : "?", why);
    if (s->o) { post(s->o->c, s->o->id, 2, ""); flush(s->o->c); }
    cs_free(s);
}
static int cast_streams_of(struct cgrant *g)
{
    int n = 0;
    for (int i = 0; i < CAST_STREAMS; i++) n += cstreams[i].used && cstreams[i].g == g;
    return n;
}

/* ------------------------------------------------------------ the windows */
static void cast_sign_close(struct cgrant *g) { if (g->sign) { ui_window *w = g->sign; g->sign = 0; ui_window_close(w); } }
static void cast_ask_close(struct cgrant *g) { if (g->ask) { ui_window *w = g->ask; g->ask = 0; ui_window_close(w); } }

static void cg_over(struct cgrant *g, const char *why)    /* no more pictures from it; the asker hears it if it waits for that */
{
    for (int i = 0; i < CAST_STREAMS; i++) if (cstreams[i].used && cstreams[i].g == g) cs_end(&cstreams[i], why);
    cast_sign_close(g);
    cast_ask_close(g);
    if (g->o && g->out >= 0) { post(g->o->c, g->o->id, 2, ""); flush(g->o->c); }
    else if (g->o && g->out == -1) { post(g->o->c, g->o->id, 1, ""); flush(g->o->c); }
    if (g->out != -2) klog(KLOG_INFO, "cast: share of %s over (%s)", g->who, why);
    g->out = -2;
    if (!g->o) memset(g, 0, sizeof *g);
}

static int cast_sign_ev(const struct ui_event *ev)
{
    struct cgrant *g = ui_window_user(ev->win);
    int mine = g && g->used && g->sign == ev->win;
    if (ev->type == UI_EV_DESTROY) { if (mine) g->sign = 0; return 1; }
    if (!mine) return 0;
    if (ev->type == UI_EV_CLOSE || (ev->type == UI_EV_COMMAND && ev->command.id == CAST_CMD_STOP)) {
        g->sign = 0;                                      /* it closes by itself (CLOSE), or below */
        if (ev->type == UI_EV_COMMAND) ui_window_close(ev->win);
        cg_over(g, "the owner stopped it");
        return ev->type == UI_EV_COMMAND;
    }
    return 0;
}
static void cast_sign_open(struct cgrant *g)
{
    if (g->sign || g->out < 0) return;
    struct comp_out *o = &comp_outs[g->out];
    char t[160];
    ksnprintf(t, sizeof t, "%s sees screen %d (%s).", g->who, g->out + 1, o->name);
    int w = ui_text_width(ui_font(UI_FONT_BODY), t, -1) + 32;
    if (w < 300) w = 300;
    struct ui_window_desc d = { "Screen sharing", o->x + o->w - w - 40 > o->x ? o->x + o->w - w - 40 : o->x, o->y + 40, w, 92, 0, 0,
                                UI_WIN_DIALOG, UI_ICON_WARNING, 0, cast_sign_ev, g };
    cast_wins_open();
    if (!(g->sign = ui_window_open(&d))) return;
    ui_label(g->sign, 16, 14, w - 32, 22, t, UI_ALIGN_LEFT);
    ui_button(g->sign, w - 16 - 130, 48, 130, 30, "Stop sharing", CAST_CMD_STOP);
    ksnprintf(t, sizeof t, "%s is showing screen %d. Stop it there, or with Stop sharing.", g->who, g->out + 1);
    ui_notify(g->who, t, UI_ICON_WARNING);
}

static void cast_grant_to(struct cgrant *g, int i)
{
    struct comp_out *o = &comp_outs[i];
    g->out = i;
    strlcpy(g->oname, o->name, sizeof g->oname);
    klog(KLOG_INFO, "cast: %s may show screen %d (%s, %dx%d)", g->who, i + 1, o->name, o->w, o->h);
    if (g->o) { post(g->o->c, g->o->id, 0, "uiiiis", g->node, o->x, o->y, o->w, o->h, o->name); flush(g->o->c); }
}
static int cast_ask_ev(const struct ui_event *ev)
{
    struct cgrant *g = ui_window_user(ev->win);
    int mine = g && g->used && g->ask == ev->win;
    if (ev->type == UI_EV_DESTROY) { if (mine) g->ask = 0; return 1; }
    if (!mine) return 0;
    if (ev->type == UI_EV_TIMER) {
        if (ev->timer.id == CAST_T_WAKE) for (int i = 0; i < g->nbtn; i++) ui_widget_enable(g->btn[i], 1);
        if (ev->timer.id == CAST_T_LATE) { g->ask = 0; ui_window_close(ev->win); cg_over(g, "no answer"); }
        return 1;
    }
    if (ev->type == UI_EV_CLOSE) { g->ask = 0; cg_over(g, "refused"); return 0; }
    if (ev->type != UI_EV_COMMAND) return 0;
    int k = ev->command.id - CAST_CMD_OUT0;
    g->ask = 0;
    ui_window_close(ev->win);
    if (k >= 0 && k < comp_nout && comp_outs[k].px) cast_grant_to(g, k);
    else cg_over(g, "refused");
    return 1;
}
static int cast_ask_open(struct cgrant *g)
{
    int n = 0, w = 460, y = 74;
    for (int i = 0; i < comp_nout; i++) n += comp_outs[i].px != 0;
    if (!n) return -1;
    struct ui_window_desc d = { "Share your screen", UI_POS_CENTER, UI_POS_CENTER, w, y + n * 38 + 58, 0, 0, UI_WIN_DIALOG, UI_ICON_QUESTION, 0,
                                cast_ask_ev, g };
    cast_wins_open();
    if (!(g->ask = ui_window_open(&d))) return -1;
    char t[160];
    ksnprintf(t, sizeof t, "%s wants to show a screen to the people in its call.", g->who);
    ui_label(g->ask, 16, 14, w - 32, 22, t, UI_ALIGN_LEFT);
    ui_label(g->ask, 16, 38, w - 32, 22, n > 1 ? "Which one may it show? It sees all that is on it." :
                                                 "It sees all that is on your screen while it shows it.", UI_ALIGN_LEFT);
    g->nbtn = 0;
    for (int i = 0; i < comp_nout; i++) {
        struct comp_out *o = &comp_outs[i];
        if (!o->px) continue;
        if (n > 1) ksnprintf(t, sizeof t, "Show screen %d  (%s, %d x %d%s)", i + 1, o->name, o->w, o->h, o->primary ? ", the taskbar's" : "");
        else ksnprintf(t, sizeof t, "Show my screen  (%d x %d)", o->w, o->h);
        g->btn[g->nbtn] = ui_button(g->ask, 16, y, w - 32, 30, t, CAST_CMD_OUT0 + i);
        if (g->btn[g->nbtn]) ui_widget_enable(g->btn[g->nbtn], 0);
        g->nbtn++;
        y += 38;
    }
    ui_button(g->ask, w - 16 - 120, y + 12, 120, 30, "Cancel", CAST_CMD_CANCEL);
    ui_timer_start(g->ask, CAST_T_WAKE, CAST_WAKE_MS, 0);
    ui_timer_start(g->ask, CAST_T_LATE, CAST_ASK_MS, 0);
    return 0;
}

/* ------------------------------------------------------------ requests */
static void x_cgrant(struct wlo *o)                       /* the asker destroyed it, or went */
{
    struct cgrant *g = o->data;
    if (!g) return;
    g->o = 0;
    o->data = 0;
    if (g->out != -2) cg_over(g, "the program ended it");
    else memset(g, 0, sizeof *g);
}
static void d_cgrant(struct wlc *c, struct wlo *o, int op, struct wla *a) { (void)c; (void)op; (void)a; obj_destroy(o); }

static void x_cstream(struct wlo *o)
{
    struct cstream *s = o->data;
    o->data = 0;
    if (!s) return;
    struct cgrant *g = s->g;
    s->o = 0;
    cs_free(s);
    if (g && g->used && g->out >= 0 && !cast_streams_of(g)) cast_sign_close(g);     /* it stopped showing: nothing to stop */
}
static void d_cstream(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    struct cstream *s = o->data;
    if (op == 0) { obj_destroy(o); return; }
    if (s && a[0].u < CAST_BUFS) s->held[a[0].u] = 0;   /* release */
}

static void cast_open(struct wlc *c, uint32_t id, uint32_t node)
{
    struct cgrant *g = 0;
    struct cstream *s = 0;
    int fence = cast_fence(c);
    for (int i = 0; i < CAST_GRANTS; i++)
        if (cgrants[i].used && cgrants[i].node == node && cgrants[i].out >= 0 && cgrants[i].fence == fence) g = &cgrants[i];
    for (int i = 0; i < CAST_STREAMS && !s; i++) if (!cstreams[i].used) s = &cstreams[i];
    struct wlo *n = obj_new(c, id, &I_cstream, 1, 0);
    if (!n) return;
    if (!g || !s || cast_streams_of(g) >= 2) {
        klog(KLOG_INFO, "cast: open refused (%s)", !g ? "no such share for it" : "too many streams");
        post(c, n->id, 2, "");
        return;
    }
    struct comp_out *o = &comp_outs[g->out];
    memset(s, 0, sizeof *s);
    s->w = o->w;
    s->h = o->h;
    s->stride = o->w * 4;
    s->one = ((size_t)s->stride * (size_t)s->h + 4095) & ~(size_t)4095;   /* each picture on a page of its own: the client maps one */
    s->bytes = s->one * CAST_BUFS;
    void *map = 0;
    if (!(s->f = memfd_rw("dv-cast", s->bytes, &map))) { post(c, n->id, 2, ""); klog(KLOG_WARN, "cast: no memory for a stream"); return; }
    s->used = 1;
    s->map = map;
    s->g = g;
    s->o = n;
    s->seen = comp_presents - 1;                          /* the first picture at once */
    n->data = s;
    post(c, n->id, 0, "huuuuu", s->f, (uint32_t)s->w, (uint32_t)s->h, (uint32_t)s->stride, (uint32_t)CAST_BUFS, (uint32_t)s->one);
    klog(KLOG_INFO, "cast: %s shows screen %d (%dx%d)", g->who, g->out + 1, s->w, s->h);
    cast_sign_open(g);
}

static void d_cast(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    if (op == 2) { cast_open(c, a[0].u, a[1].u); return; }
    struct cgrant *g = 0;                                 /* ask */
    int busy = 0, fence = cast_fence(c), mine = 0;
    for (int i = 0; i < CAST_GRANTS; i++) {
        if (!cgrants[i].used) { if (!g) g = &cgrants[i]; continue; }
        busy |= cgrants[i].ask != 0;
        mine += cgrants[i].fence == fence;
    }
    struct wlo *n = obj_new(c, a[0].u, &I_cgrant, 1, 0);
    if (!n) return;
    const char *no = !c->fenced || !c->known[0] ? "not a package's own" : lock_is_on ? "the screen is locked" : busy ? "another asks already" :
                     !g || mine >= 2 ? "too many shares" : 0;
    if (!no) {
        memset(g, 0, sizeof *g);
        g->used = 1;
        g->node = cast_node();
        g->fence = fence;
        g->out = -1;
        g->o = n;
        strlcpy(g->who, c->kname, sizeof g->who);
        n->data = g;
        if (cast_ask_open(g)) { memset(g, 0, sizeof *g); n->data = 0; no = "no window"; }
        else klog(KLOG_INFO, "cast: %s asks to show a screen", g->who);
    }
    if (no) { klog(KLOG_INFO, "cast: asking refused (%s)", no); post(c, n->id, 1, ""); }
}

static void bind_cast(struct wlc *c, struct wlo *o)       /* the shares it may open (libpipewire's stand-in lists them as nodes) */
{
    int fence = cast_fence(c);
    for (int i = 0; i < CAST_GRANTS; i++) {
        struct cgrant *g = &cgrants[i];
        if (!g->used || g->out < 0 || g->fence != fence || !comp_outs[g->out].px) continue;
        post(c, o->id, 0, "uuu", g->node, (uint32_t)comp_outs[g->out].w, (uint32_t)comp_outs[g->out].h);
    }
}
static const char *const r_cast[] = { "", "n", "nu" };
const struct wli I_cast = { "dv_cast_v1", N(r_cast), r_cast, d_cast, 0 };
static const char *const r_cgrant[] = { "" };
static const struct wli I_cgrant = { "dv_cast_grant_v1", N(r_cgrant), r_cgrant, d_cgrant, x_cgrant };
static const char *const r_cstream[] = { "", "u" };
static const struct wli I_cstream = { "dv_cast_stream_v1", N(r_cstream), r_cstream, d_cstream, x_cstream };

/* ------------------------------------------------------------ the pictures (comp_main.c, after each compose) */
static int cast_out_of(struct cgrant *g)                  /* its screen's index now, after the screens changed; -1 gone */
{
    if (g->out >= 0 && g->out < comp_nout && !strcmp(comp_outs[g->out].name, g->oname)) return g->out;
    for (int i = 0; i < comp_nout; i++) if (!strcmp(comp_outs[i].name, g->oname)) return i;
    return -1;
}
/* when its next picture is due: a frame that changed something, at most 30 a second (20 above 1920x1080); else the same picture
 * once a second, so that a picture that came before the program was ready is not the last one it ever gets */
static uint64_t cast_due(const struct cstream *s)
{
    return s->last_ms + (s->seen != comp_presents ? (uint64_t)(s->w * s->h > 1920 * 1080 ? 50 : 33) : 1000u);
}

void cast_tick(void)
{
    uint64_t now = clock_ms();
    for (int i = 0; i < CAST_GRANTS; i++) {
        struct cgrant *g = &cgrants[i];
        if (!g->used || g->out < 0) continue;
        int k = cast_out_of(g);
        if (k < 0 || !comp_outs[k].px) { cg_over(g, "the screen is gone"); continue; }
        g->out = k;
    }
    for (int i = 0; i < CAST_STREAMS; i++) {
        struct cstream *s = &cstreams[i];
        if (!s->used || !s->o || lock_is_on || now < cast_due(s)) continue;
        struct comp_out *o = &comp_outs[s->g->out];
        if (o->w != s->w || o->h != s->h) { cs_end(s, "the screen's size changed"); continue; }
        int b = 0;
        while (b < CAST_BUFS && s->held[b]) b++;
        if (b == CAST_BUFS) continue;                     /* it has them all: the next frame then */
        const uint32_t *cv = vga_backbuf();               /* the canvas: o's part starts at o->x, o->y; vga_w a row */
        if (!cv || o->x < 0 || o->y < 0 || o->x + s->w > vga_w || o->y + s->h > vga_h) { cs_end(s, "the screen is not on the canvas"); continue; }
        wm_worker_wait();                                 /* the frame is whole (as comp_cap_tick) */
        uint8_t *d = s->map + s->one * (size_t)b;
        for (int y = 0; y < s->h; y++)
            memcpy(d + (size_t)y * (size_t)s->stride, cv + (size_t)(o->y + y) * (size_t)vga_w + (size_t)o->x, (size_t)s->w * 4);
        s->held[b] = 1;
        s->seen = comp_presents;
        s->last_ms = now;
        s->sent++;
        post(s->o->c, s->o->id, 1, "uu", (uint32_t)b, (uint32_t)now);
        flush(s->o->c);
    }
}
int cast_wait_ms(void)                                    /* the loop's longest wait while a picture is due, or -1 */
{
    int ms = -1;
    uint64_t now = clock_ms();
    for (int i = 0; i < CAST_STREAMS; i++) {
        struct cstream *s = &cstreams[i];
        if (!s->used || !s->o || lock_is_on) continue;
        uint64_t due = cast_due(s);
        int w = due > now ? (int)(due - now) : 0;
        if (ms < 0 || w < ms) ms = w;
    }
    return ms;
}
