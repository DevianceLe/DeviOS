# kvm.ko: virtual machines at the processor's own speed

`/dev/kvm` as Linux has it (API version 12), so Alpine's QEMU runs unchanged with `-accel kvm`, on Intel (VT-x with EPT) and AMD (SVM with nested
paging) processors. It is an add-on (package mod-kvm, installed by default); the core is untouched. Nothing loads it by itself: the app Virtual
Machines runs `modload kvm` when it starts a machine ([virtual-machines](virtual-machines.md)). On a processor without VT-x or SVM it says so and
stays out.

This file is for people who start QEMU by hand and for developers of the add-on.

## Using it by hand

```
modload kvm
/usr/bin/qemu-system-x86_64 -accel kvm -M q35,kernel-irqchip=split -cpu host -smp 4 -m 4G ...
```

- **`kernel-irqchip=split` is required:** QEMU 11 refuses `off`, and kvm.ko has no `on` (the interrupt controllers of the whole machine stay
  in QEMU; each virtual processor's local APIC is in kvm.ko).
- **Start QEMU as `/usr/bin/qemu-system-x86_64`.** Started as `/bin/...`, which your `PATH` may find first, it looks for its firmware in
  `/bin/../share` and gives up.
- `dmesg | grep kvm` says whether `/dev/kvm` is there, or why not.

## The source

| File (`kernel/addons/kvm/`) | What |
|---|---|
| `kvm_int.h` | **Read its top first:** how a guest runs here, and what the common part and the two machines give each other |
| `kvm_main.c` | the files and ioctls, memory slots and second-level tables, CPUID, MSRs, `KVM_RUN` |
| `kvm_emul.c` | instructions that touch device memory |
| `kvm_vmx.c`, `kvm_svm.c` | Intel (VT-x, EPT, unrestricted guest) and AMD (SVM, nested paging) |
| `kvm_lapic.c`, `kvm_clock.c` | each virtual processor's interrupt controller and timer, MSIs, eventfds; the guest's clock |
| `kvm_uapi.h` | the interface as programs see it, taken from Linux's headers (named at its top) |
| `kvm_mod.c` | the add-on: `/dev/kvm`, and what it hands linux.ko |

linux.ko's side: `ux_set_kvm` (`KVM_RUN` on the processor it came in on), `ux_park_halt` and `ux_unpark_halt` (a guest in `HLT`),
`ux_set_efd_hook`, `ux_set_kvm_fork`.

## How a guest runs

- **`KVM_RUN` stays on its processor.** A QEMU thread's `ioctl(vcpu, KVM_RUN)` goes through linux.ko's fast system call path on an AP and into
  `kvm_fast_run()`, without the kernel lock ([smp-kernel](smp-kernel.md)). Interrupts are off the whole time, nothing may block or sleep.
  What cannot be done that way (a page that must come back from swap, an eventfd to signal) is noted, and the same `KVM_RUN` is taken again by the
  thread's kernel task (`kvm_run_slow`), which may block.
- **A session** is `begin`, any number of `enter`, `end`, on one processor without a break. Virtualization is switched on in `begin` and off in
  `end` (VMXON/VMXOFF, EFER.SVME), so between sessions no processor has it on. That is why a restart, a crash, the quick core swap and a live
  patch need to know nothing of kvm.ko.
- **A host interrupt ends the session** and is not handled inside: it stays pending in the local APIC, the system call is wound back, and the
  interrupt arrives in the program as in any program. Then QEMU runs into `KVM_RUN` again.
- **An NMI** (the live patcher's stop, a panic, the watchdog) leaves the guest, ends with virtualization off and goes to the kernel's handler.
- `KVM_SIGNAL_MSI`, which QEMU's devices send for almost everything, is done on the processor it comes in on, without the kernel lock
  (`msi_fast`).
- **Memory:** one set of second-level tables per machine, 4 levels, 4 KiB pages, built on demand. A mapped page is held, so swap leaves it alone.
  Pages leave the tables only while no virtual processor is in a session.

## Rules that are easy to break

- **Nothing in a session may block, and nothing may turn interrupts on.** The halt in place (`lapic_halt`: a guest in `HLT` keeps its processor)
  is the one place that takes interrupts (`sti; hlt`, where the kernel's stubs only acknowledge). So it gives each one back to its processor as a
  self-IPI: at once when the wake was neither its own timer nor the guest's, otherwise within one slice (`halt_owes`). Without that, an IPI that
  came close to the halt's timer was lost, an idle guest with a short timer never left its session, and CPU 0 waited in `smp_run` for that
  processor until the watchdog panicked. Do not add another `sti` inside a session without the same.
- **A page the guest has is the program's own writable page.** `npt_map` breaks copy-on-write first, also for a read, and a fork throws all
  tables away (`kvm_forked`). A page the program gives away (`madvise`, `munmap` without taking the slot out) stays with the guest: so
  `KVM_CAP_SYNC_MMU` is 0, and QEMU leaves its memory balloon off.
- **What QEMU has to save must be in `msr_list`.** A register missing there is lost without a word when a machine is saved and put back.
- **A CPUID bit is a promise.** Whoever adds one adds the MSR for both makers, and starts a Linux guest with several processors on Intel **and**
  on AMD.
- `host` in `msr_write`: QEMU may set what a guest may not (putting back an older state).

## Updates

- kvm.ko is not unloaded or replaced while a machine runs: `modreload` waits until the last one is gone. A live patch goes in while guests run.
- linux.ko may be swapped under a running machine.
- A restart that an update wants waits by itself while a QEMU runs (`user/software/sw_hold.c`). "Restart now" by hand, and every other way of
  turning off, shut the machines down first ([virtual-machines](virtual-machines.md)).

## What it does not do

- Guest memory in 4 KiB pages only, and never swapped out.
- No nested machines, no SMM (so no Secure Boot firmware in the guest), no debugging of a guest (gdb), no hardware task switch, no TSC scaling.
- `KVM_SET_SIGNAL_MASK` is taken and does nothing (QEMU uses `immediate_exit`).
- SPEC_CTRL is not offered to guests; two hyper-threads of one core can still watch each other.
- At most 32 virtual processors and 512 memory slots per machine.
