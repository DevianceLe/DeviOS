/* wl_dnd.h -- dnd ("apparently I can't click drag on discord"): drag and drop between Wayland
 * clients, wl_data_device.start_drag and all that follows it.  Chromium and Electron drag with it inside their own window
 * too (Discord's servers and channels, pictures, text): every drag used to be cancelled at once, so nothing there moved.
 *
 * Part of wl_server.c, which includes it once, after wl_clip.h: the data sources and devices are the clipboard's.  As
 * there, the server keeps no data: a target's receive hands its pipe to the program that drags.
 *
 * THE DRAG  start_drag names a press of the client's (its serial, or one of ours after it) whose button is still held,
 * while the pointer is on one of its surfaces.  From then on the pointer is the drag's, as it is a menu's in a grab
 * (wl_grab_mouse): no window gets a click or a motion, and the client's wl_pointer has a leave.  The icon, a surface of the
 * client's of at most DND_ICON_MAX on the screen, is drawn under the pointer in a layer no click reaches (LK_TIP); its
 * attach and offset move it.  The surface under the pointer (a window's or a menu's) gets wl_data_device.enter with an
 * offer of the source's types and, version 3, its actions; motion; leave when the pointer goes elsewhere.  accept goes to
 * the source as target; set_actions on either side picks the action (the target's preferred one, else the lowest both
 * have; copy for one that says nothing) and both hear it.  When the held button comes up over a target that accepted a
 * type with an action: drop, the source hears dnd_drop_performed, later dnd_finished when the target says finish.  Else,
 * on Esc, when the source or the origin goes, or at the lock: cancelled.  A drag without a source (the client passes the
 * data itself) reaches only the client's own surfaces, with no offer, and drops there.
 *
 * THE FENCE (wl_fence.h) as for the clipboard (wl_clip.h): a fenced program reads what another program drags only through
 * the drop on its window, the owner's own act as Ctrl+V is for a paste, and within a second after it; what it drags
 * itself, the program it is dropped on may read (as anybody may paste what it copied).  It starts a drag only with a press
 * of the owner's that is still held.  Within one connection everything goes, as a paste of its own copy does.
 *
 * LOG  that a drag began (its number of types, the icon's size), was dropped or cancelled, or refused: never a type or
 * any data. */

#define DND_ICON_MAX 512                                  /* screen pixels: a larger icon is not drawn */
#define DND_DROP_MS 1000                                  /* a fenced target reads another's drag so long after its drop */

struct wdoff {                                            /* a drag's wl_data_offer */
    struct wlo *src;                                      /* its wl_data_source; 0: inert (left, finished, the source gone) */
    uint32_t acts, pref;                                  /* the target's set_actions */
    uint64_t drop_ms;                                     /* when the drop went to it, 0 */
    int said;                                             /* a fenced read refused: logged */
};
static struct {
    struct wlc *c;                                        /* the client that drags; 0: no drag */
    struct wlo *src;                                      /* its source, 0: none */
    struct wsurf *origin, *icon, *over;                   /* over: the surface that had enter */
    struct wlo *dev, *offer;                              /* over's client's data device; its offer of this drag */
    struct ui_layer *L;                                   /* the icon's */
    int x, y;                                             /* the pointer */
    int ix, iy, pdx, pdy;                                 /* the icon's corner from the pointer; what attach/offset add at its commit */
    uint8_t btn, held;                                    /* the buttons that hold it; all that are down now */
} dnd;

static const struct wli I_dndoffer;

static uint32_t dnd_src_acts(struct wlo *src)
{
    struct wsrc *s = src->data;
    return src->ver >= 3 && s->acts_set ? s->acts : 1;
}
static void dnd_unlink(struct wlo *off)
{
    struct wdoff *d = off ? off->data : 0;
    if (!d || !d->src) return;
    struct wsrc *s = d->src->data;
    if (s && s->doff == off) s->doff = 0;
    d->src = 0;
}
/* the action the source and the target of offer off agree on, to both when it changes */
static void dnd_action(struct wlo *off)
{
    struct wdoff *d = off ? off->data : 0;
    struct wlo *src = d ? d->src : 0;
    if (!src) return;
    struct wsrc *s = src->data;
    uint32_t av = (off->ver >= 3 ? d->acts : 1u) & dnd_src_acts(src);
    uint32_t act = !av ? 0 : off->ver >= 3 && (d->pref & av) ? d->pref : av & (0u - av);
    if (act == s->act) return;
    s->act = act;
    if (src->ver >= 3) { post(src->c, src->id, 5, "u", act); flush(src->c); }
    if (off->ver >= 3) { post(off->c, off->id, 2, "u", act); flush(off->c); }
}

/* ------------------------------------------------------------ the offer */
static void dnd_receive(struct wlo *o, struct wla *a)
{
    struct wdoff *d = o->data;
    struct wlo *src = d->src;
    if (lock_is_on || !src) return;                       /* an empty pipe */
    if (o->c->fenced && src->c != o->c && (!d->drop_ms || clock_ms() - d->drop_ms > DND_DROP_MS)) {
        if (!d->said++) klog(KLOG_INFO, "wl: client %d is fenced: what another program drags it reads only after the drop", o->c->idx);
        return;
    }
    post(src->c, src->id, 1, "sh", a[0].s, a[1].f);      /* send */
    flush(src->c);                                        /* our copy of the pipe closes after the dispatch */
}
static void d_dndoffer(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wdoff *d = o->data;
    struct wlo *src = d->src;
    struct wsrc *s = src ? src->data : 0;
    switch (op) {
    case 0:                                               /* accept: a type or none */
        if (!s || d->drop_ms) return;
        s->accepted = a[1].s != 0;
        post(src->c, src->id, 0, "s", a[1].s);            /* target */
        flush(src->c);
        return;
    case 1: dnd_receive(o, a); return;
    case 2: obj_destroy(o); return;
    case 3:                                               /* finish */
        if (!d->drop_ms) { wl_error(c, o->id, 0, "finish before the drop"); return; }
        if (!s) return;
        if (src->ver >= 3) { post(src->c, src->id, 4, ""); flush(src->c); }     /* dnd_finished */
        dnd_unlink(o);
        return;
    case 4:                                               /* set_actions */
        if (a[0].u & ~7u) { wl_error(c, o->id, 1, "invalid action mask"); return; }
        if (a[1].u && ((a[1].u & (a[1].u - 1)) || !(a[1].u & a[0].u))) { wl_error(c, o->id, 2, "invalid action"); return; }
        d->acts = a[0].u;
        d->pref = a[1].u;
        dnd_action(o);
        return;
    }
}
static void x_dndoffer(struct wlo *o)
{
    struct wdoff *d = o->data;
    if (!d) return;
    struct wlo *src = d->src;
    if (src && d->drop_ms && src->ver >= 3) {             /* dropped and never finished: an old target says no finish */
        post(src->c, src->id, o->ver >= 3 ? 2 : 4, "");   /* cancelled, dnd_finished */
        flush(src->c);
    }
    dnd_unlink(o);
    if (dnd.offer == o) dnd.offer = 0;
    kmfree(d);
    o->data = 0;
}
static const struct wli I_dndoffer = { "wl_data_offer", N(r_offer), r_offer, d_dndoffer, x_dndoffer };

/* ------------------------------------------------------------ the icon */
static void dnd_icon_free(void)
{
    if (dnd.L) wm_layer_free(dnd.L);
    dnd.L = 0;
}
static void dnd_icon(void)                                /* the icon at the pointer, as its surface is now */
{
    struct wsurf *s = dnd.icon;
    int w = s && s->has && s->px ? surf_lw(s) : 0, h = w ? surf_lh(s) : 0;
    if (w <= 0 || h <= 0 || w > DND_ICON_MAX || h > DND_ICON_MAX) { dnd_icon_free(); return; }
    int x = dnd.x + dnd.ix, y = dnd.y + dnd.iy;
    if (!dnd.L) {
        if (!(dnd.L = wm_layer_new(LK_TIP, x, y, w, h, 1))) return;      /* LK_TIP: wm_layer_at looks through it */
        dnd.L->shadow = GFX_SH_NONE;
        dnd.L->radius = 0;
        dnd.L->owner = 0;
    } else if ((dnd.L->w != w || dnd.L->h != h) && wm_layer_resize(dnd.L, w, h)) { dnd_icon_free(); return; }
    wm_layer_move(dnd.L, x, y);
    struct ui_layer *L = dnd.L;
    wm_worker_wait();                                     /* the worker may be composing this layer */
    memset(L->px, 0, (size_t)L->pw * (size_t)L->ph * 4);
    pop_draw(s, L, 0, 0, 0);
    for (size_t i = 0, n = (size_t)L->pw * (size_t)L->ph; i < n; i++) {     /* premultiplied -> straight, as pop_show */
        uint32_t v = L->px[i], al = v >> 24;
        if (al && al != 255) {
            uint32_t r = ((v >> 16) & 255) * 255 / al, g = ((v >> 8) & 255) * 255 / al, b = (v & 255) * 255 / al;
            L->px[i] = al << 24 | (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
        }
    }
    wm_layer_show(L, 1);
    wm_layer_raise(L);
    wm_layer_damage(L);
}
/* wl_surface.attach's x, y and wl_surface.offset of a drag's icon: they move it at its next commit */
static void dnd_offset(struct wsurf *s, int x, int y)
{
    if (dnd.c && s == dnd.icon) { dnd.pdx += x; dnd.pdy += y; }
}
static void dnd_commit(struct wsurf *s)
{
    if (!dnd.c || s != dnd.icon) return;
    dnd.ix += sp(dnd.pdx);
    dnd.iy += sp(dnd.pdy);
    dnd.pdx = dnd.pdy = 0;
    dnd_icon();
}

/* ------------------------------------------------------------ where the pointer is */
/* the surface at screen x, y that may be a target (a menu's, a window's content) and the place in it, 0: none */
static struct wsurf *dnd_at(int x, int y, int *lx, int *ly)
{
    struct wpop *p = pop_at(x, y);
    if (p && p->o && p->xs && p->xs->s) {
        *lx = x - p->x + (p->xs->geom_set ? p->xs->geom.x : 0);
        *ly = y - p->y + (p->xs->geom_set ? p->xs->geom.y : 0);
        return p->xs->s;
    }
    struct ui_layer *l = wm_layer_at(x, y);
    struct ui_window *w = l && l->kind == LK_WINDOW ? l->owner : 0;
    struct wtop *t = w && !w->modal_count && !w->minimized ? top_of_win(wm_handle(w)) : 0;
    struct ui_rect r;
    int gx, gy;
    if (!t || t->orphan || !t->o || !t->xs || !t->xs->s) return 0;
    wm_content_rect(w, &r);
    if (!ui_rect_hit(&r, x, y)) return 0;
    top_off(t, &gx, &gy);
    *lx = x - r.x + gx;
    *ly = y - r.y + gy;
    return t->xs->s;
}
static struct wlo *dnd_device(struct wlc *c)
{
    for (struct wlo *d = dd_list; d; d = d->next) if (d->c == c) return d;
    return 0;
}
static void dnd_enter(struct wsurf *s, int lx, int ly)
{
    struct wlc *c = s->o->c;
    struct wlo *d = dnd_device(c), *n = 0;
    dnd.over = s;
    if (!d) return;
    dnd.dev = d;
    if (dnd.src) {
        struct wsrc *ss = dnd.src->data;
        struct wdoff *od = kzalloc(sizeof *od);
        if (od && !(n = obj_new_srv(c, &I_dndoffer, d->ver, od))) kmfree(od);
        if (n) {
            od->src = dnd.src;
            ss->doff = n;
            post(c, d->id, 0, "n", n->id);                /* data_offer */
            for (int i = 0; i < ss->n; i++) post(c, n->id, 0, "s", ss->mime[i]);
            if (n->ver >= 3) post(c, n->id, 1, "u", dnd_src_acts(dnd.src));     /* source_actions */
        }
    }
    dnd.offer = n;
    post(c, d->id, 1, "uoffo", next_serial(), s->o->id, lfix(lx), lfix(ly), n ? n->id : 0u);
    flush(c);
    if (n && n->ver < 3) dnd_action(n);                   /* a target before version 3 says no actions: copy */
}
/* leave the surface that had enter; dropped: its offer stays the source's for the transfer */
static void dnd_leave(int dropped)
{
    struct wsurf *s = dnd.over;
    struct wlo *dev = dnd.dev, *off = dnd.offer, *src = dnd.src;
    dnd.over = 0;
    dnd.dev = dnd.offer = 0;
    if (!s) return;
    if (dev) { post(dev->c, dev->id, 2, ""); flush(dev->c); }
    if (dropped || !off) return;
    dnd_unlink(off);
    struct wsrc *ss = src ? src->data : 0;
    if (!ss) return;
    if (ss->accepted) { ss->accepted = 0; post(src->c, src->id, 0, "s", (const char *)0); }
    if (ss->act) { ss->act = 0; if (src->ver >= 3) post(src->c, src->id, 5, "u", 0u); }
    flush(src->c);
}
static void dnd_focus(void)
{
    int lx = 0, ly = 0;
    struct wsurf *s = lock_is_on ? 0 : dnd_at(dnd.x, dnd.y, &lx, &ly);
    if (s && !dnd.src && s->o->c != dnd.c) s = 0;        /* a drag without a source: its own surfaces only */
    if (s != dnd.over) {
        dnd_leave(0);
        if (s) dnd_enter(s, lx, ly);
        return;
    }
    if (s && dnd.dev) {
        post(dnd.dev->c, dnd.dev->id, 3, "uff", now32(), lfix(lx), lfix(ly));
        flush(dnd.dev->c);
    }
}

/* ------------------------------------------------------------ begin, end */
static void dnd_end(int dropped)
{
    if (!dnd.c) return;
    dnd_leave(dropped);
    dnd_icon_free();
    swallow_btn |= dnd.held;                              /* buttons still down: their release goes to nobody */
    memset(&dnd, 0, sizeof dnd);
}
static void dnd_cancel(const char *why)
{
    if (!dnd.c) return;
    klog(KLOG_INFO, "wl: drag of client %d cancelled (%s)", dnd.c->idx, why);
    dnd_leave(0);
    if (dnd.src) src_cancel(dnd.src);
    dnd_end(0);
}
static void dnd_drop(void)
{
    struct wlo *src = dnd.src, *off = dnd.offer, *dev = dnd.dev;
    struct wsrc *ss = src ? src->data : 0;
    int ok = dev && (ss ? off && ss->accepted && ss->act : dnd.over && dnd.over->o->c == dnd.c);
    if (!ok) { dnd_cancel("no target took it"); return; }
    if (off) ((struct wdoff *)off->data)->drop_ms = clock_ms() | 1;
    post(dev->c, dev->id, 4, "");                         /* drop */
    flush(dev->c);
    if (src && src->ver >= 3) { post(src->c, src->id, 3, ""); flush(src->c); }  /* dnd_drop_performed */
    klog(KLOG_INFO, "wl: drag of client %d dropped on client %d", dnd.c->idx, dev->c->idx);
    dnd_end(1);
}
/* wl_data_device.start_drag (wl_clip.h's d_ddevice) */
static void dnd_start(struct wlc *c, struct wlo *dev, struct wla *a)
{
    struct wlo *src = a[0].o;
    struct wsurf *origin = surf_of(a[1].o), *icon = surf_of(a[2].o);
    struct wsrc *ss = src ? src->data : 0;
    const char *no = 0;
    if (!origin || (a[2].o && !icon)) { wl_error(c, dev->id, 0, "start_drag: not a surface"); return; }
    if (icon && icon->role && icon->role != ROLE_DND) { wl_error(c, dev->id, 0, "start_drag: the icon has another role"); return; }
    if (lock_is_on) no = "the lock";
    else if (dnd.c) no = "a drag is on";
    else if (!c->press_serial || (int32_t)(a[3].u - c->press_serial) < 0 || (int32_t)(serial_n - a[3].u) <= 0) no = "not a press of its";
    else if (btn_client != c || !btn_held) no = "no button held";
    else if (!ptr_focus || ptr_focus->o->c != c) no = "the pointer is elsewhere";
    else if (ss && (ss->dnd || clip_src == src)) no = "a source used before";
    if (no) {
        klog(KLOG_INFO, "wl: client %d: a drag refused (%s)", c->idx, no);
        if (src) src_cancel(src);
        return;
    }
    memset(&dnd, 0, sizeof dnd);
    dnd.c = c;
    dnd.src = src;
    dnd.origin = origin;
    dnd.icon = icon;
    dnd.btn = dnd.held = btn_held;
    if (ss) ss->dnd = 1;
    if (icon) icon->role = ROLE_DND;
    wm_pointer(&dnd.x, &dnd.y);
    ptr_leave();                                          /* the pointer is the drag's now */
    btn_held = 0;                                         /* the client hears of no release */
    wm_set_capture_none();                                /* nor any window: wm.c's capture of the press ends */
    plain_pop = 0;
    plain_btn = wm_btn = 0;
    klog(KLOG_INFO, "wl: drag of client %d: %d types%s, icon %dx%d", c->idx, ss ? ss->n : 0, src ? "" : " (within it)",
         icon && icon->has ? surf_lw(icon) : 0, icon && icon->has ? surf_lh(icon) : 0);
    dnd_icon();
    dnd_focus();
}

/* ------------------------------------------------------------ hooks */
/* wl_grab_mouse: every pointer event while a drag is on; 0: there is none */
static int dnd_mouse(int x, int y, uint8_t pressed, uint8_t released, int moved)
{
    if (!dnd.c) return 0;
    dnd.held = (uint8_t)((dnd.held | pressed) & ~released);
    if (moved) {
        dnd.x = x;
        dnd.y = y;
        if (dnd.L) wm_layer_move(dnd.L, x + dnd.ix, y + dnd.iy);
        dnd_focus();
    }
    if (released & dnd.btn) dnd_drop();
    return 1;
}
static void dnd_key(const struct input_key *k)            /* wl_input.h: every key */
{
    if (dnd.c && k->down && k->code == KEY_ESC) dnd_cancel("Esc");
}
static void dnd_suspend(void) { dnd_cancel("the lock or the rescue screen"); }      /* wl_input.h */
static void dnd_source_gone(struct wlo *o)                /* wl_clip.h: x_dsource */
{
    struct wsrc *s = o->data;
    if (s && s->doff) dnd_unlink(s->doff);
    if (dnd.c && dnd.src == o) {
        dnd.src = 0;
        dnd_cancel("its source is gone");
    }
}
static void dnd_device_gone(struct wlo *o) { if (dnd.dev == o) dnd.dev = 0; }     /* wl_clip.h: x_ddevice */
static void dnd_surface_gone(struct wsurf *s)             /* x_surface */
{
    if (!dnd.c) return;
    if (s == dnd.icon) { dnd.icon = 0; dnd_icon_free(); }
    if (s == dnd.over) dnd_leave(0);
    if (s == dnd.origin) { dnd.origin = 0; dnd_cancel("its surface is gone"); }
}
