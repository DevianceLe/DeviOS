/* dc_tray.c -- Discord's icon in the taskbar's tray: the StatusNotifierWatcher on the stayer's bus (dc_bus.c), with dv-compositor's dv_tray_v1
 * behind it (user/include/dvtray.h, user/comp/wl_tray.h), which hands it to dv-shell.
 *
 * WHY.  Electron on Wayland has one way to a tray icon: the StatusNotifierItem of KDE's spec on the session bus.  It asks whether
 * org.kde.StatusNotifierWatcher has an owner and whether a host is there (IsStatusNotifierHostRegistered), takes a name of its own, exports
 * org.kde.StatusNotifierItem at /StatusNotifierItem and its menu (com.canonical.dbusmenu) at /com/canonical/dbusmenu, and registers.
 * Without a watcher it has no icon at all, and Discord's "minimize to tray" hides a window nobody can bring back.
 *
 * WHAT IT DOES.  The stayer is the watcher and the host in one, and only while dv-compositor has dv_tray_v1 (tray_there): otherwise
 * nobody owns the name, and Discord does what it did before.  For each item it asks the item's properties (GetAll: IconPixmap, ToolTip,
 * Title, Status, Menu, ItemIsMenu) and the menu's layout (GetLayout), again after each NewIcon, NewToolTip, NewTitle, NewStatus,
 * PropertiesChanged, LayoutUpdated or ItemsPropertiesUpdated, and gives dv-compositor the icon (made 32 pixels at most), the tooltip and the
 * menu (flat: a submenu's entries follow its name).  The compositor's events come back as calls: a left click Activate(x, y), a middle
 * click SecondaryActivate, a right click AboutToShow on the menu (or ContextMenu when there is none), a menu entry Event(id, "clicked").
 * The icon goes when Discord gives its name up or leaves the bus.
 *
 * THE COMPOSITOR'S CONNECTION is its own (as the portal's), opened when the stayer starts and again every TRAY_RETRY_MS while it is not
 * there (dv-compositor starts anew): then all items are sent again.  It never waits for it: what it does not take ends the connection.
 *
 * As dc_bus.c: nothing a client sends makes it fall, every length is looked at.  Nothing of what Discord says is logged: no tooltip, no label. */
#include "discord.h"
#include "dvtray.h"
#include "utf8cut.h"

#define WATCHER  "org.kde.StatusNotifierWatcher"
#define WPATH    "/StatusNotifierWatcher"
#define SNI      "org.kde.StatusNotifierItem"
#define DBM      "com.canonical.dbusmenu"
#define PROPS    "org.freedesktop.DBus.Properties"
#define TI       2                                      /* items at once: what dv-compositor takes of a fenced program */
#define TRAY_RETRY_MS 2000
#define CHUNK    2048                                   /* icon bytes in one message (a Wayland message: 4096 at most) */

struct sni {
    uint32_t owner;                                     /* the bus's client; 0: free */
    uint32_t key;                                       /* its number with dv-compositor */
    char name[96], path[96], menu[96];                  /* the bus name it registered (or ""), its object, its menu's */
    uint32_t s_props, s_menu, s_show;                   /* calls that wait for their answer: serials */
    int want_props, want_menu;                          /* asked again while a call waited */
    uint32_t state;
    char tip[DVT_TIP_MAX];
    int w, h;
    uint32_t px[DVT_ICON_MAX * DVT_ICON_MAX];
    uint8_t m[DVT_MENU_MAX];
    uint32_t nm;
    /* what dv-compositor has: sent again when it differs; on_comp 0: nothing (a new connection) */
    int on_comp, sw, sh;
    uint32_t sstate, snm;
    char stip[DVT_TIP_MAX];
    uint32_t spx[DVT_ICON_MAX * DVT_ICON_MAX];
    uint8_t sm[DVT_MENU_MAX];
};
static struct sni items[TI];
static uint32_t next_key;

/* ------------------------------------------------------------ dv-compositor */
enum { T_REG = 2, T_SYNC = 3, T_TRAY = 4 };
static int tfd = -1, tstate;                            /* 1 the registry asked, 2 bound: there */
static uint32_t tname;
static uint64_t tretry;
static uint8_t tin[4096];
static uint32_t ntin;

static void comp_lost(const char *why);
static int tsend(uint32_t id, int op, const char *sig, ...)     /* u: a number; s: a string; a: (const void *, uint32_t bytes) */
{
    uint8_t b[4096];
    uint32_t n = 8;
    __builtin_va_list ap;
    if (tfd < 0) return -1;
    __builtin_va_start(ap, sig);
    for (; *sig; sig++) {
        const void *p;
        uint32_t l;
        if (*sig == 's') { p = __builtin_va_arg(ap, const char *); l = (uint32_t)strlen(p) + 1; }
        else if (*sig == 'a') { p = __builtin_va_arg(ap, const void *); l = __builtin_va_arg(ap, uint32_t); }
        else {
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            if (n + 4 > sizeof b) { __builtin_va_end(ap); return -1; }
            memcpy(b + n, &v, 4);
            n += 4;
            continue;
        }
        uint32_t pd = (l + 3) & ~3u;
        if (n + 4 + pd > sizeof b) { __builtin_va_end(ap); return -1; }
        memcpy(b + n, &l, 4);
        memset(b + n + 4, 0, pd);
        if (l) memcpy(b + n + 4, p, l);
        n += 4 + pd;
    }
    __builtin_va_end(ap);
    uint32_t h = n << 16 | (uint32_t)op;
    memcpy(b, &id, 4);
    memcpy(b + 4, &h, 4);
    for (uint32_t k = 0; k < n;) {
        long r = dv_write(tfd, b + k, n - k);
        if (r == -EINTR) continue;
        if (r <= 0) { comp_lost("it does not take what it is sent"); return -1; }
        k += (uint32_t)r;
    }
    return 0;
}
int tray_there(void) { return tstate == 2; }

/* what changed since dv-compositor last heard of it: set, icon (in pieces), menu */
static void push(struct sni *t)
{
    if (tstate != 2 || !t->owner) return;
    if (!t->on_comp || t->sstate != t->state || strcmp(t->stip, t->tip)) {
        if (tsend(T_TRAY, DVT_RQ_SET, "uus", t->key, t->state, t->tip)) return;
        t->sstate = t->state;
        strlcpy(t->stip, t->tip, sizeof t->stip);
    }
    uint32_t bytes = (uint32_t)(t->w * t->h) * 4;
    if (!t->on_comp || t->sw != t->w || t->sh != t->h || memcmp(t->spx, t->px, bytes)) {
        if (!bytes && tsend(T_TRAY, DVT_RQ_ICON, "uuuua", t->key, 0u, 0u, 0u, (const void *)0, 0u)) return;
        for (uint32_t off = 0; off < bytes; off += CHUNK)
            if (tsend(T_TRAY, DVT_RQ_ICON, "uuuua", t->key, (uint32_t)t->w, (uint32_t)t->h, off, (const uint8_t *)t->px + off,
                      bytes - off < CHUNK ? bytes - off : (uint32_t)CHUNK)) return;
        t->sw = t->w;
        t->sh = t->h;
        memcpy(t->spx, t->px, bytes);
    }
    if (!t->on_comp || t->snm != t->nm || memcmp(t->sm, t->m, t->nm)) {
        if (tsend(T_TRAY, DVT_RQ_MENU, "ua", t->key, (const void *)t->m, t->nm)) return;
        t->snm = t->nm;
        memcpy(t->sm, t->m, t->nm);
    }
    t->on_comp = 1;
}

static void comp_lost(const char *why)
{
    if (tfd >= 0) { dv_close(tfd); if (tstate == 2) klog(KLOG_WARN, "discord tray: dv-compositor: %s", why); }
    tfd = -1;
    tstate = 0;
    tname = 0;
    ntin = 0;
    tretry = clock_ms() + TRAY_RETRY_MS;
    for (int i = 0; i < TI; i++) items[i].on_comp = 0;
}
static int comp_socket(void)                            /* a new connection to dv-compositor: fd or -errno */
{
    const char *dir = dv_getenv("XDG_RUNTIME_DIR"), *sock = dv_getenv("WAYLAND_DISPLAY");
    struct dv_sockaddr_un a = { DV_AF_UNIX, "" };
    ksnprintf(a.path, sizeof a.path, "%s/%s", dir ? dir : "/run/user/0", sock ? sock : "wayland-0");
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    int r = dv_connect(fd, &a, (uint32_t)(2 + strlen(a.path) + 1));
    if (r) { dv_close(fd); return r < 0 ? r : -EIO; }
    return fd;
}
static void comp_open(void)
{
    if (tfd >= 0 || clock_ms() < tretry) return;
    tretry = clock_ms() + TRAY_RETRY_MS;
    int fd = comp_socket();
    if (fd < 0) return;
    dv_fcntl(fd, DV_F_SETFL, DV_O_NONBLOCK);
    tfd = fd;
    ntin = 0;
    tname = 0;
    if (tsend(1, 1, "u", (uint32_t)T_REG) || tsend(1, 0, "u", (uint32_t)T_SYNC)) return;
    tstate = 1;
}

static void click(struct sni *t, uint32_t op, const uint8_t *p, uint32_t n);
static void comp_event(uint32_t id, uint32_t op, const uint8_t *p, uint32_t n)
{
    uint32_t v[3] = { 0, 0, 0 };
    for (uint32_t i = 0; i < 3 && i * 4 + 4 <= n; i++) memcpy(&v[i], p + i * 4, 4);
    if (id == 1 && op == 0) { comp_lost("it refused a request"); return; }
    if (id == 1) return;                                /* delete_id */
    if (id == T_REG && op == 0) {
        uint32_t l = v[1];
        if (n >= 8 && l == sizeof DVT_NAME && l <= n - 8 && !memcmp(p + 8, DVT_NAME, l)) tname = v[0];
        return;
    }
    if (id == T_SYNC && op == 0) {
        if (!tname) { dv_close(tfd); tfd = -1; tstate = 0; tretry = clock_ms() + 60000; return; }    /* an older DeviOS: no tray; look again later */
        if (tsend(T_REG, 0, "usuu", tname, DVT_NAME, 1u, (uint32_t)T_TRAY)) return;
        tstate = 2;
        klog(KLOG_INFO, "discord tray: dv-compositor has a tray");
        for (int i = 0; i < TI; i++) if (items[i].owner) push(&items[i]);
        return;
    }
    if (id != T_TRAY || n < 4) return;
    for (int i = 0; i < TI; i++) if (items[i].owner && items[i].key == v[0]) { click(&items[i], op, p, n); return; }
}
int tray_fds(struct dv_pollfd *q, int cap)
{
    comp_open();
    if (tfd < 0 || cap < 1) return 0;
    q[0].fd = tfd;
    q[0].events = DV_POLLIN;
    q[0].revents = 0;
    return 1;
}
void tray_ready(const struct dv_pollfd *q, int n)
{
    if (n < 1 || tfd < 0 || q[0].fd != tfd || !q[0].revents) return;
    long r = dv_read(tfd, tin + ntin, sizeof tin - ntin);
    if (r == -EINTR || r == -EAGAIN) return;
    if (r <= 0) { comp_lost("the connection closed"); return; }
    ntin += (uint32_t)r;
    uint32_t at = 0;
    while (tfd >= 0 && ntin - at >= 8) {
        uint32_t id, h;
        memcpy(&id, tin + at, 4);
        memcpy(&h, tin + at + 4, 4);
        uint32_t sz = h >> 16;
        if (sz < 8 || sz > sizeof tin || (sz & 3)) { comp_lost("it sent nonsense"); return; }
        if (ntin - at < sz) break;
        comp_event(id, h & 0xFFFF, tin + at + 8, sz - 8);
        at += sz;
    }
    if (tfd >= 0 && at) { memmove(tin, tin + at, ntin - at); ntin -= at; }
}

/* ------------------------------------------------------------ asking the item */
static void ask_props(struct sni *t)
{
    static struct dbw b;
    if (t->s_props) { t->want_props = 1; return; }
    b.n = 0;
    b.bad = 0;
    dbw_str(&b, SNI);
    t->s_props = bus_call(t->owner, t->path, PROPS, "GetAll", "s", &b);
    t->want_props = 0;
}
static void ask_menu(struct sni *t)
{
    static struct dbw b;
    if (!t->menu[0]) return;
    if (t->s_menu) { t->want_menu = 1; return; }
    b.n = 0;
    b.bad = 0;
    dbw_u32(&b, 0);                                     /* from the root, */
    dbw_u32(&b, 0xFFFFFFFFu);                           /* all of it, */
    uint32_t a = dbw_arr(&b, 's');                      /* with every property */
    dbw_arr_end(&b, a, 's');
    t->s_menu = bus_call(t->owner, t->menu, DBM, "GetLayout", "iias", &b);
    t->want_menu = 0;
}

/* a(iiay), ARGB32 in network order: the smallest at least DVT_ICON_MAX, else the largest; made DVT_ICON_MAX at most, averaged */
struct pick { const uint8_t *p; int w, h; };
static void pixmaps(struct dbr *v, struct pick *best)
{
    uint32_t len = dbr_u32(v);
    dbr_pad(v, 8);
    if (v->bad || len > v->n - v->at) return;
    uint32_t stop = v->at + len;
    while (!v->bad && v->at < stop) {
        dbr_pad(v, 8);
        int w = (int)dbr_u32(v), h = (int)dbr_u32(v);
        uint32_t n = dbr_u32(v);
        if (v->bad || n > v->n - v->at) return;
        const uint8_t *p = v->b + v->at;
        v->at += n;
        if (w < 1 || h < 1 || w > 1024 || h > 1024 || n != (uint32_t)(w * h * 4)) continue;
        int side = w > h ? w : h, bside = best->w > best->h ? best->w : best->h;
        if (!best->p || (side >= DVT_ICON_MAX ? bside < DVT_ICON_MAX || side < bside : bside < DVT_ICON_MAX && side > bside)) {
            best->p = p; best->w = w; best->h = h;
        }
    }
}
static void icon_take(struct sni *t, const struct pick *s)
{
    int side = s->w > s->h ? s->w : s->h;
    int tw = side <= DVT_ICON_MAX ? s->w : s->w * DVT_ICON_MAX / side, th = side <= DVT_ICON_MAX ? s->h : s->h * DVT_ICON_MAX / side;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++) {
            int x0 = x * s->w / tw, x1 = (x + 1) * s->w / tw, y0 = y * s->h / th, y1 = (y + 1) * s->h / th;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            uint64_t sa = 0, sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    const uint8_t *q = s->p + ((size_t)yy * (size_t)s->w + (size_t)xx) * 4;      /* A R G B */
                    sa += q[0]; sr += (uint64_t)q[1] * q[0]; sg += (uint64_t)q[2] * q[0]; sb += (uint64_t)q[3] * q[0];
                    cnt++;
                }
            uint32_t a = (uint32_t)(sa / cnt), r = sa ? (uint32_t)(sr / sa) : 0, g = sa ? (uint32_t)(sg / sa) : 0, b = sa ? (uint32_t)(sb / sa) : 0;
            t->px[y * tw + x] = a << 24 | r << 16 | g << 8 | b;
        }
    t->w = tw;
    t->h = th;
}

struct props { struct pick icon; char tip[DVT_TIP_MAX], title[DVT_TIP_MAX], status[16], menu[96]; int is_menu, has_menu; };
static void text(char *d, size_t cap, const char *s)    /* whole characters, nothing below a space */
{
    size_t n = utf8_cpy(d, s, cap);
    for (size_t i = 0; i < n; i++) if ((uint8_t)d[i] < ' ') d[i] = ' ';
}
static void prop(void *d, const char *key, const char *vsig, struct dbr *v)
{
    struct props *x = d;
    if (!strcmp(key, "IconPixmap") && !strcmp(vsig, "a(iiay)")) pixmaps(v, &x->icon);
    else if (!strcmp(key, "Title") && !strcmp(vsig, "s")) text(x->title, sizeof x->title, dbr_str(v));
    else if (!strcmp(key, "Status") && !strcmp(vsig, "s")) strlcpy(x->status, dbr_str(v), sizeof x->status);
    else if (!strcmp(key, "ItemIsMenu") && !strcmp(vsig, "b")) x->is_menu = dbr_u32(v) != 0;
    else if (!strcmp(key, "Menu") && !strcmp(vsig, "o")) { const char *p = dbr_str(v); x->has_menu = !v->bad && strlen(p) < sizeof x->menu; if (x->has_menu) strlcpy(x->menu, p, sizeof x->menu); }
    else if (!strcmp(key, "ToolTip") && !strcmp(vsig, "(sa(iiay)ss)")) {
        dbr_pad(v, 8);
        dbr_str(v);                                     /* its icon's name */
        dbr_skip(v, "a(iiay)", 1);                      /* its pictures */
        text(x->tip, sizeof x->tip, dbr_str(v));        /* the title; the description below it is left out */
    }
}
static void got_props(struct sni *t, struct dbr *r)
{
    static struct props x;
    memset(&x, 0, sizeof x);
    dbr_dict(r, prop, &x);
    if (r->bad) { klog(KLOG_WARN, "discord tray: properties that do not read"); return; }
    int first = !t->w && x.icon.p;
    t->state = strcmp(x.status, "Passive") ? DVT_ST_SHOWN : 0;
    if (!strcmp(x.status, "NeedsAttention")) t->state |= DVT_ST_ATTENTION;
    if (x.is_menu) t->state |= DVT_ST_MENU;
    strlcpy(t->tip, x.tip[0] ? x.tip : x.title, sizeof t->tip);
    if (x.icon.p) icon_take(t, &x.icon);
    else t->w = t->h = 0;                               /* none of its own: dv-shell draws the package's picture */
    if (first) klog(KLOG_INFO, "discord tray: an icon %dx%d", t->w, t->h);
    if (x.has_menu && strcmp(x.menu, t->menu)) { strlcpy(t->menu, x.menu, sizeof t->menu); ask_menu(t); }
    push(t);
}

/* the menu: flat, at most DVT_MENU_ITEMS entries; a submenu's name (off) and its entries after it */
struct mprops { char label[64]; int enabled, visible, sep, checked, sub; };
static void mprop(void *d, const char *key, const char *vsig, struct dbr *v)
{
    struct mprops *x = d;
    if (!strcmp(key, "label") && !strcmp(vsig, "s")) {
        const char *s = dbr_str(v);
        char b[128];
        size_t k = 0;
        for (; *s && k + 1 < sizeof b; s++) {           /* "_" marks the key (a mnemonic), "__" is one "_" */
            if (*s == '_' && s[1] != '_') continue;
            if (*s == '_') s++;
            b[k++] = *s;
        }
        b[k] = 0;
        text(x->label, sizeof x->label, b);
    } else if (!strcmp(key, "enabled") && !strcmp(vsig, "b")) x->enabled = dbr_u32(v) != 0;
    else if (!strcmp(key, "visible") && !strcmp(vsig, "b")) x->visible = dbr_u32(v) != 0;
    else if (!strcmp(key, "type") && !strcmp(vsig, "s")) x->sep = !strcmp(dbr_str(v), "separator");
    else if (!strcmp(key, "toggle-state") && !strcmp(vsig, "i")) x->checked = dbr_u32(v) == 1;
    else if (!strcmp(key, "children-display") && !strcmp(vsig, "s")) x->sub = !strcmp(dbr_str(v), "submenu");
}
struct mout { uint8_t *b; uint32_t n, k, sep_at; int last_sep; };
static void entry(struct mout *o, uint32_t cmd, uint32_t fl, const char *label)
{
    uint32_t l = fl & DVT_MI_SEP ? 0 : (uint32_t)strlen(label) + 1, pd = (l + 3) & ~3u;
    if ((fl & DVT_MI_SEP) && (o->last_sep || !o->k)) return;    /* no separator first or twice */
    if (o->k >= DVT_MENU_ITEMS || o->n + 12 + pd > DVT_MENU_MAX) return;
    if (fl & DVT_MI_SEP) o->sep_at = o->n;
    memcpy(o->b + o->n, &cmd, 4);
    memcpy(o->b + o->n + 4, &fl, 4);
    memcpy(o->b + o->n + 8, &l, 4);
    memset(o->b + o->n + 12, 0, pd);
    if (l) memcpy(o->b + o->n + 12, label, l);
    o->n += 12 + pd;
    o->k++;
    o->last_sep = (fl & DVT_MI_SEP) != 0;
}
static void layout(struct mout *o, struct dbr *r, int depth, int show)    /* (ia{sv}av) */
{
    struct mprops x;
    memset(&x, 0, sizeof x);
    x.enabled = x.visible = 1;
    dbr_pad(r, 8);
    uint32_t id = dbr_u32(r);
    dbr_dict(r, mprop, &x);
    if (r->bad) return;
    show = show && x.visible;
    if (depth && show) {
        if (x.sep) entry(o, id, DVT_MI_SEP, "");
        else if (x.label[0]) entry(o, id, (x.enabled && !x.sub ? 0 : DVT_MI_DISABLED) | (x.checked ? DVT_MI_CHECKED : 0), x.label);
    }
    uint32_t len = dbr_u32(r);
    if (r->bad || len > r->n - r->at) { r->bad = 1; return; }
    uint32_t stop = r->at + len;
    while (!r->bad && r->at < stop) {
        const char *vs = dbr_sig(r);
        if (r->bad) return;
        if (strcmp(vs, "(ia{sv}av)") || depth >= 4) { const char *e = dbr_skip(r, vs, 1); if (!e || *e) r->bad = 1; continue; }
        layout(o, r, depth + 1, show);
    }
    if (r->at != stop) r->bad = 1;
}
static void got_menu(struct sni *t, struct dbr *r)
{
    static uint8_t b[DVT_MENU_MAX];
    struct mout o = { b, 0, 0, 0, 0 };
    dbr_u32(r);                                         /* its revision */
    layout(&o, r, 0, 1);
    if (r->bad) { klog(KLOG_WARN, "discord tray: a menu that does not read"); return; }
    if (o.last_sep) { o.n = o.sep_at; o.k--; }          /* no separator last (never two in a row: entry) */
    if (!t->nm && o.n) klog(KLOG_INFO, "discord tray: a menu of %u entries", o.k);
    memcpy(t->m, b, o.n);
    t->nm = o.n;
    push(t);
}

/* ------------------------------------------------------------ the compositor's events: the owner's clicks */
static void click(struct sni *t, uint32_t op, const uint8_t *p, uint32_t n)
{
    static struct dbw b;
    uint32_t v[3] = { 0, 0, 0 };
    for (uint32_t i = 0; i < 3 && i * 4 + 4 <= n; i++) memcpy(&v[i], p + i * 4, 4);
    b.n = 0;
    b.bad = 0;
    if (op == DVT_EV_PICK) {
        dbw_u32(&b, v[1]);                              /* the entry */
        dbw_str(&b, "clicked");
        dbw_sig(&b, "i");                               /* its data: a variant, nothing in it */
        dbw_u32(&b, 0);
        dbw_u32(&b, (uint32_t)clock_ms());              /* a timestamp */
        bus_call(t->owner, t->menu, DBM, "Event", "isvu", &b);
        return;
    }
    if (op == DVT_EV_CONTEXT && t->menu[0]) {           /* the menu is shown by dv-shell: the item may make it fresh for the next time */
        dbw_u32(&b, 0);
        if (!t->s_show) t->s_show = bus_call(t->owner, t->menu, DBM, "AboutToShow", "i", &b);
        return;
    }
    if (op > DVT_EV_CONTEXT) return;
    dbw_u32(&b, v[1]);
    dbw_u32(&b, v[2]);
    bus_call(t->owner, t->path, SNI, op == DVT_EV_ACTIVATE ? "Activate" : op == DVT_EV_SECONDARY ? "SecondaryActivate" : "ContextMenu", "ii", &b);
}

/* discord-one: dv-discord was started again while this one runs: Discord shows its window, as after a left click on its icon.  0: it has no icon */
int tray_activate(void)
{
    static struct dbw b;
    for (int i = 0; i < TI; i++) {
        if (!items[i].owner || !items[i].path[0]) continue;
        b.n = 0;
        b.bad = 0;
        dbw_u32(&b, 0);
        dbw_u32(&b, 0);
        return bus_call(items[i].owner, items[i].path, SNI, "Activate", "ii", &b) != 0;
    }
    return 0;
}

/* ------------------------------------------------------------ the bus's side */
static struct sni *of(uint32_t client, const char *path)
{
    for (int i = 0; i < TI; i++) if (items[i].owner == client && (!path || !strcmp(items[i].path, path))) return &items[i];
    return 0;
}
static void drop(struct sni *t)
{
    if (t->on_comp && tstate == 2) tsend(T_TRAY, DVT_RQ_REMOVE, "u", t->key);
    klog(KLOG_INFO, "discord tray: an icon gone");
    memset(t, 0, sizeof *t);
}
static void watcher_prop(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    b.n = 0;
    b.bad = 0;
    const char *ifc = dbr_str(r);
    if (strcmp(ifc, WATCHER)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "the watcher has no such interface"); return; }
    if (!strcmp(m->member, "GetAll")) {
        uint32_t d = dbw_arr(&b, '{');
        dbw_entry(&b, "IsStatusNotifierHostRegistered", "b"); dbw_u32(&b, tray_there());
        dbw_entry(&b, "ProtocolVersion", "i"); dbw_u32(&b, 0);
        dbw_entry(&b, "RegisteredStatusNotifierItems", "as");
        uint32_t a = dbw_arr(&b, 's');
        for (int i = 0; i < TI; i++) if (items[i].owner) dbw_str(&b, items[i].name[0] ? items[i].name : items[i].path);
        dbw_arr_end(&b, a, 's');
        dbw_arr_end(&b, d, '{');
        bus_return(m, "a{sv}", &b, -1);
        return;
    }
    if (strcmp(m->member, "Get")) { bus_error(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "nothing here can be changed"); return; }
    const char *p = dbr_str(r);
    if (r->bad) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "Get takes ss"); return; }
    if (!strcmp(p, "IsStatusNotifierHostRegistered")) { dbw_sig(&b, "b"); dbw_u32(&b, tray_there()); }
    else if (!strcmp(p, "ProtocolVersion")) { dbw_sig(&b, "i"); dbw_u32(&b, 0); }
    else if (!strcmp(p, "RegisteredStatusNotifierItems")) {
        dbw_sig(&b, "as");
        uint32_t a = dbw_arr(&b, 's');
        for (int i = 0; i < TI; i++) if (items[i].owner) dbw_str(&b, items[i].name[0] ? items[i].name : items[i].path);
        dbw_arr_end(&b, a, 's');
    } else { bus_error(m, "org.freedesktop.DBus.Error.UnknownProperty", "no such property"); return; }
    bus_return(m, "v", &b, -1);
}
void tray_call(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    const char *ifc = m->iface ? m->iface : WATCHER, *mb = m->member;
    b.n = 0;
    b.bad = 0;
    if (!strcmp(ifc, PROPS)) { watcher_prop(m, r); return; }
    if (!strcmp(ifc, "org.freedesktop.DBus.Peer") && !strcmp(mb, "Ping")) { bus_return(m, "", 0, -1); return; }
    if (!strcmp(ifc, "org.freedesktop.DBus.Introspectable") && !strcmp(mb, "Introspect")) {
        dbw_str(&b, "<node><interface name=\"" WATCHER "\">"
                    "<method name=\"RegisterStatusNotifierItem\"><arg type=\"s\" direction=\"in\"/></method>"
                    "<method name=\"RegisterStatusNotifierHost\"><arg type=\"s\" direction=\"in\"/></method>"
                    "<property name=\"RegisteredStatusNotifierItems\" type=\"as\" access=\"read\"/>"
                    "<property name=\"IsStatusNotifierHostRegistered\" type=\"b\" access=\"read\"/>"
                    "<property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>"
                    "<signal name=\"StatusNotifierItemRegistered\"><arg type=\"s\"/></signal>"
                    "<signal name=\"StatusNotifierItemUnregistered\"><arg type=\"s\"/></signal>"
                    "<signal name=\"StatusNotifierHostRegistered\"/></interface></node>");
        bus_return(m, "s", &b, -1);
        return;
    }
    if (strcmp(ifc, WATCHER)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "no such interface here"); return; }
    if (!strcmp(mb, "RegisterStatusNotifierHost")) { bus_return(m, "", 0, -1); return; }
    if (strcmp(mb, "RegisterStatusNotifierItem")) { bus_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "the watcher has no such method"); return; }
    const char *s = dbr_str(r);
    if (r->bad || strlen(s) >= sizeof items[0].name) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "RegisterStatusNotifierItem takes s"); return; }
    const char *path = s[0] == '/' ? s : "/StatusNotifierItem";       /* a path (its own connection is the service), or a bus name */
    struct sni *t = of(m->from, path);
    if (!t) t = of(0, 0);
    if (!t) { bus_error(m, "org.freedesktop.DBus.Error.LimitsExceeded", "too many tray icons"); return; }
    bus_return(m, "", 0, -1);
    if (!t->owner) {
        memset(t, 0, sizeof *t);
        t->owner = m->from;
        if (!++next_key) next_key = 1;
        t->key = next_key;
        t->state = DVT_ST_SHOWN;
        strlcpy(t->path, path, sizeof t->path);
        klog(KLOG_INFO, "discord tray: an icon registered");
    }
    strlcpy(t->name, s[0] == '/' ? "" : s, sizeof t->name);
    dbw_str(&b, s);
    bus_signal(m->from, WPATH, WATCHER, "StatusNotifierItemRegistered", "s", &b);
    ask_props(t);
}
void tray_reply(const struct dbm *m, struct dbr *r)
{
    for (int i = 0; i < TI; i++) {
        struct sni *t = &items[i];
        if (!t->owner || t->owner != m->from || !m->reply || (m->reply != t->s_props && m->reply != t->s_menu && m->reply != t->s_show)) continue;
        if (m->reply == t->s_props) {
            t->s_props = 0;
            if (m->type == 2 && !strcmp(m->sig, "a{sv}")) got_props(t, r);
            else klog(KLOG_WARN, "discord tray: the icon's properties not given");
            if (t->owner && t->want_props) ask_props(t);
        } else if (m->reply == t->s_menu) {
            t->s_menu = 0;
            if (m->type == 2 && !strcmp(m->sig, "u(ia{sv}av)")) got_menu(t, r);
            if (t->owner && t->want_menu) ask_menu(t);
        } else if (m->reply == t->s_show) {
            t->s_show = 0;
            if (m->type == 2 && !strcmp(m->sig, "b") && dbr_u32(r)) ask_menu(t);      /* it changed the menu for the showing */
        }
        return;
    }
}
void tray_signal(const struct dbm *m, struct dbr *r)
{
    (void)r;
    for (int i = 0; i < TI; i++) {
        struct sni *t = &items[i];
        if (t->owner != m->from || !m->path || !m->iface) continue;
        if (!strcmp(m->path, t->path) && ((!strcmp(m->iface, SNI) && !strncmp(m->member, "New", 3)) ||
                                          (!strcmp(m->iface, PROPS) && !strcmp(m->member, "PropertiesChanged")))) ask_props(t);
        else if (t->menu[0] && !strcmp(m->path, t->menu) && !strcmp(m->iface, DBM) &&
                 (!strcmp(m->member, "LayoutUpdated") || !strcmp(m->member, "ItemsPropertiesUpdated"))) ask_menu(t);
    }
}
void tray_released(uint32_t client, const char *name)
{
    for (int i = 0; i < TI; i++) if (items[i].owner == client && items[i].name[0] && !strcmp(items[i].name, name)) drop(&items[i]);
}
void tray_gone(uint32_t client)
{
    for (int i = 0; i < TI; i++) if (items[i].owner == client) drop(&items[i]);
}
