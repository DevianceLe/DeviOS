# Core updates without a restart

How a change of the kernel reaches a running DeviOS: as a live patch of the running code, and when that cannot be, as a restart that you start
yourself, which in a virtual machine is a quick core swap without the BIOS. For kernel developers, and for anyone who runs their own update feed.

Start with [small-core](small-core.md), which says what the core is and gives the short version of how to write a patchable change.

## The ways a change goes in

| What changed | How it goes in | Restart |
|---|---|---|
| A swapped add-on (acpi, swap, sound, net, desktop, update, linux) | the new version takes over with the running one's data ([small-core](small-core.md)) | no |
| Another add-on | a live patch; if that does not fit, it is reloaded ([addons](addons.md)) | no |
| The core, or an add-on of the boot bundle | a live patch | no |
| The core, when no patch can be made or it does not go in | the new core waits; Software offers "Restart to finish" | yes, when you choose |
| Only the desktop program | it takes over by itself when no window is open | no |

Nothing restarts by itself.

## Live patches

A live patch replaces changed functions of the running core, or of a loaded add-on, while everything keeps running. The stop that does it takes
a few tens of microseconds, at most a few hundred.

### What a patch is

`user/build/dvpatch.c` makes it; `user/build/dvpatch.h` describes the file. It compares the running build's objects with the new build's,
function by function. Every function and every variable has a section of its own (`-ffunction-sections -fdata-sections`). A relocation is
compared by what it points at (a name such as `debug.c:build_id`), not by an address; strings and constants are compared by content.

The patch, a `.dvlp` file, is an ELF64 relocatable object with an info section (`struct dvlp_info` in `kernel/livepatch.h`). It holds the changed
functions, what is new, and for each old function the SHA-256 of its code, so it only goes onto the code it was made for. An add-on's patch names
the SHA-256 of the `.ko` it was made from.

### The patcher

The patcher is the add-on `livepatch.ko` (`kernel/addons/update/livepatch.c`); its side in the core is `kernel/lphook.c`. Applying a patch:

1. **Link** the patch against the running code: first what earlier patches of the same target added, then the core's symbol table, or the
   add-on's own symbols and the exports of the core and the other add-ons.
2. **Check** that the target is the one the patch was made for, and that every old function's code has the SHA-256 the patch names.
3. **Stop.** The work goes to the main loop (task 0), which runs it between two passes (`kloop_step` calls `livepatch_step`). Each idle CPU comes
   out of user mode into its scheduler loop and waits with interrupts off; a CPU that runs a long job is held by an NMI.
4. **Look at every stack.** When a function to be replaced is in use on one, everything goes on and the patch is tried again on the next pass, for
   up to 10 seconds. After that it is "deferred" and tried every 60 seconds, or refused when the caller wants an answer at once (the updater).
   Stacks are read by their frame pointers, so what an old call left behind does not count. From the first function without a frame on
   (assembly, and the files built without frame pointers) every word counts, to be safe. `livepatch stacks` shows what is in use.
5. **Write** a jump (`E9 rel32`) over the first 5 bytes of each old function, then the new initial values and the `DV_ATPATCH` code, serialise
   every CPU, and let everything go.

The old code stays in memory: something may still point at it. The newest patch of the core, and the newest of each add-on, can be taken back out.
An add-on's patches go away with the add-on: once it is unloaded, reloaded or has crashed, the file's own code runs.

The list of patches is kept by the core (`lphook.c`), so a new version of the patcher takes it over. Without the patcher nothing can be patched,
and everything else works.

Refused as targets: the patcher itself (it is reloaded), and the swapped add-ons, which take over while they run; the build makes no patch for
those (`ko_live()` in `user/build/dvmake.c`).

### Commands

```
livepatch                  the running core and its patches (status -v: every function)
livepatch apply FILE.dvlp  patch the running core or an add-on
livepatch force FILE.dvlp  the same, also when some of the changed code only runs when the add-on starts
livepatch revert [ADD-ON]  take the newest patch of the core, or of an add-on, back out
livepatch stacks [N]       what is on a stack at N stops of all CPUs (such a function is busy for a patch)
```

A file applied by hand needs `livepatch.unsigned=1` on the command line. The updater's files are checked against the signed release.

The log (the full list is at the top of `kernel/livepatch.h`):

```
livepatch: applied r<from> -> r<to> funcs <n> pause <us> us
livepatch: applied <add-on> <from> -> <to> funcs <n> pause <us> us
livepatch: deferred <to> (busy: <function>)
livepatch: FAILED <to>: <reason>
livepatch: reverted <to> -> <from> funcs <n> pause <us> us
core: running r<N> (base r<B> patches <k>)
```

### Writing a change that goes in live

Most changes simply do: changed code, new functions, new variables, new and changed texts and constant tables. These need a word from you, with
the macros of `kernel/livepatch.h`:

| What changed | What happens | What you can do |
|---|---|---|
| A variable's initial value | refused: the running value may have moved on | `DV_NEWVAL(var);` writes the new value into the running system. Only for what nothing but the source sets |
| The same, but the running value must be converted (a counter's unit, a list to rebuild) | refused | `DV_ATPATCH(var) { ... }`: this code runs while all CPUs stand still. Short, no waiting, no allocating, no printing. Such a patch cannot be taken out |
| A variable's size (a bigger table) | refused | a new variable with a new name |
| A struct, union, enum value or variable type of running data | dvpatch cannot see this in gcc's objects; the release check that compares the C types refuses it | put new data into a new variable; or, when nothing in memory has the old form, `DV_LAYOUT_OK("the printed words");` |
| A `#define` whose number data in memory holds | **nothing sees it** | do not renumber: add |
| Code that only runs at the start (init functions, a table read once) | the patch goes in; that part counts from the next start, and the build says which | for an add-on the updater reloads it instead |
| A new variable that only init code sets | refused, with the name | set it where it is used, or with `DV_ATPATCH` |
| A function that is always in use (`vfs_read`: some program waits in it) | the patch waits, then is refused | `DV_INUSE_OK(fn, "what changed");`: calls that run now end in the old code, new calls take the new. Not when old and new must not run side by side (another order of locks, another meaning of a field) |
| A `DV_NOPATCH` function (the task switch, the main loop, the stop itself) | refused | the same line, with more care. Better: change the body it calls |
| An endless loop | the loop on the stack stays the old one | give it a body: a tiny loop that calls a `noinline` function ([small-core](small-core.md) lists them) |
| Assembly, the linker script | refused | a restart |
| `KABI_HASH` | refused | new exports go into `kernel/kexports_add.c` |

`DV_NEWVAL`, `DV_ATPATCH`, `DV_INUSE_OK` and `DV_LAYOUT_OK` each count for the one release in which that change is made. They may stay in the
source afterwards, or go.

### Exports a patch can add

`kernel/kexports.c` and the types it reaches are the base of the module ABI (`KABI_HASH`). Exports added later go into the table in
`kernel/kexports_add.c`, which is outside the hash.

- **How a patch adds one:** dvpatch sees the table change. The patch replaces `kexports_add()` and carries the new table and any new function.
  The loader's lookup searches `kexports[]`, then `kexports_add()`, then the other add-ons' `MOD_EXPORT`s.
- **An add-on that uses an added export** keeps the base hash and loads in any core that has the symbol. A core without it refuses the add-on:
  `needs <sym>, which this core does not export yet (a newer core or core patch adds it)`.
- **Entries are never removed or changed** until the next base ABI, which is a restart release.
- `struct mod_info` (version 2) has `hooks`, entry points by name (`mod_hook(m, name)`), and 4 spare slots, so new entry points need no new ABI.

### A new form of the `.dvlp` file

It needs two releases: the maker comes from the new tree, but the patcher that reads the file is the one that runs. First ship a patcher that
knows both forms, then use the new one. `info_version` 2 has fields for add-ons and initial values; a patcher that does not know a version
refuses the file.

## Making the patches in a build

DeviOS's build file `build.dv` has a step `core-patch`:

1. It writes `selfbuild/kobj.tar`: `release`, `kabi`, `kernel.elf`, every core object in link order and the boot bundle's add-ons, all with fixed
   mode, owner and time, so the same objects always give the same bytes. **Keep this file for every release you publish**: the next build needs it.
2. Given the previous release's objects as `PREV=` (the unpacked `kobj.tar`, with the running add-ons beside it as `PREV/mod/<name>.ko`), it runs
   dvpatch for the core and for each add-on that changed. Objects made by gcc need `DVPATCH_FLAGS=--no-layout`, because they do not describe
   their types.
3. It writes, with a line in the log for each:
   - `selfbuild/core-patch.dvlp` and `core-patch.txt`: `core-patch r<from> -> this: <n> functions`, or `core-patch none (<reason>)`;
   - `selfbuild/mod/<name>.dvlp` and `mod-patch.txt`: `mod-patch <made> made, <n> not`, then a line for each add-on that changed.

A build inside DeviOS gets `PREV` from an extra disk ([selfbuild](selfbuild.md)).

**Publishing them:** whoever publishes the feed tries the patches on a machine that runs the previous release, writes the new core's release
number into each `.dvlp`, and puts them into the package `core-patch` (`pkg/core-patch.pkg`): `/boot/core-patch.dvlp` for the core and
`/boot/patch/<name>.dvlp` for each add-on. A release without one leaves the package out, and its core waits for a restart. A changed core
package's notes say "Goes in live" or "Needs a restart to finish: <reason>"; Software shows that before anything is installed.
[update-contract](update-contract.md) describes the feed.

## How the updater puts them in

The updater (`lib/pkg/pkg.c`, with `user/software/sw_live.c`) does this:

- The core's patch goes in **before** the core package is written. The package still writes the whole new core to the disk, so a cold start runs
  the same code without a patch on top.
- A new patcher is loaded before anything else is patched.
- An add-on is patched. When that does not fit (another version runs, or the change is in start code) it is reloaded; when it is in use, it waits
  for the next start.
- The add-ons inside `kernel.bin` can only be patched. One without a patch waits for the next start.
- `/lib/modules/<KABI_HASH>/core.id` says for which core the installed add-ons are: its id, `next` (a new core waits for its restart), or
  `live <id>` (the new core's code runs in core `<id>` by a patch).

**When there is no patch, or it does not go in,** nothing has changed in the running system. The new core waits; Software says why and offers
"Restart to finish". The new add-ons wait with it, because they belong to the new core.

## The quick core swap

"Restart to finish" in Software (`upd_restart` in `kernel/update.c`) and `coreswap swap [FILE] [ID]` in a Terminal start a new core without going
through the firmware. The old core's half is `kernel/addons/update/coreswap.c` (in update.ko); the new core's half is `kernel/handover.c`, in the
core, because it runs before any add-on is there. `kernel/handover.h` describes the whole swap.

**Where it is on:** in a virtual machine (the CPU says it runs under a hypervisor), with `coreswap=1` on the command line, or on a computer that
`/etc/devios/coreswap` lists: one line per computer, `pci VVVV:DDDD ...`, the PCI ids it must all have (a file without such a line counts for any
computer). `coreswap=0` turns it off. Everywhere else the restart goes through the firmware as usual.

1. **Stage.** Read the new core (`/boot/kernel.bin` unless you name one). It must carry a core info block, `dvci_block` (`struct dvci`), whose
   offset is the dword at +12 of kernel.bin's header, and say that it takes a swap (`DVCI_F_SWAP4`). A core without one is refused and the restart
   goes through the firmware. Log: `coreswap: start <from> -> <to> layer 4`.
2. **End the session** as a restart would: apps save their state and their windows become "Updating..." ghosts; the apps get 2 seconds each, 8
   at most; then the session record is written and the apps end. File systems are synced.
3. **Write the record:** `DVHAND01`, 4 KiB aligned, above 256 MiB, in one piece, sealed with SHA-256. Log: `coreswap: freeze <ms> ms`.

   | Section | What it holds |
   |---|---|
   | `MEMMAP` | the E820 map |
   | `BOOTINFO` | stage 2's boot information |
   | `CMDLINE` | the command line |
   | `FB` | the screen's mode and address |
   | `SESSION` | the session record: which apps and windows come back ([session](session.md)) |
   | `TERMS` | the kernel Terminals' text; empty, since the kernel has no Terminals of its own |
   | `WALLPAPR` | empty: the compositor keeps the wallpaper |

4. **Jump:**
   - interrupts off; the other CPUs get an INIT and wait to be started by the new core's normal start-up;
   - this CPU's APIC timer and the PICs are masked;
   - PCI bus mastering is turned off on every function but bridges and the display, so no DMA or MSI lands in memory the new core reuses;
   - the trampoline (144 bytes, below) is copied to 0x20000, with its own identity map at 0x21000 to 0x26FFF (0 to 4 GiB in 2 MiB pages, the
     rest of the memory in 1 GiB pages);
   - it loads its GDT and an empty IDT, copies the image to 0x100000 and enters it with RDI = the record and RSI = `DVHO`.
5. **The new core:**
   - `_start` keeps RDI and RSI before it clears `.bss`;
   - `mem.c` checks the record (magic, SHA-256, section bounds) and cuts it out of the memory map before the arenas exist;
   - `vga.c` keeps the screen's mode and picture: no mode set, which would blank it. There is no intro and no autostart;
   - after the desktop is up, the session comes back: the apps start again at their old places;
   - the log says `boot: core swap build <id> layer 4`, then `coreswap: up <id> layer 4 in <ms> ms apps <n>`, measured from the freeze with the
     TSC, which keeps counting across the jump.
6. A damaged record means a fresh start: `coreswap: fallback layer 4: <reason> (a fresh start)`.
7. **The watchdog:** a new core that does not reach `coreswap: up` within 20 seconds (`coreswap.watchdog=`) restarts through the firmware.

`coreswap.test=FILE` makes DeviOS swap to FILE once, 20 seconds (`coreswap.test_s=`) after its desktop is up; the watchdog then waits 60
seconds. `coreswap status` and `coreswap dvci FILE` show what a core can take.

The trampoline's source (nasm, `bits 64`, `org 0`). `coreswap.c` carries its bytes, so it is kept here:

```nasm
    cli
    mov cr3, rcx                 ; the low identity map
    lea rsp, [rel stack_top]
    lgdt [rel gdtr]              ; 0x08 64-bit code, 0x10 data (stage 2's)
    lidt [rel idtr]              ; empty
    push qword 0x08
    lea rax, [rel next]
    push rax
    o64 retf
next: mov eax, 0x10
    mov ds, eax / es / ss / fs / gs
    mov r8, rdi
    mov edi, 0x100000
    mov rcx, rdx
    cld
    rep movsb                    ; the image to 0x100000
    mov rdi, r8                  ; the record
    mov esi, 0x4F485644          ; "DVHO"
    mov eax, 0x100000
    jmp rax
```

## When only the desktop program is new

`dv-compositor` cannot be replaced while windows are open, and no restart is asked for. It takes over by itself once no window is open (the chat
bubble does not count) and nobody has touched the computer for 20 seconds (`update.desktop_s=`), or when you press "Close them and finish" in
Software.

## Limits and what is not built

- **Programs do not keep running across a swap.** The swap ends the session as a restart does; apps come back from the session record. Keeping
  processes, memory and open files across the jump is designed (`DVCI_F_SWAP3`) but not built.
- The quick swap is on only where it was checked: virtual machines, and computers you list in `/etc/devios/coreswap`.
- A core that the quick swap started runs from memory and confirms no slot: the slot the update wrote it to stays armed, and the next start
  from the firmware tries it once ([core-slots](core-slots.md)).
- No swap from an NVMe drive: there a core starts only through `devios.efi` ([nvme-root](nvme-root.md)).
- When only the boot bundle's add-ons are new, the core is the same, and the swap says no: they load at the next full start.
- The handover record stays reserved in the new core's memory until the next start.
- The old core's log does not carry over into the new core's `dmesg`.
- Only the newest patch of a target can be taken out, and a patch with `DV_ATPATCH` not at all.
