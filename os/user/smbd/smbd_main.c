/* smbd_main.c -- dv-smbd (docs/smbd.md): this computer's folders as read-only guest SMB shares, DeviOS's own server (smbd.h).
 *
 *   dv-smbd boot      the boot job (package smb-share): keeps `serve` running while /etc/devios/shares is there; again after an end
 *                     (5 s, longer after quick ends), at once after a change of the file; a new version of itself takes over
 *   dv-smbd serve     the server in the foreground: listens on port 445 (all addresses), a worker thread per connection
 *   dv-smbd status    is it listening, connections, sessions, MB served per share (from the server's state file)
 *   dv-smbd check     reads the file and says what is wrong with it, line by line
 * Options for tests and by hand: -p PORT, -b IPV4 (the address to listen on), -c FILE (in place of /etc/devios/shares), -s FILE (the
 * state file in place of /run/dv-smbd.state; the boot job's pid file is then FILE.pid in place of /run/dv-smbd.pid).
 *
 * /etc/devios/shares, one share per line, '#' for comments; no package brings it:
 *     NAME /path [ALLOW=a.b.c.d,a.b.c.0/24,...]       a share; its ALLOW= narrows who may use it
 *     ALLOW=a.b.c.d,a.b.c.0/24,...                    who may connect at all; without it: the private ranges and loopback
 * The kernel log gets counts only: no share, no path, no address. */
#include "smbd.h"

struct counters smbd_cnt;
static const char *conf_file = SMBD_CONF, *state_file = SMBD_STATE, *pid_file = SMBD_PIDFILE;
static int port = SMBD_PORT;
static uint32_t bind_ip;
static long boss;                                    /* the boot job's process: the server ends when it is gone */

static void say(int fd, const char *fmt, ...)
{
    char b[1200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    dv_write(fd, b, strlen(b));
}

/* ------------------------------------------------------------ the configuration */
static int parse_ip(const char *s, size_t n, uint32_t *ip)
{
    uint32_t v = 0;
    int parts = 0;
    size_t i = 0;
    while (parts < 4) {
        uint32_t x = 0;
        size_t d = 0;
        while (i < n && k_isdigit(s[i]) && d < 4) { x = x * 10 + (uint32_t)(s[i++] - '0'); d++; }
        if (!d || x > 255) return -1;
        v = v << 8 | x;
        parts++;
        if (parts < 4) { if (i >= n || s[i] != '.') return -1; i++; }
    }
    if (i != n) return -1;
    *ip = v;
    return 0;
}
static int parse_allow(const char *s, struct allow *a, int *na)
{
    *na = 0;
    while (*s) {
        const char *e = s;
        while (*e && *e != ',') e++;
        const char *sl = s;
        while (sl < e && *sl != '/') sl++;
        uint32_t ip, bits = 32;
        if (parse_ip(s, (size_t)(sl - s), &ip)) return -1;
        if (sl < e) {
            char *end;
            bits = (uint32_t)kstrtoul(sl + 1, &end, 10);
            if (end != e || bits > 32 || end == sl + 1) return -1;
        }
        if (*na >= SMBD_ALLOWS) return -1;
        uint32_t mask = bits ? 0xFFFFFFFFu << (32 - bits) : 0;
        a[*na].net = ip & mask;
        a[*na].mask = mask;
        (*na)++;
        s = *e ? e + 1 : e;
    }
    return *na ? 0 : -1;
}
int smbd_allowed(const struct allow *a, int n, uint32_t ip)
{
    static const struct allow priv[] = { { 0x0A000000u, 0xFF000000u }, { 0xAC100000u, 0xFFF00000u }, { 0xC0A80000u, 0xFFFF0000u },
                                         { 0xA9FE0000u, 0xFFFF0000u }, { 0x7F000000u, 0xFF000000u } };
    if (!n) { a = priv; n = (int)(sizeof priv / sizeof priv[0]); }
    for (int i = 0; i < n; i++) if ((ip & a[i].mask) == a[i].net) return 1;
    return 0;
}
static int under(const char *p, const char *dir) { size_t n = strlen(dir); return !strncmp(p, dir, n) && (p[n] == '/' || !p[n]); }
/* a share's folder: its real path (symlinks resolved), a folder, and not one of the system's own: 0, -ENOENT (not there yet), or another -errno */
static int root_of(const char *conf, char *real, const char **why)
{
    static const char *never[] = { "/", "/etc", "/root", "/proc", "/sys", "/dev", "/run", "/boot", "/usr", "/var", "/bin", "/sbin", "/lib",
                                   "/lib64", "/home", "/tmp", "/mnt", "/media" };
    static const char *never_in[] = { "/etc", "/root", "/proc", "/sys", "/dev", "/run", "/boot", "/var/lib/devios", "/usr/lib", "/usr/bin",
                                      "/usr/sbin", "/usr/share/devios" };
    struct share t;
    struct fsinfo fi;
    *why = "";
    t.root[0] = 0;
    while (*conf == '/') conf++;
    uint32_t st = smbd_resolve(&t, conf, real);
    if (st == 0xC0000034u || st == 0xC000003Au) { *why = "the folder is not there (yet)"; return -ENOENT; }
    if (st) { *why = "the folder cannot be resolved"; return -EINVAL; }
    for (unsigned i = 0; i < sizeof never / sizeof never[0]; i++) if (!strcmp(real, never[i])) { *why = "a system folder or a whole home: not shared"; return -EPERM; }
    for (unsigned i = 0; i < sizeof never_in / sizeof never_in[0]; i++) if (under(real, never_in[i])) { *why = "inside a system folder: not shared"; return -EPERM; }
    const char *h = !strncmp(real, "/home/", 6) ? real + 6 : 0;
    if (h && !strchr(h, '/')) { *why = "a whole home folder: not shared (share a folder in it)"; return -EPERM; }
    int e = smbd_stat_path(real, &fi);
    if (e == -ENOENT) { *why = "the folder is not there (yet)"; return -ENOENT; }
    if (e || !fi.dir) { *why = "not a folder"; return -ENOTDIR; }
    return 0;
}
static uint32_t name_serial(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)k_tolower((unsigned char)*s++)) * 16777619u; return h; }

int smbd_conf_load(const char *file, struct config *c, int err)
{
    void *data = 0;
    size_t len = 0;
    int bad = 0, ln = 0;
    memset(c, 0, sizeof *c);
    if (vfs_read_all(file, &data, &len, 1 << 20)) return -1;
    char *s = data;
    while (len) {
        char line[2 * VFS_PATH_MAX];
        size_t l = 0;
        while (l < len && s[l] != '\n') l++;
        size_t k = l < sizeof line - 1 ? l : sizeof line - 1;
        memcpy(line, s, k);
        line[k] = 0;
        s += l < len ? l + 1 : l;
        len -= l < len ? l + 1 : l;
        ln++;
        char *w[4];
        int nw = 0;
        char *p = line;
        while (*p && nw < 4) {
            while (k_isspace(*p)) p++;
            if (!*p || *p == '#') break;
            w[nw++] = p;
            while (*p && !k_isspace(*p)) p++;
            if (*p) *p++ = 0;
        }
        while (k_isspace(*p)) p++;
        if (!nw) continue;
        if (*p && *p != '#') { if (err >= 0) say(err, "line %d: too many words\n", ln); bad++; continue; }
        if (!strncmp(w[0], "ALLOW=", 6)) {
            if (nw != 1 || parse_allow(w[0] + 6, c->allow, &c->nallow)) { if (err >= 0) say(err, "line %d: ALLOW= wants a.b.c.d or a.b.c.0/24, by commas\n", ln); bad++; c->nallow = 0; }
            continue;
        }
        if (nw < 2 || nw > 3) { if (err >= 0) say(err, "line %d: NAME /path [ALLOW=...]\n", ln); bad++; continue; }
        size_t nl = strlen(w[0]);
        int okname = nl >= 1 && nl <= 80 && strcasecmp(w[0], "IPC$");
        for (size_t i = 0; i < nl && okname; i++) okname = k_isalnum(w[0][i]) || strchr("-_.$", w[0][i]);
        for (int i = 0; i < c->nsh && okname; i++) okname = strcasecmp(c->sh[i].name, w[0]) != 0;
        if (!okname) { if (err >= 0) say(err, "line %d: a share's name: letters, digits, - _ . $, up to 80, once, not IPC$\n", ln); bad++; continue; }
        if (w[1][0] != '/' || strlen(w[1]) >= VFS_PATH_MAX) { if (err >= 0) say(err, "line %d: the folder must be an absolute path\n", ln); bad++; continue; }
        if (c->nsh >= SMBD_SHARES) { if (err >= 0) say(err, "line %d: more than %d shares\n", ln, SMBD_SHARES); bad++; continue; }
        struct share *sh = &c->sh[c->nsh];
        if (nw == 3 && (strncmp(w[2], "ALLOW=", 6) || parse_allow(w[2] + 6, sh->allow, &sh->nallow))) {
            if (err >= 0) say(err, "line %d: the third word is ALLOW=a.b.c.d,... \n", ln);
            bad++;
            memset(sh, 0, sizeof *sh);
            continue;
        }
        const char *why;
        int r = root_of(w[1], sh->root, &why);
        if (r && r != -ENOENT) { if (err >= 0) say(err, "line %d: %s\n", ln, why); bad++; memset(sh, 0, sizeof *sh); continue; }
        strlcpy(sh->name, w[0], sizeof sh->name);
        strlcpy(sh->conf, w[1], sizeof sh->conf);
        sh->ready = r == 0;
        if (r) sh->root[0] = 0;
        if (r && err >= 0) say(err, "line %d: %s; served once it is\n", ln, why);
        sh->serial = name_serial(sh->name);
        c->nsh++;
    }
    kmfree(data);
    return bad;
}
static void recheck(struct config *c)               /* a share whose folder was not there: is it now? */
{
    for (int i = 0; i < c->nsh; i++) {
        if (c->sh[i].ready) continue;
        const char *why;
        char real[VFS_PATH_MAX];
        if (root_of(c->sh[i].conf, real, &why)) continue;
        strlcpy(c->sh[i].root, real, sizeof c->sh[i].root);
        __atomic_store_n(&c->sh[i].ready, 1, __ATOMIC_SEQ_CST);
        klog(KLOG_INFO, "smbd: share %d of %d is there now", i + 1, c->nsh);
    }
}

/* ------------------------------------------------------------ the workers: one thread per connection, kept for the next */
struct worker { volatile int fd; uint32_t ip; struct config *cfg; };
static struct worker W[SMBD_CONNS];
static volatile int nworkers;
static void worker(void *arg)
{
    struct worker *w = arg;
    for (;;) {
        while (w->fd < 0) dv_futex_wait(&w->fd, -1, -1);
        smbd_serve_conn(w->fd, w->ip, w->cfg);
        dv_syscall(NR_shutdown, w->fd, 2, 0, 0, 0, 0);
        dv_close(w->fd);
        __atomic_fetch_sub(&smbd_cnt.conns, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&w->fd, -1, __ATOMIC_SEQ_CST);
    }
}
static int hand_over(int fd, uint32_t ip, struct config *cfg)
{
    for (int i = 0; i < nworkers; i++) {
        struct worker *w = &W[i];
        if (w->fd >= 0) continue;
        w->ip = ip;
        w->cfg = cfg;
        CNT_ADD(smbd_cnt.conns, 1);
        __atomic_store_n(&w->fd, fd, __ATOMIC_SEQ_CST);
        dv_futex_wake(&w->fd, 1);
        return 0;
    }
    if (nworkers >= SMBD_CONNS) return -1;
    struct worker *w = &W[nworkers];
    w->ip = ip;
    w->cfg = cfg;
    w->fd = fd;
    CNT_ADD(smbd_cnt.conns, 1);
    if (dv_thread_spawn(worker, w, 256 * 1024) < 0) { w->fd = -1; __atomic_fetch_sub(&smbd_cnt.conns, 1, __ATOMIC_RELAXED); return -1; }
    nworkers++;
    return 0;
}

/* ------------------------------------------------------------ the state file (dv-smbd status) */
static void write_state(struct config *c, int listening)
{
    char b[8192], tmp[VFS_PATH_MAX];
    int n = ksnprintf(b, sizeof b, "pid %d\nport %d\nlistening %s\nconnections %u\nsessions %u\nrefused %u\ndenied %u\nmb %llu\n",
                      dv_getpid(), port, listening ? "yes" : "no", smbd_cnt.conns, smbd_cnt.sessions, smbd_cnt.refused, smbd_cnt.denied,
                      (unsigned long long)(smbd_cnt.bytes >> 20));
    for (int i = 0; c && i < c->nsh && n < (int)sizeof b - 200; i++)
        n += ksnprintf(b + n, sizeof b - (size_t)n, "share %s %llu %u %u %s\n", c->sh[i].name, (unsigned long long)(c->sh[i].bytes >> 20),
                       c->sh[i].opens, c->sh[i].trees, c->sh[i].ready ? "ready" : "waiting");
    ksnprintf(tmp, sizeof tmp, "%s.new", state_file);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) return;
    dv_write(fd, b, (size_t)n);
    dv_close(fd);
    dv_rename(tmp, state_file);
}
static int file_sig(const char *path, uint64_t *sig)   /* mtime and size: 0, or -errno when it is not there */
{
    struct lstat_ l;
    long r = dv_syscall(NR_stat, (long)path, (long)&l, 0, 0, 0, 0);
    if (r) return (int)r;
    *sig = (uint64_t)l.mtime * 1000003u + (uint64_t)l.mtime_ns + (uint64_t)l.size * 31u;
    return 0;
}

/* ------------------------------------------------------------ serve */
struct sin { uint16_t family, port; uint32_t addr; uint8_t zero[8]; };
static int serve(void)
{
    struct { void *h; unsigned long fl; void *rest; uint64_t mask; } ign = { (void *)1, 0, 0, 0 };
    dv_syscall(13, 13, (long)&ign, 0, 8, 0, 0);                     /* SIGPIPE: ignored (a client that went is seen by send) */
    struct config *c = kzalloc(sizeof *c);
    uint64_t sig = 0;
    if (!c) return 1;
    if (file_sig(conf_file, &sig) || smbd_conf_load(conf_file, c, -1) < 0) { klog(KLOG_INFO, "smbd: no shares file: nothing to serve"); return 3; }
    if (!c->nsh) { klog(KLOG_INFO, "smbd: the shares file names no share: nothing to serve"); return 3; }
    int s = dv_socket(2, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (s < 0) return 4;
    int one = 1;
    dv_syscall(NR_setsockopt, s, 1, 2, (long)&one, sizeof one, 0); /* SO_REUSEADDR */
    struct sin a = { 2, (uint16_t)((port & 0xFF) << 8 | (port >> 8 & 0xFF)), k_htonl(bind_ip), { 0 } };
    long r = dv_syscall(NR_bind, s, (long)&a, sizeof a, 0, 0, 0);
    if (r >= 0) r = dv_syscall(NR_listen, s, 64, 0, 0, 0, 0);
    if (r < 0) { klog(KLOG_WARN, "smbd: cannot listen on port %d (%ld)", port, r); write_state(c, 0); return 4; }
    int ready_n = 0;
    for (int i = 0; i < c->nsh; i++) ready_n += c->sh[i].ready;
    klog(KLOG_INFO, "smbd: listening on port %d, %d shares (%d there now)", port, c->nsh, ready_n);
    smbd_proto_init();
    write_state(c, 1);
    uint64_t last = clock_ms(), lastsig = sig;
    for (;;) {
        struct dv_pollfd p = { s, DV_POLLIN, 0 };
        int k = dv_poll(&p, 1, 2000);
        if (k > 0) {
            struct sin peer;
            uint32_t pl = sizeof peer;
            long fd = dv_syscall(NR_accept, s, (long)&peer, (long)&pl, 0, 0, 0);
            if (fd >= 0) {
                uint32_t ip = k_ntohl(peer.addr);
                int nod = 1;
                dv_syscall(NR_setsockopt, fd, 6, 1, (long)&nod, sizeof nod, 0);   /* TCP_NODELAY */
                dv_fcntl((int)fd, DV_F_SETFD, DV_FD_CLOEXEC);
                CNT_ADD(smbd_cnt.total_conns, 1);
                if (!smbd_allowed(c->allow, c->nallow, ip)) {
                    uint32_t n = CNT_ADD(smbd_cnt.refused, 1) + 1;
                    if (!(n & (n - 1))) klog(KLOG_INFO, "smbd: refused a connection from an address that is not allowed (%u so far)", n);   /* 1, 2, 4, 8 ... */
                    dv_close((int)fd);
                } else if (hand_over((int)fd, ip, c)) {
                    CNT_ADD(smbd_cnt.refused, 1);
                    klog(KLOG_WARN, "smbd: %d connections at once: one more refused", SMBD_CONNS);
                    dv_close((int)fd);
                }
            }
        }
        uint64_t now = clock_ms();
        if (now - last < 2000) continue;
        last = now;
        if (boss && dv_syscall(NR_getppid, 0, 0, 0, 0, 0, 0) != boss) return 0;     /* the boot job went: so does the server */
        recheck(c);
        if (file_sig(conf_file, &sig)) { klog(KLOG_INFO, "smbd: the shares file is gone: the server ends"); dv_close(s); write_state(0, 0); return 3; }
        if (sig != lastsig) {                                       /* changed: new connections get the new list, open ones keep theirs */
            struct config *n = kzalloc(sizeof *n);
            int bad = n ? smbd_conf_load(conf_file, n, -1) : -1;
            if (bad >= 0 && n->nsh) { c = n; klog(KLOG_INFO, "smbd: the shares file was read again: %d shares, %d bad lines", c->nsh, bad); }
            else kmfree(n);
            lastsig = sig;
        }
        write_state(c, 1);
    }
}

/* ------------------------------------------------------------ status, check */
static int status(void)
{
    void *d = 0;
    size_t len = 0;
    uint64_t sig;
    const char *none = file_sig(conf_file, &sig) ? " (no shares file: nothing to serve)" : "";
    if (vfs_read_all(state_file, &d, &len, 65536)) { say(1, "dv-smbd: not running%s\n", none); return 1; }
    char *s = d, *share[SMBD_SHARES];
    int nshare = 0, listening = 0;
    long pid = 0, prt = 0, conns = 0, sess = 0, refused = 0, denied = 0, mb = 0;
    s[len ? len - 1 : 0] = 0;
    for (char *line = s, *nx; line && *line; line = nx) {
        if ((nx = strchr(line, '\n'))) *nx++ = 0;
        if (!strncmp(line, "pid ", 4)) pid = kstrtol(line + 4, 0, 10);
        else if (!strncmp(line, "port ", 5)) prt = kstrtol(line + 5, 0, 10);
        else if (!strncmp(line, "listening ", 10)) listening = !strcmp(line + 10, "yes");
        else if (!strncmp(line, "connections ", 12)) conns = kstrtol(line + 12, 0, 10);
        else if (!strncmp(line, "sessions ", 9)) sess = kstrtol(line + 9, 0, 10);
        else if (!strncmp(line, "refused ", 8)) refused = kstrtol(line + 8, 0, 10);
        else if (!strncmp(line, "denied ", 7)) denied = kstrtol(line + 7, 0, 10);
        else if (!strncmp(line, "mb ", 3)) mb = kstrtol(line + 3, 0, 10);
        else if (!strncmp(line, "share ", 6) && nshare < SMBD_SHARES) share[nshare++] = line + 6;
    }
    if (!pid || dv_kill((int)pid, 0)) { kmfree(d); say(1, "dv-smbd: not running%s\n", none); return 1; }
    say(1, "dv-smbd: %s port %ld, %ld connections, %ld sessions, %ld MB served, %ld refused connections, %ld writes refused\n",
        listening ? "listening on" : "NOT listening on", prt, conns, sess, mb, refused, denied);
    for (int i = 0; i < nshare; i++) {
        char *w[5];
        int nw = 0;
        for (char *p = share[i]; *p && nw < 5;) { w[nw++] = p; while (*p && *p != ' ') p++; if (*p) *p++ = 0; }
        if (nw == 5) say(1, "  %-20s %8s MB served, %s opens, %s connects%s\n", w[0], w[1], w[2], w[3], strcmp(w[4], "waiting") ? "" : ", its folder is not there yet");
    }
    kmfree(d);
    return listening ? 0 : 1;
}
static int check(void)
{
    struct config *c = kzalloc(sizeof *c);
    uint64_t sig;
    if (!c) return 1;
    if (file_sig(conf_file, &sig)) { say(1, "dv-smbd: no %s: nothing is served\n", conf_file); return 0; }
    int bad = smbd_conf_load(conf_file, c, 1);
    if (bad < 0) { say(1, "dv-smbd: %s cannot be read\n", conf_file); return 1; }
    for (int i = 0; i < c->nsh; i++)
        say(1, "share %-20s %s%s\n", c->sh[i].name, c->sh[i].ready ? c->sh[i].root : c->sh[i].conf, c->sh[i].nallow ? " (its own ALLOW=)" : "");
    say(1, "who may connect: %s\n", c->nallow ? "the ALLOW= line" : "the private ranges and loopback (no ALLOW= line)");
    say(1, "dv-smbd: %d shares, %d bad lines\n", c->nsh, bad);
    return bad ? 1 : 0;
}

/* ------------------------------------------------------------ boot: the boot job */
/* /run outlives a restart, so the pid file can name a process of this start: at boot a low pid is often a kernel
 * task, which has no cmdline. Only a readable cmdline that names smbd counts as the server running. */
static int alive_smbd(long pid)
{
    char path[64], b[256];
    if (pid <= 0 || dv_kill((int)pid, 0)) return 0;
    ksnprintf(path, sizeof path, "/proc/%ld/cmdline", pid);
    int fd = dv_open(path, 0, 0);
    if (fd < 0) return 0;
    long n = dv_read(fd, b, sizeof b - 1);
    dv_close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return strstr(b, "smbd") != 0;
}
static long fork_serve(long me)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return pid;
    boss = me;
    dv_exit_group(serve());
}
static void stop(long pid)
{
    int st;
    if (pid <= 0) return;
    dv_kill((int)pid, 15);
    for (int i = 0; i < 50; i++) { if (dv_syscall(NR_wait4, pid, (long)&st, 1, 0, 0, 0) == pid) return; dv_sleep_ms(100); }
    dv_kill((int)pid, 9);
    dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0);
}
static int boot(int stay)
{
    void *d = 0;
    size_t len = 0;
    if (!stay && !vfs_read_all(pid_file, &d, &len, 64)) {
        char b[32];
        size_t k = len < sizeof b - 1 ? len : sizeof b - 1;
        memcpy(b, d, k); b[k] = 0;
        kmfree(d);
        if (alive_smbd(kstrtol(b, 0, 10))) { say(1, "dv-smbd: already running\n"); return 0; }
    }
    if (!stay) {
        long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);          /* started by the session or by hand: it stays when they go */
        if (pid < 0) return 1;
        if (pid) return 0;
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        int nul = dv_open("/dev/null", 2, 0);
        for (int i = 0; nul >= 0 && i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
        if (nul > 2) dv_close(nul);
    }
    long me = dv_getpid(), child = 0;
    char b[32];
    int fd = dv_open(pid_file, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd >= 0) { ksnprintf(b, sizeof b, "%ld\n", me); dv_write(fd, b, strlen(b)); dv_close(fd); }
    uint64_t exe_sig = 0, conf_sig = 0, waiting_sig = 0, start = 0, next = 0;
    uint32_t backoff = 0;
    int have_exe = !file_sig(SMBD_EXE, &exe_sig), waiting = 0;
    for (;;) {
        uint64_t sig = 0, now = clock_ms();
        if (have_exe && file_sig(SMBD_EXE, &sig)) {                 /* the package went */
            stop(child);
            dv_unlink(pid_file);
            dv_unlink(state_file);
            klog(KLOG_INFO, "smbd: taken off this computer");
            return 0;
        }
        if (have_exe && sig != exe_sig) {                           /* a new version: it takes over */
            stop(child);
            klog(KLOG_INFO, "smbd: a new version of the service takes over");
            static char *const av[] = { SMBD_EXE, "boot", "--stay", 0 };
            dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
            return 1;
        }
        int have_conf = !file_sig(conf_file, &conf_sig);
        if (!have_conf) { if (child) { stop(child); child = 0; } dv_unlink(state_file); waiting = 0; }
        if (child) {
            int st = 0;
            long r = dv_syscall(NR_wait4, child, (long)&st, 1, 0, 0, 0);
            if (r == child) {
                int code = (st & 0x7f) ? 128 + (st & 0x7f) : (st >> 8) & 0xff;
                child = 0;
                if (code == 3) { waiting = 1; waiting_sig = conf_sig; }   /* nothing to serve: until the file changes */
                else {
                    backoff = now - start < 60000 && backoff ? (backoff < 30 ? backoff * 2 : 60) : 5;   /* 5 s, then 10, 20, 40, 60 while it keeps falling */
                    next = now + backoff * 1000u;
                    klog(KLOG_WARN, "smbd: the server ended (%d), again in %u s", code, backoff);
                }
            }
        }
        if (waiting && conf_sig != waiting_sig) { waiting = 0; next = 0; }
        if (have_conf && !child && !waiting && now >= next) { start = now; child = fork_serve(me); if (child < 0) child = 0; }
        dv_sleep_ms(2000);
    }
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    int stay = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--stay")) stay = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "-p")) { port = (int)kstrtol(argv[++i], 0, 10); if (port <= 0 || port > 65535) port = SMBD_PORT; }
        else if (i + 1 < argc && !strcmp(argv[i], "-b")) { if (parse_ip(argv[i + 1], strlen(argv[i + 1]), &bind_ip)) { say(2, "dv-smbd: -b wants an IPv4 address\n"); return 2; } i++; }
        else if (i + 1 < argc && !strcmp(argv[i], "-c")) conf_file = argv[++i];
        else if (i + 1 < argc && !strcmp(argv[i], "-s")) {                /* the boot job's pid file goes beside it */
            static char pf[VFS_PATH_MAX];
            state_file = argv[++i];
            ksnprintf(pf, sizeof pf, "%s.pid", state_file);
            pid_file = pf;
        }
        else { say(2, "dv-smbd: what is %s?\n", argv[i]); return 2; }
    }
    if (!strcmp(cmd, "serve")) return serve();
    if (!strcmp(cmd, "boot")) return boot(stay);
    if (!strcmp(cmd, "status")) return status();
    if (!strcmp(cmd, "check")) return check();
    say(2, "dv-smbd boot | serve | status | check   [-p PORT] [-b IPV4] [-c SHARES-FILE] [-s STATE-FILE]   (docs/smbd.md)\n");
    return 2;
}
