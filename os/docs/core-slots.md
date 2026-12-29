# Two kernel slots

A bad new kernel must not leave an installed drive that cannot start. So the boot area of an installed DeviOS holds two kernels. A new one is
started **once**; if that start resets before the kernel confirms itself, the next start is the confirmed kernel's again. This file is exact:
it is the reference for stage 2 (`anim.asm`, DISKBOOT build), `kernel/bootslot.h`, `kernel/addons/update/bootslot.c` and `kernel/bootinfo.h`.
For the bigger picture of updates see [core-swap](core-swap.md) and [updater](updater.md).

## Commands

```
bootslot [status]             which slot this start came from, and the drive's slots block
bootslot confirm              make the running slot the confirmed one
bootslot write FILE [--id ID] put the kernel FILE into the slot that is not confirmed, and try it once at the next start
```

`bootslot` (`user/sys/slots.c`) talks to `/proc/bootslot` and `/dev/dvupdate`. A try confirms itself 60 seconds after the desktop is up;
`bootslot.confirm_s=N` on the command line changes that.

## The slots

| Slot | LBA | Size |
|---|---|---|
| A | 17 (where the kernel always was) | up to 30720 sectors (15 MiB) |
| B | 30737 (17 + 30720) | up to 30720 sectors, so it ends by LBA 61456 |

Both lie below partition 1 (LBA 65536) and below the boot-control sector (LBA 65535). `anim.asm` refuses to assemble if slot A could reach slot B,
or slot B could reach LBA 65535.

On a drive that DeviOS shares with another system, the boot area is a partition of DeviOS's own, and the same sectors count from that partition's
start (`kernel/bootarea.h`, [shared-drive](shared-drive.md)). On a drive started through UEFI, `devios.efi` does stage 2's part
([nvme-root](nvme-root.md)).

## The boot-control sector (LBA 65535)

It is used only when every used partition of the drive starts at LBA 65536 or later.

| Offset | Size | Owner |
|---|---|---|
| +0 | 32 | network boot once (`kernel/addons/net/netonce.h`) |
| +32 | 96 | **the slots block** (below) |
| +128 | 384 | zero |

**Each writer reads the sector and writes back only its own block**, then reads the whole sector back. Neither checks or repairs the other's
block.

### The slots block (+32 to +127), little-endian

| Offset | Size | Field |
|---|---|---|
| +32 | 8 | `DVSLOTS1` (a changed layout gets a new magic, `DVSLOTS2`) |
| +40 | u32 | disk signature: this drive's MBR bytes 440-443. A block left by another install never counts |
| +44 | u32 | `active`: the confirmed slot, 0 = A, 1 = B. Anything above 1 makes the block invalid |
| +48 | u32 | `try`: the slot to start once, or 0xFFFFFFFF for none |
| +52 | u32 | `state`: 0 none, 1 armed, 2 trying, 3 failed |
| +56 | u32 | slot A's size in sectors (0 = empty) |
| +60 | u32 | slot B's size in sectors (0 = empty) |
| +64 | 16 | slot A's build id, NUL-padded (information) |
| +80 | 16 | slot B's build id, NUL-padded (information) |
| +96 | u32 | generation: +1 on every write, stage 2's too |
| +100 | 24 | zero (reserved) |
| +124 | u32 | check: the 24 dwords at +32 to +127 sum to 0 (mod 2^32) |

**Valid** means: the magic, this drive's disk signature, the check, and `active` at most 1.

| State | Meaning |
|---|---|
| 0 none | start `active` |
| 1 armed | start `try` once at the next start |
| 2 trying | stage 2 started `try`; the kernel has not confirmed it yet |
| 3 failed | the try reset, or could not be loaded, before it was confirmed; stage 2 went back to `active`. Kept as information until the next write |

## Stage 2, in order (DISKBOOT build only)

1. **Network boot once first**, from both entry points (0x8000 from the MBR, 0x8002 when the network gave the start back). An armed try is never
   used up by a network start.
2. **Layout check:** LBA 0 ends in 0xAA55, entry 1 is used, and every used entry starts at LBA 65536 or later. If not, stage 2 loads LBA 17 as
   it always did and tells the kernel nothing.
3. From here on the drive has layout 2: the boot info gets `BI_SLOT`, slot 0, `SLB_PLAIN`.
4. **Read LBA 65535.** Without a valid slots block, stage 2 loads slot A at LBA 17 and prints nothing.
5. **The confirmed slot** is `active`, or A when `active`'s size is 0.
6. By `state`:
   - **1 armed**, `try` is 0 or 1, and that slot's size is not 0: stage 2 writes `state` = 2, generation + 1 and the check. It writes the
     sector, reads it back and requires the state and the check. Only then does it load `try` (`SLB_TRY`). If the write or the read-back fails,
     it loads the confirmed slot (`SLB_NOWRITE`).
   - **2 trying**, found at this start: the last try never confirmed itself. Stage 2 writes `state` = 3 (generation + 1, the check) and loads
     the confirmed slot (`SLB_FAILED`). If that write fails, nothing changes: the next start finds `trying` again and does the same.
   - **Anything else:** the confirmed slot (`SLB_ACTIVE`).
7. **Loading** works from the chosen slot's LBA. The layout-2 `DVKL` header gives the size, at most 30720 sectors.
8. **A try that cannot be loaded** (`KERNEL HEADER BAD` or a disk error): stage 2 writes `state` = 3 and loads the confirmed slot instead
   (`SLB_LOADERR`). It does not halt. The same error on a start that is not a try halts, as before.
9. Stage 2 only ever changes +52, +96 and +124 of the sector. Everything else, +0 to +31 included, is written back as it was read.

### What stage 2 prints (COM1 and the text screen)

Nothing for `SLB_PLAIN`. Otherwise one of these lines:

```
Kernel slot B: trying it once
Kernel slot A (confirmed)
Kernel slot B (confirmed): the last try failed (it restarted before it was confirmed)
Kernel slot A (confirmed): a try is armed but the boot-control sector cannot be written
Kernel slot B (confirmed): the try cannot be loaded
```

### The boot-info block (`kernel/bootinfo.h`)

| Field | Value |
|---|---|
| flag `BI_SLOT` (0x10) | stage 2 chose the slot on a layout-2 drive |
| +40 u32 `slot` | the slot loaded, 0 = A, 1 = B |
| +44 u32 `slot_boot` | why that slot: 0 `PLAIN` (no valid block, LBA 17), 1 `ACTIVE`, 2 `TRY` (this start is a try), 3 `FAILED` (back after a failed try), 4 `NOWRITE`, 5 `LOADERR` (`BOOTSLOT_BOOT_*` in `kernel/bootslot.h`) |

### Stage 2's trailer (LBA 16)

| Bytes of stage 2 | Offset in LBA 16 | Content |
|---|---|---|
| 8168-8175 | 488 | `DVSLOTS1`: this stage 2 starts the kernel slots |
| 8176-8183 | 496 | `NETONCE1`: it acts on the boot-control sector |
| 8184-8191 | 504 | `KMAX` and the load limit |

The kernel writes slots only on a drive whose stage 2 has `DVSLOTS1`.

## The kernel's side (`kernel/addons/update/bootslot.c`, in update.ko)

**At the start** it logs one line:

- `bootslot: slot <A|B> confirmed ...`, or
- `bootslot: slot <A|B> trying build <id> ...`, or the failed try named, with why: it restarted before it was confirmed, or it hung before the
  desktop was up and was given up, or stage 2 could not load it;
- `bootslot: off: ...` (a network or memory start, an older stage 2).

**A try that hangs** does not wait for you: the core's try watch (`kernel/trywd.c`) restarts the computer when the desktop is not up 90 seconds
after the start (`trywd.s=`, 0 is off), and stage 2 then goes back to the confirmed kernel.

**Writing a new kernel** (`bootslot_write_core`, `bootslot_write_core_id`):

1. The image must be a kernel.bin with the `DVKL` header, at most 15 MiB.
2. The target is the slot that is not `active`.
3. The block is written first with the target emptied (size 0, and `try` and `state` cleared if they named it), so no start loads a half-written
   slot.
4. The image is written, flushed, read back and compared.
5. The block is read again, because the other block of the sector may have changed meanwhile. Then the target's size and build id are set, with
   `try` = target and `state` = 1.
6. `active` never changes here.
7. A drive without a block gets one at the first write: `active` = A, slot A's size from the header at LBA 17.

**Confirming** (`bootslot_confirm`): 60 seconds after the desktop is up, a task that runs only when this start is a try confirms it, when all of
these hold:

- `state` is 2;
- `try` is the running slot;
- the generation has not changed since this start, so the slot was not written again.

It then sets `active` = the running slot, `state` = 0, `try` = none, and the slot's build id = the running build, and logs
`bootslot: slot <X> confirmed build <id>`.

**A kernel written straight to LBA 17** (the installer's `write_boot` in `kernel/install.c`, which keeps the disk signature):
`bootslot_slot_a_written` makes slot A the confirmed slot again (`active` = A, no try, slot A's size updated). Without this, a drive whose
confirmed slot is B would keep starting B's older kernel. A first install writes a new disk signature, so an old block no longer counts.

**A spare:** writing `spare` to `/proc/bootslot` right after a kernel was written takes the try back and leaves that kernel lying in its slot.
Recovery uses this when it moves the drive to ext4, so both slots hold a kernel that can start from there ([recovery](recovery.md)).

**Every write** goes through the block layer's write gate as `root`, and only to the drive this installed system started from.

## How updates use the slots

The updater (`boot_write` in `kernel/update.c`, and `lib/pkg/pkg.c`) puts a new kernel into the slot that is not active when
`bootslot_usable` says the drive can take it, reads it back and arms it for one try. The MBR's code and stage 2 are written only when they changed.
Elsewhere it writes LBA 17 as described above. Then:

- **The try confirms itself** 60 seconds after the desktop is up. `upd_core_confirmed` removes the old kernel's add-ons, which the update kept
  for it in `/var/lib/dvpkg/after-core`.
- **A try that resets before it confirms:** stage 2 starts the confirmed kernel again. Its `bootslot.c` calls `upd_core_try_failed(build)`,
  which rolls the update back (nothing is written to the boot area: the running kernel is the one going back) and skips that build. Its kept
  add-ons load through the previous release's signed list, so its network is up first.
- **After disk trouble during the update** (a port reset, an I/O error), the updater reads back every written file, XFS's inodes and allocation
  group headers, and the boot area (`bootslot_check_armed`) before it offers the restart. What does not check out is taken back
  (`bootslot_disarm`) and the update is rolled back.
- **The updater holds the next release back** while a new kernel waits for its restart or has not confirmed itself, because the way back undoes
  only the last update ([small-core](small-core.md)).

## Limits

- After going back to an older release, its kernel has no build id in the slot list (`fnv-...` instead).
- A kernel started by the quick core swap runs from memory and confirms no slot; the slot it was written to stays armed for the next start from
  the firmware ([core-swap](core-swap.md)).
- A computer that resets during the 60 seconds before the confirmation goes back to the old kernel, even when the new one was fine, and the
  updater then skips that build. A later release brings a new kernel.
