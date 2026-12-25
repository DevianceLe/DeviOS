/* netonce.h -- "network boot once": the boot-control sector of an installed
 * drive.
 *
 * The test laptop's BIOS starts its hard drive first, and the PC can still ask
 * for one network (PXE) boot: the running OS writes a request into its boot
 * drive's boot-control sector and restarts; stage 2 (anim.asm -DDISKBOOT)
 * clears the request and hands that one boot to the network card's boot ROM
 * (its PnP Bootstrap Entry Vector) or to int 18h.  The boot after it is the
 * drive's again.
 *
 * THE SECTOR: LBA 65535 of the boot drive, the last sector of kernel layout
 * 2's 32 MiB boot area (LBA 0 the MBR, 1-16 stage 2, 17.. the kernel, at most
 * 30720 sectors, so it ends by LBA 30736; partition 1 from LBA 65536).
 * Nothing else writes it: the installer's partition() writes LBA 0-33 and
 * the last sector, write_boot() LBA 0-16 and 17 .. max(17 + kernel, 2048) - 1,
 * mkfs and XFS only partition 1 (and anim.asm refuses to assemble a load
 * limit that would let a kernel reach it).  It is used only when every partition entry
 * of the MBR starts at 65536 or later (older drives start partition 1 at
 * 2048), and only with a stage 2 that ends in "NETONCE1" + "KMAX".
 *
 * THE BOOT-CONTROL RECORD.
 * Bytes +0..+31 are network boot once's block; +32..+127 the core swap's
 * slots block ("DVSLOTS1", its own check); the rest zero.  Each feature
 * reads the sector and writes back only its own block.
 *   +0   "DVBOOTCT"
 *   +8   u32 version  = NETONCE_VERSION (the version byte; +9..+11 zero)
 *   +12  u32 request  = NETONCE_REQ_NET1 ("NET1"): start from the network once
 *   +16  u32 disk_sig = this drive's MBR disk signature (bytes 440-443), so a
 *                       block left over from another install never counts
 *   +20  u32 via      = NETONCE_VIA_*: how stage 2 hands the boot over
 *   +24  u32 set_at   = UNIX seconds when it was set (information only)
 *   +28  u32 check    : the 8 dwords at +0..+31 sum to 0 (mod 2^32)
 * Anything else in +0..+31 (all zeros above all) is "no request".  Stage 2
 * acts only on a request it has cleared first (zeros over +0..+31 written,
 * then read back), so a boot can never loop through the network.
 *
 * Log markers (the PC's tools read them): "netonce: network boot once set on
 * /dev/<disk>", "netonce: refused: <why>", and on the boot after a request
 * that did not reach the network, "netonce: network boot did not happen:
 * <why>; started from the drive". */
#ifndef NETONCE_H
#define NETONCE_H
#include <stddef.h>

#define NETONCE_LBA         65535u
#define NETONCE_PART_MIN    65536u
#define NETONCE_VERSION     1u
#define NETONCE_REQ_NET1    0x3154454Eu     /* "NET1" */

#define NETONCE_BLOCK       32      /* bytes +0..+31: this feature's block of the record */

#define NETONCE_VIA_AUTO    0   /* the network card's boot ROM, else int 18h */
#define NETONCE_VIA_ROM     1   /* the ROM only (none: boot the drive) */
#define NETONCE_VIA_INT18   2   /* int 18h only: the BIOS's next boot device */

/* bootinfo.h's netonce field, with BI_NETONCE: why the boot stayed on the drive */
#define NETONCE_ST_ROM_RET  1   /* the network card's ROM gave the start back: it returned or
                                   called int 18h (no DHCP answer, no boot file, LOCALBOOT) */
#define NETONCE_ST_I18_RET  2   /* int 18h returned */
#define NETONCE_ST_NOROM    3   /* the ROM only was asked for, and there is none */
#define NETONCE_ST_NOCLEAR  4   /* the request could not be cleared, so it was not acted on */

struct module;
void netonce_init(struct module *self, int how);  /* net_mod.c: /proc/netonce, and this boot's BI_NETONCE line */
int  netonce_via_parse(const char *s);          /* "auto" "rom" "int18" -> NETONCE_VIA_*, or -1 */
/* 0 when this system can take a request (an installed system on a layout-2
 * drive whose stage 2 knows it); else -errno and the reason in why. */
int  netonce_check(char *why, size_t wcap);
/* write the request (read back to check); 0, or -errno and why (logged) */
int  netonce_set(int via, char *why, size_t wcap);
int  netonce_cancel(char *why, size_t wcap);
int  netonce_pending(int *via);                 /* 1 set (and *via), 0 not, -errno */
/* set the request, then restart (vfs_sync, power_reboot).  0, or -errno and why: no restart */
int  netonce_reboot(int via, char *why, size_t wcap);

#endif
