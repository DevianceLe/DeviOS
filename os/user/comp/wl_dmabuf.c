/* wl_dmabuf.c -- zwp_linux_dmabuf_v1 (version 4), part of wl_server.c (which includes it).
 *
 * OpenGL and Vulkan programs that draw with the Radeon hand their frames over as dma-bufs of /dev/dri
 * (kernel/addons/gpu/gpu_drm.c).  One plane, linear, XRGB8888 or ARGB8888: such a buffer is mapped like a wl_shm
 * pool's memory and copied at the commit the same way.  Unlike wl_shm the picture may still be in the
 * making when the commit arrives: the dma-buf polls readable once the GPU is done with it, and until then
 * the client's requests wait (dmabuf_hold), not the desktop.
 * Offered only while a card offers a render node; without one Mesa draws with the CPU into wl_shm.
 *
 * gpu-unified: the same for every card (kernel/gpudri.h).  The render node is the first of /dev/dri/renderD128..135
 * that is there (the first card's), and the feedback names it.  A card's dma-buf only has to map (PROT_READ, MAP_SHARED: its
 * pixels, linear, in memory the CPU reads) and poll readable when its jobs are done: the composition does not know the card.
 * A fenced client (linux.ko's DVFP_GPU: Discord, Chrome ...) gets the global too; its dma-bufs count among its pools and
 * are read where they lie, as a dma-buf cannot be made shorter under us (a memfd can: wl_server.c reads those first). */
#define DMA_XR24 0x34325258u
#define DMA_AR24 0x34325241u
#define DMA_HANG_MS 2000                        /* a job this late was most likely ended by the driver (gpu_hang.c) */
#define DMA_HOLD_MS 12000                       /* longer than the driver takes to end a job that hangs */
int pfile_fd(const struct pfile *f);             /* comp_sys.c */
struct memfd *memfd_of_dmabuf(struct pfile *f, uint64_t need);
struct wparams { struct pfile *f; uint32_t off, stride, modhi, modlo; int bad, used; };

static uint32_t dmabuf_minor = 128;            /* the render node's minor, as dmabuf_there found it last */
static int dmabuf_there(void)
{
    char node[24];
    for (uint32_t m = 128; m < 136; m++) {
        ksnprintf(node, sizeof node, "/dev/dri/renderD%u", m);
        if (dv_syscall(21, (long)node, 0, 0, 0, 0, 0) == 0) { dmabuf_minor = m; return 1; }   /* access(F_OK) */
    }
    return 0;
}

static void bind_dmabuf(struct wlc *c, struct wlo *o)
{
    if (o->ver >= 4) return;                                    /* the feedback says it */
    for (int i = 0; i < 2; i++) {
        uint32_t f = i ? DMA_AR24 : DMA_XR24;
        post(c, o->id, 0, "u", f);
        if (o->ver >= 3) post(c, o->id, 1, "uuu", f, 0u, 0u);
    }
}

static void dmabuf_feedback(struct wlc *c, struct wlo *o)
{
    static struct pfile *table;
    static const uint32_t entries[8] = { DMA_XR24, 0, 0, 0, DMA_AR24, 0, 0, 0 };        /* format, pad, modifier: LINEAR */
    uint64_t dev = (226u << 8) | dmabuf_minor;                  /* the render node (Linux's dev_t for major 226, minor < 256) */
    static const uint16_t both[2] = { 0, 1 };
    if (!table) table = memfd_kernel("dmabuf-formats", entries, sizeof entries);
    if (!table) { wl_error(c, 1, 2, "out of memory"); return; }
    post(c, o->id, 1, "hu", table, (uint32_t)sizeof entries);   /* format_table */
    post(c, o->id, 2, "a", (const void *)&dev, 8u);             /* main_device */
    post(c, o->id, 4, "a", (const void *)&dev, 8u);             /* tranche_target_device */
    post(c, o->id, 6, "u", 0u);                                 /* tranche_flags */
    post(c, o->id, 5, "a", (const void *)both, 4u);             /* tranche_formats */
    post(c, o->id, 3, "");                                      /* tranche_done */
    post(c, o->id, 0, "");                                      /* done */
}

static void d_dmabuf(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    if (op == 1) {
        struct wparams *p = kzalloc(sizeof *p);
        if (!p) { wl_error(c, 1, 2, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &I_dmaparams, o->ver, p)) kmfree(p);
        return;
    }
    struct wlo *f = obj_new(c, a[0].u, &I_dmafeedback, o->ver, 0);
    if (f) dmabuf_feedback(c, f);
}

static void d_dmafeedback(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c; (void)op; (void)a;
    obj_destroy(o);
}

static void x_dmaparams(struct wlo *o)
{
    struct wparams *p = o->data;
    if (p) { if (p->f) proc_pfile_put(p->f); kmfree(p); }
    o->data = 0;
}

/* a wl_buffer on the plane's dma-buf: the file moves to the buffer's own pool.  0, or why not */
static const char *dmabuf_make(struct wlc *c, struct wparams *p, uint32_t id, int32_t w, int32_t h, uint32_t fmt, uint32_t flags)
{
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return "bad size";
    if (fmt != DMA_XR24 && fmt != DMA_AR24) return "format not offered";
    if (p->bad || !p->f || p->modhi || p->modlo || flags) return "one linear plane, no flags";
    if (p->stride < (uint32_t)w * 4 || p->stride > 65536 || p->off > 0x10000000u) return "bad stride or offset";
    uint64_t need = (uint64_t)p->off + (uint64_t)(h - 1) * p->stride + (uint64_t)w * 4;
    if (c->fenced && fence_pools(c)) return "too many pools";
    struct memfd *m = need > 0x7FFFFFFFu ? 0 : memfd_of_dmabuf(p->f, need);
    if (!m) return "the dma-buf is too small or cannot be mapped";
    struct wbuf_pool *pl = kzalloc(sizeof *pl);
    struct wbuf *b = kzalloc(sizeof *b);
    if (!pl || !b) { kmfree(pl); kmfree(b); return "out of memory"; }
    pl->refs = 1; pl->f = p->f; pl->m = m; pl->size = (int32_t)need; pl->dma = 1;
    if (c->fenced) { pl->fc = c; c->npools++; }                 /* gpu-unified: a fenced client's, among its pools */
    p->f = 0;
    b->pool = pl; b->off = (int32_t)p->off; b->w = w; b->h = h; b->stride = (int32_t)p->stride; b->fmt = fmt == DMA_XR24;
    b->o = obj_new(c, id, &I_buffer, 1, b);
    if (!b->o) { pool_put(pl); kmfree(b); }                     /* (obj_new said why) */
    static int told[WLC_MAX], pid[WLC_MAX];
    if (pid[c->idx] != c->pid) { pid[c->idx] = c->pid; told[c->idx] = 0; }
    if (told[c->idx]++ < 1) klog(KLOG_INFO, "wl: client %d pid %d shows dma-bufs: %dx%d, %u bytes a row", c->idx, c->pid, w, h, p->stride);
    return 0;
}

static void d_dmaparams(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wparams *p = o->data;
    if (op == 0) { obj_destroy(o); return; }
    if (op == 1) {                                              /* add: fd, plane, offset, stride, modifier */
        if (p->used) { wl_error(c, o->id, 0, "add: the params were used"); return; }
        if (a[1].u > 3) { wl_error(c, o->id, 1, "add: bad plane"); return; }
        if (a[1].u || p->f) { p->bad = 1; return; }
        p->f = a[0].f;
        a[0].f = 0;
        p->off = a[2].u; p->stride = a[3].u; p->modhi = a[4].u; p->modlo = a[5].u;
        return;
    }
    if (p->used) { wl_error(c, o->id, 0, "create: the params were used"); return; }
    p->used = 1;
    if (op == 2) { post(c, o->id, 1, ""); return; }             /* create: failed (its buffer would need an id of ours) */
    const char *e = dmabuf_make(c, p, a[0].u, (int32_t)a[1].u, (int32_t)a[2].u, a[3].u, a[4].u);
    if (e) { klog(KLOG_WARN, "wl: client %d: dma-buf refused: %s", c->idx, e); wl_error(c, o->id, 7, e); }
}

/* s is about to be committed with a dma-buf the GPU still draws into: 1 = later */
static int dmabuf_hold(struct wlc *c, struct wsurf *s)
{
    struct wlo *bo = s && s->p_attach && !s->p_null ? obj_get(c, s->p_bid) : 0;
    int wait = 0;
    if (bo && bo->uid == s->p_buid && bo->ifc == &I_buffer && ((struct wbuf *)bo->data)->pool->dma) {
        struct dv_pollfd pf = { pfile_fd(((struct wbuf *)bo->data)->pool->f), DV_POLLIN, 0 };
        wait = dv_poll(&pf, 1, 0) == 0;
    }
    uint64_t now = clock_ms();
    if (!wait) {
        if (c->held && now - c->held >= DMA_HANG_MS) { c->nudge = now + 1000; c->nudged = 0; }
        c->held = 0;
        return 0;
    }
    if (!c->held) c->held = now ? now : 1;
    if (now - c->held < DMA_HOLD_MS) return 1;
    klog(KLOG_WARN, "wl: client %d: a dma-buf was not finished after %d s; shown as it is", c->idx, DMA_HOLD_MS / 1000);
    c->held = 0;
    return 0;
}
