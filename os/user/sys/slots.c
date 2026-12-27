/* slots.c -- bootslot and coreswap, the two kernel slots of an installed drive and the
 * swap to a new core without the BIOS.  The add-on update.ko (kernel/updmod.h) has the facts in /proc/bootslot and
 * /proc/coreswap; a new core goes to the drive through /dev/dvupdate, as an update's does (kernel/devupd.h). */
#include "sys.h"
#include "bootslot.h"
#include "handover.h"
#include "devupd.h"

#define P_SLOT "/proc/bootslot"
#define P_SWAP "/proc/coreswap"

static void cut(char *s) { char *e = s ? strchr(s, '\n') : 0; if (e) *e = 0; }

static int slot_status(int argc, char **argv)
{
    static const char *const how[][2] = { { "try", "a try, not confirmed yet" }, { "plain", "no slots block: LBA 17, as before" } };
    int e;
    char *t = sys_text(P_SLOT, &e), *f[6], *l;
    if (!t) return sys_missing(argc, argv, P_SLOT, e);
    for (char *p = t; (l = sys_line(&p)); ) {
        if (!strncmp(l, "why ", 4)) { p_printf("kernel slots: not available: %s\n", l + 4); return 1; }
        sys_split(l, ' ', f, 5);
        if (!strcmp(f[0], "this")) {
            const char *h = "the confirmed slot";
            for (int i = 0; i < 2; i++) if (!strcmp(f[2], how[i][0])) h = how[i][1];
            if (f[1][0] == '-') p_printf("this start: not through the kernel slots\n");
            else p_printf("this start: slot %s (%s)\n", f[1], h);
        } else if (!strcmp(f[0], "block")) {
            char *g[2];
            sys_split(f[4], ' ', g, 2);
            p_printf("slots block: %s; active %s, try %s, state %s, generation %s\n", f[1][0] == 'v' ? "valid" : "none yet", f[2],
                     f[3][0] == '-' ? "none" : f[3], g[0], g[1]);
        } else if (!strcmp(f[0], "slot")) p_printf("  slot %s: LBA %s, %s sectors, build %s\n", f[1], f[2], f[3], f[4]);
        else if (!strcmp(f[0], "area")) p_printf("  in the boot partition %s, counted from its start\n", f[1]);
        else if (!strcmp(f[0], "extra")) p_printf("  each with its driver %s.ko beside it\n", f[1]);
    }
    return 0;
}

static int all(int fd, const void *p, size_t n)
{
    const char *s = p;
    while (n) {
        long w = dv_write(fd, s, n);
        if (w <= 0) return w < 0 ? (int)w : -EIO;
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

/* DVU_SLOT_WRITE: u64 the image's length, the build id, the image -> rc, why */
static int slot_write(const char *file, const char *id)
{
    char path[256], why[200] = "";
    void *d = 0;
    size_t n = 0;
    int rc = p_abspath(file, path, sizeof path);
    if (rc >= 0) rc = vfs_read_all(path, &d, &n, BOOTSLOT_MAX_SECTORS * 512u);
    if (rc < 0) { p_dprintf(2, "bootslot: %s: %s\n", file, kstrerror(rc)); return 1; }
    int fd = dv_open(DVUPD_PATH, 02 | DV_O_CLOEXEC, 0);          /* O_RDWR */
    if (fd < 0) { p_dprintf(2, "bootslot: %s: %s\n", DVUPD_PATH, kstrerror(fd)); return 1; }
    uint64_t len = n;
    struct dvupd_hdr h = { DVU_SLOT_WRITE, (uint32_t)(sizeof len + strlen(id) + 1 + n) };
    struct dvupd_rep r = { -EIO, 0 };
    rc = all(fd, &h, sizeof h);
    if (!rc) rc = all(fd, &len, sizeof len);
    if (!rc) rc = all(fd, id, strlen(id) + 1);
    if (!rc) rc = all(fd, d, n);
    if (!rc && dv_read(fd, &r, sizeof r) != (long)sizeof r) rc = -EIO;
    if (!rc && r.len) {
        long k = dv_read(fd, why, sizeof why - 1);
        why[k > 0 ? k : 0] = 0;
    }
    if (rc || r.rc < 0) { p_dprintf(2, "bootslot: %s\n", why[0] ? why : kstrerror(rc ? rc : r.rc)); return 1; }
    p_printf("bootslot: written and armed: the next start tries it once\n");
    return 0;
}

int bootslot_main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    char *a = 0;
    if (!strcmp(cmd, "status") && argc <= 2) return slot_status(argc, argv);
    if (!strcmp(cmd, "confirm") && argc == 2) {
        int rc = sys_command(P_SLOT, "confirm", &a);
        if (!a) return sys_missing(argc, argv, P_SLOT, rc);
        cut(a);
        if (rc < 0) { p_dprintf(2, "bootslot: not confirmed: %s\n", a[0] ? a : kstrerror(rc)); return 1; }
        p_printf(a[0] == '1' ? "bootslot: slot %s confirmed\n" : "bootslot: slot %s is already the confirmed slot\n", a[0] ? a + 2 : "?");
        return 0;
    }
    if (!strcmp(cmd, "write") && (argc == 3 || (argc == 5 && !strcmp(argv[3], "--id")))) return slot_write(argv[2], argc == 5 ? argv[4] : "");
    p_dprintf(2, "Usage: bootslot [status] | confirm | write FILE [--id ID]\n");
    return 2;
}

/* ------------------------------------------------------------ restart-to (image-root, kernel/bootonce.h) */
static int once_status(void)
{
    int e;
    char *t = sys_text(P_SLOT, &e), *l;
    if (!t) { p_dprintf(2, "restart-to: %s: %s\n", P_SLOT, kstrerror(e)); return 1; }
    for (char *p = t; (l = sys_line(&p)); ) {
        if (strncmp(l, "once ", 5)) continue;
        l += 5;
        if (!strncmp(l, "asked", 5)) p_printf("asked: the next start of devios.efi goes to Windows Boot Manager, once\n");
        else if (!strncmp(l, "went", 4)) p_printf("went: the last request started Windows Boot Manager\n");
        else if (!strncmp(l, "not", 3)) p_printf("not: the last request was not taken: %s\n", l[3] ? l + 4 : "?");
        else p_printf("none: no request\n");
        return 0;
    }
    p_printf("none: no request (this update.ko does not know them)\n");
    return 0;
}

int restart_to_main(int argc, char **argv)
{
    char *a = 0;
    int again = !(argc == 3 && !strcmp(argv[2], "--no-restart"));
    if (argc == 2 && !strcmp(argv[1], "status")) return once_status();
    if ((argc == 2 && !strcmp(argv[1], "cancel")) || ((argc == 2 || !again) && !strcmp(argv[1], "windows"))) {
        int rc = sys_command(P_SLOT, argv[1][0] == 'c' ? "once cancel" : "once windows", &a);
        if (!a) return sys_missing(argc, argv, P_SLOT, rc);
        cut(a);
        if (rc < 0) { p_dprintf(2, "restart-to: %s\n", a[0] ? a : kstrerror(rc)); return 1; }
        if (argv[1][0] == 'c') { p_printf("restart-to: the request is taken back\n"); return 0; }
        p_printf("restart-to: the next start goes to Windows Boot Manager, once\n");
        if (!again) return 0;
        long r = dv_syscall(169, (long)0xfee1deadu, 672274793L, 0x01234567L, 0, 0, 0);       /* reboot(2): the kernel's safe restart */
        if (r) { p_dprintf(2, "restart-to: the restart was refused (%s); the request stays\n", kstrerror((int)r)); return 1; }
        return 0;
    }
    p_dprintf(2, "Usage: restart-to windows [--no-restart] | status | cancel\n");
    return 2;
}

/* ------------------------------------------------------------ coreswap */
static int show_dvci(const char *file)
{
    void *d = 0;
    size_t n = 0;
    struct dvci c;
    if (vfs_read_all(file, &d, &n, BOOTSLOT_MAX_SECTORS * 512u + 4096) < 0) { p_printf("coreswap: cannot read %s\n", file); return 1; }
    const uint8_t *p = d;                                        /* as coreswap_dvci (kernel/addons/update/coreswap.c) */
    uint32_t off = n < 16 || memcmp(p + 4, "DVKL", 4) ? 0 : get_le32(p + 12);
    if (off && off <= n && n - off >= sizeof c) memcpy(&c, p + off, sizeof c);
    else memset(&c, 0, sizeof c);
    if (c.magic != DVCI_MAGIC || c.version < 1 || c.ncaps > 64) {
        p_printf("%s: no core info block (an older core: a swap to it is refused)\n", file);
        return 1;
    }
    p_printf("%s: DVCI v%u kabi %.16s features%s%s%s, handover v%u, %u section types\n", file, c.version, c.kabi,
             c.features & DVCI_F_LIVEPATCH ? " livepatch" : "", c.features & DVCI_F_SWAP4 ? " swap4" : "",
             c.features & DVCI_F_SWAP3 ? " swap3" : "", c.ho_version, c.ncaps);
    return 0;
}

int coreswap_main(int argc, char **argv)
{
    char line[400], *a = 0, *t, *f[4], *l;
    const char *id = "";
    unsigned feat = 0;
    int e;
    if (argc >= 2 && !strcmp(argv[1], "swap")) {
        ksnprintf(line, sizeof line, "swap %s %s", argc >= 3 ? argv[2] : "/boot/kernel.bin", argc >= 4 ? argv[3] : "new");
        int rc = sys_command(P_SWAP, line, &a);
        if (!a) return sys_missing(argc, argv, P_SWAP, rc);
        cut(a);
        p_printf("coreswap: not swapped: %s\n", a[0] ? a : kstrerror(rc));
        return rc < 0 ? 1 : 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "dvci")) return show_dvci(argv[2]);
    if (!(t = sys_text(P_SWAP, &e))) return sys_missing(argc, argv, P_SWAP, e);
    for (char *p = t; (l = sys_line(&p)); ) {
        if (!strncmp(l, "bios", 4)) {
            const char *bad = l[4] ? l + 5 : "";
            p_printf("This core started from the BIOS%s%s.\n", bad[0] ? "; a handover record was refused: " : "", bad);
            continue;
        }
        sys_split(l, ' ', f, 4);
        if (!strcmp(f[0], "core")) { id = f[1]; feat = (unsigned)kstrtoul(f[2], 0, 10); }
        if (!strcmp(f[0], "swap")) p_printf("This core came from a core swap: %s -> %s (layer %s), record %s KiB.\n", f[1], id, f[2], f[3]);
    }
    p_printf("Core %s, DVCI features%s%s, layer 3 %s.\n", id, feat & DVCI_F_LIVEPATCH ? " livepatch" : "",
             feat & DVCI_F_SWAP4 ? " swap4" : "", feat & DVCI_F_SWAP3 ? "yes" : "not yet (every swap is layer 4)");
    return 0;
}
