/* cmd_sys.c -- system commands: ps sleep date uptime uname hostname whoami
 * id env printenv clear reset dmesg free which man stty edit open textview. */
#include "r3apps.h"
#include "clock.h"
#include "debug.h"
#include "net.h"      /* power_reboot */
#include "vfs.h"
#include "mem.h"
#include "smp.h"
#include "uproc.h"     /* swap_mem_report */
#include "ui.h"        /* ui_app_launch (edit, textview) */

static int ps_main(int argc, char **argv)
{
    int full = 0, bsd = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') { if (strchr(argv[i], 'u')) bsd = 1; continue; }
        if (strchr(argv[i], 'f')) full = 1;
    }
    struct proc_info *v = kmalloc(sizeof *v * 128);
    int n = proc_list(v, 128);
    uint64_t now = clock_ms();
    struct bw w = { .fd = 1 };
    if (bsd) bw_str(&w, "USER         PID %CPU %MEM    VSZ   RSS TTY      STAT START   TIME COMMAND\n");
    else if (full) bw_str(&w, "UID          PID    PPID  C STIME TTY          TIME CMD\n");
    else bw_str(&w, "    PID TTY          TIME CMD\n");
    for (int i = 0; i < n; i++) {
        struct proc_info *p = &v[i];
        uint64_t s = p->cpu_ms / 1000;
        char t[16], st[8];
        ksnprintf(t, sizeof t, "%02llu:%02llu:%02llu", (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60));
        uint64_t up = (now - p->start_ms) / 1000;
        ksnprintf(st, sizeof st, "%02llu:%02llu", (unsigned long long)(up / 3600 % 24), (unsigned long long)(up / 60 % 60));
        /* An ended process its parent has not waited for. */
        if (p->state == 'Z') ksnprintf(p->cmdline, sizeof p->cmdline, "[%s] <defunct>", p->name);
        if (bsd) bw_printf(&w, "%-8s %7d  0.0  0.0 %6u %5u %-8s %c    %s %6s %s\n", "user", p->pid, p->rss_kb * 2, p->rss_kb, p->tty, p->state, st, t + 3, p->cmdline);
        else if (full) bw_printf(&w, "%-8s %7d %7d  0 %s %-8s %s %s\n", p->pid == 1 ? "root" : "user", p->pid, p->ppid, st, p->tty, t, p->cmdline);
        else bw_printf(&w, "%7d %-8s %s %s\n", p->pid, p->tty, t, p->name);
    }
    bw_flush(&w);
    kmfree(v);
    return 0;
}
static int sleep_main(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "sleep: missing operand\n"); return 1; }
    uint64_t ms = 0;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        uint64_t whole = 0, frac = 0, scale = 1000;
        while (k_isdigit((uint8_t)*s)) whole = whole * 10 + (uint64_t)(*s++ - '0');
        if (*s == '.') { s++; while (k_isdigit((uint8_t)*s)) { if (scale > 1) { scale /= 10; frac += (uint64_t)(*s - '0') * scale; } s++; } }
        uint64_t mul = *s == 'm' ? 60 : *s == 'h' ? 3600 : *s == 'd' ? 86400 : 1;
        if (*s && *s != 's' && mul == 1) { p_dprintf(2, "sleep: invalid time interval '%s'\n", argv[i]); return 1; }
        ms += (whole * 1000 + frac) * mul;
    }
    if (p_sleep_ms((uint32_t)ms) == -EINTR) { int s = p_signal_pending(); return 128 + (s ? s : SIGINT); }
    return 0;
}
static int date_main(int argc, char **argv)
{
    int utc = 0;
    int64_t t = clock_time();
    const char *fmt = "%a %b %e %H:%M:%S %Z %Y", *set = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-u")) utc = 1;
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
            const char *d = argv[++i];
            if (d[0] == '@') t = kstrtoll(d + 1, 0, 10);
            else { p_dprintf(2, "date: invalid date '%s'\n", d); return 1; }
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) set = argv[++i];
        else if (argv[i][0] == '+') fmt = argv[i] + 1;
        else { p_dprintf(2, "date: invalid date '%s'\n", argv[i]); return 1; }
    }
    if (set) {
        /* "YYYY-MM-DD HH:MM[:SS]" or "@N" (UTC) */
        struct clock_tm tm = {0};
        if (set[0] == '@') t = kstrtoll(set + 1, 0, 10);
        else {
            char *e;
            tm.year = (int)kstrtol(set, &e, 10); if (*e == '-') tm.mon = (int)kstrtol(e + 1, &e, 10);
            if (*e == '-') tm.mday = (int)kstrtol(e + 1, &e, 10);
            if (*e == ' ' || *e == 'T') tm.hour = (int)kstrtol(e + 1, &e, 10);
            if (*e == ':') tm.min = (int)kstrtol(e + 1, &e, 10);
            if (*e == ':') tm.sec = (int)kstrtol(e + 1, &e, 10);
            if (tm.year < 1970 || tm.mon < 1 || tm.mon > 12 || tm.mday < 1) { p_dprintf(2, "date: invalid date '%s'\n", set); return 1; }
            t = clock_timegm(&tm);
            struct clock_tm lt;
            clock_localtime(t, &lt);
            t -= lt.utcoff;
        }
        int e = clock_set_time(t, 0);
        if (e) { p_dprintf(2, "date: cannot set date: %s\n", kstrerror(e)); return 1; }
    }
    struct clock_tm tm;
    if (utc) clock_gmtime(t, &tm); else clock_localtime(t, &tm);
    char out[256];
    clock_strftime(out, sizeof out, fmt, &tm);
    p_printf("%s\n", out);
    return 0;
}
static void uptime_str(char *out, size_t cap)
{
    uint64_t s = clock_ms() / 1000;
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    int d = (int)(s / 86400), h = (int)(s / 3600 % 24), m = (int)(s / 60 % 60);
    char up[32];
    if (d) ksnprintf(up, sizeof up, "%d day%s, %2d:%02d", d, d > 1 ? "s" : "", h, m);
    else if (h) ksnprintf(up, sizeof up, "%2d:%02d", h, m);
    else ksnprintf(up, sizeof up, "%d min", m);
    ksnprintf(out, cap, " %02d:%02d:%02d up %s,  1 user,  load average: 0.00, 0.00, 0.00", tm.hour, tm.min, tm.sec, up);
}
static int uptime_main(int argc, char **argv)
{
    char t[128];
    if (argc > 1 && !strcmp(argv[1], "-p")) {
        uint64_t s = clock_ms() / 1000;
        p_printf("up %llu hours, %llu minutes\n", (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60));
        return 0;
    }
    uptime_str(t, sizeof t);
    p_printf("%s\n", t);
    return 0;
}
/* reboot: netonce.c registers it (a plain restart through power_request with
 * the shutdown sound, or --network once); it replaced the copy here,
 * which would have registered first and hidden `reboot --network` */
static void hostname_of(char *out, size_t cap)
{
    char *h;
    size_t n;
    if (!vfs_read_all("/etc/hostname", (void **)&h, &n, 256)) {
        size_t k = 0;
        while (k < n && h[k] != '\n' && k + 1 < cap) { out[k] = h[k]; k++; }
        out[k] = 0;
        kmfree(h);
        if (k) return;
    }
    strlcpy(out, "devios", cap);
}
static int uname_main(int argc, char **argv)
{
    int s = 0, n = 0, r = 0, v = 0, m = 0, o = 0, c;
    struct cmd_opt op = {0};
    while ((c = cmd_getopt(&op, argc, argv, "asnrvmpio")) != -1) {
        if (c == 'a') s = n = r = v = m = o = 1;
        else if (c == 's') s = 1; else if (c == 'n') n = 1; else if (c == 'r') r = 1; else if (c == 'v') v = 1;
        else if (c == 'm' || c == 'p' || c == 'i') m = 1; else if (c == 'o') o = 1; else return 1;
    }
    if (!(s | n | r | v | m | o)) s = 1;
    char host[64];
    hostname_of(host, sizeof host);
    struct bw w = { .fd = 1 };
    int first = 1;
#define PUT(cond, str) if (cond) { if (!first) bw_ch(&w, ' '); bw_str(&w, str); first = 0; }
    PUT(s, "DeviOS");
    PUT(n, host);
    PUT(r, "3.0.0-devios");
    PUT(v, debug_build_id());
    PUT(m, "x86_64");
    PUT(o, "DeviOS");
#undef PUT
    bw_ch(&w, '\n');
    bw_flush(&w);
    return 0;
}
static int hostname_main(int argc, char **argv)
{
    if (argc > 1) {
        char t[80];
        int l = ksnprintf(t, sizeof t, "%s\n", argv[1]);
        int e = vfs_write_all("/etc/hostname", t, (size_t)l);
        if (e) { p_dprintf(2, "hostname: %s\n", kstrerror(e)); return 1; }
        return 0;
    }
    char h[64];
    hostname_of(h, sizeof h);
    p_printf("%s\n", h);
    return 0;
}
static int whoami_main(int argc, char **argv) { (void)argc; (void)argv; const char *u = p_getenv("USER"); p_printf("%s\n", u ? u : "user"); return 0; }
/* USER's line in /etc/passwd (with accounts: theirs, docs/accounts.md): its uid; -1 when it has none */
static int passwd_uid(const char *u)
{
    void *d = 0;
    size_t n = 0, ul = strlen(u);
    int id = -1;
    if (vfs_read_all("/etc/passwd", &d, &n, 65536) || !d) return -1;
    for (char *l = d, *end = (char *)d + n; l < end && id < 0; ) {
        char *e = memchr(l, '\n', (size_t)(end - l));
        if ((size_t)((e ? e : end) - l) > ul + 3 && !strncmp(l, u, ul) && l[ul] == ':') {
            char *f = memchr(l + ul + 1, ':', (size_t)((e ? e : end) - (l + ul + 1)));
            if (f) id = (int)kstrtol(f + 1, 0, 10);
        }
        l = e ? e + 1 : end;
    }
    kmfree(d);
    return id;
}
static int id_main(int argc, char **argv)
{
    const char *u = p_getenv("USER");
    int root = u && !strcmp(u, "root");
    const char *name = root ? "root" : u && *u ? u : "user";
    int id = root ? 0 : passwd_uid(name);
    if (id < 0) id = 1000;
    if (argc > 1 && (!strcmp(argv[1], "-u") || !strcmp(argv[1], "-g"))) { p_printf("%d\n", id); return 0; }
    if (argc > 1 && !strcmp(argv[1], "-un")) { p_printf("%s\n", name); return 0; }
    p_printf("uid=%d(%s) gid=%d(%s) groups=%d(%s)\n", id, name, id, name, id, name);
    return 0;
}
static int env_main(int argc, char **argv)
{
    int i = 1, clear = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-i") || !strcmp(argv[i], "-")) clear = 1;
        else if (!strcmp(argv[i], "-u") && i + 1 < argc) p_unsetenv(argv[++i]);
        else break;
    }
    if (clear) { char **e = p_environ(); while (e[0]) { char n[128]; char *eq = strchr(e[0], '='); size_t l = eq ? (size_t)(eq - e[0]) : strlen(e[0]); if (l >= sizeof n) l = sizeof n - 1; memcpy(n, e[0], l); n[l] = 0; p_unsetenv(n); } }
    for (; i < argc && strchr(argv[i], '='); i++) {
        char *eq = strchr(argv[i], '=');
        *eq = 0;
        p_setenv(argv[i], eq + 1, 1);
        *eq = '=';
    }
    if (i < argc) {
        int pid = proc_spawn(argv[i], argv + i, p_environ(), 0);
        if (pid < 0) { p_dprintf(2, "env: '%s': %s\n", argv[i], pid == -ENOENT ? "No such file or directory" : kstrerror(pid)); return pid == -ENOENT ? 127 : 126; }
        int st;
        while (proc_wait(pid, &st, 0) == -EINTR) { }
        return PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + PROC_WTERMSIG(st);
    }
    struct bw w = { .fd = 1 };
    for (char **e = p_environ(); *e; e++) { bw_str(&w, *e); bw_ch(&w, '\n'); }
    bw_flush(&w);
    return 0;
}
static int printenv_main(int argc, char **argv)
{
    if (argc < 2) return env_main(1, argv);
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        const char *v = p_getenv(argv[i]);
        if (v) p_printf("%s\n", v); else rc = 1;
    }
    return rc;
}
static int clear_main(int argc, char **argv)
{
    (void)argc;
    out_str(1, !strcmp(argv[0], "reset") ? "\033c\033[H\033[2J\033[3J" : "\033[H\033[2J\033[3J");
    if (!strcmp(argv[0], "reset")) {
        struct p_termios t;
        if (!p_tcgetattr(0, &t)) { t.flags = P_ICANON | P_ECHO | P_ISIG | P_ICRNL | P_ONLCR; t.vmin = 1; t.vtime = 0; p_tcsetattr(0, &t); }
    }
    return 0;
}
static int dmesg_main(int argc, char **argv)
{
    int maxlvl = 7, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "Cn:l:")) != -1) {
        if (c == 'C') { dmesg_clear(); return 0; }
        if (c == 'n') { klog_set_console_level((int)kstrtol(o.arg, 0, 10)); return 0; }
        if (c == 'l') {
            static const char *const names[] = { "emerg", "alert", "crit", "err", "warn", "notice", "info", "debug" };
            maxlvl = -1;
            for (int i = 0; i < 8; i++) if (strstr(o.arg, names[i])) maxlvl = maxlvl < i ? i : maxlvl;
            if (maxlvl < 0) maxlvl = (int)kstrtol(o.arg, 0, 10);
            continue;
        }
        return 1;
    }
    uint32_t cur = 0;
    struct klog_rec rec;
    char *text = kmalloc(1024);
    struct bw w = { .fd = 1 };
    while (dmesg_read(&cur, &rec, text, 1024) > 0) {
        if (rec.level > maxlvl) continue;
        bw_printf(&w, "[%5u.%06u] %s\n", rec.ts_ms / 1000, rec.ts_ms % 1000 * 1000, text);
        if (cmd_intr()) break;
    }
    bw_flush(&w);
    kmfree(text);
    return 0;
}
/* shared = shared memory (memfd, /dev/shm), buff/cache = the file cache, available = free + what
 * the cache gives back + what the kernel's reserve leaves programs; -h human, -m MiB */
static int free_main(int argc, char **argv)
{
    int h = 0, m = 0;
    for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "-h")) h = 1; else if (!strcmp(argv[i], "-m")) m = 1; }
    struct vm_summary s;
    vm_mem_summary(&s);
    uint64_t used = s.used > s.cache ? s.used - s.cache : 0;
    uint64_t v[9] = { s.total, used, s.free, s.shm, s.cache, s.avail, s.swap_total, s.swap_total - s.swap_free, s.swap_free };
    p_printf("               total        used        free      shared  buff/cache   available\n");
    if (h) {
        char a[9][16];
        for (int i = 0; i < 9; i++) cmd_human(v[i], a[i]);
        p_printf("Mem:    %12s%12s%12s%12s%12s%12s\nSwap:   %12s%12s%12s\n", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
    } else {
        int sh = m ? 20 : 10;
        p_printf("Mem:    %12llu%12llu%12llu%12llu%12llu%12llu\nSwap:   %12llu%12llu%12llu\n",
                 (unsigned long long)(v[0] >> sh), (unsigned long long)(v[1] >> sh), (unsigned long long)(v[2] >> sh),
                 (unsigned long long)(v[3] >> sh), (unsigned long long)(v[4] >> sh), (unsigned long long)(v[5] >> sh),
                 (unsigned long long)(v[6] >> sh), (unsigned long long)(v[7] >> sh), (unsigned long long)(v[8] >> sh));
    }
    return 0;
}
static int which_main(int argc, char **argv)
{
    int rc = 0, all = 0, i = 1;
    if (i < argc && !strcmp(argv[i], "-a")) { all = 1; i++; }
    const char *path = p_getenv("PATH");
    if (!path) path = "/bin:/usr/bin";
    for (; i < argc; i++) {
        int found = 0;
        if (strchr(argv[i], '/')) { struct vfs_stat st; if (!p_stat(argv[i], &st) && (st.mode & 0111)) { p_printf("%s\n", argv[i]); found = 1; } }
        else for (const char *s = path; ; ) {
            const char *c = strchr(s, ':');
            int l = c ? (int)(c - s) : (int)strlen(s);
            char cand[VFS_PATH_MAX];
            ksnprintf(cand, sizeof cand, "%.*s/%s", l ? l : 1, l ? s : ".", argv[i]);
            struct vfs_stat st;
            if (!p_stat(cand, &st) && S_ISREG(st.mode) && (st.mode & 0111)) { p_printf("%s\n", cand); found = 1; if (!all) break; }
            if (!c) break;
            s = c + 1;
        }
        if (!found) rc = 1;
    }
    return rc;
}
static int man_main(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "What manual page do you want?\nFor example, try 'man man'.\n"); return 1; }
    if (!strcmp(argv[1], "-k") && argc > 2) {
        int n = proc_prog_count(), any = 0;
        for (int i = 0; i < n; i++) {
            const struct proc_prog *p = proc_prog_at(i);
            if (strstr(p->name, argv[2]) || (p->summary && strstr(p->summary, argv[2]))) { p_printf("%s (1) - %s\n", p->name, p->summary ? p->summary : ""); any = 1; }
        }
        return any ? 0 : 16;
    }
    const struct proc_prog *p = proc_find_prog(argv[1]);
    if (!p) {
        char path[96];
        ksnprintf(path, sizeof path, "/usr/share/man/%s.txt", argv[1]);
        int fd = p_open(path, O_RDONLY, 0);
        if (fd < 0) { p_dprintf(2, "No manual entry for %s\n", argv[1]); return 16; }
        char buf[4096];
        ssize_t r;
        while ((r = p_read(fd, buf, sizeof buf)) > 0) p_write(1, buf, (size_t)r);
        p_close(fd);
        return 0;
    }
    char up[32];
    size_t k = 0;
    for (; p->name[k] && k < sizeof up - 1; k++) up[k] = (char)k_toupper((uint8_t)p->name[k]);
    up[k] = 0;
    p_printf("%s(1)%*sDeviOS Manual%*s%s(1)\n\nNAME\n       %s - %s\n\nSYNOPSIS\n", up, 10, "", 10, "", up, p->name, p->summary ? p->summary : "");
    const char *u = p->usage ? p->usage : "";
    while (*u) {
        const char *e = strchr(u, '\n');
        int l = e ? (int)(e - u) : (int)strlen(u);
        p_printf("       %.*s\n", l, u);
        u += l + (e ? 1 : 0);
    }
    if (!p->usage) p_printf("       %s [OPTION]... [ARGUMENT]...\n", p->name);
    p_printf("\nSEE ALSO\n       help(1), sh(1)\n");
    return 0;
}
static int stty_main(int argc, char **argv)
{
    struct p_termios t;
    int e = p_tcgetattr(0, &t);
    if (e) { p_dprintf(2, "stty: 'standard input': Inappropriate ioctl for device\n"); return 1; }
    int rows = 24, cols = 80;
    p_winsize(0, &rows, &cols);
    if (argc == 1 || !strcmp(argv[1], "-a")) {
        p_printf("speed 38400 baud; rows %d; columns %d; line = 0;\n%sicanon %secho %sisig %sicrnl %sonlcr min = %u; time = %u;\n", rows, cols,
                 t.flags & P_ICANON ? "" : "-", t.flags & P_ECHO ? "" : "-", t.flags & P_ISIG ? "" : "-",
                 t.flags & P_ICRNL ? "" : "-", t.flags & P_ONLCR ? "" : "-", t.vmin, t.vtime);
        (void)0;
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int off = a[0] == '-';
        if (off) a++;
        uint32_t bit = !strcmp(a, "icanon") ? P_ICANON : !strcmp(a, "echo") ? P_ECHO : !strcmp(a, "isig") ? P_ISIG :
                       !strcmp(a, "icrnl") ? P_ICRNL : !strcmp(a, "onlcr") ? P_ONLCR : 0;
        if (bit) { if (off) t.flags &= ~bit; else t.flags |= bit; continue; }
        if (!strcmp(a, "size")) { p_printf("%d %d\n", rows, cols); continue; }
        if (!strcmp(a, "sane")) { t.flags = P_ICANON | P_ECHO | P_ISIG | P_ICRNL | P_ONLCR; t.vmin = 1; t.vtime = 0; continue; }
        if (!strcmp(a, "raw")) { if (off) t.flags |= P_ICANON | P_ISIG | P_ICRNL; else { t.flags &= ~(uint32_t)(P_ICANON | P_ISIG | P_ICRNL); t.vmin = 1; t.vtime = 0; } continue; }
        if (!strcmp(a, "cooked")) { t.flags |= P_ICANON | P_ISIG | P_ICRNL; continue; }
        if (!strcmp(a, "min") && i + 1 < argc) { t.vmin = (uint8_t)kstrtol(argv[++i], 0, 10); continue; }
        if (!strcmp(a, "time") && i + 1 < argc) { t.vtime = (uint8_t)kstrtol(argv[++i], 0, 10); continue; }
        if ((!strcmp(a, "rows") || !strcmp(a, "cols") || !strcmp(a, "columns")) && i + 1 < argc) {
            struct tty_winsize ws = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
            if (a[0] == 'r') ws.rows = (uint16_t)kstrtol(argv[++i], 0, 10); else ws.cols = (uint16_t)kstrtol(argv[++i], 0, 10);
            vfs_ioctl(p_file(0), TTY_TIOCSWINSZ, &ws);
            continue;
        }
        p_dprintf(2, "stty: invalid argument '%s'\n", argv[i]);
        return 1;
    }
    return p_tcsetattr(0, &t) ? 1 : 0;
}
/* edit / open / textview: the apps run on task 0, so hand the request over.  They go
 * through ui_app_launch, so the Editor is the ring-3 one when it is installed;
 * textview is the Editor read-only (the Text Viewer was merged into it). */
struct launch { int editor, view; char path[VFS_PATH_MAX]; };
static void launch_cb(void *a)
{
    struct launch *l = a;
    if (l->editor) ui_app_launch("editor", l->path[0] ? l->path : 0);
    else if (l->view) ui_app_launch("textview", l->path);
    else apps_open_path(l->path);
    kmfree(l);
}

static int edit_main(int argc, char **argv)
{
    struct launch *l = kzalloc(sizeof *l);
    if (!l) return 1;
    l->editor = !strcmp(argv[0], "edit");
    l->view = !strcmp(argv[0], "textview");
    if (argc > 1) p_abspath(argv[1], l->path, sizeof l->path);
    else if (!l->editor) { p_dprintf(2, "%s: missing operand\n", argv[0]); kmfree(l); return 1; }
    ktimer_start(0, launch_cb, l);
    return 0;
}

static const struct proc_prog sys_progs[] = {
    { "ps", ps_main, "report processes", "Usage: ps [-e] [-f] | ps aux\n" },
    { "sleep", sleep_main, "delay for a time", "Usage: sleep NUMBER[smhd]...\n" },
    { "date", date_main, "print or set the date and time", "Usage: date [-u] [-d @SECONDS] [-s DATE] [+FORMAT]\n" },
    { "uptime", uptime_main, "how long the system has been running", 0 },
    { "uname", uname_main, "print system information", "Usage: uname [-asnrvmo]\n" },
    { "hostname", hostname_main, "show or set the host name", 0 },
    { "whoami", whoami_main, "print the user name", 0 },
    { "id", id_main, "print user and group ids", 0 },
    { "env", env_main, "run a program in a modified environment", "Usage: env [-i] [-u NAME] [NAME=VALUE]... [COMMAND [ARG]...]\n" },
    { "printenv", printenv_main, "print the environment", 0 },
    { "clear", clear_main, "clear the terminal screen", 0 },
    { "reset", clear_main, "reset the terminal", 0 },
    { "dmesg", dmesg_main, "print the kernel log", "Usage: dmesg [-C] [-n LEVEL] [-l LEVELS]\n" },
    { "free", free_main, "display memory usage", "Usage: free [-h]\n" },
    { "which", which_main, "locate a command", "Usage: which [-a] NAME...\n" },
    { "man", man_main, "show a command's manual", "Usage: man NAME | man -k WORD\n" },
    { "stty", stty_main, "change and print terminal settings", "Usage: stty [-a] [size] [sane] [raw] [[-]echo] [[-]icanon] [[-]isig] [rows N] [cols N]\n" },
    { "edit", edit_main, "open a file in the Editor", "Usage: edit [FILE]\n" },
    { "open", edit_main, "open a file with its application", "Usage: open FILE\n" },
    { "textview", edit_main, "show a file read-only in the Editor", "Usage: textview FILE\n" },
};
void cmd_sys_register(void)
{
    for (unsigned i = 0; i < sizeof sys_progs / sizeof sys_progs[0]; i++) proc_register(&sys_progs[i]);
}
