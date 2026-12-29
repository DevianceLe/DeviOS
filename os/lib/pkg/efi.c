/* efi.c -- the release's devios.efi onto the EFI partition this start came from, in dv-software only.
 *
 * The package boot-efi puts /boot/devios.efi on the root like any data file.  After every run of the package manager (pkg_apply) and
 * once when the update daemon starts, pkg_efi_after asks nvme.ko to put it on the EFI partition (nvmeinfo efi install) when it is not
 * the one last put there: /var/lib/dvpkg/efi.ok holds that one's SHA-256.
 * nvme.ko does all of the writing and says no to everything else (kernel/addons/disk/nvme_esp.c); this file writes nothing but efi.ok.
 * The answer: 0 there now (or already), 3 this computer starts no devios.efi from an EFI partition on the NVMe drive DeviOS starts from
 * (MAIN: it lies on Windows' drive, which nvme.ko only names): both are written down;
 * 1 refused (nvme.ko's log line says why), 2 an nvme.ko from before (no "efi" yet: the next start has the new one): asked again at the
 * next run or start.  `nvmeinfo efi install` by hand does the same at any time; `nvmeinfo efi back` puts devios.efi.old back. */
#include "update_int.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "ptext.h"
#include "tls.h"

#define EFI_PROG "/boot/devios.efi"
#define EFI_OK   "/var/lib/dvpkg/efi.ok"

/* nvmeinfo efi install, through /proc/cmd/nvmeinfo (kernel/modcmd.h): its status, -1 when nvme.ko is not running */
static int efi_ask(void)
{
    static const char line[] = "nvmeinfo" "\x1f" "efi" "\x1f" "install";
    char a[32];
    int err = 0;
    vfs_file *f = vfs_open(MODCMD_DIR "nvmeinfo", O_RDWR, 0, &err);
    if (!f) return -1;
    ssize_t w = vfs_write(f, line, sizeof line - 1), n = 0, k;
    while (w >= 0 && n < (ssize_t)sizeof a - 1 && (k = vfs_read(f, a + n, sizeof a - 1 - (size_t)n)) > 0) n += k;
    vfs_close(f);
    if (w < 0 || n <= 0) return -2;
    a[n] = 0;
    return (int)kstrtol(a, 0, 10);
}

void pkg_efi_after(void)
{
    static char said[65];
    char ok[80] = "", hex[65];
    void *d = 0, *o = 0;
    size_t n = 0, on = 0;
    uint8_t h[32];
    if (vfs_read_all(EFI_PROG, &d, &n, 4u << 20) || !d) { kmfree(d); return; }      /* no package boot-efi here */
    sha256(d, n, h);
    kmfree(d);
    upd_hex32(h, hex);
    if (!vfs_read_all(EFI_OK, &o, &on, sizeof ok - 1) && o) { memcpy(ok, o, on); ok[on] = 0; }
    kmfree(o);
    if (!strncmp(ok, hex, 64)) return;                          /* the one last put there */
    int r = efi_ask();
    if (r == 0 || r == 3 || r == -1) {
        ksnprintf(ok, sizeof ok, "%s\n", hex);
        if (!vfs_write_all(EFI_OK ".new", ok, strlen(ok))) vfs_rename(EFI_OK ".new", EFI_OK);
        if (r != 0 && strcmp(said, hex)) klog(KLOG_NOTICE, "update: devios.efi of this release stays in /boot: this computer does not start it from an "
                                              "EFI partition on the NVMe drive DeviOS starts from");
    } else if (strcmp(said, hex))
        klog(KLOG_WARN, "update: devios.efi of this release is not on the EFI partition yet (%s); the next run or start asks again",
             r == 2 ? "the nvme.ko that runs does not know it yet: the next start brings the new one" : "nvme's line above says why");
    strlcpy(said, hex, sizeof said);
}
