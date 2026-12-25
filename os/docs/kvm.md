# kvm.ko: virtual machines at the processor's own speed

`/dev/kvm` as Linux has it (API 12), so Alpine's QEMU runs unchanged: `-accel kvm`, with `kernel-irqchip=split` on the machine
(`-M q35,kernel-irqchip=split`; QEMU 11 refuses `off`, and we have no `on`). An add-on; the core (kernel.bin) is untouched. Package `mod-kvm`.
Nothing loads it by itself: Virtual Machines runs `modload kvm`.

| File (`kernel/addons/kvm/`) | What |
|---|---|
| `kvm_int.h` | **Read its top first**: how a guest runs here, what the common part and the two machines give each other |
| `kvm_main.c` | The files, ioctls, memory slots and second-level tables, CPUID, MSRs, the session (`KVM_RUN`) |
| `kvm_emul.c` | Instructions that touch device memory |
| `kvm_vmx.c`, `kvm_svm.c` | Intel (VT-x, EPT, unrestricted guest), AMD (SVM, nested paging) |
| `kvm_lapic.c`, `kvm_clock.c` | Each virtual processor's interrupt controller and timer, MSIs, eventfds; the guest's clock |
| `kvm_uapi.h` | The interface as programs see it (from Linux's headers, named at its top) |

`KVM_SIGNAL_MSI` (QEMU's devices send one for almost everything) is done on the processor it comes in on, without the kernel lock (`msi_fast`).

linux.ko's side: `ux_set_kvm` (KVM_RUN on the processor it came in on), `ux_park_halt` / `ux_unpark_halt` (a guest in HLT), `ux_set_efd_hook`, `ux_set_kvm_fork`.

## Rules that are easy to break
- **Virtualization is on only inside a session**, with interrupts off, on one processor. Nothing in a session may block. That is why a restart, a crash, a core swap and a live
  patch need to know nothing of it.
- **A page the guest has is the program's own writable page.** `npt_map` breaks copy-on-write first, also for a read, and a fork throws all tables away (`kvm_forked`). A page
  the program gives away (`madvise`, `munmap` without taking the slot out) stays with the guest: so `KVM_CAP_SYNC_MMU` is 0 and QEMU leaves its balloon off.
- **What QEMU has to save must be in `msr_list`.** A register that is missing there is lost without a word when a machine is saved (the timer's deadline was: it never woke).
- **A CPUID bit is a promise.** Whoever adds one adds the MSR for both makers, and starts a Linux with several processors on both.
- `host` in `msr_write`: QEMU may set what a guest may not (back to an older state).

## Updates
- kvm.ko is not unloaded or replaced while a machine runs (`modreload` waits until the last one is gone). A live patch goes in while guests run.
- linux.ko may be replaced under a running machine.
- An update's restart by itself waits while a QEMU runs (`user/software/sw_hold.c`). "Restart now" by hand and every other
  way of turning off shut the machine down first (docs/virtual-machines.md).

- Start QEMU as `/usr/bin/qemu-system-x86_64`. As `/bin/...` it looks for its BIOS in `/bin/../share` and gives up.

## What it does not do
Guest memory in 4 KiB pages only, and never swapped out; no nested machines, no SMM (so no Secure Boot firmware), no debugging of a guest (gdb), no hardware task switch, no TSC
scaling. `KVM_SET_SIGNAL_MASK` is accepted and does nothing (QEMU uses `immediate_exit`). SPEC_CTRL is not offered; two hyper-threads of one core can still watch each other.
