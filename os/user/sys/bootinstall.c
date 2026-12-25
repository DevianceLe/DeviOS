/* bootinstall.c -- bootinstall, for `devios-rebuild --install`: the updater's device writes the start area
 * (/dev/dvupdate, DVU_BOOT_WRITE: kernel/devupd.h). */
#include "sys.h"
#include "devupd.h"

int bootinstall_main(int argc, char **argv)
{
    static const size_t cap[3] = { 4096, 8192, 15u << 20 };     /* MBR, stage 2, layout 2's kernel limit */
    void *f[3];
    uint64_t len[3];
    char why[200] = "";
    if (argc != 4) {
        p_dprintf(2, "Usage: bootinstall MBR STAGE2 KERNEL\n");
        return 2;
    }
    for (int i = 0; i < 3; i++) {
        size_t n = 0;
        int rc = vfs_read_all(argv[i + 1], &f[i], &n, cap[i]);
        if (rc) { cmd_err("bootinstall", argv[i + 1], rc); return 1; }
        len[i] = n;
    }
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);          /* O_RDWR */
    if (fd < 0) return sys_missing(argc, argv, DVUPD_PATH, fd);
    struct dvupd_hdr h = { DVU_BOOT_WRITE, (uint32_t)(sizeof len + len[0] + len[1] + len[2]) };
    struct dvupd_rep r = { -EIO, 0 };
    int ok = p_write(fd, &h, sizeof h) == (ssize_t)sizeof h && p_write(fd, len, sizeof len) == (ssize_t)sizeof len;
    for (int i = 0; i < 3 && ok; i++) ok = p_write(fd, f[i], len[i]) == (ssize_t)len[i];
    if (!ok || p_read(fd, &r, sizeof r) != (ssize_t)sizeof r) r.rc = -EIO;
    else if (r.len) {
        ssize_t n = p_read(fd, why, sizeof why - 1);
        why[n > 0 ? n : 0] = 0;
    }
    if (r.rc) p_dprintf(2, "bootinstall: %s\n", why[0] ? why : kstrerror(r.rc));
    return r.rc ? 1 : 0;
}
