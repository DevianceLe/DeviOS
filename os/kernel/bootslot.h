/* bootslot.h -- two kernel slots, so a bad new core cannot leave an installed
 * DeviOS drive unbootable.
 *
 * THE SLOTS: the layout-2 boot area holds two kernels, slot A at LBA 17 (where
 * the kernel always was) and slot B at LBA 30737 (17 + 30720), each up to
 * 30720 sectors (15 MiB), both below partition 1 (LBA 65536).
 *
 * THE SLOTS BLOCK: bytes +32..+127 of the boot-control sector (LBA 65535,
 * shared with network boot once, which owns +0..+31: netonce.h).  Little-endian:
 *   +32  "DVSLOTS1"   (a changed layout gets a new magic: DVSLOTS2)
 *   +40  u32 disk_sig   this drive's MBR disk signature (bytes 440-443)
 *   +44  u32 active     the confirmed slot: 0 = A, 1 = B
 *   +48  u32 try        the slot to start once, or BOOTSLOT_NONE
 *   +52  u32 state      BOOTSLOT_ST_*
 *   +56  u32 sectors[2] slot A's, slot B's image size in sectors (0 = empty)
 *   +64  char build[2][16]  slot A's, slot B's build id, NUL-padded (information)
 *   +96  u32 generation +1 on every write (stage 2's too)
 *   +100 24 bytes zero (reserved)
 *   +124 u32 check      the 24 dwords at +32..+127 sum to 0 (mod 2^32)
 * Each writer reads the sector and writes back only its own block; +128..511
 * stay zero.  No valid block for this drive: stage 2 loads slot A at LBA 17
 * exactly as before.
 *
 * STAGE 2 (anim.asm -DDISKBOOT, after netonce): state ARMED -> writes TRYING
 * (read back) and loads the try slot; state TRYING at a start (the try reset
 * before it was confirmed) -> writes FAILED and loads the active slot; a try
 * that cannot be loaded -> FAILED, the active slot; otherwise the active slot.
 * It tells the kernel in the boot-info block (BI_SLOT; slot, slot_boot).
 *
 * THE OS: bootslot_write_core puts a new core into the slot that is not
 * active and arms it (try = that slot, state ARMED); `active` never changes
 * there, so the confirmed core stays the fallback.  A core that stage 2
 * started as a try confirms itself BOOTSLOT_CONFIRM_S seconds after "wm:
 * desktop up" (bootslot_confirm: active = its slot, state NONE, try NONE).
 * Writes go through the block layer's write gate as "root" (only on the drive
 * this installed system booted from), as netonce.c's do.
 *
 * Log markers: at boot "bootslot: slot <A|B> <confirmed|trying> ..." (or
 * "bootslot: off: <why>"); "bootslot: wrote slot <X> ...; armed: the next
 * start tries it once"; "bootslot: slot <X> confirmed build <id>";
 * "bootslot: not confirmed: <why>"; "bootslot: refused: <why>".
 * The shell command: bootslot [status] | confirm | write FILE [--id ID]
 * (user/sys/slots.c, over /proc/bootslot and /dev/dvupdate). */
#ifndef BOOTSLOT_H
#define BOOTSLOT_H
#include <stdint.h>
#include <stddef.h>

#define BOOTSLOT_LBA_A          17u
#define BOOTSLOT_LBA_B          30737u          /* 17 + 30720 */
#define BOOTSLOT_MAX_SECTORS    30720u          /* 15 MiB: stage 2's load limit */
#define BOOTSLOT_CTL_LBA        65535u          /* the boot-control sector (= NETONCE_LBA) */
#define BOOTSLOT_PART_MIN       65536u          /* used only when every partition starts here or later */
#define BOOTSLOT_BLOCK_OFF      32              /* the slots block: +32..+127 of the sector */
#define BOOTSLOT_BLOCK_LEN      96
#define BOOTSLOT_NONE           0xFFFFFFFFu     /* try: none */
#define BOOTSLOT_CONFIRM_S      60              /* after "wm: desktop up" (cmdline bootslot.confirm_s) */

#define BOOTSLOT_ST_NONE        0
#define BOOTSLOT_ST_ARMED       1       /* start `try` once at the next start */
#define BOOTSLOT_ST_TRYING      2       /* stage 2 started `try`; not confirmed yet */
#define BOOTSLOT_ST_FAILED      3       /* the try reset (or could not load) before it was confirmed */

/* bootinfo.h's slot_boot (with BI_SLOT): why stage 2 loaded that slot */
#define BOOTSLOT_BOOT_PLAIN     0       /* no valid slots block: slot A at LBA 17, as before */
#define BOOTSLOT_BOOT_ACTIVE    1       /* the active (confirmed) slot */
#define BOOTSLOT_BOOT_TRY       2       /* the armed slot, once (state now TRYING) */
#define BOOTSLOT_BOOT_FAILED    3       /* the active slot: the try in progress failed (state now FAILED) */
#define BOOTSLOT_BOOT_NOWRITE   4       /* the active slot: a try was armed, the sector could not be written */
#define BOOTSLOT_BOOT_LOADERR   5       /* the active slot: the try could not be loaded (state now FAILED) */

/* the slots block as read */
struct bootslot_block {
    uint32_t active, try_slot, state;
    uint32_t sectors[2];
    uint32_t generation;
    char     build[2][17];              /* NUL-terminated */
};

/* The slot this start came from: 0 = A, 1 = B; -1 when stage 2 did not
 * choose one (a network or MEMDISK start, an older stage 2 or drive). */
int  bootslot_running(void);

/* The drive's slots block: 1 valid (into *b), 0 none (a drive that never had
 * a second core; *b then describes slot A at LBA 17), or -errno and why. */
int  bootslot_read(struct bootslot_block *b, char *why, size_t cap);

/* Write a new core (a kernel.bin with the layout-2 "DVKL" header, at most
 * 15 MiB) to the slot that is not active, check it by reading it back, and
 * arm it: the next start tries it once.  The active slot stays as it is.
 * build: the id to record for it (at most 16 bytes; 0 = "fnv-<hash>" of the
 * image; the core replaces it with its own build id when it confirms).
 * 0, or -errno and the reason in why (logged "bootslot: refused: ...").
 * Blocks (task context). */
int  bootslot_write_core(const void *image, size_t len, char *why, size_t cap);
int  bootslot_write_core_id(const void *image, size_t len, const char *build, char *why, size_t cap);

/* The installer and the updater (install.c write_boot) wrote a kernel of
 * `sectors` sectors straight to LBA 17, with the drive's write gate already
 * open: if the drive has a slots block, slot A becomes the confirmed slot
 * again (active A, no try), so that kernel is what the next start loads.
 * 0 (also: no slots block), or -errno. */
struct blk_dev;
int  bootslot_slot_a_written(struct blk_dev *d, uint32_t sectors);
void bootslot_adopt(void);       /* the installer entered the drive: slot A, confirmed */

/* Mark the running slot active and confirmed (state NONE, try NONE), when
 * this start is the try stage 2 made of it and that slot was not rewritten
 * since.  Logs the outcome.  Blocks (task context). */
void bootslot_confirm(void);

/* the updater's side (update.c boot_write, pkg.c):
 * bootslot_usable: 0 when a new core can go to a slot of this drive (this
 * start came from it, layout 2, its stage 2 knows the slots), else -errno
 * and why (the updater then writes LBA 17 as before).
 * bootslot_check_armed: the armed try slot read back from the drive again
 * and compared with image (after disk trouble): 0 the same, else -errno/why.
 * bootslot_disarm: the armed try is taken back (its slot emptied), so the
 * next start loads the confirmed slot: 0 (also: nothing armed), or -errno.
 * The hooks the updater provides (weak): upd_core_try_failed(build) at a
 * start after the try of that build failed (stage 2 fell back to this,
 * the confirmed core); upd_core_confirmed(build) once a try confirmed. */
int  bootslot_usable(char *why, size_t cap);
int  bootslot_check_armed(const void *image, size_t len, char *why, size_t cap);
int  bootslot_disarm(char *why, size_t cap);

#endif
