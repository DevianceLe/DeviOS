/* kvm_mod.c -- the add-on kvm.ko: /dev/kvm, the interface QEMU uses to run other systems at the processor's own speed
 * (Linux's KVM interface, API 12, with kernel-irqchip=split).  One file for the compiler: the common part, the emulator for
 * device memory, Intel, AMD.  kvm_int.h has the design, docs/kvm.md the notes.
 *
 * It takes no part of the core: the vCPUs' KVM_RUN reaches it through linux.ko (ux_set_kvm, linux.c). */
#include "module.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "kobj.h"
#include "kvm_int.h"

#include "kvm_lapic.c"
#include "kvm_clock.c"
#include "kvm_main.c"
#include "kvm_emul.c"
#include "kvm_vmx.c"
#include "kvm_svm.c"

void kvm_forked(struct mm *mm, int after);
typedef void (*set_kvm_fn)(int (*fn)(struct percpu *pc, struct uthread *t));

static int kvm_hook(int on)
{
    set_kvm_fn f = (set_kvm_fn)(uintptr_t)mod_symbol("ux_set_kvm");
    if (!f) return -ENOSYS;
    f(on ? kvm_fast : 0);
    void (*e)(int (*fn)(void *obj)) = (void (*)(int (*)(void *)))(uintptr_t)mod_symbol("ux_set_efd_hook");
    if (e) e(on ? kvm_efd_signal : 0);
    void (*k)(void (*fn)(struct mm *mm, int after)) = (void (*)(void (*)(struct mm *, int)))(uintptr_t)mod_symbol("ux_set_kvm_fork");
    if (k) k(on ? kvm_forked : 0);
    ux_park_halt = (int (*)(struct uthread *, uint64_t, int (*)(void *), void *))(uintptr_t)mod_symbol("ux_park_halt");
    ux_unpark_halt = (void (*)(struct uthread *))(uintptr_t)mod_symbol("ux_unpark_halt");
    return 0;
}

static int kvm_mod_init(struct module *self)
{
    kvm_self = self;
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & X_CR4_OSXSAVE) {
        uint32_t lo, hi, a, b, c, d;
        __asm__ volatile ("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        host_xcr0 = (uint64_t)hi << 32 | lo;
        kvm_hcpuid(0xD, 0, &a, &b, &c, &d);
        host_fpu_size = b;
        if (b > 4096) { KLOG_KVM(KLOG_ERR, "this processor's registers need %u bytes", b); return -ENODEV; }
    }
    const struct kvm_ops *o = kvm_vmx_ops();
    if (!o) o = kvm_svm_ops();
    if (!o) ksnprintf(kvm_why, sizeof kvm_why, "this processor has no virtualization");
    else if (o->setup(kvm_why, sizeof kvm_why)) o = 0;
    if (!o) {
        KLOG_KVM(KLOG_NOTICE, "no /dev/kvm: %s", kvm_why);
        return -ENODEV;
    }
    kops = o;
    int r = kvm_hook(1);
    if (r) KLOG_KVM(KLOG_WARN, "linux.ko does not know it yet: no virtual machine can run");
    if (!r) r = vfs_synth_node_mod("/dev/kvm", S_IFCHR | 0666, (10 << 8) | 232, &kvm_dev_ops, 0, self);
    if (!r) r = vfs_synth_node_mod("/dev/.kvmfd", S_IFCHR | 0600, 0, &kvm_fd_ops, 0, self);
    if (r) {
        vfs_synth_remove("/dev/kvm");
        kvm_hook(0);
        o->unsetup();
        kops = 0;
        return r;
    }
    KLOG_KVM(KLOG_INFO, "%s is there: /dev/kvm", o->name);
    return 0;
}

static void kvm_mod_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    kvm_hook(0);
    delay_us(2000);                             /* an AP that just read the hook is through by then (no vCPU: it returns at once) */
    vfs_synth_remove("/dev/kvm");
    vfs_synth_remove("/dev/.kvmfd");
    if (kops) kops->unsetup();
    kops = 0;
}

MOD_INFO_BEGIN("kvm", "1.0", "Virtual machines at the processor's speed (/dev/kvm)")
    .flags = MOD_F_RELOAD_IDLE,
    .init = kvm_mod_init, .exit = kvm_mod_exit,
MOD_INFO_END
