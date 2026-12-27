/* netmount.c -- netmount: the mounts of /etc/devios/netmounts, other computers' shares and this computer's other volumes (docs/netmount.md).
 *
 *   //HOST/SHARE        /mnt/share   smb   guest,ro   a share over SMB2/3 (smbfs.ko, /proc/smbfs): always read only, as guest.  It is there
 *                                                     at once; the server is asked at the first use and again after it went away (nofail)
 *   UUID=1234ABCD5678EF90 /mnt/e     auto  ro         a volume of this computer by its UUID (NTFS's serial number, ext4's and XFS's UUID,
 *                                                     FAT's serial), mounted through the VFS like any other: auto = the type found on it,
 *                                                     or name the add-on's type; rw only where that add-on and the drive's write gate allow it
 * HOST is an IPv4 address or a name from /etc/hosts.  Lines with # are comments.
 *
 *   netmount [list]            each line with its state
 *   netmount mount -a | TARGET what is not mounted yet (the boot job runs `netmount watch`: the same every 30 seconds, quietly,
 *                              so a volume whose add-on comes later is mounted then)
 *   netmount umount TARGET
 * Nothing it says goes to the log but counts: hosts, shares and folders stay on the screen. */
#include "sys.h"
#include "debug.h"

#define CONF    "/etc/devios/netmounts"
#define SMBCTL  "/proc/smbfs"
#define DEVCTL  "/proc/devctl"
#define MAXL    32
enum { F_SRC, F_TARGET, F_TYPE, F_OPTS, NF };

struct line { char src[160], target[128], type[16]; int rw, smb; };
static struct line L[MAXL];
static int nl;

static int conf_read(void)
{
    int e;
    char *t = sys_text(CONF, &e), *f[NF], *l;
    nl = 0;
    if (!t) return e;
    for (char *p = t; (l = sys_line(&p)) && nl < MAXL; ) {
        while (*l == ' ' || *l == '\t') l++;
        if (!*l || *l == '#') continue;
        for (char *c = l; *c; c++) if (*c == '\t') *c = ' ';
        char *s = l;
        int k = 0;
        while (k < NF && *s) {                                      /* fields between any number of spaces */
            f[k++] = s;
            while (*s && *s != ' ') s++;
            while (*s == ' ') *s++ = 0;
        }
        if (k < 2 || f[F_TARGET][0] != '/') continue;
        struct line *x = &L[nl];
        memset(x, 0, sizeof *x);
        strlcpy(x->src, f[F_SRC], sizeof x->src);
        strlcpy(x->target, f[F_TARGET], sizeof x->target);
        strlcpy(x->type, k > 2 ? f[F_TYPE] : "auto", sizeof x->type);
        x->smb = !strncmp(x->src, "//", 2) || !strcmp(x->type, "smb") || !strcmp(x->type, "cifs");
        x->rw = !x->smb && k > 3 && (strstr(f[F_OPTS], "rw") == f[F_OPTS] || strstr(f[F_OPTS], ",rw"));
        nl++;
    }
    kmfree(t);
    return 0;
}
/* is something mounted at target: /proc/mounts, "source target type flags" */
static int mounted(const char *target)
{
    int e, yes = 0;
    char *t = sys_text("/proc/mounts", &e), *f[4], *l;
    for (char *p = t; t && (l = sys_line(&p)); ) if (sys_split(l, ' ', f, 4) >= 2 && !strcmp(f[1], target)) yes = 1;
    kmfree(t);
    return yes;
}

/* ------------------------------------------------------------ a host's address */
static int ip_ok(const char *s)
{
    int parts = 0;
    while (*s) {
        char *e;
        long v = kstrtol(s, &e, 10);
        if (e == s || v < 0 || v > 255 || (*e && *e != '.')) return 0;
        parts++;
        s = *e ? e + 1 : e;
    }
    return parts == 4;
}
static int resolve(const char *host, char *ip, size_t cap)
{
    int e;
    if (ip_ok(host)) { strlcpy(ip, host, cap); return 0; }
    char *t = sys_text("/etc/hosts", &e), *l;
    for (char *p = t; t && (l = sys_line(&p)); ) {
        char *f[8];
        for (char *c = l; *c; c++) if (*c == '\t') *c = ' ';
        int k = 0;
        for (char *s = l; *s && k < 8; ) {
            while (*s == ' ') *s++ = 0;
            if (!*s || *s == '#') break;
            f[k++] = s;
            while (*s && *s != ' ') s++;
        }
        for (int i = 1; i < k; i++)
            if (!strcasecmp(f[i], host) && ip_ok(f[0])) { strlcpy(ip, f[0], cap); kmfree(t); return 0; }
    }
    kmfree(t);
    return -ENOENT;
}

/* ------------------------------------------------------------ a volume by its UUID (vol_probe: storage.c) */
static int same_uuid(const char *a, const char *b)                 /* case and dashes do not count */
{
    for (;;) {
        while (*a == '-') a++;
        while (*b == '-') b++;
        if (k_toupper((unsigned char)*a) != k_toupper((unsigned char)*b)) return 0;
        if (!*a) return 1;
        a++; b++;
    }
}
static int find_uuid(const char *want, char *dev, size_t cap, char *type)
{
    int e, found = -ENOENT;
    char *t = sys_text("/proc/disks", &e), *f[3], *l, path[48], ty[16], id[48];
    for (char *p = t; t && (l = sys_line(&p)) && found; ) {
        if (sys_split(l, ' ', f, 3) < 2 || (f[1][0] != 'd' && f[1][0] != 'p')) continue;        /* "NAME disk|part ..." */
        ksnprintf(path, sizeof path, "/dev/%s", f[0]);
        if (!vol_probe(path, ty, id, 0) && same_uuid(id, want)) { strlcpy(dev, path, cap); strlcpy(type, ty, 16); found = 0; }
    }
    kmfree(t);
    return found;
}

/* ------------------------------------------------------------ mount, umount */
static int mount_one(const struct line *x, int quiet)
{
    char cmd[400], ip[48], dev[48], type[16];
    vfs_mkdir_p(x->target, 0755);
    if (x->smb) {
        const char *h = x->src + 2, *s = strchr(h, '/');
        char host[96];
        if (!s || (size_t)(s - h) >= sizeof host || !s[1] || strchr(s + 1, '/')) { if (!quiet) p_dprintf(2, "netmount: %s: not //HOST/SHARE\n", x->src); return -EINVAL; }
        memcpy(host, h, (size_t)(s - h));
        host[s - h] = 0;
        if (resolve(host, ip, sizeof ip)) { if (!quiet) p_dprintf(2, "netmount: %s: no address for %s (an IPv4 address, or a line in /etc/hosts)\n", x->src, host); return -ENOENT; }
        struct vfs_stat st;
        if (vfs_stat(SMBCTL, &st)) sys_command(DEVCTL, "modload smbfs", 0);
        ksnprintf(cmd, sizeof cmd, "mount %s %s %s", ip, s + 1, x->target);
        int r = sys_command(SMBCTL, cmd, 0);
        if (r && !quiet) cmd_err("netmount", x->target, r);
        return r;
    }
    if (strncmp(x->src, "UUID=", 5)) { if (!quiet) p_dprintf(2, "netmount: %s: a volume is named UUID=...\n", x->src); return -EINVAL; }
    int r = find_uuid(x->src + 5, dev, sizeof dev, type);
    if (r) { if (!quiet) p_dprintf(2, "netmount: %s: no volume with this UUID (yet)\n", x->src); return r; }
    ksnprintf(cmd, sizeof cmd, "mount %s %s %s %s", dev, x->target, strcmp(x->type, "auto") ? x->type : type, x->rw ? "rw" : "ro");
    r = sys_command(DEVCTL, cmd, 0);
    if (r == -EROFS && x->rw) {                                     /* the drive's write gate said no: read only, then */
        ksnprintf(cmd, sizeof cmd, "mount %s %s %s ro", dev, x->target, strcmp(x->type, "auto") ? x->type : type);
        r = sys_command(DEVCTL, cmd, 0);
        if (!r && !quiet) p_printf("netmount: %s: read only (the drive may not be written)\n", x->target);
    }
    if (r && !quiet) cmd_err("netmount", x->target, r == -ENODEV ? -ENODEV : r);
    return r;
}
static int find_line(const char *target)
{
    for (int i = 0; i < nl; i++) if (!strcmp(L[i].target, target)) return i;
    return -1;
}

int netmount_main(int argc, char **argv)
{
    const char *verb = argc > 1 ? argv[1] : "list";
    int e = conf_read();
    if (e && !strcmp(verb, "watch")) return 0;                      /* the boot job, with nothing to mount */
    if (!strcmp(verb, "list")) {
        if (e) { p_printf("netmount: no %s (one mount per line: //HOST/SHARE /mnt/NAME smb guest,ro  or  UUID=... /mnt/NAME auto ro)\n", CONF); return 0; }
        int t;
        char *st = sys_text(SMBCTL, &t);
        for (int i = 0; i < nl; i++) {
            const char *s = mounted(L[i].target) ? "mounted" : "not mounted";
            if (L[i].smb && st && mounted(L[i].target)) {                /* "N TARGET up|idle|unreachable OPEN MB" */
                char *c = st, *l, *f[5];
                for (char *p = c; (l = sys_line(&p)); ) if (sys_split(l, ' ', f, 5) >= 3 && !strcmp(f[1], L[i].target)) s = !strcmp(f[2], "up") ? "mounted, connected" :
                    !strcmp(f[2], "idle") ? "mounted, not connected now" : "mounted, the server does not answer";
                kmfree(st);
                st = sys_text(SMBCTL, &t);
            }
            p_printf("%-28s %-16s %-5s %s: %s\n", L[i].src, L[i].target, L[i].smb ? "smb" : L[i].type, L[i].smb ? "ro" : L[i].rw ? "rw" : "ro", s);
        }
        kmfree(st);
        return 0;
    }
    if (!strcmp(verb, "mount") || !strcmp(verb, "watch")) {
        int watch = verb[0] == 'w', all = watch || (argc > 2 && !strcmp(argv[2], "-a")), done = 0, bad = 0, said = -1;
        if (!all && argc != 3) { p_dprintf(2, "usage: netmount mount -a | TARGET\n"); return 2; }
        if (!all) {
            int i = find_line(argv[2]);
            if (i < 0) { p_dprintf(2, "netmount: %s is not in %s\n", argv[2], CONF); return 2; }
            if (mounted(L[i].target)) { p_printf("netmount: %s is mounted already\n", L[i].target); return 0; }
            return mount_one(&L[i], 0) ? 1 : 0;
        }
        for (;;) {
            done = bad = 0;
            for (int i = 0; i < nl; i++) {
                if (mounted(L[i].target)) { done++; continue; }
                if (mount_one(&L[i], watch)) bad++; else done++;
            }
            if (!watch) return bad ? 1 : 0;
            if (done * 100 + bad != said) { klog(KLOG_INFO, "netmount: %d of %d mounted", done, done + bad); said = done * 100 + bad; }
            dv_sleep_ms(30000);
            conf_read();
        }
    }
    if (!strcmp(verb, "umount") && argc == 3) {
        int i = find_line(argv[2]);
        char cmd[200];
        ksnprintf(cmd, sizeof cmd, "umount %s", argv[2]);
        int r = sys_command(i >= 0 && L[i].smb ? SMBCTL : DEVCTL, cmd, 0);
        if (r) { cmd_err("netmount", argv[2], r); return 1; }
        return 0;
    }
    p_dprintf(2, "usage: netmount [list] | mount -a | mount TARGET | umount TARGET\n");
    return 2;
}
