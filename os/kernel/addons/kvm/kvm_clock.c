// SPDX-License-Identifier: GPL-2.0
/* The interface is Linux's asm/pvclock-abi.h and kvm_para.h, by the Linux KVM authors (Red Hat, Inc. and others). */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* kvm_clock.c -- the guest's clock (Linux's "kvmclock"): a page of the guest's memory per virtual processor says which time
 * it was at which TSC, so the guest reads the time without leaving.  Included by kvm_mod.c.
 *
 * The structures, MSRs and rules are those of Linux's Documentation/virt/kvm/x86/msr.rst and asm/pvclock-abi.h (GPL-2.0).
 * A machine has one pair (host TSC, nanoseconds) for all its processors, taken when it starts or KVM_SET_CLOCK moves it:
 * so they agree to the nanosecond, which the "stable" bit promises.  Without it Linux in a guest finds no good clock (its
 * measurements against the 8254 take too long to go through the program) and reads the HPET, each time a trip to QEMU. */
struct pv_time { uint32_t version, pad; uint64_t tsc, ns; uint32_t mul; int8_t shift; uint8_t flags, pad2[2]; };
struct pv_wall { uint32_t version, sec, nsec; };

static uint32_t pv_mul;
static int8_t pv_shift;

static void pv_scale(void)
{
    uint64_t hz = clock_tsc_hz(), ns = 1000000000ull;
    int sh = 0;
    while (hz > ns * 2 || hz >> 32) { hz >>= 1; sh--; }
    uint32_t t = (uint32_t)hz;
    while (t <= ns || ns >> 32) {
        if (ns >> 32 || t & 0x80000000u) ns >>= 1;
        else t <<= 1;
        sh++;
    }
    pv_mul = (uint32_t)((ns << 32) / t);
    pv_shift = (int8_t)sh;
}

static uint64_t kvm_clock_now(struct kvm_vm *vm)
{
    if (!vm->clock_tsc) return 0;
    uint64_t d = clock_tsc() - vm->clock_tsc;
    d = pv_shift < 0 ? d >> -pv_shift : d << pv_shift;
    return vm->clock_ns + (uint64_t)(((unsigned __int128)d * pv_mul) >> 32);
}
static void kvm_clock_set(struct kvm_vm *vm, uint64_t ns)
{
    if (!pv_mul) pv_scale();
    kspin_lock(&vm->lock);
    vm->clock_ns = ns;
    vm->clock_tsc = clock_tsc();
    kspin_unlock(&vm->lock);
    for (int i = 0; i < vm->nvcpus; i++) if (vm->vcpu[i]) vm->vcpu[i]->pv_stale = 1;
}

/* a processor's TSC is set: processors that are set to about the same get exactly the same */
static void kvm_tsc_set(struct kvm_vcpu *v, uint64_t val)
{
    struct kvm_vm *vm = v->vm;
    uint64_t off = val - clock_tsc();
    int64_t d = (int64_t)(off - vm->tsc_off);
    if (vm->tsc_known && d < (int64_t)clock_tsc_hz() && -d < (int64_t)clock_tsc_hz()) off = vm->tsc_off;
    vm->tsc_off = off;
    vm->tsc_known = 1;
    v->tsc_off = off;
    v->pv_stale = 1;
}

/* in a session, before an entry: 0, or KVM_MEM_NEED */
static int pv_update(struct kvm_vcpu *v)
{
    void *p;
    if (v->pv_wall) {
        int r = kvm_gpa_ptr(v, v->pv_wall, 1, &p);
        if (r == KVM_MEM_NEED) return r;
        if (!r && (v->pv_wall & 4095) <= 4096 - sizeof(struct pv_wall)) {
            struct pv_wall *w = p;
            uint64_t t = (uint64_t)clock_time_ms() * 1000000ull - kvm_clock_now(v->vm);
            uint32_t ver = (w->version & ~1u) + 2;
            w->version = ver - 1;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            w->sec = (uint32_t)(t / 1000000000ull);
            w->nsec = (uint32_t)(t % 1000000000ull);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            w->version = ver;
        }
        v->pv_wall = 0;
    }
    if (v->pv_stale) {
        if (v->pv_time & 1) {
            uint64_t a = v->pv_time & ~1ull;
            int r = kvm_gpa_ptr(v, a, 1, &p);
            if (r == KVM_MEM_NEED) return r;
            if (!r && !(a & 3) && (a & 4095) <= 4096 - sizeof(struct pv_time)) {
                struct pv_time *w = p;
                uint32_t ver = (w->version & ~1u) + 2;
                w->version = ver - 1;
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                w->tsc = v->vm->clock_tsc + v->tsc_off;
                w->ns = v->vm->clock_ns;
                w->mul = pv_mul;
                w->shift = pv_shift;
                w->flags = 1;                /* all processors' clocks agree */
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                w->version = ver;
            }
        }
        v->pv_stale = 0;
    }
    return 0;
}

/* 0 done, -1 not ours */
static int pv_msr(struct kvm_vcpu *v, uint32_t m, uint64_t *val, int write, int host)
{
    if (m == 0x4B564D01u || m == 0x12) {
        if (!write) { *val = v->pv_time; return 0; }
        v->pv_time = *val;
        v->pv_stale = 1;
        return 0;
    }
    if (m == 0x4B564D00u || m == 0x11) {
        if (!write) { *val = v->pv_wall_msr; return 0; }
        v->pv_wall_msr = *val;
        if (!host && !(*val & 3)) v->pv_wall = *val;
        return 0;
    }
    return -1;
}
