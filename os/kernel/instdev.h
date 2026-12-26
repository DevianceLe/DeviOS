/* instdev.h -- /dev/install, the kernel half of the installer.
 *
 * The installer itself is the ring-3 program /usr/bin/dv-install (package
 * pkg-install, user/install/).  The kernel starts it at boot when the boot
 * medium carries /etc/devios/autoinstall (installer mode, install.c), with
 * its stdout and stderr on /dev/install: every line it writes there goes to
 * the kernel log as it is ("install: done build <id>", the markers the release tool reads).  The ioctls below are what it cannot do
 * with files alone. Only the installer process the kernel started may use them, and only in
 * installer mode; each returns 0 or -errno.
 *
 *   INSTIO_TARGET   out struct inst_target: the one fixed AHCI disk that is
 *                   not the boot medium (-ENODEV none, -EEXIST several)
 *   INSTIO_ALLOW    open the target's write gate ("install")
 *   INSTIO_MOUNT    in struct inst_mount: mount src (or, with src "" and
 *                   fstype "media", the boot medium) on dst, which must start
 *                   with /mnt/install-
 *   INSTIO_UMOUNT   in char[64]: unmount that /mnt/install-* path
 *   INSTIO_RESCAN   read the target's partition table again (/dev/sdX1 ...)
 *   INSTIO_MKFS     (gone: -ENOSYS) dv-install formats the partition itself
 *                   with pwrite on /dev/sdXN (kernel/mkfs_xfs.c built for ring 3)
 *   INSTIO_CACHE    arg 1: the write-back cache on the target, 2: the read
 *                   cache (the read-back check), 0: everything out, off
 *   INSTIO_FLUSH    arg 1: vfs_sync first; then the target's disk cache
 *   INSTIO_SWAPFILE in char[64]: an 8 GiB swap file there (swap.c; under
 *                   /mnt/install-target only)
 *   INSTIO_BOOT     in/out struct inst_boot: the boot code to the target
 *                   (MBR boot code, stage 2 at LBA 1-16, the kernel from LBA
 *                   17, each read back; bootslot slot A), why on failure
 *   INSTIO_STATUS   in struct inst_status: the install screen (the boot
 *                   intro's status view: heading, line, bar, detail lines)
 *   INSTIO_LIVE     in/out struct inst_live: 0 when the target holds the
 *                   running core (the medium still mounted on
 *                   /mnt/install-src), so INSTIO_GO can enter it with no
 *                   restart; 1 and why when a restart is needed
 *   INSTIO_GO       enter the drive: the desktop task mounts the partition,
 *                   switches the root to it and starts the desktop
 *                   ("install: entered the drive with no restart")
 *   INSTIO_DRIVE    in/out struct inst_drive: the i-th fixed SATA or NVMe drive that is not
 *                   the boot medium (for the choice on the screen)
 *   INSTIO_CHOOSE   in struct inst_choose: the target is the one drive with this
 *                   model and serial number, chosen by the owner; from now on it is
 *                   held by install.ko, which lets writes through only inside the
 *                   ranges (none given: the whole drive).  Before INSTIO_TARGET,
 *                   which then names this drive; again only for the same one
 *   INSTIO_KEY      the next key that was pressed: input_key.mods << 16 | code, 0 for none yet
 *                   (in installer mode no key gets to /dev/input: kdisp.c)
 *   INSTIO_HAND     `dv-install --hand` in a DeviOS that runs from memory (install.ko loaded by hand): the caller becomes the
 *                   installer; no screen, no restart.  -EBUSY: a system that was started from a drive, or a second one
 *   INSTIO_EXTRA    in struct inst_extra: nvme.ko's bytes for the next INSTIO_BOOT, which an NVMe drive needs (kernel/bootextra.h)
 *   INSTIO_RESTART  arg: ms to wait for the log to reach the PC; then the
 *                   restart (the shutdown sound, as every restart) */
#ifndef INSTDEV_H
#define INSTDEV_H
#include <stdint.h>

#define INSTIO_TARGET   0x44564901u
#define INSTIO_ALLOW    0x44564902u
#define INSTIO_MOUNT    0x44564903u
#define INSTIO_UMOUNT   0x44564904u
#define INSTIO_RESCAN   0x44564905u
#define INSTIO_MKFS     0x44564906u
#define INSTIO_CACHE    0x44564907u
#define INSTIO_FLUSH    0x44564908u
#define INSTIO_SWAPFILE 0x44564909u
#define INSTIO_BOOT     0x4456490Au
#define INSTIO_STATUS   0x4456490Bu
#define INSTIO_LIVE     0x4456490Cu
#define INSTIO_GO       0x4456490Du
#define INSTIO_RESTART  0x4456490Eu
#define INSTIO_DRIVE    0x4456490Fu
#define INSTIO_CHOOSE   0x44564910u
#define INSTIO_KEY      0x44564911u
#define INSTIO_HAND     0x44564912u
#define INSTIO_EXTRA    0x44564913u

#define INST_SRC "/mnt/install-src"
#define INST_DST "/mnt/install-target"

struct inst_target { char name[16]; char model[48]; uint64_t sectors; };
struct inst_mount  { char src[64]; char dst[64]; char fstype[16]; uint32_t ro; };
struct inst_mkfs   { char part[16]; char label[16]; };
struct inst_boot   { uint64_t mbr, lm, st2, ls, ker, lk; char why[160]; };
#define INST_DET 14
struct inst_status { int32_t permille; uint32_t ndet; char head[96]; char line[160]; char det[INST_DET][120]; };
struct inst_live   { char part[16]; char why[160]; };
/* bytes: in one of the drive's own sectors */
struct inst_extra  { uint64_t p, n; };
struct inst_drive  { uint32_t i, bytes; uint64_t sectors; char name[16], model[48], serial[24]; };
#define INST_RANGES 8
/* the first range is DeviOS's boot partition: INSTIO_BOOT writes there (kernel/bootarea.h) */
struct inst_choose { char model[48], serial[24]; uint32_t nranges, pad; struct { uint64_t lba, n; } range[INST_RANGES]; };

#endif
