/* kgdb_main.c -- dv-kgdb, the kernel debugger's program (kgdb.h).
 *
 *   dv-kgdb on [-p PORT] [-c CONF]   load kgdb.ko, turn it on for this boot, serve gdb in the background
 *   dv-kgdb off                      turn it off (every breakpoint out, stopped tasks go on), stop the server, unload
 *   dv-kgdb status                   on or off, the server, what the add-on counted
 *   dv-kgdb serve [-p PORT] [-c CONF] the same as on, in the foreground (Ctrl-C ends it; then dv-kgdb off)
 *   dv-kgdb symfile FILE             a symbol file of the running core from /proc/ksyms, for gdb on another machine
 *
 * /etc/devios/kgdb.conf: "allow ADDRESS" or "allow ADDRESS/BITS" lines (IPv4), "port N".  No allow line: the server
 * listens on 127.0.0.1 only (reach it through a tunnel).  One gdb at a time. */
#include "kgdb.h"

static const char *conf_file = KGDB_CONF;
static int port = KGDB_PORT, port_given;
static struct { uint32_t net, mask; } allow[KGDB_ALLOWS];
static int nallow;

void say(int fd, const char *fmt, ...)
{
    char b[1200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    dv_write(fd, b, strlen(b));
}

/* ------------------------------------------------------------ the configuration */
static int parse_ip(const char *s, uint32_t *ip, const char **end)
{
    uint32_t v = 0;
    for (int part = 0; part < 4; part++) {
        if (part && *s++ != '.') return -1;
        if (*s < '0' || *s > '9') return -1;
        uint32_t x = 0;
        int d = 0;
        while (*s >= '0' && *s <= '9' && d < 4) { x = x * 10 + (uint32_t)(*s++ - '0'); d++; }
        if (x > 255) return -1;
        v = v << 8 | x;
    }
    *ip = v;
    if (end) *end = s;
    return 0;
}
/* the number of bad lines, -1: no file */
static int conf_load(void)
{
    void *d = 0;
    size_t len = 0;
    nallow = 0;
    if (vfs_read_all(conf_file, &d, &len, 65536)) return -1;
    int bad = 0;
    for (char *l = d; *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        while (*l == ' ' || *l == '\t') l++;
        if (!strncmp(l, "allow ", 6)) {
            const char *p = l + 6, *q;
            uint32_t ip, bits = 32;
            while (*p == ' ') p++;
            if (parse_ip(p, &ip, &q)) bad++;
            else {
                if (*q == '/') bits = (uint32_t)kstrtol(q + 1, 0, 10);
                if (bits > 32) bad++;
                else if (nallow < KGDB_ALLOWS) {
                    uint32_t m = bits ? ~0u << (32 - bits) : 0;
                    allow[nallow].net = ip & m;
                    allow[nallow].mask = m;
                    nallow++;
                }
            }
        } else if (!strncmp(l, "port ", 5)) {
            long p = kstrtol(l + 5, 0, 10);
            if (p > 0 && p < 65536) { if (!port_given) port = (int)p; }
            else bad++;
        } else if (*l && *l != '#') bad++;
        if (!e) break;
        l = e + 1;
    }
    kmfree(d);
    return bad;
}
static int allowed(uint32_t ip)
{
    if (ip >> 24 == 127) return 1;
    for (int i = 0; i < nallow; i++)
        if ((ip & allow[i].mask) == allow[i].net) return 1;
    return 0;
}

/* ------------------------------------------------------------ the server */
struct sin { uint16_t family, port; uint32_t addr; uint8_t zero[8]; };
static uint32_t swap32(uint32_t v) { return v >> 24 | (v >> 8 & 0xFF00) | (v << 8 & 0xFF0000) | v << 24; }

static volatile int stop_asked;
static int serve(void)
{
    struct { void *h; unsigned long fl; void *rest; uint64_t mask; } ign = { (void *)1, 0, 0, 0 };
    dv_syscall(13, 13, (long)&ign, 0, 8, 0, 0);                     /* SIGPIPE: ignored (a gdb that went is seen by write) */
    int bad = conf_load();
    if (bad > 0) say(2, "dv-kgdb: %s: %d lines not understood (allow A.B.C.D[/BITS], port N)\n", conf_file, bad);
    char *a = 0;
    int rc = kc_cmd("on", &a);
    if (rc) {
        say(2, "dv-kgdb: the kernel debugger did not go on (%d)%s%s", rc, a && *a ? ": " : "\n", a ? a : "");
        kmfree(a);
        return 3;
    }
    kmfree(a);
    int s = dv_socket(2, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (s < 0) { kc_cmd("off", 0); return 4; }
    int one = 1;
    dv_syscall(NR_setsockopt, s, 1, 2, (long)&one, sizeof one, 0);  /* SO_REUSEADDR */
    uint32_t bind_ip = nallow ? 0 : 0x7F000001;
    struct sin sa = { 2, (uint16_t)((port & 0xFF) << 8 | (port >> 8 & 0xFF)), swap32(bind_ip), { 0 } };
    long r = dv_syscall(NR_bind, s, (long)&sa, sizeof sa, 0, 0, 0);
    if (r >= 0) r = dv_syscall(NR_listen, s, 4, 0, 0, 0, 0);
    if (r < 0) {
        say(2, "dv-kgdb: cannot listen on port %d (%ld)\n", port, r);
        kc_cmd("off", 0);
        return 4;
    }
    say(1, "dv-kgdb: on; gdb connects to port %d %s\n", port,
        nallow ? "from the addresses in the configuration" : "on 127.0.0.1 only (no allow line in the configuration)");
    klog(KLOG_INFO, "dv-kgdb: listening on port %d (%s)", port, nallow ? "allowed addresses" : "this computer only");
    while (!stop_asked) {
        struct dv_pollfd p = { s, DV_POLLIN, 0 };
        int k = dv_poll(&p, 1, 1000);
        if (k > 0) {
            struct sin peer;
            uint32_t pl = sizeof peer;
            long fd = dv_syscall(NR_accept, s, (long)&peer, (long)&pl, 0, 0, 0);
            if (fd >= 0) {
                uint32_t ip = swap32(peer.addr);
                char who[32], line[64];
                ksnprintf(who, sizeof who, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
                if (!allowed(ip)) {
                    ksnprintf(line, sizeof line, "refused %s", who);
                    kc_cmd(line, 0);
                    dv_close((int)fd);
                } else {
                    int nod = 1;
                    dv_syscall(NR_setsockopt, fd, 6, 1, (long)&nod, sizeof nod, 0);   /* TCP_NODELAY */
                    ksnprintf(line, sizeof line, "hello %s", who);
                    kc_cmd(line, 0);
                    rsp_session((int)fd, who);
                    dv_syscall(NR_shutdown, fd, 2, 0, 0, 0, 0);
                    dv_close((int)fd);
                    ksnprintf(line, sizeof line, "bye %s", who);
                    kc_cmd(line, 0);
                }
            }
        }
        if (rsp_idle() < 0) break;                       /* turned off (dv-kgdb off, or quiet too long) */
    }
    dv_close(s);
    return 0;
}

/* ------------------------------------------------------------ on, off, status */
/* /proc/modules: "load NAME" or "unload NAME"; the loader works in a task of its own (reads say -EAGAIN until done) */
static int modules_cmd(const char *line, char **answer)
{
    int fd = dv_open("/proc/modules", 2 | DV_O_CLOEXEC, 0);
    if (answer) *answer = 0;
    if (fd < 0) return fd;
    long r = dv_write(fd, line, strlen(line));
    char b[512];
    size_t n = 0;
    int e = 0;
    for (uint32_t ms = 0;;) {
        long k = dv_read(fd, b + n, sizeof b - 1 - n);
        if (k == -EINTR) continue;
        if (k == -EAGAIN) { dv_sleep_ms(ms = ms < 20 ? ms + 1 : 20); continue; }
        if (k < 0) e = (int)k;
        if (k <= 0 || n + (size_t)k >= sizeof b - 1) break;
        n += (size_t)k;
    }
    b[n] = 0;
    dv_close(fd);
    if (answer) {
        *answer = kmalloc(n + 1);
        if (*answer) memcpy(*answer, b, n + 1);
    }
    return r < 0 ? (int)r : e;
}

static long pid_read(void)
{
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(KGDB_PIDFILE, &d, &len, 64)) return 0;
    long pid = kstrtol(d, 0, 10);
    kmfree(d);
    return pid;
}
static int server_alive(long pid)
{
    if (pid <= 0) return 0;
    char path[64];
    ksnprintf(path, sizeof path, "/proc/%ld/cmdline", pid);
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(path, &d, &len, 4096)) return 0;
    int yes = len && strstr((const char *)d, "dv-kgdb") != 0;
    kmfree(d);
    return yes;
}

static int cmd_on(int fg)
{
    if (kc_fake()) return serve();
    long old = pid_read();
    if (server_alive(old)) { say(1, "dv-kgdb: already on (server %ld)\n", old); return 0; }
    char *a = 0;
    int rc = modules_cmd("load kgdb", &a);
    if (rc && rc != -EEXIST && !(a && strstr(a, "already"))) {
        say(2, "dv-kgdb: cannot load the add-on kgdb (%d)%s%s\n", rc, a && *a ? ": " : "", a ? a : "");
        kmfree(a);
        return 3;
    }
    kmfree(a);
    if (fg) return serve();
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return 1;
    if (pid) {
        /* the parent: wait until the server has said "on" (or gave up) */
        for (int i = 0; i < 100; i++) {
            char *st = 0;
            kc_cmd("status", &st);
            char want[48];
            ksnprintf(want, sizeof want, "controller %ld\n", pid);
            int on = st && strstr(st, want) != 0;
            kmfree(st);
            if (on) {
                conf_load();
                say(1, "dv-kgdb: on (server %ld); gdb connects to port %d %s\n", pid, port,
                    nallow ? "from the addresses in " KGDB_CONF : "on 127.0.0.1 only (no allow line in " KGDB_CONF ")");
                return 0;
            }
            int st2;
            if (dv_syscall(NR_wait4, pid, (long)&st2, 1, 0, 0, 0) == pid) break;   /* WNOHANG: it ended */
            dv_sleep_ms(50);
        }
        say(2, "dv-kgdb: the server did not come up (dmesg says why)\n");
        return 3;
    }
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    int nul = dv_open("/dev/null", 2, 0);
    for (int i = 0; nul >= 0 && i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
    if (nul > 2) dv_close(nul);
    char b[32];
    int fd = dv_open(KGDB_PIDFILE, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd >= 0) { ksnprintf(b, sizeof b, "%d\n", dv_getpid()); dv_write(fd, b, strlen(b)); dv_close(fd); }
    int rc2 = serve();
    dv_unlink(KGDB_PIDFILE);
    return rc2;
}

static int cmd_off(void)
{
    long pid = pid_read();
    int rc = kc_cmd("off", 0);
    if (server_alive(pid)) dv_kill((int)pid, 15);
    dv_unlink(KGDB_PIDFILE);
    if (rc == -ENOENT) { say(1, "dv-kgdb: off (the add-on was not loaded)\n"); return 0; }
    char *a = 0;
    for (int i = 0; i < 50; i++) {                      /* the server lets go of the add-on first */
        kmfree(a);
        a = 0;
        int r = modules_cmd("unload kgdb", &a);
        if (!r || r == -ENOENT) break;
        dv_sleep_ms(100);
    }
    kmfree(a);
    say(1, "dv-kgdb: off\n");
    return 0;
}

static int cmd_status(void)
{
    char *a = kc_file("/proc/kgdb");
    long pid = pid_read();
    if (!a) { say(1, "dv-kgdb: off (the add-on kgdb is not loaded)\n"); return 1; }
    say(1, "%s", a);
    say(1, "server %s\n", server_alive(pid) ? "running" : "not running");
    kmfree(a);
    return 0;
}

static int cmd_symfile(const char *out)
{
    char *ks = kc_file("/proc/ksyms");
    if (!ks) { say(2, "dv-kgdb: cannot read /proc/ksyms\n"); return 1; }
    size_t len = 0;
    uint8_t *f = kg_core_elf(ks, &len);
    kmfree(ks);
    if (!f) return 1;
    int fd = dv_open(out, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) { say(2, "dv-kgdb: %s: cannot write (%d)\n", out, fd); kmfree(f); return 1; }
    dv_write(fd, f, len);
    dv_close(fd);
    kmfree(f);
    say(1, "dv-kgdb: %s: the core's symbols (%zu bytes); in gdb: symbol-file %s\n", out, len, out);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    if (kc_init(argc, argv)) return 2;
    const char *arg = 0;
    for (int i = 2; i < argc; i++) {
        if (i + 1 < argc && !strcmp(argv[i], "-p")) {
            port = (int)kstrtol(argv[++i], 0, 10);
            port_given = 1;
            if (port <= 0 || port > 65535) { say(2, "dv-kgdb: -p wants a port\n"); return 2; }
        } else if (i + 1 < argc && !strcmp(argv[i], "-c")) conf_file = argv[++i];
        else if (!strncmp(argv[i], "--fake-", 7)) i++;   /* the test build's (kgdb_fake.c) */
        else if (!arg && argv[i][0] != '-') arg = argv[i];
        else { say(2, "dv-kgdb: what is %s?\n", argv[i]); return 2; }
    }
    if (!strcmp(cmd, "on")) return cmd_on(0);
    if (!strcmp(cmd, "serve")) return cmd_on(1);
    if (!strcmp(cmd, "off")) return cmd_off();
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "symfile") && arg) return cmd_symfile(arg);
    say(2, "dv-kgdb on | off | status | serve | symfile FILE   [-p PORT] [-c CONF]   (docs/kernel-debugger.md)\n");
    return 2;
}
