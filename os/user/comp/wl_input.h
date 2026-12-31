/* wl_input.h -- what a game needs from the Wayland server.
 *
 * Part of wl_server.c, which includes it once, after its helpers: it uses
 * their static state and is in a file of its own only to keep that one short.
 *
 *  - wl_region: real rectangles (add, subtract), for the constraints and the opaque region.
 *  - zwp_relative_pointer_v1: the pointer's own movement (the kernel adds no
 *    acceleration, so both pairs of the event are the same).
 *  - zwp_pointer_constraints_v1: lock and confine.  One constraint is active
 *    at a time, only while its window has the focus, the pointer is on the
 *    surface and nothing of the desktop is open over it: con_update() decides
 *    that again on every pass of the loop and before every pointer event, so
 *    Alt+Tab, the Super key, a closed window and a dead client all end it.
 *    The kernel's own pointer goes on moving, hidden, and is put back at the
 *    end or when it leaves a confined one's region (comp_ptr_put).
 *  - Pointer images: hidden (set_cursor with no surface or an empty one) and the shapes of
 *    wp_cursor_shape_device_v1 that the kernel has a picture for.  A client's
 *    own picture still shows as the arrow.
 *  - Keys: what the focused client believes is held, so that a release the
 *    desktop swallowed (Alt+Tab, the rescue screen) still reaches it.
 *  - zwp_idle_inhibit_manager_v1: while a visible window asks for it, the
 *    screen does not dim (comp_active).
 *
 * MARKERS  wl: pointer locked | confined client N   wl: pointer free client N (...) */

/* ------------------------------------------------------------ regions */
static void region_put(struct wregion *g, int x0, int y0, int x1, int y1)
{
    if (x1 <= x0 || y1 <= y0 || g->n >= WR_MAX) return;
    g->r[g->n++] = (struct ui_rect){ x0, y0, x1 - x0, y1 - y0 };
}
static void region_sub(struct wregion *g, int x, int y, int w, int h)
{
    static struct wregion o;
    o = *g;
    g->n = 0;
    for (int i = 0; i < o.n; i++) {
        int ax = o.r[i].x, ay = o.r[i].y, bx = ax + o.r[i].w, by = ay + o.r[i].h;
        int cx = x > ax ? x : ax, cy = y > ay ? y : ay, dx = x + w < bx ? x + w : bx, dy = y + h < by ? y + h : by;
        if (cx >= dx || cy >= dy) { region_put(g, ax, ay, bx, by); continue; }
        region_put(g, ax, ay, bx, cy);
        region_put(g, ax, dy, bx, by);
        region_put(g, ax, cy, cx, dy);
        region_put(g, dx, cy, bx, dy);
    }
}
static void d_region(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    struct wregion *g = o->data;
    if (op == 0) { obj_destroy(o); return; }
    int x = (int)a[0].u, y = (int)a[1].u, w = (int)a[2].u, h = (int)a[3].u;
    if (w <= 0 || h <= 0) return;
    if (x < -0x8000) x = -0x8000;
    if (y < -0x8000) y = -0x8000;
    if (x > 0x8000) x = 0x8000;
    if (y > 0x8000) y = 0x8000;
    if (w > 0x10000) w = 0x10000;                         /* clients add INT32_MAX squares for "everything" */
    if (h > 0x10000) h = 0x10000;
    region_sub(g, x, y, w, h);                            /* the rectangles stay disjoint */
    if (op == 1) region_put(g, x, y, x + w, y + h);
}
static int region_has(const struct wregion *g, int x, int y)
{
    for (int i = 0; i < g->n; i++) if (ui_rect_hit(&g->r[i], x, y)) return 1;
    return 0;
}

/* ------------------------------------------------------------ the pointer's picture */
static int cur_hidden, cur_slot;                          /* what the client under the pointer asked for */

static struct wsurf *cur_surf;                            /* its picture (set_cursor), 0: none, a shape or hidden */

static void cursor_reset(void) { cur_hidden = 0; cur_slot = 0; cur_surf = 0; }

/* a picture of its own shows as the arrow, but one with nothing in it means no pointer: GTK (Firefox
 * under requestPointerLock) hides it with an empty or a transparent surface.  Also from its commits */
static void cursor_look(void)
{
    struct wsurf *s = cur_surf;
    int seen = s->has && (!s->alpha || (int64_t)s->bw * s->bh > 256 * 256);
    for (int i = 0; s->has && !seen && i < s->bw * s->bh; i++) seen = s->px[i] >> 24 != 0;
    cur_hidden = !seen;
    wm_cursor_update();
}

static void d_pointer(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 1) { obj_destroy(o); return; }
    if (!ptr_focus || ptr_focus->o->c != c) return;       /* set_cursor: only from the client it is on */
    cur_slot = 0;
    cur_hidden = 1;
    if ((cur_surf = surf_of(a[1].o))) cursor_look();
    else wm_cursor_update();
}

static void d_shapedev(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    /* wp_cursor_shape_device_v1.shape -> kcursor.c's pictures */
    static const uint8_t slot[35] = { [6] = 5, [7] = 2, [8] = 2, [9] = 1, [18] = 3, [19] = 4, [20] = 2, [21] = 2, [22] = 4,
                                      [23] = 2, [24] = 2, [25] = 3, [26] = 3, [27] = 4, [28] = 2, [29] = 2, [30] = 3, [31] = 4 };
    if (op == 0) { obj_destroy(o); return; }
    if (!a[1].u || a[1].u >= sizeof slot) { wl_error(c, o->id, 1, "set_shape: no such shape"); return; }
    if (!ptr_focus || ptr_focus->o->c != c) return;
    cur_hidden = 0;
    cur_surf = 0;
    cur_slot = slot[a[1].u];
    wm_cursor_update();
}

/* wm.c: the picture over window w's content (-1 hidden), or -2: not a client's */
int wl_cursor_of(struct ui_window *w)
{
    struct wtop *t = ptr_focus ? top_of_win(wm_handle(w)) : 0;
    if (!t || !t->xs || !t->xs->s || surf_root(ptr_focus) != t->xs->s) return -2;
    if (cur_hidden) return start_menu_open() || devshell_grab() ? 0 : -1;    /* the desktop is in use: show it */
    return cur_slot;
}

/* ------------------------------------------------------------ buttons */
static void btns_release(void)
{
    for (int b = 0; b < 5 && ptr_focus && ptr_focus->o->c == btn_client; b++)
        if (btn_held & (1 << b)) ptr_button(ptr_focus, 1 << b, 0);
    btn_held = 0;
}

/* wm.c: the side buttons, which the desktop has no use for, go to the client the pointer is on */
void wl_side_buttons(struct ui_window *w, int x, int y, uint8_t changed, uint8_t down)
{
    struct wtop *t = w ? top_of_win(wm_handle(w)) : 0;
    struct wsurf *s = t && t->xs ? t->xs->s : 0;
    for (int bit = 8; bit <= 16; bit <<= 1) {
        if (!(changed & bit)) continue;
        if (!(down & bit)) { if (ptr_focus && (btn_held & bit)) ptr_button(ptr_focus, bit, 0); continue; }
        if (!s) continue;
        struct ui_rect r;
        int gx, gy;
        wm_content_rect(w, &r);
        if (!ui_rect_hit(&r, x, y)) continue;
        top_off(t, &gx, &gy);
        if (ptr_focus != s) ptr_move(s, x - r.x + gx, y - r.y + gy);
        ptr_button(s, bit, 1);
    }
}

/* ------------------------------------------------------------ relative motion */
static struct wlo *rel_list;                              /* every zwp_relative_pointer_v1 (o->next) */

static void x_rel(struct wlo *o) { list_unlink(&rel_list, o); }

static void rel_send(uint32_t time_ms, int dx, int dy)
{
    if (!ptr_focus || (!dx && !dy)) return;
    struct wlc *c = ptr_focus->o->c;
    uint64_t now = clock_ms(), t = now - (uint32_t)((uint32_t)now - time_ms);
    if (now - t > 10000) t = now;
    t *= 1000;
    int sent = 0;
    for (struct wlo *r = rel_list; r; r = r->next)
        if (r->c == c) {
            post(c, r->id, 0, "uuffff", (uint32_t)(t >> 32), (uint32_t)t, dx * 256, dy * 256, dx * 256, dy * 256);
            sent = 1;
        }
    if (sent) { ptr_frame(c); flush(c); }
}

static const char *const r_rel[] = { "" };
static const struct wli I_rel = { "zwp_relative_pointer_v1", N(r_rel), r_rel, d_release0, x_rel };
static void d_relmgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    if (a[1].o->ifc != &I_pointer) { wl_error(c, 1, 1, "get_relative_pointer: not a pointer"); return; }
    struct wlo *r = obj_new(c, a[0].u, &I_rel, 1, 0);
    if (!r) return;
    r->next = rel_list;
    rel_list = r;
}
static const char *const r_relmgr[] = { "", "no" };
const struct wli I_relmgr = { "zwp_relative_pointer_manager_v1", N(r_relmgr), r_relmgr, d_relmgr, 0 };

/* ------------------------------------------------------------ constraints */
struct wcon {
    struct wcon *next;
    struct wlo *o;
    struct wsurf *s;                                      /* 0: the surface went */
    int confine, oneshot;
    int spent;                                            /* a oneshot one that was active */
    int all, p_set, p_all;                                /* no region: the whole surface; pending until the commit */
    struct wregion g, p_g;
    int hint, hx, hy, p_hint, p_hx, p_hy;                 /* where the client draws a pointer of its own */
};
static struct wcon *cons, *con_on;

/* the window that shows s, its content on the screen and s's origin in it; 0: none */
static struct ui_window *surf_where(struct wsurf *s, int *ox, int *oy)
{
    struct wsurf *root = surf_root(s);
    struct wtop *t = root->xs ? root->xs->top : 0;
    struct ui_window *w = t && t->win ? wm_win(t->win) : 0;
    if (!w) return 0;
    struct ui_rect r;
    int gx, gy, sx, sy;
    wm_content_rect(w, &r);
    top_off(t, &gx, &gy);
    surf_offset(s, &sx, &sy);
    *ox = r.x - gx + sx;
    *oy = r.y - gy + sy;
    return w;
}

/* the desktop lets w's client hold the pointer: w has the focus and nothing is open over it */
static int con_allowed(struct ui_window *w)
{
    return !lock_is_on && !comp_suspended() && w == wm_focused() && !w->minimized && !w->closing && !w->ghost && !w->modal_count &&
           !start_menu_open() && !devshell_grab() && !ui_menu_open_any() && !pop_grabbing();
}

static void con_free(const char *why, int tell)
{
    struct wcon *k = con_on;
    if (!k) return;
    con_on = 0;
    int ox, oy;
    struct ui_window *w = k->s ? surf_where(k->s, &ox, &oy) : 0;
    if (!k->confine && k->hint && w) {
        int hx = k->hx >> 8, hy = k->hy >> 8;
        if (hx >= 0 && hy >= 0 && hx < surf_lw(k->s) && hy < surf_lh(k->s)) wm_pointer_warp(ox + hx, oy + hy);
    }
    comp_ptr_put();                                       /* where it was locked, or where the client says */
    if (w && w != wm_focused()) btns_release();           /* its release goes to whoever has the focus now */
    if (tell) {
        post(k->o->c, k->o->id, 1, "");                   /* unlocked, unconfined */
        flush(k->o->c);
    }
    if (k->oneshot) k->spent = 1;
    klog(KLOG_INFO, "wl: pointer free client %d (%s)", k->o->c->idx, why);
    wm_cursor_update();
}

/* a confined pointer inside the region (the nearest place in it); 1: x, y changed */
static int con_clamp(struct wcon *k, int *x, int *y)
{
    int ox, oy, bx = 0, by = 0;
    if (!k->s || !surf_where(k->s, &ox, &oy)) return 0;
    int lx = *x - ox, ly = *y - oy, w = surf_lw(k->s), h = surf_lh(k->s);
    struct ui_rect all = { 0, 0, w, h };
    int n = k->all ? 1 : k->g.n;
    int64_t best = -1;
    for (int i = 0; i < n; i++) {
        struct ui_rect r = k->all ? all : k->g.r[i];
        if (!ui_rect_isect(&r, &r, &all)) continue;
        int cx = lx < r.x ? r.x : lx >= r.x + r.w ? r.x + r.w - 1 : lx, cy = ly < r.y ? r.y : ly >= r.y + r.h ? r.y + r.h - 1 : ly;
        int64_t d = (int64_t)(cx - lx) * (cx - lx) + (int64_t)(cy - ly) * (cy - ly);
        if (best < 0 || d < best) { best = d; bx = cx; by = cy; }
    }
    if (best <= 0) return 0;
    *x = ox + bx;
    *y = oy + by;
    return 1;
}

int wl_pointer_locked(void) { return con_on && !con_on->confine; }

static void con_update(void)
{
    if (!cons) return;
    int ox, oy, x, y;
    if (con_on) {
        struct ui_window *w = con_on->s ? surf_where(con_on->s, &ox, &oy) : 0;
        if (!w) con_free("its window is gone", 1);
        else if (!con_allowed(w)) con_free(w == wm_focused() ? "the desktop needs it" : "focus", 1);
        if (con_on) return;
    }
    wm_pointer(&x, &y);
    for (struct wcon *k = cons; k; k = k->next) {
        struct ui_window *w = k->s && !k->spent && k->s->has ? surf_where(k->s, &ox, &oy) : 0;
        if (!w || !con_allowed(w) || !wm_pointer_in(w)) continue;
        int lx = x - ox, ly = y - oy;
        if (lx < 0 || ly < 0 || lx >= surf_lw(k->s) || ly >= surf_lh(k->s)) continue;
        if (!k->all && !region_has(&k->g, lx, ly)) continue;
        con_on = k;
        struct wsurf *root = surf_root(k->s);
        if (ptr_focus != root) {                          /* the window came to a pointer that did not move */
            int rx, ry;
            surf_offset(k->s, &rx, &ry);
            ptr_move(root, lx + rx, ly + ry);
        }
        post(k->o->c, k->o->id, 0, "");                   /* locked, confined */
        flush(k->o->c);
        klog(KLOG_INFO, "wl: pointer %s client %d", k->confine ? "confined" : "locked", k->o->c->idx);
        wm_cursor_update();
        return;
    }
}

/* wm.c: every pointer event first.  1: it was a locked pointer's (the desktop's pointer did not move);
 * else *x, *y may have been put back into a confined pointer's region */
int wl_pointer_event(const struct input_event *ie, int *x, int *y)
{
    const struct input_mouse *m = &ie->mouse;
    con_update();
    if (con_on && !con_on->confine) {
        struct wsurf *s = ptr_focus;
        rel_send(ie->time_ms, m->dx, m->dy);
        for (int b = 0; b < 5 && s; b++)
            if (m->changed & (1 << b)) ptr_button(s, 1 << b, (m->buttons >> b) & 1);
        if (s && (m->wheel || m->hwheel)) ptr_wheel(s, m->wheel, m->hwheel);
        if (!(m->buttons & 7)) wm_set_capture_none();     /* the press that made the client lock it */
        return 1;
    }
    if (con_on && con_clamp(con_on, x, y)) comp_ptr_put();
    if (rel_list && !devshell_grab()) rel_send(ie->time_ms, m->dx, m->dy);
    return 0;
}

static void con_commit(struct wsurf *s)                   /* the surface's commit takes what is pending */
{
    for (struct wcon *k = cons; k; k = k->next) {
        if (k->s != s) continue;
        if (k->p_hint) { k->p_hint = 0; k->hint = 1; k->hx = k->p_hx; k->hy = k->p_hy; }
        if (k->p_set) { k->p_set = 0; k->all = k->p_all; k->g = k->p_g; }
    }
}
static void con_surface_gone(struct wsurf *s)
{
    if (con_on && con_on->s == s) con_free("its surface is gone", 1);
    for (struct wcon *k = cons; k; k = k->next) if (k->s == s) k->s = 0;
    if (cur_surf == s) { cur_surf = 0; cur_hidden = 1; }
}
static void x_con(struct wlo *o)
{
    struct wcon *k = o->data;
    if (!k) return;
    if (con_on == k) con_free("the client let go", 0);
    for (struct wcon **p = &cons; *p; p = &(*p)->next) if (*p == k) { *p = k->next; break; }
    kmfree(k);
    o->data = 0;
}
static void con_region(struct wcon *k, struct wlo *r)
{
    k->p_set = 1;
    k->p_all = !r;
    if (r) { k->p_g = *(struct wregion *)r->data; region_sp(&k->p_g); }   /* scaling: screen pixels */
}
static void d_locked(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wcon *k = o->data;
    if (op == 0) { obj_destroy(o); return; }
    if (op == 1) {                                        /* the hint in 24.8 screen pixels (scaling) */
        k->p_hint = 1;
        k->p_hx = wsc == 100 ? (int)a[0].u : (int)((int64_t)(int32_t)a[0].u * wsc / 100);
        k->p_hy = wsc == 100 ? (int)a[1].u : (int)((int64_t)(int32_t)a[1].u * wsc / 100);
        return;
    }
    if (a[0].o && a[0].o->ifc != &I_region) { wl_error(c, 1, 1, "set_region: not a region"); return; }
    con_region(k, a[0].o);
}
static void d_confined(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    if (a[0].o && a[0].o->ifc != &I_region) { wl_error(c, 1, 1, "set_region: not a region"); return; }
    con_region(o->data, a[0].o);
}
static const char *const r_locked[] = { "", "ff", "?o" };
static const char *const r_confined[] = { "", "?o" };
static const struct wli I_locked = { "zwp_locked_pointer_v1", N(r_locked), r_locked, d_locked, x_con };
static const struct wli I_confined = { "zwp_confined_pointer_v1", N(r_confined), r_confined, d_confined, x_con };

static void d_conmgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    struct wsurf *s = surf_of(a[1].o);
    if (!s || a[2].o->ifc != &I_pointer || (a[3].o && a[3].o->ifc != &I_region)) {
        wl_error(c, 1, 1, "pointer constraint: wrong object");
        return;
    }
    for (struct wcon *k = cons; k; k = k->next)
        if (k->s == s && !k->spent) { wl_error(c, o->id, 1, "the surface has a pointer constraint"); return; }
    if (a[4].u != 1 && a[4].u != 2) { wl_error(c, 1, 1, "pointer constraint: no such lifetime"); return; }
    struct wcon *k = kzalloc(sizeof *k);
    if (!k) { wl_error(c, 1, 2, "out of memory"); return; }
    struct wlo *n = obj_new(c, a[0].u, op == 1 ? &I_locked : &I_confined, 1, k);
    if (!n) { kmfree(k); return; }
    k->o = n;
    k->s = s;
    k->confine = op == 2;
    k->oneshot = a[4].u == 1;
    k->all = !a[3].o;
    if (a[3].o) { k->g = *(struct wregion *)a[3].o->data; region_sp(&k->g); }
    k->next = cons;
    cons = k;
    con_update();
}
static const char *const r_conmgr[] = { "", "noo?ou", "noo?ou" };
const struct wli I_conmgr = { "zwp_pointer_constraints_v1", N(r_conmgr), r_conmgr, d_conmgr, 0 };

/* ------------------------------------------------------------ keys */
static uint8_t key_phys[KEY_MAX / 8 + 1], key_sent[KEY_MAX / 8 + 1];   /* held; held as kbd_focus's client knows it */
#define KBIT(m, k)  ((m)[(k) / 8] >> ((k) % 8) & 1)
#define KSET(m, k)  ((m)[(k) / 8] |= (uint8_t)(1 << ((k) % 8)))
#define KCLR(m, k)  ((m)[(k) / 8] &= (uint8_t)~(1 << ((k) % 8)))

/* what wl_keyboard.enter lists: the held keys */
static uint32_t keys_enter(uint32_t *v, uint32_t max)
{
    uint32_t n = 0;
    memset(key_sent, 0, sizeof key_sent);
    for (int k = 0; k < KEY_MAX && n < max; k++) {
        int code = KBIT(key_phys, k) ? wl_hid_to_evdev((uint16_t)k) : 0;
        if (code) { v[n++] = (uint32_t)code; KSET(key_sent, k); }
    }
    return n;
}
/* a press that brings the keyboard to a window is news for it, not a key that was held before: around kbd_enter */
static void key_fresh(const struct input_key *k, int back)
{
    if (!k->down || k->code >= KEY_MAX) return;
    if (back) KSET(key_phys, k->code);
    else KCLR(key_phys, k->code);
}
/* a key event for the focused client: 0 when it says nothing new to it */
static int key_news(const struct input_key *k)
{
    if (k->code >= KEY_MAX) return 0;
    if (!!k->down == KBIT(key_sent, k->code)) return 0;
    if (k->down) KSET(key_sent, k->code);
    else KCLR(key_sent, k->code);
    return 1;
}
/* wm.c, before a key event is routed */
void wl_key_state(const struct input_key *k)
{
    dnd_key(k);                                           /* dnd: Esc ends a drag (wl_dnd.h) */
    if (k->code >= KEY_MAX) return;
    if (k->down) KSET(key_phys, k->code);
    else KCLR(key_phys, k->code);
}
/* ... and after: a release the desktop kept for itself, and the modifiers */
void wl_key_sync(void)
{
    if (!kbd_focus) return;
    struct wlc *c = kbd_focus->o->c;
    for (int i = 0; i < (int)sizeof key_sent; i++) {
        if (!(key_sent[i] & ~key_phys[i])) continue;
        for (int k = i * 8; k < i * 8 + 8 && k < KEY_MAX; k++) {
            if (!KBIT(key_sent, k) || KBIT(key_phys, k)) continue;
            KCLR(key_sent, k);
            uint32_t ser = next_serial(), code = (uint32_t)wl_hid_to_evdev((uint16_t)k);
            for (struct wlo *kb = c->keyboards; kb; kb = kb->next) post(c, kb->id, 3, "uuuu", ser, now32(), code, 0u);
        }
    }
    kbd_send_mods(c, input_mods(), 0);
    flush(c);
}
/* the rescue screen takes the keyboard: releases do not come here any more */
void wl_input_suspend(void)
{
    dnd_suspend();                                        /* dnd: no drag goes on behind the lock (wl_dnd.h) */
    memset(key_phys, 0, sizeof key_phys);
    comp_input_key_mods((uint16_t)(input_mods() & (MOD_CAPS | MOD_NUM)));
    wl_key_sync();
    btns_release();
    con_update();
}

/* the lock: the lock came.  Popups close, held keys and buttons are let go, a held pointer is freed, and no client
 * has the pointer or the keyboard (kbd_enter and ptr_move refuse until it is open again). */
void wl_lock(void)
{
    for (int k = 0; k < WL_POPS; k++) {
        struct wpop *t = pop_grabbing();
        if (!t) break;
        pop_done(t);
    }
    swallow_btn = 0;
    wl_input_suspend();
    if (con_on) con_free("the lock", 1);
    ptr_leave();
    kbd_leave();
}

/* wm.c: F1 is the desktop's build key, but not in a Linux program (a game has its own use for it) */
int wl_own_f1(struct ui_window *w)
{
    struct wtop *t = w ? top_of_win(wm_handle(w)) : 0;
    return t && t->o && !t->o->c->app_id[0];
}

/* ------------------------------------------------------------ idle inhibitors */
static struct wlo *inh_list;                              /* o->data: the surface's object id, checked by uid */
struct winh { uint32_t id, uid; };

static void x_inh(struct wlo *o) { list_unlink(&inh_list, o); kmfree(o->data); o->data = 0; }
static const char *const r_inh[] = { "" };
static const struct wli I_inh = { "zwp_idle_inhibitor_v1", N(r_inh), r_inh, d_release0, x_inh };
static void d_inhmgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    if (!surf_of(a[1].o)) { wl_error(c, 1, 1, "create_inhibitor: not a surface"); return; }
    struct winh *h = kzalloc(sizeof *h);
    if (!h) { wl_error(c, 1, 2, "out of memory"); return; }
    h->id = a[1].o->id;
    h->uid = a[1].o->uid;
    struct wlo *n = obj_new(c, a[0].u, &I_inh, 1, h);
    if (!n) { kmfree(h); return; }
    n->next = inh_list;
    inh_list = n;
}
static const char *const r_inhmgr[] = { "", "no" };
const struct wli I_inhmgr = { "zwp_idle_inhibit_manager_v1", N(r_inhmgr), r_inhmgr, d_inhmgr, 0 };

static void inh_tick(void)
{
    static uint64_t next;
    uint64_t now = clock_ms();
    if (!inh_list || now < next || comp_suspended()) return;
    next = now + 5000;
    for (struct wlo *o = inh_list; o; o = o->next) {
        struct winh *h = o->data;
        struct wlo *so = obj_get(o->c, h->id);
        struct wsurf *s = so && so->uid == h->uid ? surf_of(so) : 0;
        int ox, oy;
        struct ui_window *w = s ? surf_where(s, &ox, &oy) : 0;
        if (w && !w->minimized && !w->closing) { comp_active(); return; }
    }
}
