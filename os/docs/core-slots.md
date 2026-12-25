# DeviOS kernel slots: the slots block and stage 2's behaviour

A bad new core must not leave an installed drive unbootable. The layout-2 boot area holds two kernels; stage 2
starts a new one **once**, and if that start resets before the core confirms itself, the next start is the
confirmed core's again. This file is exact: stage 2 (`anim.asm`, DISKBOOT build), `kernel/bootslot.h`,
`kernel/addons/update/bootslot.c` and `kernel/bootinfo.h` implement it.

## The slots

| Slot | LBA | Size |
|---|---|---|
| A | 17 (the kernel's place) | up to 30720 sectors (15 MiB) |
| B | 30737 (17 + 30720) | up to 30720 sectors, so it ends by LBA 61456 |

Both lie below partition 1 (LBA 65536) and below the boot-control sector (LBA 65535). `anim.asm` refuses to
assemble if slot A could reach slot B or slot B could reach LBA 65535.

## The boot-control sector (LBA 65535 of the boot drive)

Shared with network boot once. Used only when every
used MBR partition starts at LBA 65536 or later.

| Offset | Size | Owner |
|---|---|---|
| +0 | 32 | network boot once (`DVBOOTCT` ...; `kernel/addons/net/netonce.h`) |
| +32 | 96 | **the slots block** (below) |
| +128 | 384 | zero |

**Each writer reads the sector and writes back only its own block**, then reads the whole sector back. Neither
feature checks or repairs the other's block.

### The slots block (+32..+127), little-endian

| Offset | Size | Field |
|---|---|---|
| +32 | 8 | `DVSLOTS1` (a changed layout gets a new magic, `DVSLOTS2`) |
| +40 | u32 | disk signature: this drive's MBR bytes 440-443. A block left by another install never counts |
| +44 | u32 | `active`: the confirmed slot, 0 = A, 1 = B. Anything above 1 makes the block invalid |
| +48 | u32 | `try`: the slot to start once, or 0xFFFFFFFF for none |
| +52 | u32 | `state`: 0 none, 1 armed, 2 trying, 3 failed |
| +56 | u32 | slot A sectors (0 = empty) |
| +60 | u32 | slot B sectors (0 = empty) |
| +64 | 16 | slot A build id, NUL-padded (information) |
| +80 | 16 | slot B build id, NUL-padded (information) |
| +96 | u32 | generation: +1 on every write, stage 2's included |
| +100 | 24 | zero (reserved) |
| +124 | u32 | check: the 24 dwords at +32..+127 sum to 0 (mod 2^32) |

**Valid** = the magic, this drive's disk signature, the check, and `active` <= 1.

States:
- **0 none**: boot `active`.
- **1 armed**: start `try` once at the next start.
- **2 trying**: stage 2 started `try`; the core has not confirmed it yet.
- **3 failed**: the try reset (or could not be loaded) before it was confirmed; stage 2 went back to `active`.
  Kept as information until the next write.

## Stage 2 (DISKBOOT build only), in order

1. **netonce first**, from both entry points (0x8000 from the MBR, 0x8002 when the network gave the start back).
   An armed try is never used up by a network boot.
2. **Layout check:** LBA 0 has 0xAA55, entry 1 is used, and every used entry starts at LBA 65536 or later. If
   not, stage 2 loads LBA 17 as before and tells the kernel nothing.
3. Layout 2 from here on: boot info gets `BI_SLOT`, slot 0, `SLB_PLAIN`.
4. **Read LBA 65535.** If there is no valid slots block, stage 2 loads slot A at LBA 17 exactly as before and
   prints nothing.
5. **The confirmed slot** is `active`, or A if `active`'s sector count is 0.
6. By `state`:
   - **1 armed**, `try` is 0 or 1, and that slot's sector count is not 0: stage 2 writes `state` = 2, generation
     + 1 and the check. It writes the sector, reads it back, and requires the state and the check. Only then does
     it load `try` (`SLB_TRY`). If the write or the read-back fails, it loads the confirmed slot
     (`SLB_NOWRITE`).
   - **2 trying**, found at this start: the last try never confirmed. Stage 2 writes `state` = 3 (generation + 1,
     the check) and loads the confirmed slot (`SLB_FAILED`). A failed write changes nothing: the next start
     finds `trying` again and does the same.
   - **Anything else:** stage 2 loads the confirmed slot (`SLB_ACTIVE`).
7. **Loading** works as before, from the chosen slot's LBA. The layout-2 `DVKL` header gives the size, at most
   30720 sectors.
8. **A try that cannot be loaded** (`KERNEL HEADER BAD` or a disk error): stage 2 writes `state` = 3 and loads
   the confirmed slot instead (`SLB_LOADERR`). It does not halt. The same error on a non-try start halts, as
   before.
9. Stage 2 only ever changes +52, +96 and +124 of the sector. Everything else, +0..+31 included, is written back
   as read.

### What stage 2 prints (COM1 and the text screen)

Nothing for `SLB_PLAIN`. Otherwise one of these lines:

```
Kernel slot B: trying it once
Kernel slot A (confirmed)
Kernel slot B (confirmed): the last try failed (it restarted before it was confirmed)
Kernel slot A (confirmed): a try is armed but the boot-control sector cannot be written
Kernel slot B (confirmed): the try cannot be loaded
```

### The boot-info block (`kernel/bootinfo.h`, after netonce's +36)

| Field | Value |
|---|---|
| flag `BI_SLOT` (0x10) | stage 2 chose the slot on a layout-2 drive |
| +40 u32 `slot` | the slot loaded, 0 = A, 1 = B |
| +44 u32 `slot_boot` | why that slot. 0 `PLAIN`: no valid block, LBA 17. 1 `ACTIVE`. 2 `TRY`: this start is a try. 3 `FAILED`: back after a failed try. 4 `NOWRITE`. 5 `LOADERR` (`BOOTSLOT_BOOT_*` in `bootslot.h`) |

### Stage 2's trailer (LBA 16)

| Bytes of stage 2 | LBA 16 offset | Content |
|---|---|---|
| 8168-8175 | 488 | `DVSLOTS1`: this stage 2 boots the kernel slots |
| 8176-8183 | 496 | `NETONCE1` |
| 8184-8191 | 504 | `KMAX` + the load limit |

`bootslot.c` writes slots only on a drive whose stage 2 has `DVSLOTS1`.

## The OS (`kernel/addons/update/bootslot.c`)

**At boot,** one line:
- `bootslot: slot <A|B> confirmed ...`, or
- `bootslot: slot <A|B> trying build <id> ...`, with the failed try named when there was one, or
- `bootslot: off: ...` (a network or MEMDISK start, an older stage 2).

**Writing a new core** (`bootslot_write_core[_id]`):
1. The image must be a kernel.bin with the `DVKL` header, at most 15 MiB.
2. Target = the slot that is not `active`.
3. The block is written first with the target emptied: sectors 0, and `try`/`state` cleared if they named it.
   So no start loads a half-written slot.
4. The image is written, flushed, read back and compared.
5. The block is read again: netonce may have changed +0..+31 meanwhile. Then the target's sectors and build id
   are set, with `try` = target and `state` = 1.
6. `active` never changes here.
7. A drive without a block gets one at the first write: `active` = A, slot A's size from the header at LBA 17.

**A spare**: the word "spare" to `/proc/bootslot`, right after a core was written, takes the try back and leaves the core in its slot, as the one before lies
there after an update. `dv-recovery next ext4` puts the running core into the other slot this way.

**Confirming** (`bootslot_confirm`): 60 s after `wm: desktop up` (cmdline `bootslot.confirm_s` for tests), a
task started only when this start is a try calls it. It confirms only when all of these hold:
- `state` is 2;
- `try` is the running slot;
- the generation is unchanged since this start, so the slot was not rewritten.

It then sets `active` = the running slot, `state` = 0, `try` = none and the slot's build id = the running
build, and logs `bootslot: slot <X> confirmed build <id>`.

**A kernel written straight to LBA 17** (`install.c` `write_boot`: the auto-installer's update mode and the
updater's `kernel` kind, which keep the disk signature): `bootslot_slot_a_written` makes slot A the
confirmed slot again (`active` = A, no try, slot A's size updated) and logs `bootslot: a new kernel at LBA 17 (<n>
sectors): slot A is the confirmed slot`. Without this, a drive whose confirmed slot is B would keep starting
B's older core after such an install or update. A first install writes a new disk signature, so an old block
no longer counts. The auto-installer still writes LBA 17 this way.

**The updater uses the slots** (update.c `boot_write`, since the Build 105 boot loop): on a drive where
`bootslot_usable` says yes, a new core goes to the slot that is not active (`bootslot_write_core_id` with the
release's build id), read back and armed for one try; the MBR's code and stage 2 are written only when they
changed (`install_update_bootcode`). Elsewhere it writes LBA 17 as above. Then:
- the try confirms itself 60 s after the desktop is up; `upd_core_confirmed` removes the old core's module
  files, which the apply kept for it (`/var/lib/dvpkg/after-core`);
- a try that resets before it confirms: stage 2 starts the confirmed core again; its `bootslot_init` calls
  `upd_core_try_failed(build)`, which rolls the update back (no boot write: the running core is the one going
  back) and skips that build. Its kept modules load through the previous release's signed manifest
  (`upd_module_trusted`), so its network is up first;
- after disk trouble during the apply (a port reset, an I/O error: `blk_trouble`) the updater reads back every
  written file, XFS's inodes and AG headers (`xfs_check_disk`) and the boot area (`bootslot_check_armed`)
  before it offers the restart; what does not verify is taken back (`bootslot_disarm`) and rolled back.
**The command:** `bootslot [status] | confirm | write FILE [--id ID]`.

**Every write** goes through the block layer's write gate as `root`, on the drive this installed system booted
from.
