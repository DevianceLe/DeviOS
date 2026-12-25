/* disks.c -- lsblk, blkid, blkfault (/proc/disks: kernel/blk.c). */
#include "sys.h"

#define DISKS "/proc/disks"
enum { NAME, TYPE, MAJOR, MINOR, REMOVABLE, SECTORS, READONLY, MOUNT, FIELDS };       /* a device's line */

static const char *dev_name(const char *s) { return strncmp(s, "/dev/", 5) ? s : s + 5; }

/* lsblk's SIZE the way util-linux writes it: powers of 1024, one decimal
 * rounded to the nearest tenth and left out when it is 0 ("465.8G", "40G") */
static void human(uint64_t bytes, char *b, size_t cap)
{
    static const char u[] = "BKMGTPE";
    int i = 0;
    while (i < 6 && bytes >> (10 * (i + 1))) i++;
    uint64_t whole = bytes >> (10 * i), frac = i ? bytes & ((1ull << (10 * i)) - 1) : 0;
    if (frac) {
        frac = frac >= ~0ull / 1000 ? ((frac >> 10) * 1000) >> (10 * i - 10) : (frac * 1000) >> (10 * i);
        frac = (frac + 50) / 100;
        if (frac == 10) { whole++; frac = 0; }
    }
    if (frac) ksnprintf(b, cap, "%llu.%llu%c", (unsigned long long)whole, (unsigned long long)frac, u[i]);
    else ksnprintf(b, cap, "%llu%c", (unsigned long long)whole, u[i]);
}

int lsblk_main(int argc, char **argv)
{
    int e;
    char *t = sys_text(DISKS, &e), *f[FIELDS], *l, sz[16];
    if (!t) return sys_missing(argc, argv, DISKS, e);
    p_printf("NAME    MAJ:MIN RM   SIZE RO TYPE MOUNTPOINTS\n");
    for (char *p = t; (l = sys_line(&p)); ) {
        if (sys_split(l, ' ', f, FIELDS) < READONLY) continue;
        int part = f[TYPE][0] == 'p';
        human(kstrtoull(f[SECTORS], 0, 10) * 512, sz, sizeof sz);
        p_printf("%s%-*s %3s:%-3s %2s %6s %2s %-4s %s\n", part ? "`-" : "", part ? 5 : 7, f[NAME], f[MAJOR], f[MINOR],
                 f[REMOVABLE], sz, f[READONLY], f[TYPE], f[MOUNT]);
    }
    return 0;
}

int blkid_main(int argc, char **argv)
{
    int e, found = 0;
    char *t = sys_text(DISKS, &e), *f[FIELDS], *l, cmd[64];
    if (!t) return sys_missing(argc, argv, DISKS, e);
    for (char *p = t; (l = sys_line(&p)); ) {
        char *info = 0;
        if (sys_split(l, ' ', f, FIELDS) < READONLY || (argc > 1 && strcmp(dev_name(argv[1]), f[NAME]))) continue;
        ksnprintf(cmd, sizeof cmd, "probe %s", f[NAME]);
        if (sys_command(DISKS, cmd, &info) == 0) {
            p_printf("/dev/%s: %s", f[NAME], info);
            found++;
        }
        kmfree(info);
    }
    return found ? 0 : 2;
}

int blkfault_main(int argc, char **argv)
{
    static const char *const mode[] = { "none", "reset", "lose", "reset (after a loss)" };
    int e, disk = 0, off = argc >= 3 && !strcmp(argv[2], "off");
    long n = argc >= 4 ? kstrtol(argv[3], 0, 10) : 0, min = argc >= 5 ? kstrtol(argv[4], 0, 10) : 1;
    char *t = sys_text(DISKS, &e), *f[FIELDS], *l, cmd[96];
    if (!t) return sys_missing(argc, argv, DISKS, e);
    for (char *p = t; (l = sys_line(&p)); ) {
        int k = sys_split(l, ' ', f, FIELDS);
        if (k >= READONLY) disk |= argc >= 3 && !strcmp(dev_name(argv[1]), f[NAME]);
        else if (argc == 2 && !strcmp(argv[1], "status") && !strcmp(f[0], "trouble")) {
            p_printf("disk trouble since this start: %s; test fault: %s\n", f[1], mode[kstrtoul(f[2], 0, 10) & 3]);
            return 0;
        }
    }
    if (!disk || (!off && (argc < 4 || argc > 5 || n < 1 || min < 1 || (strcmp(argv[2], "reset") && strcmp(argv[2], "lose"))))) {
        p_dprintf(2, "Usage: blkfault status | DISK reset N [MIN] | DISK lose N [MIN] | DISK off\n");
        return 2;
    }
    ksnprintf(cmd, sizeof cmd, "fault %s %s %ld %ld", argv[1], argv[2], n, min);
    e = sys_command(DISKS, cmd, 0);
    if (e == -EPERM) p_dprintf(2, "blkfault: only on a QEMU disk with blk.faults=1 on the fw_cfg command line\n");
    else if (e) cmd_err(argv[0], argv[1], e);
    return e ? 1 : 0;
}
