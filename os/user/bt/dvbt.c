/* dvbt.c -- DeviOS's Bluetooth: the daemon and its command line tool, one program (/usr/bin/dvbt).
 * docs/bluetooth.md.
 *
 *   dvbt [info]                          the controller: state, USB ids, firmware, connections
 *   dvbt scan [SECONDS] [--active]       LE devices nearby (address, type, signal, name), 10 s
 *   dvbt devices                         the devices seen lately
 *   dvbt services ADDR                   connect, list the GATT services and characteristics, let go
 *   dvbt read ADDR CHAR                  CHAR: a handle (0x0012) or a UUID (fff1, or the whole one)
 *   dvbt write ADDR CHAR HEX [--no-response]
 *   dvbt listen ADDR CHAR [SECONDS]      notifications, 30 s
 *   dvbt --daemon [--dev /dev/hci0]      the daemon (started by the first client when it is not running)
 *   --sock PATH (or DVBT_SOCK) for another socket than /run/dv-bt.sock
 *
 * THE DAEMON holds the controller (/dev/hci0, from the btusb add-on) and serves clients on a Unix
 * socket, one text line a request: "TAG COMMAND ARGS", answered by "TAG ok ..." or "TAG err CODE
 * text", with "TAG ..." lines before the answer where a list comes back; lines that start with "*"
 * come by themselves (advertisements, notifications, lost links).  The commands:
 *   info | scan on [active] | scan off | devices | connect ADDR [MS] [public|random] | services ID |
 *   read ID HANDLE | write ID HANDLE HEX | writecmd ID HANDLE HEX | notify ID HANDLE 0|1|2 |
 *   disconnect ID
 * A connection belongs to the client that made it and ends when that client goes.  The Python
 * module bleak (data/usr/lib/python3/bleak, the hub's BleakClient) and this tool are clients.
 * Error codes: noadapter notfound timeout dropped busy disconnected att hci invalid cancelled nomem.
 *
 * The log (stderr; /dev/kmsg when a client started it) names no device and no address. */
#include "bt.h"
#include "klib.h"
#include "debug.h"
#include "dvsys.h"
#include "btctl.h"

#define NR_bind    49
#define NR_listen  50
#define NR_accept4 288
#define NR_chmod   90
#define NR_fork    57
#define NR_setsid  112
#define NR_dup2    33
#define NR_execve  59
#define NR_wait4   61
#define NR_rt_sigaction 13
#define F_OFD_SETLK 37

/* ------------------------------------------------------------------- helpers */
uint64_t bt_now(void) { return dv_mono_ns() / 1000000ull; }

void bt_hex(char *out, const uint8_t *p, int n)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2 * i] = hx[p[i] >> 4]; out[2 * i + 1] = hx[p[i] & 15]; }
    out[2 * n] = 0;
}

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static int unhex(const char *s, uint8_t *out, int cap)
{
    int n = 0;
    if (!strcmp(s, "-")) return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        if (*s == ':' || *s == ' ') { s++; continue; }
        int a = hexval(s[0]), b = s[1] ? hexval(s[1]) : -1;
        if (a < 0 || b < 0 || n >= cap) return -1;
        out[n++] = (uint8_t)(a << 4 | b);
        s += 2;
    }
    return n;
}

void bt_addr_str(char *out, const uint8_t *a)           /* the address is little-endian on the air */
{
    ksnprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

int bt_addr_parse(const char *s, uint8_t *a)
{
    for (int i = 5; i >= 0; i--) {
        int x = hexval(s[0]), y = hexval(s[1]);
        if (x < 0 || y < 0) return -1;
        a[i] = (uint8_t)(x << 4 | y);
        s += 2;
        if (i && *s++ != ':') return -1;
    }
    return *s ? -1 : 0;
}

void bt_uuid_str(char *out, const uint8_t *u)           /* ATT keeps UUIDs little-endian */
{
    uint8_t b[16];
    for (int i = 0; i < 16; i++) b[i] = u[15 - i];
    ksnprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5],
              b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

int bt_uuid_parse(const char *s, uint8_t *u)
{
    uint8_t b[16];
    char h[33];
    int n = 0;
    for (const char *p = s; *p; p++) if (*p != '-') { if (n >= 32) return -1; h[n++] = *p; }
    h[n] = 0;
    if (n == 4 || n == 8) {                             /* short: on the Bluetooth base UUID */
        char full[37];
        ksnprintf(full, sizeof full, "%s%s-0000-1000-8000-00805f9b34fb", n == 4 ? "0000" : "", h);
        return bt_uuid_parse(full, u);
    }
    if (n != 32 || unhex(h, b, 16) != 16) return -1;
    for (int i = 0; i < 16; i++) u[i] = b[15 - i];
    return 0;
}

/* ------------------------------------------------------------------- clients of the daemon */
#define MAXCL 16
struct client {
    int fd, used, scan, dead;
    char in[4096];
    int inlen;
    char *out;
    int outlen, outcap;
};
static struct client cls[MAXCL];
static uint64_t adv_sent[BT_MAXDEV];

static void cl_flush(struct client *c)
{
    while (c->outlen && !c->dead) {
        struct dv_iovec v = { c->out, (size_t)c->outlen };
        struct dv_msghdr m = { 0, 0, &v, 1, 0, 0, 0 };
        long r = dv_sendmsg(c->fd, &m, DV_MSG_DONTWAIT | DV_MSG_NOSIGNAL);
        if (r == -EAGAIN) return;
        if (r <= 0) { c->dead = 1; return; }
        memmove(c->out, c->out + r, (size_t)(c->outlen - r));
        c->outlen -= (int)r;
    }
}

static void cl_put(struct client *c, const char *s, int n)
{
    if (!c || c->dead) return;
    if (c->outlen + n > c->outcap) {
        int cap = c->outcap ? c->outcap * 2 : 8192;
        while (cap < c->outlen + n) cap *= 2;
        if (cap > (1 << 20)) { c->dead = 1; return; }   /* it does not read: let it go */
        char *o = krealloc(c->out, (size_t)cap);
        if (!o) { c->dead = 1; return; }
        c->out = o;
        c->outcap = cap;
    }
    memcpy(c->out + c->outlen, s, (size_t)n);
    c->outlen += n;
    cl_flush(c);
}

void cl_reply(struct client *c, const char *tag, const char *fmt, ...)
{
    char b[1400];
    int n = ksnprintf(b, sizeof b, "%s ", tag);
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    n += kvsnprintf(b + n, sizeof b - (size_t)n - 1, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n';
    cl_put(c, b, n);
}

void cl_event(struct client *c, const char *fmt, ...)
{
    char b[1400] = "* ";
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = 2 + kvsnprintf(b + 2, sizeof b - 3, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n';
    cl_put(c, b, n);
}

int cl_scan_wanted(void)
{
    int w = 0;
    for (int i = 0; i < MAXCL; i++) if (cls[i].used && !cls[i].dead && cls[i].scan > w) w = cls[i].scan;
    return w;
}

static void adv_line(char *b, int cap, const struct bt_seen *s)
{
    char a[18], nm[65], d[63];
    bt_addr_str(a, s->addr);
    bt_hex(nm, (const uint8_t *)s->name, (int)strnlen(s->name, sizeof s->name));
    bt_hex(d, s->data, s->dlen);
    ksnprintf(b, (size_t)cap, "%s %s %d %u %s %s", a, s->type ? "random" : "public", s->rssi, s->evtype, nm[0] ? nm : "-", d[0] ? d : "-");
}

void cl_adv_all(const struct bt_seen *s)
{
    int i = (int)(s - bt_seen);
    if (bt_now() - adv_sent[i] < 1000 && adv_sent[i]) return;   /* each device once a second at most */
    adv_sent[i] = bt_now();
    char b[200];
    adv_line(b, sizeof b, s);
    for (int k = 0; k < MAXCL; k++) if (cls[k].used && cls[k].scan) cl_event(&cls[k], "adv %s", b);
}

static int ntok(char *s, char **t, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t' || *s == '\r') *s++ = 0;
        if (!*s) break;
        t[n++] = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '\r') s++;
    }
    return n;
}

static struct bt_conn *own_conn(struct client *c, const char *tag, const char *id)
{
    struct bt_conn *k = bt_conn_by_id((int)kstrtol(id, 0, 10));
    if (!k || k->owner != c) { cl_reply(c, tag, "err invalid no connection %s of yours", id); return 0; }
    return k;
}

static void cl_line(struct client *c, char *line)
{
    char *t[8];
    int n = ntok(line, t, 8);
    if (n < 2) { if (n == 1) cl_reply(c, t[0], "err invalid no command"); return; }
    const char *tag = t[0], *cmd = t[1];
    if (strlen(tag) > 20) { cl_reply(c, "?", "err invalid tag too long"); return; }
    if (!strcmp(cmd, "info")) {
        char a[18];
        int nc = 0;
        for (int i = 0; i < BT_MAXCONN; i++) nc += bt_conns[i].state == C_UP;
        bt_addr_str(a, bta.addr);
        if (bta.state == HCI_UP)
            cl_reply(c, tag, "ok state=up dev=%s usb=%04x:%04x addr=%s hci=%u maker=%u le_mtu=%u le_bufs=%d conns=%d fw=%s",
                     bta.dev, bta.vendor, bta.product, a, bta.hci_ver, bta.manufacturer, bta.acl_mtu, bta.acl_pkts, nc,
                     bta.fw[0] ? bta.fw : "-");
        else {
            char w[96];
            strlcpy(w, bta.why[0] ? bta.why : "no Bluetooth controller", sizeof w);
            for (char *p = w; *p; p++) if (*p == ' ') *p = '_';
            cl_reply(c, tag, "ok state=%s dev=%s usb=%04x:%04x why=%s", bta.state == HCI_SETUP ? "setup" : "down",
                     bta.dev[0] ? bta.dev : "-", bta.vendor, bta.product, w);
        }
    } else if (!strcmp(cmd, "scan") && n >= 3) {
        c->scan = !strcmp(t[2], "on") ? (n >= 4 && !strcmp(t[3], "active") ? 2 : 1) : 0;
        hci_scan_update();
        if (c->scan && bta.state != HCI_UP) cl_reply(c, tag, "err noadapter Bluetooth adapter is not available (%s)", bta.why);
        else cl_reply(c, tag, "ok");
    } else if (!strcmp(cmd, "devices")) {
        char b[200];
        for (int i = 0; i < BT_MAXDEV; i++)
            if (bt_seen[i].used) {
                adv_line(b, sizeof b, &bt_seen[i]);
                cl_reply(c, tag, "dev %s %u", b, (unsigned)((bt_now() - bt_seen[i].seen) / 1000));
            }
        cl_reply(c, tag, "ok");
    } else if (!strcmp(cmd, "connect") && n >= 3) {
        uint8_t a[6];
        if (bt_addr_parse(t[2], a)) { cl_reply(c, tag, "err invalid not an address: AA:BB:CC:DD:EE:FF"); return; }
        int ms = n >= 4 ? (int)kstrtol(t[3], 0, 10) : 10000;
        int at = n >= 5 ? (!strcmp(t[4], "public") ? 0 : !strcmp(t[4], "random") ? 1 : -1) : -1;
        bt_connect(c, tag, a, at, ms < 500 ? 500 : ms > 120000 ? 120000 : ms);
    } else if (!strcmp(cmd, "services") && n >= 3) {
        struct bt_conn *k = own_conn(c, tag, t[2]);
        if (!k) return;
        if (!k->ready) { cl_reply(c, tag, "err disconnected not connected"); return; }
        att_list(k, c, tag);
        cl_reply(c, tag, "ok %d %u", k->id, k->mtu);
    } else if (!strcmp(cmd, "read") && n >= 4) {
        struct bt_conn *k = own_conn(c, tag, t[2]);
        if (k) att_read(k, c, tag, (uint16_t)kstrtoul(t[3], 0, 0));
    } else if ((!strcmp(cmd, "write") || !strcmp(cmd, "writecmd")) && n >= 5) {
        struct bt_conn *k = own_conn(c, tag, t[2]);
        uint8_t v[512];
        int vl = unhex(t[4], v, sizeof v);
        if (!k) return;
        if (vl < 0) { cl_reply(c, tag, "err invalid not hex: %s", t[4]); return; }
        att_write(k, c, tag, (uint16_t)kstrtoul(t[3], 0, 0), v, vl, cmd[5] != 'c');
    } else if (!strcmp(cmd, "notify") && n >= 5) {
        struct bt_conn *k = own_conn(c, tag, t[2]);
        if (k) att_notify(k, c, tag, (uint16_t)kstrtoul(t[3], 0, 0), (int)kstrtol(t[4], 0, 10) & 3);
    } else if (!strcmp(cmd, "disconnect") && n >= 3) {
        struct bt_conn *k = own_conn(c, tag, t[2]);
        if (!k) return;
        k->owner = 0;                                   /* nothing more reaches this client about it ... */
        k->tag[0] = 0;
        att_client_gone(k, c);
        if (k->state == C_CREATING || k->state == C_UP || k->state == C_CLOSING) {
            k->downer = c;                              /* ... but "ok" once the link is down (conn_free) */
            strlcpy(k->dtag, tag, sizeof k->dtag);
            bt_disconnect(k);
        } else {
            bt_disconnect(k);
            cl_reply(c, tag, "ok");
        }
    } else {
        cl_reply(c, tag, "err invalid unknown command or arguments: %s", cmd);
    }
}

static void cl_read(struct client *c)
{
    for (;;) {
        if (c->inlen >= (int)sizeof c->in - 1) { c->dead = 1; return; }   /* a line too long */
        long r = dv_read(c->fd, c->in + c->inlen, sizeof c->in - 1 - (size_t)c->inlen);
        if (r == -EAGAIN || r == -EINTR) return;
        if (r <= 0) { c->dead = 1; return; }
        c->inlen += (int)r;
        char *s = c->in, *e;
        while ((e = memchr(s, '\n', (size_t)(c->in + c->inlen - s))) != 0) {
            *e = 0;
            cl_line(c, s);
            if (c->dead) return;
            s = e + 1;
        }
        c->inlen -= (int)(s - c->in);
        memmove(c->in, s, (size_t)c->inlen);
    }
}

static void cl_drop(struct client *c)
{
    bt_client_gone(c);
    dv_close(c->fd);
    kmfree(c->out);
    memset(c, 0, sizeof *c);
    hci_scan_update();
}

/* ------------------------------------------------------------------- the daemon */
static int listen_on(const char *path)
{
    struct dv_sockaddr_un u;
    memset(&u, 0, sizeof u);
    u.family = DV_AF_UNIX;
    strlcpy(u.path, path, sizeof u.path);
    dv_unlink(path);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (fd < 0) return fd;
    long r = dv_syscall(NR_bind, fd, (long)&u, sizeof u, 0, 0, 0);
    if (r >= 0) r = dv_syscall(NR_listen, fd, 8, 0, 0, 0, 0);
    if (r < 0) { dv_close(fd); return (int)r; }
    dv_syscall(NR_chmod, (long)path, 0666, 0, 0, 0, 0);
    return fd;
}

static int lock_one(const char *path)
{
    int fd = dv_open(path, 2 | DV_O_CREAT | DV_O_CLOEXEC, 0600);
    if (fd < 0) return 0;                               /* no lock file possible: go on */
    struct { int16_t type, whence; int64_t start, len; int32_t pid, pad; } fl = { 1, 0, 0, 0, 0, 0 };   /* F_WRLCK, all */
    long r = dv_fcntl(fd, F_OFD_SETLK, (long)&fl);
    return r == -EAGAIN || r == -EACCES ? -1 : 0;       /* held: another daemon (the fd stays open: the lock) */
}

static int try_open(const char *want)
{
    if (want) return hci_open(want);
    int r = -ENOENT;
    for (int i = 0; i < BTCTL_MAX; i++) {
        char p[16];
        ksnprintf(p, sizeof p, "/dev/hci%d", i);
        r = hci_open(p);
        if (r != -ENOENT && r != -EBUSY) return r;
    }
    strlcpy(bta.why, "no Bluetooth controller (is the btusb add-on there?)", sizeof bta.why);
    return r;
}

static int daemon_main(const char *dev, const char *sock)
{
    char lk[120];
    ksnprintf(lk, sizeof lk, "%s.lock", sock);
    if (lock_one(lk) < 0) { klog(KLOG_INFO, "dvbt: already running"); return 0; }
    struct { long handler, flags, restorer, mask; } ign = { 1, 0, 0, 0 };     /* SIGPIPE: ignore */
    dv_syscall(NR_rt_sigaction, 13, (long)&ign, 0, 8, 0, 0);
    int lfd = listen_on(sock);
    if (lfd < 0) { klog(KLOG_ERR, "dvbt: cannot listen on %s: %s", sock, kstrerror(lfd)); return 1; }
    klog(KLOG_INFO, "dvbt: started (pid %d)", dv_getpid());
    uint64_t quiet_until = 0, busy_at = bt_now();
    for (;;) {
        uint64_t now = bt_now();
        int ncl = 0;
        for (int i = 0; i < MAXCL; i++) ncl += cls[i].used;
        if (bta.fd >= 0 || ncl) busy_at = now;
        else if (now - busy_at > 60000) {               /* no controller and nobody asking for a minute: a client starts it again */
            klog(KLOG_INFO, "dvbt: no Bluetooth controller (%s): stopping until a program asks", bta.why[0] ? bta.why : "none");
            dv_unlink(sock);
            return 0;
        }
        if (bta.fd < 0 && now >= bta.next_try) {
            int r = try_open(dev);
            if (r) {
                bta.next_try = bt_now() + (bta.state == HCI_FAILED ? 30000 : 2000);
                if (now >= quiet_until) { klog(KLOG_INFO, "dvbt: waiting: %s", bta.why); quiet_until = now + 600000; }
            }
            hci_scan_update();
        }
        struct dv_pollfd pf[2 + MAXCL];
        struct client *who[2 + MAXCL];
        int np = 0;
        pf[np].fd = lfd; pf[np].events = DV_POLLIN; pf[np].revents = 0; who[np++] = 0;
        int devi = -1;
        if (bta.fd >= 0) { devi = np; pf[np].fd = bta.fd; pf[np].events = DV_POLLIN; pf[np].revents = 0; who[np++] = 0; }
        for (int i = 0; i < MAXCL; i++)
            if (cls[i].used) {
                pf[np].fd = cls[i].fd;
                pf[np].events = (short)(DV_POLLIN | (cls[i].outlen ? DV_POLLOUT : 0));
                pf[np].revents = 0;
                who[np++] = &cls[i];
            }
        uint64_t dl = hci_next_deadline();
        if (bta.fd < 0 && bta.next_try < dl) dl = bta.next_try;
        now = bt_now();
        int wait = dl == ~0ull ? 1000 : dl <= now ? 0 : dl - now > 1000 ? 1000 : (int)(dl - now);
        dv_poll(pf, np, wait);
        if (pf[0].revents & DV_POLLIN)
            for (;;) {
                int fd = (int)dv_syscall(NR_accept4, lfd, 0, 0, DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0, 0);
                if (fd < 0) break;
                struct client *c = 0;
                for (int i = 0; i < MAXCL && !c; i++) if (!cls[i].used) c = &cls[i];
                if (!c) { dv_close(fd); continue; }
                memset(c, 0, sizeof *c);
                c->used = 1;
                c->fd = fd;
            }
        if (devi >= 0 && pf[devi].revents) {
            int r = hci_pump(0);
            if (r < 0 || (pf[devi].revents & (DV_POLLHUP | DV_POLLERR))) hci_close(r == -ENODEV || r == 0 ? "unplugged" : kstrerror(r));
        }
        for (int i = 0; i < np; i++) {
            struct client *c = who[i];
            if (!c || !c->used) continue;
            if (pf[i].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) cl_read(c);
            if (pf[i].revents & DV_POLLOUT) cl_flush(c);
        }
        hci_tick();
        for (int i = 0; i < MAXCL; i++) if (cls[i].used && cls[i].dead) cl_drop(&cls[i]);
    }
}

/* ------------------------------------------------------------------- the command line tool */
static int cfd = -1;
static char cbuf[16384];
static int clen;
static int tagno;

static void out(const char *s) { dv_write(1, s, strlen(s)); }
static void outf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void outf(const char *fmt, ...)
{
    char b[1200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    dv_write(1, b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}

static int sock_connect(const char *sock)
{
    struct dv_sockaddr_un u;
    memset(&u, 0, sizeof u);
    u.family = DV_AF_UNIX;
    strlcpy(u.path, sock, sizeof u.path);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    int r = dv_connect(fd, &u, sizeof u);
    if (r < 0) { dv_close(fd); return r; }
    return fd;
}

static void spawn_daemon(const char *self, const char *sock)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return;
    if (pid == 0) {
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0) != 0) dv_exit_group(0);
        int nul = dv_open("/dev/null", 2, 0), log = dv_open("/dev/kmsg", 1, 0);
        if (log < 0) log = nul;
        dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, log, 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0);
        char *argv[] = { (char *)self, "--daemon", "--sock", (char *)sock, 0 };
        dv_syscall(NR_execve, (long)self, (long)argv, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_syscall(NR_wait4, pid, 0, 0, 0, 0, 0);
}

static int need_daemon(const char *self, const char *sock)
{
    int fd = sock_connect(sock);
    if (fd >= 0) return fd;
    spawn_daemon(self, sock);
    for (int i = 0; i < 100; i++) {                     /* 10 s */
        dv_sleep_ms(100);
        if ((fd = sock_connect(sock)) >= 0) return fd;
    }
    out("dvbt: the Bluetooth daemon does not start (see dmesg)\n");
    return -1;
}

/* the next line from the daemon (without its newline), waiting up to ms: 1, 0 on timeout, -1 gone */
static int next_line(char *line, int cap, int ms)
{
    uint64_t end = bt_now() + (uint64_t)ms;
    for (;;) {
        char *e = memchr(cbuf, '\n', (size_t)clen);
        if (e) {
            int n = (int)(e - cbuf);
            int k = n < cap - 1 ? n : cap - 1;
            memcpy(line, cbuf, (size_t)k);
            line[k] = 0;
            clen -= n + 1;
            memmove(cbuf, e + 1, (size_t)clen);
            return 1;
        }
        uint64_t now = bt_now();
        if (now >= end) return 0;
        struct dv_pollfd pf = { cfd, DV_POLLIN, 0 };
        if (dv_poll(&pf, 1, (int)(end - now)) <= 0) continue;
        long r = dv_read(cfd, cbuf + clen, sizeof cbuf - 1 - (size_t)clen);
        if (r <= 0) return -1;
        clen += (int)r;
    }
}

static void (*on_event)(const char *line);

/* send a request and wait for its answer; list lines go to on_list.  Returns the answer's rest ("ok ..."/"err ..."). */
static const char *request(const char *req, int ms, void (*on_list)(const char *rest))
{
    static char ans[1400];
    char b[1400], line[1400], tag[16];
    ksnprintf(tag, sizeof tag, "%d", ++tagno);
    int n = ksnprintf(b, sizeof b, "%s %s\n", tag, req);
    dv_write(cfd, b, (size_t)n);
    size_t tl = strlen(tag);
    uint64_t end = bt_now() + (uint64_t)ms;
    for (;;) {
        uint64_t now = bt_now();
        int r = next_line(line, sizeof line, now >= end ? 0 : (int)(end - now));
        if (r < 0) return "err gone the daemon went away";
        if (r == 0) return "err timeout no answer from the daemon";
        if (line[0] == '*') { if (on_event) on_event(line + 2); continue; }
        if (strncmp(line, tag, tl) || line[tl] != ' ') continue;
        const char *rest = line + tl + 1;
        if (!strncmp(rest, "ok", 2) || !strncmp(rest, "err", 3)) { strlcpy(ans, rest, sizeof ans); return ans; }
        if (on_list) on_list(rest);
    }
}

static int bad(const char *ans)
{
    if (!strncmp(ans, "ok", 2)) return 0;
    const char *m = ans + 4;
    while (*m && *m != ' ') m++;
    outf("dvbt: %s\n", *m ? m + 1 : ans);
    return 1;
}

static void unhex_name(const char *h, char *out, int cap)
{
    uint8_t b[40];
    int n = strcmp(h, "-") ? unhex(h, b, (int)sizeof b - 1) : 0;
    if (n < 0) n = 0;
    int k = 0;
    for (int i = 0; i < n && k < cap - 1; i++) out[k++] = b[i] >= 0x20 && b[i] < 0x7F ? (char)b[i] : '?';
    out[k] = 0;
}

/* "ADDR TYPE RSSI EVTYPE NAMEHEX DATAHEX [AGE]" */
static char seen_addr[BT_MAXDEV][18];
static int nseen;
static void print_adv(const char *s, int dedupe)
{
    char buf[256], *t[8], nm[40];
    strlcpy(buf, s, sizeof buf);
    int n = ntok(buf, t, 8);
    if (n < 6) return;
    if (dedupe) {
        for (int i = 0; i < nseen; i++) if (!strcmp(seen_addr[i], t[0])) return;
        if (nseen < BT_MAXDEV) strlcpy(seen_addr[nseen++], t[0], 18);
    }
    unhex_name(t[4], nm, sizeof nm);
    if (n >= 7) outf("%s  %-6s %4s dBm  %3s s ago  %s\n", t[0], t[1], t[2], t[6], nm);
    else outf("%s  %-6s %4s dBm  %s\n", t[0], t[1], t[2], nm);
}
static void ev_adv(const char *line) { if (!strncmp(line, "adv ", 4)) print_adv(line + 4, 1); }
static void list_dev(const char *rest) { if (!strncmp(rest, "dev ", 4)) print_adv(rest + 4, 0); }

/* the services of a connection, kept for looking a characteristic up */
struct cchr { uint16_t value, cccd; uint8_t props; char uuid[37]; };
static struct cchr cch[BT_MAXCHR];
static int ncch;
static int verbose_list;
static void list_svc(const char *rest)
{
    char b[200], *t[8];
    strlcpy(b, rest, sizeof b);
    int n = ntok(b, t, 8);
    if (n >= 4 && !strcmp(t[0], "svc") && verbose_list) outf("service %s  (handles %s-%s)\n", t[3], t[1], t[2]);
    if (n >= 6 && !strcmp(t[0], "chr")) {
        uint8_t p = (uint8_t)kstrtoul(t[3], 0, 16);
        if (ncch < BT_MAXCHR) {
            struct cchr *c = &cch[ncch++];
            c->value = (uint16_t)kstrtoul(t[2], 0, 16);
            c->cccd = (uint16_t)kstrtoul(t[4], 0, 16);
            c->props = p;
            strlcpy(c->uuid, t[5], sizeof c->uuid);
        }
        if (verbose_list)
            outf("  characteristic %s  handle %s  %s%s%s%s%s%s\n", t[5], t[2], p & 0x02 ? "read " : "", p & 0x08 ? "write " : "",
                 p & 0x04 ? "write-without-response " : "", p & 0x10 ? "notify " : "", p & 0x20 ? "indicate " : "",
                 (p & 0x3E) || (p & 0x02) ? "" : "-");
    }
}

static int connect_to(const char *addr, int *id)
{
    char req[80];
    ksnprintf(req, sizeof req, "connect %s 15000", addr);
    const char *a = request(req, 60000, list_svc);
    if (bad(a)) return -1;
    *id = (int)kstrtol(a + 3, 0, 10);
    return 0;
}

static int find_char(const char *spec, uint16_t *value)
{
    if (spec[0] == '0' && (spec[1] == 'x' || spec[1] == 'X') && strlen(spec) <= 6) { *value = (uint16_t)kstrtoul(spec, 0, 16); return 0; }
    uint8_t u[16];
    char us[37];
    if (bt_uuid_parse(spec, u)) { outf("dvbt: %s is neither a handle (0x0012) nor a UUID\n", spec); return -1; }
    bt_uuid_str(us, u);
    for (int i = 0; i < ncch; i++) if (!strcmp(cch[i].uuid, us)) { *value = cch[i].value; return 0; }
    outf("dvbt: the device has no characteristic %s\n", us);
    return -1;
}

static int listen_ms, listen_id;
static void ev_ntf(const char *line)
{
    char b[1300], *t[5];
    strlcpy(b, line, sizeof b);
    int n = ntok(b, t, 5);
    if (n >= 4 && !strcmp(t[0], "ntf")) outf("notification %s: %s\n", t[2], t[3]);
    if (n >= 2 && !strcmp(t[0], "gone")) { out("dvbt: the device disconnected\n"); listen_ms = 0; }
}

static int usage(void)
{
    out("dvbt [info] | scan [SECONDS] [--active] | devices | services ADDR | read ADDR CHAR |\n"
        "     write ADDR CHAR HEX [--no-response] | listen ADDR CHAR [SECONDS] | --daemon [--dev PATH]\n"
        "  CHAR: a handle (0x0012) or a UUID (fff1 or the whole one); --sock PATH for another daemon\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *sock = dv_getenv("DVBT_SOCK"), *dev = 0;
    char *a[12];
    int n = 0, daemon = 0, active = 0, noresp = 0;
    if (!sock || !*sock) sock = BT_SOCK;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--daemon")) daemon = 1;
        else if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock = argv[++i];
        else if (!strcmp(argv[i], "--active")) active = 1;
        else if (!strcmp(argv[i], "--no-response")) noresp = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) return usage();
        else if (n < 12) a[n++] = argv[i];
    }
    if (daemon) return daemon_main(dev, sock);
    const char *self = argv[0] && strchr(argv[0], '/') ? argv[0] : "/usr/bin/dvbt";
    const char *cmd = n ? a[0] : "info";
    if ((cfd = need_daemon(self, sock)) < 0) return 1;
    if (!strcmp(cmd, "info") || !strcmp(cmd, "status")) {
        const char *r = request("info", 30000, 0);
        if (bad(r)) return 1;
        char b[600], *t[16];
        strlcpy(b, r + 3, sizeof b);
        int k = ntok(b, t, 16);
        for (int i = 0; i < k; i++) {
            char *eq = strchr(t[i], '=');
            if (!eq) continue;
            *eq = 0;
            for (char *p = eq + 1; *p; p++) if (*p == '_') *p = ' ';
            outf("%-8s %s\n", t[i], eq + 1);
        }
        return 0;
    }
    if (!strcmp(cmd, "scan")) {
        int secs = n >= 2 ? (int)kstrtol(a[1], 0, 10) : 10;
        if (secs <= 0) secs = 10;
        on_event = ev_adv;
        if (bad(request(active ? "scan on active" : "scan on", 10000, 0))) return 1;
        char line[1400];
        uint64_t end = bt_now() + (uint64_t)secs * 1000;
        while (bt_now() < end) {
            int r = next_line(line, sizeof line, (int)(end - bt_now()));
            if (r < 0) break;
            if (r > 0 && line[0] == '*') ev_adv(line + 2);
        }
        request("scan off", 5000, 0);
        outf("%d device%s\n", nseen, nseen == 1 ? "" : "s");
        return 0;
    }
    if (!strcmp(cmd, "devices")) return bad(request("devices", 10000, list_dev));
    if (n < 2) return usage();
    int id;
    if (!strcmp(cmd, "services")) {
        verbose_list = 1;
        if (connect_to(a[1], &id)) return 1;
        char r[40];
        ksnprintf(r, sizeof r, "disconnect %d", id);
        request(r, 5000, 0);
        return 0;
    }
    if ((!strcmp(cmd, "read") && n >= 3) || (!strcmp(cmd, "write") && n >= 4) || (!strcmp(cmd, "listen") && n >= 3)) {
        uint16_t h;
        if (connect_to(a[1], &id)) return 1;
        int rc = 1;
        char req[1200];
        if (find_char(a[2], &h)) goto done;
        if (cmd[0] == 'r') {
            ksnprintf(req, sizeof req, "read %d 0x%04x", id, h);
            const char *r = request(req, 15000, 0);
            if (!bad(r)) { outf("%s\n", r + 3); rc = 0; }
        } else if (cmd[0] == 'w') {
            int resp = !noresp;
            for (int i = 0; i < ncch; i++)               /* only "write-without-response": no answer to wait for */
                if (cch[i].value == h && !(cch[i].props & 0x08) && (cch[i].props & 0x04)) resp = 0;
            ksnprintf(req, sizeof req, "%s %d 0x%04x %s", resp ? "write" : "writecmd", id, h, a[3]);
            rc = bad(request(req, 15000, 0));
            if (!rc) out("written\n");
        } else {
            int how = 1;
            for (int i = 0; i < ncch; i++) if (cch[i].value == h && !(cch[i].props & 0x10)) how = 2;
            ksnprintf(req, sizeof req, "notify %d 0x%04x %d", id, h, how);
            on_event = ev_ntf;
            if (bad(request(req, 15000, 0))) goto done;
            listen_id = id;
            listen_ms = (n >= 4 ? (int)kstrtol(a[3], 0, 10) : 30) * 1000;
            uint64_t end = bt_now() + (uint64_t)listen_ms;
            char line[1400];
            while (listen_ms && bt_now() < end) {
                int r = next_line(line, sizeof line, (int)(end - bt_now()));
                if (r < 0) break;
                if (r > 0 && line[0] == '*') ev_ntf(line + 2);
            }
            rc = 0;
        }
    done:
        ksnprintf(req, sizeof req, "disconnect %d", id);
        request(req, 5000, 0);
        return rc;
    }
    return usage();
}
