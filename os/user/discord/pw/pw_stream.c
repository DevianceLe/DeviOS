/* pw_stream.c -- screen-share, libpipewire-0.3.so.0 for Discord (pw.h): pw_stream, an input stream of one share's pictures.
 *
 * Discord connects an input stream to the share's node.  We open dv_cast_stream_v1 for that number; dv-compositor answers
 * with a pool (count pictures, each on pages of its own, XRGB8888 = SPA's BGRx).  Then, as with PipeWire: PAUSED, the format
 * (param_changed), one add_buffer for each picture (MemFd: the pool's fd, the picture's offset, and our own mapping as data),
 * STREAMING; process for each new picture; dequeue gives Discord the newest, queue gives it back (release).  A picture that
 * waited and was not taken goes back when a newer one comes: the screen's latest is what counts.
 * When the screen's size changes dv-compositor ends the stream: we open it again once, and Discord hears the new format. */
#include "pw.h"

enum { NR_mmap = 9, NR_munmap = 11 };
enum { E_NOTSUP = 95, E_INVAL = 22, E_PIPE = 32 };
enum { SPA_DIRECTION_INPUT = 0, PW_STREAM_FLAG_INACTIVE = 1 << 1 };

static void set_state(struct pwi_stream *s, int state, const char *err)
{
    int old = s->state;
    if (old == state && state != PW_STREAM_STATE_ERROR) return;
    s->state = state;
    s->error = err;
    pwi_log("stream %p: %s -> %s%s%s", s, pw_stream_state_as_string(old), pw_stream_state_as_string(state), err ? ": " : "", err ? err : "");
    PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, state_changed, old, state, err);
}
static void err_later(struct pwi_stream *s, const char *why)
{
    size_t n = pwi_len(why);
    if (n >= sizeof s->errbuf) n = sizeof s->errbuf - 1;
    pwi_cpy(s->errbuf, why, n);
    s->errbuf[n] = 0;
    s->err_pending = 1;
    if (s->core) pwi_wake(pwi_core_loop(s->core));
}

/* ------------------------------------------------------------ the video format, as a pod */
static uint8_t *pod_prop(uint8_t *o, uint32_t key, uint32_t type, uint32_t size, uint32_t a, uint32_t b)
{
    uint32_t v[6] = { key, 0, size, type, a, b };
    pwi_cpy(o, v, sizeof v);
    return o + 24;                                            /* key, flags, the pod's size and type, a value padded to 8 */
}
int pwi_pod_format(uint8_t *b, size_t cap, uint32_t id, uint32_t fmt, uint32_t w, uint32_t h)
{
    if (cap < 8 + 8 + 6 * 24) return -1;
    uint8_t *o = b + 8;
    uint32_t hd[2] = { 0x40003, id };                         /* SPA_TYPE_OBJECT_Format, EnumFormat or Format */
    pwi_cpy(o, hd, 8);
    o += 8;
    o = pod_prop(o, 1, 3, 4, 2, 0);                           /* mediaType: Id video */
    o = pod_prop(o, 2, 3, 4, 1, 0);                           /* mediaSubtype: Id raw */
    o = pod_prop(o, 0x20001, 3, 4, fmt, 0);                   /* VIDEO_format: Id */
    o = pod_prop(o, 0x20003, 10, 8, w, h);                    /* VIDEO_size: Rectangle */
    o = pod_prop(o, 0x20004, 11, 8, 0, 1);                    /* VIDEO_framerate: Fraction 0/1, as it changes */
    o = pod_prop(o, 0x20005, 11, 8, w * h > 1920u * 1080u ? 20 : 30, 1);   /* VIDEO_maxFramerate: dv-compositor's rate */
    uint32_t hdr[2] = { (uint32_t)(o - b - 8), 15 };          /* SPA_TYPE_Object */
    pwi_cpy(b, hdr, 8);
    return (int)(o - b);
}
/* what Discord offers, for the log: the formats of its EnumFormat pods (a value or a choice's values), with a modifier or not */
static void log_offer(const struct spa_pod *pod)
{
    const uint8_t *p = (const uint8_t *)pod;
    uint32_t size = pod->size, type = pod->type;
    if (type != 15 || size < 8 || size > 65536) { pwi_log("connect: a param of type %u", type); return; }
    uint32_t ot, oid;
    pwi_cpy(&ot, p + 8, 4);
    pwi_cpy(&oid, p + 12, 4);
    int mod = 0;
    char fm[64];
    uint32_t nf = 0;
    for (uint32_t at = 8; at + 16 <= size;) {
        uint32_t key, vsize, vtype;
        pwi_cpy(&key, p + 8 + at, 4);
        pwi_cpy(&vsize, p + 8 + at + 8, 4);
        pwi_cpy(&vtype, p + 8 + at + 12, 4);
        if (vsize > size - at - 16) break;
        if (key == 0x20002) mod = 1;
        if (key == 0x20001) {
            const uint8_t *v = p + 8 + at + 16;
            uint32_t n = vtype == 3 ? 1 : 0, step = 4, off = 0;
            if (vtype == 19 && vsize >= 16) {                 /* Choice: type, flags, the child pod's size and type, values */
                uint32_t csize;
                pwi_cpy(&csize, v + 8, 4);
                step = csize ? csize : 4;
                off = 16;
                n = (vsize - 16) / step;
            }
            for (uint32_t i = 0; i < n && nf + 4 < sizeof fm; i++) {
                uint32_t f;
                pwi_cpy(&f, v + off + i * step, 4);
                if (nf) fm[nf++] = ',';
                if (f >= 10) fm[nf++] = (char)('0' + f / 10 % 10);
                fm[nf++] = (char)('0' + f % 10);
            }
        }
        at += 16 + ((vsize + 7) & ~7u);
    }
    fm[nf] = 0;
    pwi_log("connect: offers object %x id %u, formats %s%s", ot, oid, nf ? fm : "-", mod ? " (dma-buf modifiers)" : "");
}

/* ------------------------------------------------------------ the pool */
static void pool_free(struct pwi_pool *p)
{
    if (p->map) pwi_sys(NR_munmap, (long)p->map, (long)p->size, 0, 0, 0, 0);
    pwi_close(p->fd);
    pwi_set(p, 0, sizeof *p);
    p->fd = -1;
}
static void bufs_setup(struct pwi_stream *s)
{
    struct pwi_pool *p = &s->cur;
    for (uint32_t i = 0; i < p->count; i++) {
        void *ud = s->pb[i].user_data;
        pwi_set(&s->pb[i], 0, sizeof s->pb[i]);
        s->pb[i].user_data = ud;
        s->pb[i].buffer = &s->sb[i];
        s->sb[i].n_metas = 2;
        s->sb[i].n_datas = 1;
        s->sb[i].metas = s->meta[i];
        s->sb[i].datas = &s->sd[i];
        s->meta[i][0].type = SPA_META_Header;
        s->meta[i][0].size = sizeof s->mh[i];
        s->meta[i][0].data = &s->mh[i];
        s->meta[i][1].type = SPA_META_VideoCrop;
        s->meta[i][1].size = sizeof s->crop[i];
        s->meta[i][1].data = &s->crop[i];
        s->sd[i].type = SPA_DATA_MemFd;
        s->sd[i].flags = 1 | 8;                               /* READABLE, MAPPABLE */
        s->sd[i].fd = p->fd;
        s->sd[i].mapoffset = i * p->one;
        s->sd[i].maxsize = p->one;
        s->sd[i].data = p->map + (size_t)i * p->one;
        s->sd[i].chunk = &s->ch[i];
        s->ch[i].offset = 0;
        s->ch[i].size = p->stride * p->h;
        s->ch[i].stride = (int32_t)p->stride;
        s->ch[i].flags = 0;
        s->crop[i].x = s->crop[i].y = 0;
        s->crop[i].w = p->w;
        s->crop[i].h = p->h;
    }
}
static void give_back(struct pwi_stream *s, int i)
{
    s->st[i] = 0;
    if (s->wl_id && s->core) pwi_core_send(s->core, s->wl_id, 1, "u", (uint32_t)i);
}

/* ------------------------------------------------------------ dv_cast_stream_v1 */
static void cast_open(struct pwi_stream *s)
{
    struct pwi_core *c = s->core;
    int cast = c ? pwi_core_cast(c) : -1;
    if (cast <= 0) { if (cast < 0) err_later(s, "no connection to dv-compositor"); return; }
    uint32_t node = s->target, w, h;
    if (node == PW_ID_ANY) node = pwi_core_first_node(c);
    if (node == PW_ID_ANY || pwi_core_node_size(c, node, &w, &h)) { err_later(s, "no such share (it ended, or another program's)"); return; }
    s->wl_id = pwi_core_newid(c);
    if (!s->wl_id) { err_later(s, "no object ids left"); return; }
    s->target = node;
    s->opened = 0;
    pwi_core_send(c, (uint32_t)cast, 2, "uu", s->wl_id, node);
    pwi_log("stream %p: open %u (object %u)", s, node, s->wl_id);
}
static void cast_close(struct pwi_stream *s)
{
    if (s->wl_id && s->core) pwi_core_send(s->core, s->wl_id, 0, "");
    s->wl_id = 0;
}
void pwi_stream_core_up(struct pwi_stream *s) { if (s->connected && !s->wl_id && !s->err_pending) cast_open(s); }
void pwi_stream_core_gone(struct pwi_stream *s, const char *why)
{
    if (!why) { cast_close(s); return; }                      /* detached: the core goes */
    s->wl_id = 0;
    if (s->connected) err_later(s, why);
}
int pwi_stream_event(struct pwi_stream *s, uint32_t id, uint32_t op, const uint8_t *p, uint32_t n, int fd)
{
    if (!id || id != s->wl_id) return 0;
    uint32_t v[6];
    for (uint32_t i = 0; i < 6; i++) { v[i] = 0; if (i * 4 + 4 <= n) pwi_cpy(&v[i], p + i * 4, 4); }
    if (op == 0) {                                            /* buffers: (fd) w h stride count size */
        uint32_t w = v[0], h = v[1], stride = v[2], count = v[3], one = v[4];
        uint64_t total = (uint64_t)one * count;
        if (fd < 0 || n < 20 || !w || !h || w > 16384 || h > 16384 || stride < w * 4 || stride > 65536 || !count || count > PWI_BUFS ||
            (uint64_t)stride * h > one || (one & 4095) || total > (1ull << 30)) {
            pwi_close(fd);
            pwi_log("stream %p: a pool that makes no sense (%ux%u stride %u, %u of %u)", s, w, h, stride, count, one);
            err_later(s, "dv-compositor sent a pool that makes no sense");
            return 1;
        }
        long m = pwi_sys(NR_mmap, 0, (long)total, 1, 1, fd, 0);    /* PROT_READ, MAP_SHARED */
        if (m < 0 && m > -4096) { pwi_close(fd); err_later(s, "the pictures' memory cannot be mapped"); return 1; }
        if (s->cur.fd >= 0 && !s->fresh) s->old = s->cur;     /* Discord had it: it lets go first (pwi_stream_run) */
        else if (s->cur.fd >= 0) pool_free(&s->cur);
        s->cur.fd = fd; s->cur.map = (uint8_t *)m; s->cur.size = (size_t)total;
        s->cur.w = w; s->cur.h = h; s->cur.stride = stride; s->cur.count = count; s->cur.one = one;
        for (int i = 0; i < PWI_BUFS; i++) s->st[i] = 0;
        s->nready = 0;
        s->news = 0;
        s->fresh = 1;
        s->opened = 1;
        pwi_log("stream %p: pool of %u, %ux%u stride %u", s, count, w, h, stride);
    } else if (op == 1) {                                     /* frame: index ms */
        uint32_t i = v[0];
        if (fd >= 0) pwi_close(fd);
        if (i >= s->cur.count || s->st[i]) { pwi_log("stream %p: frame %u is not one we can take", s, i); return 1; }
        for (int k = 0; k < s->nready; k++) give_back(s, s->ready[k]);     /* only the newest waits */
        s->nready = 0;
        s->st[i] = 1;
        s->ready[s->nready++] = (int)i;
        s->mh[i].flags = 0;
        s->mh[i].offset = 0;
        s->mh[i].pts = (int64_t)pwi_now_ns();
        s->mh[i].dts_offset = 0;
        s->mh[i].seq = s->seq++;
        s->news = 1;
    } else if (op == 2) {                                     /* ended */
        if (fd >= 0) pwi_close(fd);
        uint64_t now = pwi_now_ns();
        int again = s->opened && s->connected && now - s->reopened_ns > 2000000000ull;
        pwi_log("stream %p: ended by dv-compositor%s", s, again ? ", opening it again (the screen's size changed?)" : "");
        cast_close(s);
        if (again) { s->reopened_ns = now; cast_open(s); }
        else { if (s->core) pwi_core_node_gone(s->core, s->target); err_later(s, "the share ended"); }
    } else if (fd >= 0) pwi_close(fd);
    return 1;
}

int pwi_stream_work(struct pwi_stream *s)
{
    if (s->dead || !s->connected) return 0;
    if (s->err_pending) return 1;
    if (s->state == PW_STREAM_STATE_ERROR) return 0;
    if (s->fresh) return 1;
    if (s->state == PW_STREAM_STATE_PAUSED && s->active && s->nbuf) return 1;
    if (s->state == PW_STREAM_STATE_STREAMING && !s->active) return 1;
    return s->news && s->state == PW_STREAM_STATE_STREAMING;
}
void pwi_stream_run(struct pwi_stream *s)
{
    if (s->err_pending) {
        s->err_pending = 0;
        set_state(s, PW_STREAM_STATE_ERROR, s->errbuf);
        return;
    }
    if (s->fresh && !s->dead) {
        s->fresh = 0;
        if (s->state == PW_STREAM_STATE_STREAMING) set_state(s, PW_STREAM_STATE_PAUSED, 0);
        if (s->state != PW_STREAM_STATE_PAUSED) set_state(s, PW_STREAM_STATE_PAUSED, 0);
        for (int i = 0; i < s->nbuf && !s->dead; i++) PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, remove_buffer, &s->pb[i]);
        s->nbuf = 0;
        if (s->old.fd >= 0 && s->old.map) pool_free(&s->old);
        if (s->dead) return;
        bufs_setup(s);
        uint8_t b[256];
        int len = pwi_pod_format(b, sizeof b, SPA_PARAM_Format, SPA_VIDEO_FORMAT_BGRx, s->cur.w, s->cur.h);
        PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, param_changed, SPA_PARAM_Format, len > 0 ? (const struct spa_pod *)b : 0);
        for (uint32_t i = 0; i < s->cur.count && !s->dead; i++) {
            PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, add_buffer, &s->pb[i]);
            s->nbuf = (int)i + 1;
        }
    }
    if (s->dead) return;
    if (s->state == PW_STREAM_STATE_PAUSED && s->active && s->nbuf) set_state(s, PW_STREAM_STATE_STREAMING, 0);
    if (s->state == PW_STREAM_STATE_STREAMING && !s->active) set_state(s, PW_STREAM_STATE_PAUSED, 0);
    if (s->news && s->state == PW_STREAM_STATE_STREAMING && !s->dead) {
        s->news = 0;
        PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, process);
    }
}

/* ------------------------------------------------------------ what Discord calls */
const char *pw_stream_state_as_string(int state)
{
    return state == PW_STREAM_STATE_ERROR ? "error" : state == PW_STREAM_STATE_UNCONNECTED ? "unconnected" :
           state == PW_STREAM_STATE_CONNECTING ? "connecting" : state == PW_STREAM_STATE_PAUSED ? "paused" :
           state == PW_STREAM_STATE_STREAMING ? "streaming" : "invalid-state";
}
void *pw_stream_new(void *core, const char *name, struct pw_properties *props)
{
    struct pwi_stream *s = core ? pwi_alloc(sizeof *s) : 0;
    if (!s) { pw_properties_free(props); return 0; }
    s->name = pwi_dup(name ? name : "stream");
    s->props = props ? props : pw_properties_new(0);
    s->hooks.next = s->hooks.prev = &s->hooks;
    s->cur.fd = s->old.fd = -1;
    s->target = PW_ID_ANY;
    s->node_id = PW_ID_ANY;
    pwi_core_attach(core, s);
    pwi_log("pw_stream_new %p", s);
    return s;
}
void pw_stream_add_listener(void *stream, struct spa_hook *h, const struct pw_stream_events *e, void *data)
{
    struct pwi_stream *s = stream;
    if (s && h) pwi_hook_add(&s->hooks, h, e, data);
}
int pw_stream_connect(void *stream, int direction, uint32_t target, uint32_t flags, const struct spa_pod **params, uint32_t n)
{
    struct pwi_stream *s = stream;
    if (!s || s->dead) return -E_INVAL;
    pwi_log("pw_stream_connect %p: direction %d, target %u, flags %x, %u params", s, direction, target, flags, n);
    for (uint32_t i = 0; params && i < n && i < 16; i++) if (params[i]) log_offer(params[i]);
    if (direction != SPA_DIRECTION_INPUT) return -E_NOTSUP;  /* we only show pictures; nobody here takes them */
    if (s->connected) return -E_INVAL;
    if (target == PW_ID_ANY) {                                /* or the target in the properties, as a number */
        const char *t = pw_properties_get(s->props, "target.object");
        if (!t) t = pw_properties_get(s->props, "node.target");
        uint32_t v = 0;
        int ok = t && *t;
        for (; ok && *t; t++) { if (*t < '0' || *t > '9') ok = 0; else v = v * 10 + (uint32_t)(*t - '0'); }
        if (ok) target = v;
    }
    s->target = target;
    s->flags = flags;
    s->active = !(flags & PW_STREAM_FLAG_INACTIVE);
    s->connected = 1;
    s->node_id = 0x7F00u + (uint32_t)((uintptr_t)s >> 12 & 0xFF);
    set_state(s, PW_STREAM_STATE_CONNECTING, 0);
    if (s->core && !s->dead) pwi_stream_core_up(s);
    if (s->core) pwi_wake(pwi_core_loop(s->core));
    return 0;
}
int pw_stream_disconnect(void *stream)
{
    struct pwi_stream *s = stream;
    if (!s) return -E_INVAL;
    if (!s->connected) return 0;
    pwi_log("pw_stream_disconnect %p", s);
    s->connected = 0;
    cast_close(s);
    for (int i = 0; i < s->nbuf && !s->dead; i++) PWI_EMIT(&s->hooks, !s->dead, struct pw_stream_events, remove_buffer, &s->pb[i]);
    s->nbuf = 0;
    pool_free(&s->cur);
    pool_free(&s->old);
    s->fresh = s->news = s->nready = s->err_pending = 0;
    for (int i = 0; i < PWI_BUFS; i++) s->st[i] = 0;
    if (!s->dead) set_state(s, PW_STREAM_STATE_UNCONNECTED, 0);
    return 0;
}
static void stream_free(void *p)
{
    struct pwi_stream *s = p;
    pw_properties_free(s->props);
    pwi_free(s->name);
    pwi_free(s);
}
void pw_stream_destroy(void *stream)
{
    struct pwi_stream *s = stream;
    if (!s || s->dead) return;
    pwi_log("pw_stream_destroy %p", s);
    pw_stream_disconnect(s);
    PWI_EMIT(&s->hooks, 1, struct pw_stream_events, destroy);
    s->dead = 1;
    pwi_hooks_clean(&s->hooks);
    if (s->core) pwi_core_detach(s->core, s);
    if (pwi_busy) pwi_later(s, stream_free); else stream_free(s);
}
struct pw_buffer *pw_stream_dequeue_buffer(void *stream)
{
    struct pwi_stream *s = stream;
    if (!s || !s->nready || s->fresh) return 0;
    int i = s->ready[--s->nready];                            /* the newest; there is one at most */
    s->nready = 0;
    s->st[i] = 2;
    return &s->pb[i];
}
int pw_stream_queue_buffer(void *stream, struct pw_buffer *b)
{
    struct pwi_stream *s = stream;
    if (!s || !b) return -E_INVAL;
    long i = b - s->pb;
    if (i < 0 || i >= PWI_BUFS || s->st[i] != 2) return -E_INVAL;
    give_back(s, (int)i);
    return 0;
}
int pw_stream_update_params(void *stream, const struct spa_pod **params, uint32_t n)
{
    (void)params;
    pwi_log("pw_stream_update_params %p: %u params", stream, n);
    return 0;
}
int pw_stream_set_active(void *stream, int active)
{
    struct pwi_stream *s = stream;
    if (!s) return -E_INVAL;
    s->active = active != 0;
    if (s->core) pwi_wake(pwi_core_loop(s->core));
    return 0;
}
static int state_of(struct pwi_stream *s, const char **error)
{
    if (error) *error = s && s->state == PW_STREAM_STATE_ERROR ? s->error : 0;
    return s ? s->state : PW_STREAM_STATE_ERROR;
}
int pw_stream_get_state(void *stream, const char **error) { return state_of(stream, error); }
const char *pw_stream_get_name(void *stream) { return stream ? ((struct pwi_stream *)stream)->name : 0; }
const struct pw_properties *pw_stream_get_properties(void *stream) { return stream ? ((struct pwi_stream *)stream)->props : 0; }
uint32_t pw_stream_get_node_id(void *stream) { return stream ? ((struct pwi_stream *)stream)->node_id : PW_ID_ANY; }
int pw_stream_flush(void *stream, int drain) { (void)stream; (void)drain; return 0; }
int pw_stream_set_control(void *stream, uint32_t id, uint32_t n, void *values, ...) { (void)stream; (void)id; (void)n; (void)values; return 0; }   /* float *values */
int pw_stream_set_error(void *stream, int res, const char *error, ...)
{
    struct pwi_stream *s = stream;
    if (s && !s->dead) { err_later(s, error ? error : "error"); s->err_pending = 0; set_state(s, PW_STREAM_STATE_ERROR, s->errbuf); }
    return res;
}
