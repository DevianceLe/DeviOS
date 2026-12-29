/* kvm_main.c -- the common part of kvm.ko: /dev/kvm, machines, memory, virtual CPUs, KVM_RUN.
 * kvm_int.h says how a guest runs here; kvm_mod.c is the file that is compiled.
 *
 * FILES.  /dev/kvm; KVM_CREATE_VM and KVM_CREATE_VCPU give new files of the hidden node /dev/.kvmfd (as the DRM's shared
 * buffers do).  The ioctls of all three arrive in kvm_dev_ioctl / kvm_fd_ioctl in the thread's kernel task with the kernel
 * lock held, except for those of a virtual CPU that kvm_fast() takes on an AP.
 *
 * WHO MAY TOUCH WHAT.  A vCPU's state belongs to the one who claimed it (v->running, 0 -> 1 + CPU): a session, or an ioctl.
 * vm->slot[], the dirty bitmaps and entries that go away change only between kvm_vm_stop and kvm_vm_go, when no vCPU of the
 * VM is claimed; new entries are put in under vm->lock. */

#define MSR_EFER_       0xC0000080u
#define PEND_NONE   0
#define PEND_PIO_IN 1                           /* run->io's data goes to AL/AX/EAX */
#define PEND_PIO_OUT 2                          /* nothing to take: past the instruction already */
#define PEND_EMUL   3                           /* kvm_emulate_more */

const struct kvm_ops *kops;
static struct module *kvm_self;
static char kvm_why[128];                       /* why there is no virtualization here */
static uint64_t host_xcr0;                      /* 0: no XSAVE */
static uint32_t host_fpu_size;
static volatile int kvm_nvms;
static void *fd_pending;                        /* the object the next open of /dev/.kvmfd gets (kernel lock) */
static int fd_pending_kind;

enum { KF_VM = 1, KF_VCPU };
struct kvm_file { int kind; struct kvm_vm *vm; struct kvm_vcpu *v; };

/* ------------------------------------------------------------ the guest's FPU */
static inline void fpu_out(void *a)
{
    if (host_xcr0)
        __asm__ volatile ("xsave64 (%0)" : : "r"(a), "a"((uint32_t)host_xcr0), "d"((uint32_t)(host_xcr0 >> 32)) : "memory");
    else __asm__ volatile ("fxsave64 (%0)" : : "r"(a) : "memory");
}
static inline void fpu_in(void *a)
{
    if (host_xcr0)
        __asm__ volatile ("xrstor64 (%0)" : : "r"(a), "a"((uint32_t)host_xcr0), "d"((uint32_t)(host_xcr0 >> 32)) : "memory");
    else __asm__ volatile ("fxrstor64 (%0)" : : "r"(a) : "memory");
}
static inline void xcr0_set(uint64_t x)
{
    __asm__ volatile ("xsetbv" : : "c"(0), "a"((uint32_t)x), "d"((uint32_t)(x >> 32)));
}
static int xcr0_ok(uint64_t x)
{
    if (!host_xcr0 || !(x & 1) || (x & ~host_xcr0)) return 0;
    if ((x & 4) && !(x & 2)) return 0;
    if ((x & 0xE0) && ((x & 0xE0) != 0xE0 || !(x & 4))) return 0;
    return 1;
}

/* n zeroed pages in a row, page-aligned, the kernel's address = the physical one */
static void *kalloc_aligned_pages(int n)
{
    uint8_t *raw = kzalloc((size_t)n * 4096 + 4096 + 16);
    if (!raw) return 0;
    uint8_t *p = (uint8_t *)(((uintptr_t)raw + 16 + 4095) & ~(uintptr_t)4095);
    ((void **)p)[-1] = raw;
    return p;
}
static void kfree_aligned_pages(void *p) { if (p) kmfree(((void **)p)[-1]); }

static struct kvm_vm *kvm_vms;                   /* (the kernel lock) */

/* ------------------------------------------------------------ stopping a VM's vCPUs */
static void kvm_vm_stop(struct kvm_vm *vm)
{
    vm->stop++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t t0 = clock_us();
    for (int i = 0; i < vm->nvcpus; i++) {
        struct kvm_vcpu *v = vm->vcpu[i];
        uint64_t next = 0;
        while (v && __atomic_load_n(&v->running, __ATOMIC_SEQ_CST)) {
            uint64_t now = clock_us();
            if (now >= next) { tlb_shootdown(vm->mm); next = now + 200; }   /* an IPI to every CPU in this program */
            if (now - t0 > 2000000) {
                KLOG_KVM(KLOG_ERR, "virtual CPU %d does not stop", v->idx);
                break;
            }
            __asm__ volatile ("pause");
        }
    }
}
static void kvm_vm_go(struct kvm_vm *vm)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    vm->stop--;
}

static int kvm_claim(struct kvm_vcpu *v)
{
    int none = 0;
    if (!__atomic_compare_exchange_n(&v->running, &none, smp_cpu_index() + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (v->vm->stop) {
        __atomic_store_n(&v->running, 0, __ATOMIC_SEQ_CST);
        return 0;
    }
    return 1;
}
static void kvm_unclaim(struct kvm_vcpu *v) { __atomic_store_n(&v->running, 0, __ATOMIC_SEQ_CST); }

/* ------------------------------------------------------------ memory: slots and second-level tables */
static struct kvm_slot *slot_find(struct kvm_vcpu *v, uint64_t gfn)
{
    struct kvm_vm *vm = v->vm;
    int h = v->slot_hint;
    if (h < vm->nslots && gfn - vm->slot[h].gfn < vm->slot[h].npages) return &vm->slot[h];
    for (int i = 0; i < vm->nslots; i++)
        if (gfn - vm->slot[i].gfn < vm->slot[i].npages) { v->slot_hint = i; return &vm->slot[i]; }
    return 0;
}

/* the leaf entry of gfn; create: makes the tables (vm->lock held), 0 = none or no memory */
static uint64_t *npt_leaf(struct kvm_vm *vm, uint64_t gfn, int create)
{
    uint64_t *t = vm->root;
    if (gfn >> (KVM_MAX_GPA_BITS - 12)) return 0;
    for (int l = 3; l > 0; l--) {
        uint64_t *e = &t[(gfn >> (9 * l)) & 511];
        if (!*e) {
            if (!create) return 0;
            uint64_t pa = pm_alloc(FR_PT, 0);
            if (!pa) return 0;
            vm->tables++;
            __atomic_store_n(e, pa | kops->pt_table, __ATOMIC_SEQ_CST);
        }
        t = (uint64_t *)(uintptr_t)(*e & PTE_ADDR);
    }
    return &t[gfn & 511];
}

/* take the pages [gfn, gfn + n) out (wp 0) or make them read-only (wp 1); the VM is stopped */
static void npt_zap(struct kvm_vm *vm, uint64_t gfn, uint64_t n, int wp)
{
    uint64_t end = gfn + n;
    int any = 0;
    while (gfn < end) {
        uint64_t *t = vm->root;
        int l;
        for (l = 3; l > 0; l--) {
            uint64_t e = t[(gfn >> (9 * l)) & 511];
            if (!e) break;
            t = (uint64_t *)(uintptr_t)(e & PTE_ADDR);
        }
        if (l) {                                /* nothing below: on to the next entry of this level */
            gfn = ((gfn >> (9 * l)) + 1) << (9 * l);
            continue;
        }
        uint64_t *e = &t[gfn & 511];
        if (*e && wp) { if (*e & 2) { *e &= ~2ull; any = 1; } }
        else if (*e) {
            uint64_t pa = *e & PTE_ADDR;
            *e = 0;
            pm_free(pa);
            vm->pages--;
            any = 1;
        }
        gfn++;
    }
    if (any) __atomic_add_fetch(&vm->gen, 1, __ATOMIC_SEQ_CST);
}

/* linux.ko: the program forks.  From then on its pages are shared with the child, and its next write to one makes a copy: the guest
 * would go on with the old page.  So nothing runs meanwhile, and after it every page is asked for again (npt_map: the program's own) */
void kvm_forked(struct mm *mm, int after)
{
    for (struct kvm_vm *vm = kvm_vms; vm; vm = vm->next) {
        if (vm->mm != mm) continue;
        if (!after) { vm->forking++; kvm_vm_stop(vm); continue; }
        npt_zap(vm, 0, 1ull << (KVM_MAX_GPA_BITS - 12), 0);
        if (vm->forking) { vm->forking--; kvm_vm_go(vm); }
    }
}

static void npt_free(uint64_t *t, int l)
{
    for (int i = 0; i < 512; i++) {
        if (!t[i]) continue;
        uint64_t pa = t[i] & PTE_ADDR;
        if (l > 0) npt_free((uint64_t *)(uintptr_t)pa, l - 1);
        else pm_free(pa);
    }
    pm_free((uint64_t)(uintptr_t)t);
}

static void need(struct kvm_vcpu *v, int what, uint64_t addr, int write)
{
    v->need = what;
    v->need_addr = addr;
    v->need_write = write;
}

/* gpa's page into the tables */
/* A page was missing: its neighbours will be asked for next.  So the rest of its 64 KiB goes in with it, 16 pages for one exit;
 * those the program has not touched yet are made here (the program's memory is the guest's: Linux backs it with 2 MiB at once).
 * Nothing here has to work: what does not is left for its own fault */
#define AROUND 16
static void npt_around(struct kvm_vcpu *v, struct kvm_slot *s, uint64_t gfn)
{
    struct kvm_vm *vm = v->vm;
    struct mm *mm = vm->mm;
    int ro = (s->flags & KVM_MEM_READONLY) != 0;
    uint64_t pa[AROUND], g0 = gfn & ~(uint64_t)(AROUND - 1), have = 0;
    for (int k = 0; k < AROUND; k++) {
        uint64_t g = g0 + (uint64_t)k;
        pa[k] = 0;
        if (g == gfn || g - s->gfn >= s->npages) continue;
        uint64_t ua = s->uaddr + ((g - s->gfn) << 12);
        for (int tries = 0; tries < 2 && !pa[k]; tries++) {
            kspin_lock(&mm->lock);
            uint64_t *pte = pte_walk(mm, ua, 0), e = pte ? *pte : 0;
            if ((e & PTE_P) && (e & PTE_US) && (e & PTE_RW) && pm_frame(e & PTE_ADDR)) {
                pa[k] = e & PTE_ADDR;
                pm_get(pa[k]);
                have++;
            }
            kspin_unlock(&mm->lock);
            if (!pa[k] && (tries || vm_fault(mm, ua, 6, 0))) break;
        }
    }
    if (!have) return;
    kspin_lock(&vm->lock);
    uint64_t *l = npt_leaf(vm, g0, 1);
    for (int k = 0; k < AROUND; k++) {
        if (!pa[k] || !l || l[k]) continue;
        uint64_t n = pa[k] | kops->pt_leaf;
        if (ro || s->dirty) n &= ~2ull;
        __atomic_store_n(&l[k], n, __ATOMIC_SEQ_CST);
        vm->pages++;
        pa[k] = 0;
    }
    kspin_unlock(&vm->lock);
    for (int k = 0; k < AROUND; k++) if (pa[k]) pm_free(pa[k]);
}

static int npt_map(struct kvm_vcpu *v, uint64_t gpa, int write)
{
    struct kvm_vm *vm = v->vm;
    struct mm *mm = vm->mm;
    uint64_t gfn = gpa >> 12, pa = 0;
    struct kvm_slot *s = slot_find(v, gfn);
    if (!s) return KVM_MEM_MMIO;
    int ro = (s->flags & KVM_MEM_READONLY) != 0;
    if (write && ro) return KVM_MEM_MMIO;
    uint64_t ua = s->uaddr + ((gfn - s->gfn) << 12);
    int rd = 0;                                 /* the program itself can only read it.  Else it must have the page for itself first, also
                                                 * when the guest only reads: its next write would copy it, and the guest had the old one */
    for (int tries = 0; !pa; tries++) {
        kspin_lock(&mm->lock);
        uint64_t *pte = pte_walk(mm, ua, 0), e = pte ? *pte : 0;
        if ((e & PTE_P) && (e & PTE_US) && (rd || (e & PTE_RW)) && pm_frame(e & PTE_ADDR)) {
            pa = e & PTE_ADDR;
            pm_get(pa);                         /* the tables' own reference: swap and the mover leave it alone */
        }
        kspin_unlock(&mm->lock);
        if (pa) break;
        int f = tries > 3 ? -EAGAIN : vm_fault(mm, ua, rd ? 4 : 6, 0);
        if (f && f != -EAGAIN && ro && !rd) { rd = 1; continue; }
        if (f) {
            need(v, NEED_PAGE, ua, !rd);
            return KVM_MEM_NEED;
        }
    }
    int r = KVM_MEM_OK, fresh = 0;
    kspin_lock(&vm->lock);
    uint64_t *l = npt_leaf(vm, gfn, 1);
    if (!l) {
        need(v, NEED_PAGE, ua, !ro);            /* out of frames: the slow path may wait for one */
        r = KVM_MEM_NEED;
    } else {
        uint64_t n = pa | kops->pt_leaf;
        if (ro || (s->dirty && !write)) n &= ~2ull;
        if (*l && (*l & PTE_ADDR) != pa) {      /* the program has another page there now */
            need(v, NEED_REMAP, gfn, 0);
            r = KVM_MEM_NEED;
        } else {
            if (*l) { n |= *l & 2; pm_free(pa); }
            else { vm->pages++; fresh = 1; }
            __atomic_store_n(l, n, __ATOMIC_SEQ_CST);
            pa = 0;
            if (write && s->dirty) {            /* QEMU watches this memory (its picture): the neighbours that are there count as written too, else a guest
                                                 * that draws its whole screen comes here for each of its 2000 pages in every frame */
                uint64_t g0 = gfn & ~(uint64_t)(AROUND - 1);
                l -= gfn - g0;
                for (uint64_t g = g0; g < g0 + AROUND; g++, l++) {
                    if (g != gfn && (g < s->gfn || g - s->gfn >= s->npages || !*l || (*l & 2))) continue;      /* one that is there is the program's own to write (npt_around) */
                    if (g != gfn) __atomic_or_fetch(l, 2, __ATOMIC_SEQ_CST);
                    __atomic_or_fetch(&s->dirty[(g - s->gfn) >> 6], 1ull << ((g - s->gfn) & 63), __ATOMIC_SEQ_CST);
                }
            }
        }
    }
    kspin_unlock(&vm->lock);
    if (pa) pm_free(pa);
    if (fresh) npt_around(v, s, gfn);
    return r;
}

int kvm_gpa_ptr(struct kvm_vcpu *v, uint64_t gpa, int write, void **p)
{
    for (int i = 0; i < 2; i++) {
        uint64_t *l = npt_leaf(v->vm, gpa >> 12, 0), e = l ? __atomic_load_n(l, __ATOMIC_SEQ_CST) : 0;
        if ((e & 1) && (!write || (e & 2))) {
            *p = (void *)(uintptr_t)((e & PTE_ADDR) | (gpa & 0xFFF));
            return KVM_MEM_OK;
        }
        if (i) break;
        int r = npt_map(v, gpa, write);
        if (r) return r;
    }
    return KVM_MEM_MMIO;
}

/* ------------------------------------------------------------ registers, exceptions */
void kvm_skip(struct kvm_vcpu *v, int len)
{
    v->rip += (uint64_t)len;
    if (!(v->s.cr0 & X_CR0_PE)) v->rip &= 0xFFFFFFFFull;
    v->ev.shadow = 0;
    v->dirty |= KVD_REGS;
}

void kvm_inject(struct kvm_vcpu *v, int nr, int has_err, uint32_t err)
{
    struct kvm_ev *e = &v->ev;
    if (e->exc) {                               /* a second one: a double fault, or the end */
        int o = e->exc_nr;
        int c1 = o == 0 || (o >= 10 && o <= 13), c2 = nr == 0 || (nr >= 10 && nr <= 13);
        if (o == 8) { v->x.hw = 8; v->ev.exc_nr = 0xFF; return; }          /* the session says shutdown */
        if ((c1 && c2) || (o == 14 && (c2 || nr == 14))) { nr = 8; has_err = 1; err = 0; }
    }
    if (!(v->s.cr0 & X_CR0_PE)) has_err = 0;    /* real mode pushes none */
    e->exc = 1;
    e->exc_nr = (uint8_t)nr;
    e->exc_has_err = (uint8_t)has_err;
    e->exc_err = err;
    e->soft_len = 0;
}

struct kvm_cpuid_entry2 *kvm_cpuid_find(struct kvm_vcpu *v, uint32_t fn, uint32_t idx)
{
    for (int i = 0; i < v->ncpuid; i++) {
        struct kvm_cpuid_entry2 *e = &v->cpuid[i];
        if (e->function == fn && (!(e->flags & KVM_CPUID_FLAG_SIGNIFCANT_INDEX) || e->index == idx)) return e;
    }
    return 0;
}
static uint32_t gcpuid(struct kvm_vcpu *v, uint32_t fn, uint32_t idx, int reg)
{
    struct kvm_cpuid_entry2 *e = kvm_cpuid_find(v, fn, idx);
    return !e ? 0 : reg == 0 ? e->eax : reg == 1 ? e->ebx : reg == 2 ? e->ecx : e->edx;
}

static uint64_t cr4_allowed(struct kvm_vcpu *v)
{
    uint64_t ok = 0x7FF;                        /* VME .. OSXMMEXCPT */
    uint32_t c = gcpuid(v, 1, 0, 2), b7 = gcpuid(v, 7, 0, 1), c7 = gcpuid(v, 7, 0, 2);
    if (c & (1u << 26)) ok |= X_CR4_OSXSAVE;
    if (c & (1u << 17)) ok |= X_CR4_PCIDE;
    if (b7 & 1) ok |= 0x10000;                  /* FSGSBASE */
    if (b7 & (1u << 7)) ok |= X_CR4_SMEP;
    if (b7 & (1u << 20)) ok |= X_CR4_SMAP;
    if (c7 & (1u << 2)) ok |= 0x800;            /* UMIP */
    ok &= ~0x800ull | ((c7 & (1u << 2)) ? 0x800 : 0);
    return ok;
}

/* 32-bit PAE: the four top entries come from memory.  0, 2 = not yet (the page must come in first) */
static int pdptrs(struct kvm_vcpu *v, uint64_t cr0, uint64_t cr3, uint64_t cr4, uint64_t efer)
{
    if (!(cr0 & X_CR0_PG) || !(cr4 & X_CR4_PAE) || (efer & X_EFER_LMA)) return 0;
    void *p;
    int r = kvm_gpa_ptr(v, cr3 & 0xFFFFFFE0ull, 0, &p);
    if (r == KVM_MEM_NEED) return 2;
    if (r == KVM_MEM_OK) memcpy(v->s.pdptr, p, 32);
    return 0;
}

int kvm_set_cr0(struct kvm_vcpu *v, uint64_t val)
{
    uint64_t old = v->s.cr0, efer = v->s.efer;
    val |= X_CR0_ET;
    if (val >> 32) return 1;
    val &= 0xE005003Full;
    if ((val & X_CR0_NW) && !(val & X_CR0_CD)) return 1;
    if ((val & X_CR0_PG) && !(val & X_CR0_PE)) return 1;
    if ((val & X_CR0_PG) && !(old & X_CR0_PG)) {
        if (v->s.efer & X_EFER_LME) {
            if (!(v->s.cr4 & X_CR4_PAE) || (v->s.seg[S_CS].ar & 0x2000)) return 1;
            efer |= X_EFER_LMA;
        }
    }
    if (!(val & X_CR0_PG) && (old & X_CR0_PG)) {
        if (v->s.cr4 & X_CR4_PCIDE) return 1;
        efer &= ~X_EFER_LMA;
    }
    if (((old ^ val) & X_CR0_PG) && pdptrs(v, val, v->s.cr3, v->s.cr4, efer)) return 2;
    v->s.efer = efer;
    v->s.cr0 = val;
    v->dirty |= KVD_SYS;
    if ((old ^ val) & (X_CR0_PG | X_CR0_WP | X_CR0_PE)) v->tlb_flush = 1;
    return 0;
}
int kvm_set_cr3(struct kvm_vcpu *v, uint64_t val)
{
    int keep = (v->s.cr4 & X_CR4_PCIDE) && (val >> 63);
    if (keep) val &= ~(1ull << 63);
    if (v->s.efer & X_EFER_LMA) { if (val >> 52) return 1; }
    else val &= 0xFFFFFFFFull;
    if (pdptrs(v, v->s.cr0, val, v->s.cr4, v->s.efer)) return 2;
    if (!keep) v->tlb_flush = 1;
    v->s.cr3 = val;
    v->dirty |= KVD_SYS;
    return 0;
}
int kvm_set_cr4(struct kvm_vcpu *v, uint64_t val)
{
    uint64_t old = v->s.cr4;
    if (val & ~cr4_allowed(v)) return 1;
    if ((v->s.efer & X_EFER_LMA) && !(val & X_CR4_PAE)) return 1;
    if ((val & X_CR4_PCIDE) && !(old & X_CR4_PCIDE) && (!(v->s.efer & X_EFER_LMA) || (v->s.cr3 & 0xFFF))) return 1;
    if (old != val && pdptrs(v, v->s.cr0, v->s.cr3, val, v->s.efer)) return 2;
    v->s.cr4 = val;
    v->dirty |= KVD_SYS;
    if (old != val) v->tlb_flush = 1;
    return 0;
}
int kvm_set_efer(struct kvm_vcpu *v, uint64_t val)
{
    uint64_t ok = X_EFER_SCE | X_EFER_LME | X_EFER_LMA | X_EFER_NXE;
    uint32_t a, b, c, d;
    kvm_hcpuid(0x80000001u, 0, &a, &b, &c, &d);
    if (d & (1u << 25)) ok |= 1u << 14;         /* FFXSR (AMD) */
    if (val & ~ok) return 1;
    if ((v->s.cr0 & X_CR0_PG) && ((val ^ v->s.efer) & X_EFER_LME)) return 1;
    val = (val & ~X_EFER_LMA) | (v->s.efer & X_EFER_LMA);
    if ((val ^ v->s.efer) & X_EFER_NXE) v->tlb_flush = 1;
    v->s.efer = val;
    v->dirty |= KVD_SYS;
    return 0;
}

/* ------------------------------------------------------------ MSRs */
static const uint32_t msr_list[] = {
    0x4B564D00, 0x4B564D01, 0x6E0 /* or a machine that is put back never wakes */, 0x10, 0x1B, 0x3B, 0x174, 0x175, 0x176, 0x277, 0x1A0, 0x1D9, 0x8B,
    0xC0000081, 0xC0000082, 0xC0000083, 0xC0000084, 0xC0000102, 0xC0000103,
    0xC0000080, 0xC0000100, 0xC0000101,
};

static const uint32_t msr_feat[] = { 0x8B };    /* the microcode's version: QEMU wants a list that is not empty */

/* 0 done, 1 = #GP / unknown.  host: KVM_GET_MSRS */
static int msr_read(struct kvm_vcpu *v, uint32_t m, uint64_t *val, int host)
{
    *val = 0;
    int lr = lapic_msr(v, m, val, 0, host);
    if (lr < 0) lr = pv_msr(v, m, val, 0, host);
    if (lr >= 0) return lr;
    switch (m) {
    case 0x10: *val = clock_tsc() + v->tsc_off; return 0;
    case 0x3B: *val = 0; return 0;
    case 0x1B: *val = v->apic_base; return 0;
    case 0x17: case 0x2A: case 0x3A: case 0xCD: case 0xE7: case 0xE8: *val = m == 0x3A ? 1 : 0; return 0;
    case 0x8B: *val = 0x100000000ull; return 0;
    case 0xCE: *val = 0; return 0;
    case 0xFE: *val = 0x508; return 0;          /* MTRRcap: 8 variable, fixed, WC */
    case 0x174: *val = v->s.sysenter_cs; return 0;
    case 0x175: *val = v->s.sysenter_esp; return 0;
    case 0x176: *val = v->s.sysenter_eip; return 0;
    case 0x179: *val = 0; return 0;             /* MCG_CAP: no banks */
    case 0x17A: case 0x17B: return 0;
    case 0x186: case 0x187: case 0x198: case 0x199: case 0x19A: case 0x19B: case 0x19C: return host;
    case 0x1A0: *val = v->misc_enable; return 0;
    case 0x1D9: *val = v->s.debugctl; return 0;
    case 0x277: *val = v->s.pat; return 0;
    case 0x2FF: *val = v->mtrr_def; return 0;
    case 0x250: *val = v->mtrr_fix[0]; return 0;
    case 0x258: case 0x259: *val = v->mtrr_fix[1 + m - 0x258]; return 0;
    case 0xC0000080: *val = v->s.efer; return 0;
    case 0xC0000081: *val = v->s.star; return 0;
    case 0xC0000082: *val = v->s.lstar; return 0;
    case 0xC0000083: *val = v->s.cstar; return 0;
    case 0xC0000084: *val = v->s.sfmask; return 0;
    case 0xC0000100: *val = v->s.seg[S_FS].base; return 0;
    case 0xC0000101: *val = v->s.seg[S_GS].base; return 0;
    case 0xC0000102: *val = v->s.kernel_gs_base; return 0;
    case 0xC0000103: *val = v->tsc_aux; return 0;
    case 0x34: *val = v->smi_count; return 0;
    }
    if (m >= 0x200 && m < 0x210) { *val = v->mtrr_var[m - 0x200]; return 0; }
    if (m >= 0x268 && m < 0x270) { *val = v->mtrr_fix[3 + m - 0x268]; return 0; }
    if (m >= 0x400 && m < 0x480) return 0;      /* machine checks: never one */
    if (kops->rdmsr && !kops->rdmsr(v, m, val)) return 0;
    return 1;
}
static int canon(uint64_t a) { return (uint64_t)((int64_t)(a << 16) >> 16) == a; }
static int msr_write(struct kvm_vcpu *v, uint32_t m, uint64_t val, int host)
{
    int lr = lapic_msr(v, m, &val, 1, host);
    if (lr < 0) lr = pv_msr(v, m, &val, 1, host);
    if (lr >= 0) return lr;
    switch (m) {
    case 0x10: if (host) kvm_tsc_set(v, val); else { v->tsc_off = val - clock_tsc(); v->pv_stale = 1; } v->dirty |= KVD_SYS; return 0;
    case 0x3B: case 0x8B: case 0x79: case 0x3A: case 0x34: return 0;
    case 0x1B: v->apic_base = val; return 0;
    case 0x174: v->s.sysenter_cs = val & 0xFFFFFFFF; v->dirty |= KVD_SYS; return 0;
    case 0x175: if (!canon(val)) return 1; v->s.sysenter_esp = val; v->dirty |= KVD_SYS; return 0;
    case 0x176: if (!canon(val)) return 1; v->s.sysenter_eip = val; v->dirty |= KVD_SYS; return 0;
    case 0x179: case 0x17A: case 0x17B: return 0;
    case 0x1A0: v->misc_enable = val; return 0;
    case 0x1D9: return val ? 1 : 0;
    case 0x277:
        for (int i = 0; i < 8; i++) { uint8_t t = (uint8_t)(val >> (8 * i)); if (t > 7 || t == 2 || t == 3) return 1; }
        v->s.pat = val;
        v->dirty |= KVD_SYS;
        return 0;
    case 0x2FF: v->mtrr_def = val; return 0;
    case 0x250: v->mtrr_fix[0] = val; return 0;
    case 0x258: case 0x259: v->mtrr_fix[1 + m - 0x258] = val; return 0;
    case 0xC0000080:
        if (host) {                             /* LMA as given: KVM_SET_SREGS set it already */
            if (val & ~(X_EFER_SCE | X_EFER_LME | X_EFER_LMA | X_EFER_NXE | (1u << 14))) return 1;
            v->s.efer = val;
            v->dirty |= KVD_SYS;
            return 0;
        }
        return kvm_set_efer(v, val);
    case 0xC0000081: v->s.star = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000082: if (!canon(val)) return 1; v->s.lstar = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000083: if (!canon(val)) return 1; v->s.cstar = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000084: v->s.sfmask = val & 0xFFFFFFFF; v->dirty |= KVD_SYS; return 0;
    case 0xC0000100: if (!canon(val)) return 1; v->s.seg[S_FS].base = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000101: if (!canon(val)) return 1; v->s.seg[S_GS].base = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000102: if (!canon(val)) return 1; v->s.kernel_gs_base = val; v->dirty |= KVD_SYS; return 0;
    case 0xC0000103: v->tsc_aux = val & 0xFFFFFFFF; v->dirty |= KVD_SYS; return 0;
    }
    if (m >= 0x200 && m < 0x210) { v->mtrr_var[m - 0x200] = val; return 0; }
    if (m >= 0x268 && m < 0x270) { v->mtrr_fix[3 + m - 0x268] = val; return 0; }
    if (m >= 0x400 && m < 0x480) return 0;
    if (kops->wrmsr && !kops->wrmsr(v, m, val, host)) return 0;
    if (host && !val) return 0;                 /* a reset of something we do not have */
    return 1;
}

/* ------------------------------------------------------------ CPUID */
static void guest_cpuid(struct kvm_vcpu *v)
{
    uint32_t fn = (uint32_t)v->r[R_AX], idx = (uint32_t)v->r[R_CX];
    struct kvm_cpuid_entry2 *e = kvm_cpuid_find(v, fn, idx);
    if (!e && !(fn >= 0x40000000u && fn < 0x40010000u)) {
        /* past the last leaf: Intel answers with the highest basic one; others with zeros */
        struct kvm_cpuid_entry2 *z = kvm_cpuid_find(v, fn & 0x80000000u, 0);
        if (z && fn > z->eax && z->ebx == 0x756E6547u) e = kvm_cpuid_find(v, kvm_cpuid_find(v, 0, 0)->eax, idx);
    }
    uint32_t a = e ? e->eax : 0, b = e ? e->ebx : 0, c = e ? e->ecx : 0, d = e ? e->edx : 0;
    if (fn == 1 && v->lapic && !lapic_hw_on(v)) d &= ~(1u << 9);
    if (fn == 1) c = (c & ~(1u << 27)) | ((v->s.cr4 & X_CR4_OSXSAVE) ? 1u << 27 : 0);
    if (fn == 0xD && idx == 0 && e) {           /* EBX: the size for the XCR0 that is on */
        uint32_t sz = 576;
        for (int i = 2; i < 8; i++)
            if (v->xcr0 & (1u << i)) {
                uint32_t ea, eb, ec, ed;
                kvm_hcpuid(0xD, (uint32_t)i, &ea, &eb, &ec, &ed);
                if (ea + eb > sz) sz = ea + eb;
            }
        b = sz;
    }
    v->r[R_AX] = a; v->r[R_BX] = b; v->r[R_CX] = c; v->r[R_DX] = d;
}

#define B(n) (1u << (n))
static int supported_cpuid(struct kvm_cpuid_entry2 *out, int max)
{
    int n = 0;
    uint32_t a, b, c, d, top, xtop;
    kvm_hcpuid(0, 0, &top, &b, &c, &d);
    kvm_hcpuid(0x80000000u, 0, &xtop, &b, &c, &d);
    if (top > 0xD) top = 0xD;
    if (xtop > 0x80000008u) xtop = xtop >= 0x8000001Eu ? 0x8000001Eu : 0x80000008u;
    for (int part = 0; part < 2; part++) {
        uint32_t f0 = part ? 0x80000000u : 0, f1 = part ? xtop : top;
        for (uint32_t f = f0; f <= f1; f++) {
            int subs = f == 4 ? 8 : f == 0xD ? 8 : f == 0x8000001Du ? 5 : 1;
            for (int s = 0; s < subs; s++) {
                if (n >= max) return -E2BIG;
                struct kvm_cpuid_entry2 *e = &out[n];
                memset(e, 0, sizeof *e);
                kvm_hcpuid(f, (uint32_t)s, &a, &b, &c, &d);
                e->function = f;
                e->index = (uint32_t)s;
                if (subs > 1 || f == 7) e->flags = KVM_CPUID_FLAG_SIGNIFCANT_INDEX;
                switch (f) {
                case 0: a = top; break;
                case 1:
                    b &= 0x0000FF00u;
                    c &= B(0) | B(1) | B(9) | B(12) | B(13) | B(17) | B(19) | B(20) | B(22) | B(23) | B(25) | B(26) | B(28) |
                         B(29) | B(30);
                    if (!host_xcr0) c &= ~(B(26) | B(28) | B(12) | B(29));
                    if (!(host_xcr0 & 4)) c &= ~(B(28) | B(12) | B(29));
                    c |= B(31) | B(21) | B(24); /* a hypervisor; x2APIC and its TSC deadline: kvm_lapic.c */
                    d &= 0x078BFBFFu;
                    break;
                case 2: break;
                case 4: if (!(a & 31) && s) goto skip; a &= 0x3FFFu & ~0u; break;
                case 6: a = 4; b = c = d = 0; break;        /* ARAT */
                case 7:
                    a = 0;
                    b &= B(0) | B(3) | B(5) | B(7) | B(8) | B(9) | B(10) | B(18) | B(19) | B(20) | B(23) | B(24) | B(29) |
                         ((host_xcr0 & 0xE0) ? B(16) | B(17) | B(21) | B(28) | B(30) | B(31) : 0);
                    if (!(host_xcr0 & 4)) b &= ~B(5);
                    c &= B(2) | B(8) | B(9) | B(10) | B(22) | ((host_xcr0 & 0xE0) ? B(1) | B(6) | B(11) | B(12) | B(14) : 0);
                    if (!(host_xcr0 & 4)) c &= ~(B(9) | B(10));
                    d &= B(4) | B(10);
                    break;
                case 0xD:
                    if (!host_xcr0) goto skip;
                    if (s == 0) { a &= (uint32_t)host_xcr0; d = 0; c = host_fpu_size; b = c; }
                    else if (s == 1) { a &= 7; b = c = d = 0; }
                    else if (!(host_xcr0 & (1u << s))) goto skip;
                    else { c = 0; d = 0; }
                    break;
                case 0x80000000u: a = xtop; break;
                case 0x80000001u:
                    c &= B(0) | B(1) | B(5) | B(6) | B(7) | B(8) | B(11) | B(16) | B(21) | B(22);
                    if (!(host_xcr0 & 4)) c &= ~(B(11) | B(16));
                    d &= 0x0183F3FFu | B(11) | B(20) | B(22) | B(25) | B(26) | B(27) | B(29) | B(30) | B(31);
                    break;
                case 0x80000002u: case 0x80000003u: case 0x80000004u: case 0x80000005u: case 0x80000006u: break;
                case 0x80000007u: a = b = c = 0; d &= B(8); break;
                case 0x80000008u:
                    a &= 0xFFFF;
                    if ((a & 0xFF) > KVM_MAX_GPA_BITS) a = (a & 0xFF00) | KVM_MAX_GPA_BITS;
                    b = c = d = 0;                  /* (AMD's features: kvm_svm.c) */
                    break;
                case 0x8000001Du: if (!(a & 31) && s) goto skip; break;
                case 0x8000001Eu: break;
                default: a = b = c = d = 0; break;
                }
                e->eax = a; e->ebx = b; e->ecx = c; e->edx = d;
                if (kops->cpuid) kops->cpuid(e);
                n++;
            skip: ;
            }
        }
    }
    if (n + 2 > max) return -E2BIG;
    memset(&out[n], 0, 2 * sizeof *out);
    out[n].function = 0x40000000u;              /* "KVMKVMKVM", the interface's leaf with no features yet */
    out[n].eax = 0x40000001u;
    out[n].ebx = 0x4B4D564Bu; out[n].ecx = 0x564B4D56u; out[n].edx = 0x4Du;
    n++;
    out[n].function = 0x40000001u;
    out[n].eax = B(0) | B(1) | B(3) | B(24);    /* kvmclock, no waiting after a port, kvmclock as it is today, and stable */
    n++;
    return n;
}

/* ------------------------------------------------------------ KVM_RUN */
static int irq_ok(struct kvm_vcpu *v)           /* could the guest take one now? */
{
    return (v->rflags & X_FL_IF) && !v->ev.shadow && !v->ev.irq && !v->ev.exc && (!v->lapic || lapic_extint(v));
}

static int io_exit(struct kvm_vcpu *v, int in, int size, uint16_t port, uint32_t val)
{
    struct kvm_run *run = v->run;
    run->exit_reason = KVM_EXIT_IO;
    run->io.direction = in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
    run->io.size = (uint8_t)size;
    run->io.port = port;
    run->io.count = 1;
    run->io.data_offset = 4096;
    if (!in) memcpy((uint8_t *)run + 4096, &val, 4);
    return 0;
}

/* ioeventfds: kvm_main's table */
struct ioev { uint64_t addr, match; uint32_t len; uint8_t pio, any; struct pfile *f; };
#define KVM_NIOEV 256
int kvm_ioev_hit(struct kvm_vcpu *v, int pio, uint64_t addr, int len, uint64_t val)
{
    struct ioev *t = v->vm->ioev;
    if (!t) return 0;
    if (len < 8) val &= (1ull << (8 * len)) - 1;
    for (int i = 0; i < KVM_NIOEV; i++)
        if (t[i].f && t[i].pio == pio && t[i].addr == addr && (!t[i].len || t[i].len == (uint32_t)len) &&
            (t[i].any || t[i].match == val)) {
            need(v, NEED_IOEV, (uint64_t)i, 0);
            return 1;
        }
    return 0;
}

enum { RS_USER, RS_AGAIN, RS_NEED, RS_EINTR, RS_HALT };

static void run_out(struct kvm_vcpu *v)
{
    struct kvm_run *run = v->run;
    run->if_flag = (v->rflags & X_FL_IF) != 0;
    run->cr8 = v->cr8;
    run->apic_base = v->apic_base;
    run->ready_for_interrupt_injection = (uint8_t)irq_ok(v);
    run->flags = 0;
}

static int internal_error(struct kvm_vcpu *v, uint32_t sub, uint64_t d0, uint64_t d1)
{
    struct kvm_run *run = v->run;
    run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
    run->internal.suberror = sub;
    run->internal.ndata = 2;
    run->internal.data[0] = d0;
    run->internal.data[1] = d1;
    KLOG_KVM(KLOG_WARN, "virtual CPU %d stops: %s, reason %llx %llx at rip %llx", v->idx,
             sub == 1 ? "an instruction it cannot run for it" : "an exit nobody expects", (unsigned long long)d0,
             (unsigned long long)d1, (unsigned long long)v->rip);
    return RS_USER;
}

/* what the program's answer completes, before the guest goes on: -1 go on, else RS_* */
static int run_complete(struct kvm_vcpu *v)
{
    int p = v->pending_io;
    v->pending_io = PEND_NONE;
    if (p == PEND_PIO_IN) {
        uint32_t d = 0;
        memcpy(&d, (uint8_t *)v->run + 4096, v->x.size);
        if (v->x.size == 1) v->r[R_AX] = (v->r[R_AX] & ~0xFFull) | (d & 0xFF);
        else if (v->x.size == 2) v->r[R_AX] = (v->r[R_AX] & ~0xFFFFull) | (d & 0xFFFF);
        else v->r[R_AX] = d;
    }
    if (p == PEND_EMUL) {
        int r = kvm_emulate_more(v);
        if (r == EM_USER || r == EM_NEED) { v->pending_io = PEND_EMUL; return r == EM_USER ? RS_USER : RS_NEED; }
        if (r == EM_FAIL) return internal_error(v, 1, v->x.hw, v->x.gpa);
    }
    return -1;
}

static int session(struct kvm_vcpu *v, struct percpu *pc, struct uthread *t)
{
    struct kvm_run *run = v->run;
    int rs = -1, r;
    fpu_save_here(t);
    v->halted = 0;
    if (!v->lapic) v->cr8 = run->cr8 & 15;
    else if (!host_apic_known[pc->idx]) {
        host_apic[pc->idx] = (uint8_t)(host_lapic() ? host_lapic()[0x20 / 4] >> 24 : 0);
        host_apic_known[pc->idx] = 1;
    }
    if (kops->begin(v)) {
        run->exit_reason = KVM_EXIT_FAIL_ENTRY;
        run->fail_entry.hardware_entry_failure_reason = v->x.hw;
        run->fail_entry.cpu = (uint32_t)pc->idx;
        KLOG_KVM(KLOG_ERR, "%s could not be switched on on CPU %d (%llx)", kops->name, pc->idx, (unsigned long long)v->x.hw);
        return RS_USER;
    }
    fpu_in(v->fpu);
    if (host_xcr0 && v->xcr0 != host_xcr0) xcr0_set(v->xcr0);
    if (v->lapic) lapic_slept(v);
    if (v->pending_io) rs = run_complete(v);
    if (rs < 0 && run->immediate_exit) rs = RS_EINTR;
    while (rs < 0) {
        pc->user_mm = v->vm->mm;                /* sched_kick and kvm_vm_stop send an IPI to who has one */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint64_t pend = t->sigpend | (uint64_t)*proc_sigpend_ptr(t->p) >> 1;
        if (t->kick || t->up->exiting || t->dead || (pend & ~t->sigmask) || v->vm->stop) {
            rs = (pend & ~t->sigmask) || t->up->exiting ? RS_EINTR : RS_AGAIN;
            break;
        }
        if (run->request_interrupt_window && irq_ok(v)) {
            run->exit_reason = KVM_EXIT_IRQ_WINDOW_OPEN;
            rs = RS_USER;
            break;
        }
        if ((v->pv_stale || v->pv_wall) && pv_update(v)) { rs = RS_NEED; break; }
        if (v->ev.exc && v->ev.exc_nr == 0xFF) {                /* a fault in a double fault */
            v->ev.exc = 0;
            run->exit_reason = KVM_EXIT_SHUTDOWN;
            rs = RS_USER;
            break;
        }
        v->ev.want_window = run->request_interrupt_window && (!v->lapic || lapic_extint(v));
        if (v->lapic) {
            struct lapic *l = v->lapic;
            if (l->eoi_exit) {                  /* a level-triggered one: the program's IOAPIC */
                run->exit_reason = KVM_EXIT_IOAPIC_EOI;
                *(volatile uint8_t *)&run->hw = (uint8_t)(l->eoi_exit - 1);
                l->eoi_exit = 0;
                rs = RS_USER;
                break;
            }
            __atomic_store_n(&l->in_guest, pc->idx + 1, __ATOMIC_SEQ_CST);    /* from here on an IPI says that IRR changed */
            if (!lapic_before(v)) {
                r = v->mp_state != KVM_MP_STATE_HALTED ? 0 : lapic_poll(v, pc, t) ? 1 : lapic_halt(v, pc, t);
                if (r > 0) continue;
                rs = RS_HALT;
                break;
            }
            lapic_arm(v, pc);
            halt_check_owed(pc);                /* kvm_lapic.c: a host interrupt the halt may have taken, within a slice */
        }
        v->n_enter++;
        int x = kops->enter(v);
        if (v->lapic) {
            struct lapic *l = v->lapic;
            __atomic_store_n(&l->in_guest, 0, __ATOMIC_SEQ_CST);
            if (v->cr8 != ((LA(l, LA_TPR) >> 4) & 15)) LA(l, LA_TPR) = (uint32_t)v->cr8 << 4;
        }
        pc->user_mm = 0;
        pc->entries++;
        v->n_exit[x & 31]++;
        switch (x) {
        case KX_AGAIN: case KX_WINDOW: case KX_PAUSE: break;
        case KX_INTR: halt_paid(pc->idx); rs = RS_AGAIN; break;    /* the program takes it: the CPU's loop looks */
        case KX_NMI: rs = RS_AGAIN; break;
        case KX_FAULT:
            if (v->x.gpa >> KVM_MAX_GPA_BITS) goto emul;
            r = npt_map(v, v->x.gpa, v->x.write);
            if (r == KVM_MEM_NEED) rs = RS_NEED;
            if (r == KVM_MEM_MMIO) goto emul;
            break;
        case KX_IO:
            if (v->x.str) goto emul;
            if (!v->x.in) {
                uint32_t val = (uint32_t)v->r[R_AX];
                kvm_skip(v, v->x.insn_len);
                if (kvm_ioev_hit(v, 1, v->x.port, v->x.size, val)) { rs = RS_NEED; break; }
                v->pending_io = PEND_PIO_OUT;
                rs = RS_USER;
                io_exit(v, 0, v->x.size, v->x.port, val);
            } else {
                kvm_skip(v, v->x.insn_len);
                v->pending_io = PEND_PIO_IN;
                rs = RS_USER;
                io_exit(v, 1, v->x.size, v->x.port, 0);
            }
            break;
        case KX_EMUL:
        emul:
            kops->sync(v);
            r = kvm_emulate(v);
            if (r == EM_USER || r == EM_NEED) { v->pending_io = PEND_EMUL; rs = r == EM_USER ? RS_USER : RS_NEED; }
            else if (r == EM_FAIL) rs = internal_error(v, 1, v->x.hw, v->x.gpa);
            break;
        case KX_CPUID:                          /* CR4.OSXSAVE, all it needs of v->s, only ever changes through us */
            guest_cpuid(v);
            kvm_skip(v, v->x.insn_len);
            break;
        case KX_RDMSR: case KX_WRMSR: {
            uint64_t val = (v->r[R_DX] << 32) | (uint32_t)v->r[R_AX];
            uint32_t m = (uint32_t)v->r[R_CX];
            if (m != 0x6E0 && (m >> 8) != 8) kops->sync(v);         /* (the APIC's need nothing of v->s and come often) */
            r = x == KX_RDMSR ? msr_read(v, m, &val, 0) : msr_write(v, m, val, 0);
            if (r) { kvm_gp(v); break; }
            if (x == KX_RDMSR) { v->r[R_AX] = (uint32_t)val; v->r[R_DX] = val >> 32; }
            kvm_skip(v, v->x.insn_len);
            break; }
        case KX_XSETBV: {
            uint64_t val = (v->r[R_DX] << 32) | (uint32_t)v->r[R_AX];
            kops->sync(v);
            if ((uint32_t)v->r[R_CX] || !xcr0_ok(val) || ((v->s.seg[S_SS].ar >> 5) & 3)) { kvm_gp(v); break; }
            v->xcr0 = val;
            xcr0_set(val);
            kvm_skip(v, v->x.insn_len);
            break; }
        case KX_WBINVD: case KX_INVD: case KX_MONITOR: case KX_MWAIT:
            kvm_skip(v, v->x.insn_len);
            break;
        case KX_RDPMC: kvm_gp(v); break;
        case KX_VMCALL:                         /* no hypercalls: -KVM_ENOSYS */
            v->r[R_AX] = (uint64_t)-1000ll;
            kvm_skip(v, v->x.insn_len);
            break;
        case KX_HLT:
            kvm_skip(v, v->x.insn_len);
            if (v->ev.irq && (v->rflags & X_FL_IF)) break;
            if (v->lapic) { v->mp_state = KVM_MP_STATE_HALTED; break; }
            run->exit_reason = KVM_EXIT_HLT;
            rs = RS_USER;
            break;
        case KX_UD: kvm_inject(v, 6, 0, 0); break;
        case KX_DB: case KX_BP:
            run->exit_reason = KVM_EXIT_DEBUG;
            run->debug.arch.exception = x == KX_DB ? 1 : 3;
            run->debug.arch.pc = v->s.seg[S_CS].base + v->rip;
            run->debug.arch.dr6 = v->x.hw2;
            run->debug.arch.dr7 = v->s.dr7;
            rs = RS_USER;
            break;
        case KX_SHUTDOWN:
            run->exit_reason = KVM_EXIT_SHUTDOWN;
            rs = RS_USER;
            break;
        case KX_TPR:
            run->exit_reason = KVM_EXIT_SET_TPR;
            rs = RS_USER;
            break;
        case KX_NEED: rs = RS_NEED; break;
        case KX_FAIL:
            run->exit_reason = KVM_EXIT_FAIL_ENTRY;
            run->fail_entry.hardware_entry_failure_reason = v->x.hw;
            run->fail_entry.cpu = (uint32_t)pc->idx;
            KLOG_KVM(KLOG_WARN, "virtual CPU %d: the processor refuses its state: %llx %llx at rip %llx", v->idx,
                     (unsigned long long)v->x.hw, (unsigned long long)v->x.hw2, (unsigned long long)v->rip);
            rs = RS_USER;
            break;
        default: rs = internal_error(v, 3, (uint64_t)x, v->x.hw); break;
        }
    }
    pc->user_mm = 0;
    if (v->lapic) {
        __atomic_store_n(&lapic_of(v)->in_guest, 0, __ATOMIC_SEQ_CST);
        lapic_disarm(v, pc);
    }
    if (host_xcr0 && v->xcr0 != host_xcr0) xcr0_set(host_xcr0);
    fpu_out(v->fpu);
    kops->end(v);
    v->last_cpu = pc->idx;
    if (rs == RS_EINTR) run->exit_reason = KVM_EXIT_INTR;
    run_out(v);
    return rs;
}

/* ------------------------------------------------------------ which vCPU a thread runs (for the APs, no kernel lock) */
#define NBIND 128
static struct { kspinlock lock; struct uthread *t; int fd; struct kvm_vcpu *v; } bind_tab[NBIND];

static void bind(struct uthread *t, int fd, struct kvm_vcpu *v)
{
    int i = t->tid % NBIND;
    if (v->t == t && v->fd == fd && bind_tab[i].v == v) return;
    if (v->t && bind_tab[v->t_tid % NBIND].v == v) {
        int o = v->t_tid % NBIND;
        kspin_lock(&bind_tab[o].lock);
        if (bind_tab[o].v == v) bind_tab[o].v = 0;
        kspin_unlock(&bind_tab[o].lock);
    }
    kspin_lock(&bind_tab[i].lock);
    bind_tab[i].t = t;
    bind_tab[i].fd = fd;
    bind_tab[i].v = v;
    v->t = t;
    v->t_tid = t->tid;
    v->fd = fd;
    kspin_unlock(&bind_tab[i].lock);
}
static void unbind(struct kvm_vcpu *v)
{
    for (int i = 0; i < NBIND; i++) {
        kspin_lock(&bind_tab[i].lock);
        if (bind_tab[i].v == v) { bind_tab[i].v = 0; bind_tab[i].t = 0; }
        kspin_unlock(&bind_tab[i].lock);
    }
}

/* which machine a program sends interrupts to.  QEMU's devices send one for almost everything they do (KVM_SIGNAL_MSI, a network card one for
 * each packet), and through the thread's kernel task each is two trips to the boot processor.  Everything it needs is safe without the kernel lock
 * (a guest's processors send interrupts to each other the same way), so an AP does it at once. */
#define NMSI 8
static struct { kspinlock lock; struct mm *mm; int fd; struct kvm_vm *vm; } msi_tab[NMSI];

static void msi_bind(struct kvm_vm *vm, int fd)
{
    int k = -1;
    for (int i = 0; i < NMSI; i++) {
        if (msi_tab[i].vm == vm) { k = i; break; }
        if (!msi_tab[i].vm && k < 0) k = i;
    }
    if (k < 0) return;                          /* more machines than places: those go the long way */
    kspin_lock(&msi_tab[k].lock);
    msi_tab[k].mm = vm->mm;
    msi_tab[k].fd = fd;
    msi_tab[k].vm = vm;
    kspin_unlock(&msi_tab[k].lock);
}
static void msi_unbind(struct kvm_vm *vm)
{
    for (int i = 0; i < NMSI; i++) {
        kspin_lock(&msi_tab[i].lock);
        if (msi_tab[i].vm == vm) { msi_tab[i].vm = 0; msi_tab[i].mm = 0; }
        kspin_unlock(&msi_tab[i].lock);
    }
}
static int msi_fast(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    struct kvm_msi m;
    int fd = (int)t->regs.rdi, i = 0, done = 0;
    while (i < NMSI && (msi_tab[i].mm != mm || msi_tab[i].fd != fd)) i++;
    if (i == NMSI || ucopy_in(mm, &m, t->regs.rdx, sizeof m, 0)) return 0;
    kspin_lock(&msi_tab[i].lock);               /* vm_put waits for it */
    if (msi_tab[i].mm == mm && msi_tab[i].fd == fd && msi_tab[i].vm) {
        t->regs.rax = (uint64_t)(int64_t)kvm_msi(msi_tab[i].vm, m.address_lo, m.address_hi, m.data);
        done = 1;
    }
    kspin_unlock(&msi_tab[i].lock);
    return done;
}

static long vcpu_ioctl(struct kvm_vcpu *v, uint32_t req, uint64_t arg, struct mm *mm, int can_block);

/* linux.ko: ioctl(fd, 0xAE..) of a thread on an AP.  1: done (rax set, or the call wound back to run again), 0: the
 * thread's kernel task takes it */
int kvm_fast(struct percpu *pc, struct uthread *t)
{
    int i = t->tid % NBIND, fd = (int)t->regs.rdi;
    uint32_t req = (uint32_t)t->regs.rsi;
    if (req == KVM_SIGNAL_MSI) return msi_fast(t);
    if (!bind_tab[i].v) return 0;
    kspin_lock(&bind_tab[i].lock);
    struct kvm_vcpu *v = bind_tab[i].v;
    if (!v || bind_tab[i].t != t || bind_tab[i].fd != fd || v->need || !kvm_claim(v)) v = 0;
    kspin_unlock(&bind_tab[i].lock);
    if (!v) return 0;
    if (req != KVM_RUN) {
        long r = vcpu_ioctl(v, req, t->regs.rdx, t->up->mm, 0);
        kvm_unclaim(v);
        if (r == -EAGAIN) return 0;
        t->regs.rax = (uint64_t)r;
        return 1;
    }
    int rs = session(v, pc, t);
    if (rs == RS_HALT) {
        uint64_t due = lapic_of(v)->timer;
        if (!v->halt_at) v->halt_at = clock_ns();
        v->halted = 1;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        kvm_unclaim(v);
        if (v->run->immediate_exit || !ux_park_halt) rs = RS_EINTR;
        else {
            t->regs.rip -= 2;                   /* whoever wakes it starts the call again */
            int p = ux_park_halt(t, due, lapic_ready, v);
            if (p > 0) { halt_paid(pc->idx); return 2; }  /* parked: the CPU's loop looks (sched_ap_run) */
            if (!p) return 1;
            t->regs.rip += 2;
            rs = RS_EINTR;
        }
        v->run->exit_reason = KVM_EXIT_INTR;
    } else kvm_unclaim(v);
    if (rs == RS_NEED) { halt_paid(pc->idx); return 0; }      /* the thread leaves this CPU's thread loop: it looks */
    if (rs == RS_AGAIN) { t->regs.rip -= 2; return 1; }        /* rax is still the call's number */
    t->regs.rax = rs == RS_EINTR ? (uint64_t)(int64_t)-EINTR : 0;
    if (rs == RS_USER) v->n_user++;
    return 1;
}

/* KVM_RUN in the thread's kernel task: what the fast way could not do, then back to it (-EINTR: the call runs again) */
static long run_slow(struct kvm_vcpu *v, struct uthread *t)
{
    struct kvm_vm *vm = v->vm;
    if (t->up->mm != vm->mm) return -EIO;
    bind(t, (int)t->regs.rdi, v);
    int nd = v->need;
    v->need = NEED_NONE;
    if (nd == NEED_PAGE) {
        int r = vm_fault(vm->mm, v->need_addr, v->need_write ? 6 : 4, 1);
        if (r && r != -EAGAIN) {
            KLOG_KVM(KLOG_WARN, "the guest's memory at %llx is not the program's (%d)", (unsigned long long)v->need_addr, r);
            return r == -ENOMEM ? -ENOMEM : -EFAULT;
        }
        uint64_t pa = pm_alloc(FR_PT, 1);       /* the tables may have been what lacked a frame */
        if (!pa) return -ENOMEM;
        pm_free(pa);
    } else if (nd == NEED_REMAP) {
        kvm_vm_stop(vm);
        npt_zap(vm, v->need_addr, 1, 0);
        kvm_vm_go(vm);
    } else if (nd == NEED_IOEV) {
        struct ioev *e = vm->ioev ? (struct ioev *)vm->ioev + (v->need_addr % KVM_NIOEV) : 0;
        void *o = 0;
        const struct kobj_ops *ops = e && e->f ? proc_pfile_ops(e->f, &o) : 0;
        uint64_t one = 1;
        if (ops && ops->write) ops->write(o, &one, 8, O_NONBLOCK);
    }
    if (sched_ap_count() > 0) {
        v->run->exit_reason = KVM_EXIT_INTR;
        return -EINTR;
    }
    /* a computer with one CPU: here, a session at a time; interrupts wait for the way back to the program */
    if (!kvm_claim(v)) return -EINTR;
    int rs = session(v, &percpu[0], t);
    kvm_unclaim(v);
    if (rs == RS_USER) { v->n_user++; return 0; }
    if (rs == RS_HALT) task_sleep_ms(1);
    v->run->exit_reason = KVM_EXIT_INTR;
    return -EINTR;
}

/* ------------------------------------------------------------ a vCPU's ioctls */
static void seg_out(struct kvm_segment *o, const struct kvm_seg *s)
{
    memset(o, 0, sizeof *o);
    o->base = s->base; o->limit = s->limit; o->selector = s->sel;
    o->type = s->ar & 15; o->s = (s->ar >> 4) & 1; o->dpl = (s->ar >> 5) & 3; o->present = (s->ar >> 7) & 1;
    o->avl = (s->ar >> 12) & 1; o->l = (s->ar >> 13) & 1; o->db = (s->ar >> 14) & 1; o->g = (s->ar >> 15) & 1;
    o->unusable = s->unus;
}
static void seg_in(struct kvm_seg *s, const struct kvm_segment *o)
{
    s->base = o->base; s->limit = o->limit; s->sel = o->selector;
    s->ar = (uint16_t)((o->type & 15) | (o->s & 1) << 4 | (o->dpl & 3) << 5 | (o->present & 1) << 7 | (o->avl & 1) << 12 |
                       (o->l & 1) << 13 | (o->db & 1) << 14 | (o->g & 1) << 15);
    s->unus = o->unusable || !o->present;
}
static void sregs_out(struct kvm_vcpu *v, struct kvm_sregs *s)
{
    memset(s, 0, sizeof *s);
    seg_out(&s->cs, &v->s.seg[S_CS]); seg_out(&s->ds, &v->s.seg[S_DS]); seg_out(&s->es, &v->s.seg[S_ES]);
    seg_out(&s->fs, &v->s.seg[S_FS]); seg_out(&s->gs, &v->s.seg[S_GS]); seg_out(&s->ss, &v->s.seg[S_SS]);
    seg_out(&s->tr, &v->s.seg[S_TR]); seg_out(&s->ldt, &v->s.seg[S_LDT]);
    s->gdt.base = v->s.gdt_base; s->gdt.limit = (uint16_t)v->s.gdt_limit;
    s->idt.base = v->s.idt_base; s->idt.limit = (uint16_t)v->s.idt_limit;
    s->cr0 = v->s.cr0; s->cr2 = v->s.cr2; s->cr3 = v->s.cr3; s->cr4 = v->s.cr4; s->cr8 = v->cr8;
    s->efer = v->s.efer; s->apic_base = v->apic_base;
}
static int sregs_in(struct kvm_vcpu *v, const struct kvm_sregs *s)
{
    if ((s->cr0 >> 32) || ((s->cr0 & X_CR0_PG) && !(s->cr0 & X_CR0_PE))) return -EINVAL;
    if ((s->cr0 & X_CR0_NW) && !(s->cr0 & X_CR0_CD)) return -EINVAL;
    if (s->efer & ~(X_EFER_SCE | X_EFER_LME | X_EFER_LMA | X_EFER_NXE | (1ull << 14))) return -EINVAL;
    if ((s->efer & X_EFER_LMA) && (!(s->cr0 & X_CR0_PG) || !(s->cr4 & X_CR4_PAE) || !(s->efer & X_EFER_LME))) return -EINVAL;
    if ((s->efer & X_EFER_LME) && (s->cr0 & X_CR0_PG) && !(s->efer & X_EFER_LMA)) return -EINVAL;
    if (s->cr4 & ~(v->ncpuid ? cr4_allowed(v) : 0x3707FFull)) return -EINVAL;
    if (s->cr3 >> 52 || !canon(s->gdt.base) || !canon(s->idt.base)) return -EINVAL;
    const struct kvm_segment *g[] = { &s->es, &s->cs, &s->ss, &s->ds, &s->fs, &s->gs, &s->tr, &s->ldt };
    for (int i = 0; i < S_N; i++) if (!canon(g[i]->base)) return -EINVAL;
    for (int i = 0; i < S_N; i++) seg_in(&v->s.seg[i], g[i]);
    v->s.gdt_base = s->gdt.base; v->s.gdt_limit = s->gdt.limit;
    v->s.idt_base = s->idt.base; v->s.idt_limit = s->idt.limit;
    v->s.cr0 = (s->cr0 & 0xE005003Full) | X_CR0_ET;
    v->s.cr2 = s->cr2; v->s.cr3 = s->cr3; v->s.cr4 = s->cr4; v->s.efer = s->efer;
    v->cr8 = s->cr8 & 15;
    v->run->cr8 = v->cr8;
    v->apic_base = s->apic_base;
    v->dirty |= KVD_SYS;
    v->tlb_flush = 1;
    return 0;
}

#define UIN(p, n)  do { int r_ = ucopy_in(mm, (p), arg, (n), can_block); if (r_) return r_ == -EAGAIN ? r_ : -EFAULT; } while (0)
#define UOUT(p, n) do { int r_ = ucopy_out(mm, arg, (p), (n), can_block); if (r_) return r_ == -EAGAIN ? r_ : -EFAULT; } while (0)

static void vcpu_sync(struct kvm_vcpu *v) { if (v->s_stale) kops->sync(v); }

/* the vCPU is claimed.  can_block 0: on an AP, -EAGAIN sends the thread to its kernel task */
static long vcpu_ioctl(struct kvm_vcpu *v, uint32_t req, uint64_t arg, struct mm *mm, int can_block)
{
    static const uint8_t ord[16] = { R_AX, R_BX, R_CX, R_DX, R_SI, R_DI, R_SP, R_BP, R_8, R_9, R_10, R_11, R_12, R_13, R_14, R_15 };
    switch (req) {
    case KVM_GET_REGS: {
        uint64_t k[18];
        for (int i = 0; i < 16; i++) k[i] = v->r[ord[i]];
        k[16] = v->rip; k[17] = v->rflags;
        UOUT(k, sizeof k);
        return 0; }
    case KVM_SET_REGS: {
        uint64_t k[18];
        UIN(k, sizeof k);
        if (v->pending_io == PEND_EMUL && k[16] != v->rip) v->pending_io = PEND_NONE;     /* a reset in the middle of it */
        for (int i = 0; i < 16; i++) v->r[ord[i]] = k[i];
        v->rip = k[16];
        v->rflags = (k[17] & 0x3F7FD5ull) | 2;
        v->ev.exc = 0;                          /* as Linux: what waited belonged to the old registers */
        v->dirty |= KVD_REGS;
        return 0; }
    case KVM_GET_SREGS: {
        struct kvm_sregs s;
        vcpu_sync(v);
        sregs_out(v, &s);
        if (v->ev.irq && !v->ev.irq_soft) s.interrupt_bitmap[v->ev.irq_nr / 64] |= 1ull << (v->ev.irq_nr % 64);
        UOUT(&s, sizeof s);
        return 0; }
    case KVM_SET_SREGS: {
        struct kvm_sregs s;
        UIN(&s, sizeof s);
        vcpu_sync(v);
        int r = sregs_in(v, &s);
        if (r) return r;
        for (int i = 0; i < 256; i++)
            if (s.interrupt_bitmap[i / 64] & (1ull << (i % 64))) { v->ev.irq = 1; v->ev.irq_nr = (uint8_t)i; v->ev.irq_soft = 0; }
        return 0; }
    case KVM_INTERRUPT: {
        uint32_t n;
        UIN(&n, 4);
        if (n > 255) return -EINVAL;
        if (v->ev.irq) return -EEXIST;
        if (v->mp_state == KVM_MP_STATE_HALTED) v->mp_state = KVM_MP_STATE_RUNNABLE;
        v->ev.irq = 1; v->ev.irq_nr = (uint8_t)n; v->ev.irq_soft = 0;
        return 0; }
    case KVM_NMI: v->ev.nmi = 1; return 0;
    case KVM_GET_LAPIC: {
        uint32_t r[256];
        if (!v->lapic) return -EINVAL;
        lapic_state_out(v, r);
        UOUT(r, sizeof r);
        return 0; }
    case KVM_SET_LAPIC: {
        uint32_t r[256];
        if (!v->lapic) return -EINVAL;
        UIN(r, sizeof r);
        lapic_state_in(v, r);
        return 0; }
    case KVM_GET_MP_STATE: { UOUT(&v->mp_state, 4); return 0; }
    case KVM_SET_MP_STATE: { uint32_t m; UIN(&m, 4); if (m > 4) return -EINVAL; v->mp_state = m; return 0; }
    case KVM_GET_VCPU_EVENTS: {
        struct kvm_vcpu_events e;
        vcpu_sync(v);
        memset(&e, 0, sizeof e);
        e.exception.injected = v->ev.exc && v->ev.exc_nr != 0xFF;
        e.exception.nr = v->ev.exc_nr;
        e.exception.has_error_code = v->ev.exc_has_err;
        e.exception.error_code = v->ev.exc_err;
        e.interrupt.injected = v->ev.irq;
        e.interrupt.nr = v->ev.irq_nr;
        e.interrupt.soft = v->ev.irq_soft;
        e.interrupt.shadow = v->ev.shadow;
        e.nmi.pending = v->ev.nmi;
        e.nmi.masked = v->ev.nmi_masked;
        e.flags = KVM_VCPUEVENT_VALID_NMI_PENDING | KVM_VCPUEVENT_VALID_SHADOW;
        UOUT(&e, sizeof e);
        return 0; }
    case KVM_SET_VCPU_EVENTS: {
        struct kvm_vcpu_events e;
        UIN(&e, sizeof e);
        if (e.exception.injected && (e.exception.nr > 31 || e.exception.nr == 2)) return -EINVAL;
        vcpu_sync(v);
        v->ev.exc = e.exception.injected != 0;
        v->ev.exc_nr = e.exception.nr;
        v->ev.exc_has_err = e.exception.has_error_code != 0;
        v->ev.exc_err = e.exception.error_code;
        v->ev.irq = e.interrupt.injected != 0;
        v->ev.irq_nr = e.interrupt.nr;
        v->ev.irq_soft = e.interrupt.soft != 0;
        if (e.flags & KVM_VCPUEVENT_VALID_SHADOW) v->ev.shadow = e.interrupt.shadow & 3;
        if (e.flags & KVM_VCPUEVENT_VALID_NMI_PENDING) v->ev.nmi = e.nmi.pending != 0;
        v->ev.nmi_masked = e.nmi.masked != 0;
        v->dirty |= KVD_REGS | KVD_SYS;
        return 0; }
    case KVM_GET_DEBUGREGS: {
        struct kvm_debugregs d;
        vcpu_sync(v);
        memset(&d, 0, sizeof d);
        memcpy(d.db, v->s.dr, 32);
        d.dr6 = v->s.dr6;
        d.dr7 = v->s.dr7;
        UOUT(&d, sizeof d);
        return 0; }
    case KVM_SET_DEBUGREGS: {
        struct kvm_debugregs d;
        UIN(&d, sizeof d);
        if (d.flags || d.dr6 >> 32 || d.dr7 >> 32) return -EINVAL;
        vcpu_sync(v);
        memcpy(v->s.dr, d.db, 32);
        v->s.dr6 = d.dr6 | 0xFFFF0FF0u;
        v->s.dr7 = (d.dr7 & 0xFFFF2BFFu) | 0x400;
        v->dirty |= KVD_SYS;
        return 0; }
    case KVM_GET_FPU: {
        struct kvm_fpu f;
        memset(&f, 0, sizeof f);
        memcpy(&f.fcw, v->fpu, 2); memcpy(&f.fsw, v->fpu + 2, 2); f.ftwx = v->fpu[4];
        memcpy(&f.last_opcode, v->fpu + 6, 2); memcpy(&f.last_ip, v->fpu + 8, 8); memcpy(&f.last_dp, v->fpu + 16, 8);
        memcpy(&f.mxcsr, v->fpu + 24, 4); memcpy(f.fpr, v->fpu + 32, 128); memcpy(f.xmm, v->fpu + 160, 256);
        UOUT(&f, sizeof f);
        return 0; }
    case KVM_SET_FPU: {
        struct kvm_fpu f;
        UIN(&f, sizeof f);
        memcpy(v->fpu, &f.fcw, 2); memcpy(v->fpu + 2, &f.fsw, 2); v->fpu[4] = f.ftwx; v->fpu[5] = 0;
        memcpy(v->fpu + 6, &f.last_opcode, 2); memcpy(v->fpu + 8, &f.last_ip, 8); memcpy(v->fpu + 16, &f.last_dp, 8);
        memcpy(v->fpu + 24, &f.mxcsr, 4); memcpy(v->fpu + 32, f.fpr, 128); memcpy(v->fpu + 160, f.xmm, 256);
        if (host_xcr0) v->fpu[512] |= 3;
        fpu_sanitize(v->fpu);
        return 0; }
    case KVM_GET_XSAVE: case KVM_GET_XSAVE2: UOUT(v->fpu, 4096); return 0;
    case KVM_SET_XSAVE: {
        int r = ucopy_in(mm, v->fpu, arg, 4096, can_block);
        if (r == -EAGAIN) return r;             /* half of it may be in: the call comes again and brings all */
        if (r) memset(v->fpu + 512, 0, 64);
        fpu_sanitize(v->fpu);
        if (host_xcr0) { uint64_t bv; memcpy(&bv, v->fpu + 512, 8); bv &= host_xcr0; memcpy(v->fpu + 512, &bv, 8); }
        return r ? -EFAULT : 0; }
    case KVM_GET_XCRS: {
        struct kvm_xcrs x;
        memset(&x, 0, sizeof x);
        x.nr_xcrs = host_xcr0 ? 1 : 0;
        x.xcrs[0].value = v->xcr0;
        UOUT(&x, sizeof x);
        return 0; }
    case KVM_SET_XCRS: {
        struct kvm_xcrs x;
        UIN(&x, sizeof x);
        if (x.nr_xcrs > KVM_MAX_XCRS || x.flags) return -EINVAL;
        for (uint32_t i = 0; i < x.nr_xcrs; i++)
            if (x.xcrs[i].xcr == 0) { if (!xcr0_ok(x.xcrs[i].value)) return -EINVAL; v->xcr0 = x.xcrs[i].value; }
        return 0; }
    case KVM_GET_MSRS: case KVM_SET_MSRS: {
        uint32_t n;
        struct kvm_msr_entry e;
        UIN(&n, 4);
        if (n > 512) return -E2BIG;
        vcpu_sync(v);
        uint64_t base = arg + 8;
        for (uint32_t i = 0; i < n; i++) {
            arg = base + (uint64_t)i * sizeof e;
            UIN(&e, sizeof e);
            if (req == KVM_SET_MSRS) { if (msr_write(v, e.index, e.data, 1)) return i; }
            else {
                uint64_t d;
                if (msr_read(v, e.index, &d, 1)) return i;
                e.data = d;
                UOUT(&e, sizeof e);
            }
        }
        return n; }
    case KVM_SET_CPUID2: {
        uint32_t n;
        UIN(&n, 4);
        if (n > 256) return -E2BIG;
        struct kvm_cpuid_entry2 *c = kmalloc(n * sizeof *c + 1);
        if (!c) return -ENOMEM;
        int r = ucopy_in(mm, c, arg + 8, n * sizeof *c, can_block);
        if (r) { kmfree(c); return r == -EAGAIN ? r : -EFAULT; }
        vcpu_sync(v);
        kmfree(v->cpuid);
        v->cpuid = c;
        v->ncpuid = (int)n;
        v->dirty |= KVD_SYS;
        return 0; }
    case KVM_GET_CPUID2: {
        uint32_t n;
        UIN(&n, 4);
        if ((int)n < v->ncpuid) return -E2BIG;
        n = (uint32_t)v->ncpuid;
        UOUT(&n, 4);
        arg += 8;
        UOUT(v->cpuid, n * sizeof *v->cpuid);
        return 0; }
    case KVM_GET_TSC_KHZ: return (long)(clock_tsc_hz() / 1000);
    case KVM_SET_TSC_KHZ: {                     /* no scaling: only what the computer has */
        uint64_t k = clock_tsc_hz() / 1000;
        return !arg || (arg > k - k / 400 && arg < k + k / 400) ? 0 : -EINVAL; }
    case KVM_SET_SIGNAL_MASK: return 0;         /* programs use immediate_exit (KVM_CAP_IMMEDIATE_EXIT) */
    case KVM_SET_GUEST_DEBUG: {
        struct kvm_guest_debug g;
        UIN(&g, sizeof g);
        vcpu_sync(v);
        v->guest_debug = g.control;
        v->dirty |= KVD_SYS;
        return 0; }
    case KVM_X86_SETUP_MCE: case KVM_TPR_ACCESS_REPORTING: case KVM_SET_VAPIC_ADDR: case KVM_KVMCLOCK_CTRL: return 0;
    case KVM_ENABLE_CAP: return -EINVAL;
    case KVM_TRANSLATE: return -EINVAL;
    }
    return -ENOTTY;
}

/* ------------------------------------------------------------ making and freeing */
static void vm_put(struct kvm_vm *vm)
{
    if (--vm->refs) return;
    msi_unbind(vm);
    for (struct kvm_vm **q = &kvm_vms; *q; q = &(*q)->next) if (*q == vm) { *q = vm->next; break; }
    kvm_irqs_free(vm);
    kops->vm_free(vm);
    if (vm->root) npt_free(vm->root, 3);
    struct ioev *e = vm->ioev;
    for (int i = 0; e && i < KVM_NIOEV; i++) if (e[i].f) proc_pfile_put(e[i].f);
    kmfree(e);
    for (int i = 0; i < vm->nslots; i++) kmfree(vm->slot[i].dirty);
    KLOG_KVM(KLOG_INFO, "a machine is gone");
    kmfree(vm);
    kvm_nvms--;
    mod_put(kvm_self);
}

static void vcpu_reset(struct kvm_vcpu *v)
{
    struct kvm_sys *s = &v->s;
    for (int i = 0; i < S_N; i++) { s->seg[i].limit = 0xFFFF; s->seg[i].ar = 0x93; }
    s->seg[S_CS].sel = 0xF000; s->seg[S_CS].base = 0xFFFF0000ull; s->seg[S_CS].ar = 0x9B;
    s->seg[S_TR].ar = 0x8B;
    s->seg[S_LDT].ar = 0x82;
    s->gdt_limit = s->idt_limit = 0xFFFF;
    s->cr0 = 0x60000010ull;
    s->dr6 = 0xFFFF0FF0u; s->dr7 = 0x400;
    s->pat = 0x0007040600070406ull;
    v->rip = 0xFFF0; v->rflags = 2; v->r[R_DX] = 0x600;
    v->xcr0 = 1;
    v->apic_base = 0xFEE00000ull | 0x800 | (v->id ? 0 : 0x100);
    v->misc_enable = 1;
    memset(v->fpu, 0, 4096);
    v->fpu[0] = 0x7F; v->fpu[1] = 3;            /* FCW 0x37F */
    v->fpu[24] = 0x80; v->fpu[25] = 0x1F;       /* MXCSR */
    v->dirty = KVD_ALL;
    v->tlb_flush = 1;
    v->last_cpu = -1;
}

static void vcpu_free(struct kvm_vcpu *v)
{
    struct kvm_vm *vm = v->vm;
    unbind(v);
    kvm_vm_stop(vm);
    if (v->running) { KLOG_KVM(KLOG_ERR, "virtual CPU %d is left behind", v->idx); kvm_vm_go(vm); return; }
    vm->vcpu[v->idx] = 0;
    msi_unbind(vm);                             /* after that line: no msi_fast has v any more; the next interrupt binds again */
    kvm_vm_go(vm);
    KLOG_KVM(KLOG_INFO, "virtual CPU %d: %llu entries, %llu exits to the program; faults %llu, ports %llu, interrupts %llu, halts %llu",
             v->idx, (unsigned long long)v->n_enter, (unsigned long long)v->n_user, (unsigned long long)v->n_exit[KX_FAULT],
             (unsigned long long)v->n_exit[KX_IO], (unsigned long long)v->n_exit[KX_INTR], (unsigned long long)v->n_exit[KX_HLT]);
    kops->vcpu_free(v);
    kmfree(v->lapic);
    kmfree(v->cpuid);
    kmfree(v->emul);
    if (v->fpu_mem) pm_free((uint64_t)(uintptr_t)v->fpu_mem);
    if (v->run_pa) { pm_free(v->run_pa); pm_free(v->run_pa + 4096); }
    kmfree(v);
    vm_put(vm);
}

static int new_fd(int kind, void *obj)
{
    fd_pending = obj;
    fd_pending_kind = kind;
    int fd = p_open("/dev/.kvmfd", O_RDWR, 0);
    if (fd_pending) {
        fd_pending = 0;
        if (fd >= 0) fd = -EIO;
        if (kind == KF_VM) vm_put(obj);
        else vcpu_free(obj);
    }
    if (fd >= 0) proc_fd_cloexec(fd, 1);
    return fd;
}

static long create_vm(uint64_t type, struct mm *mm)
{
    if (type) return -EINVAL;
    struct kvm_vm *vm = kzalloc(sizeof *vm);
    if (!vm) return -ENOMEM;
    uint64_t pa = pm_alloc(FR_PT, 1);
    if (!pa) { kmfree(vm); return -ENOMEM; }
    vm->root = (uint64_t *)(uintptr_t)pa;
    vm->mm = mm;
    vm->refs = 1;
    int r = kops->vm_init(vm);
    if (r) { pm_free(pa); kmfree(vm); return r; }
    kvm_clock_set(vm, 0);
    vm->next = kvm_vms;
    kvm_vms = vm;
    kvm_nvms++;
    mod_get(kvm_self);
    KLOG_KVM(KLOG_INFO, "a new machine (%s)", kops->name);
    return new_fd(KF_VM, vm);
}

static long create_vcpu(struct kvm_vm *vm, uint32_t id)
{
    int at = -1;
    if (id > 255) return -EINVAL;
    for (int i = 0; i < KVM_MAX_VCPUS; i++) {
        if (vm->vcpu[i] && vm->vcpu[i]->id == (int)id) return -EEXIST;
        if (!vm->vcpu[i] && at < 0) at = i;
    }
    if (at < 0) return -EINVAL;
    struct kvm_vcpu *v = kzalloc(sizeof *v);
    if (!v) return -ENOMEM;
    v->vm = vm;
    v->id = (int)id;
    v->idx = at;
    v->run_pa = pm_alloc_contig(2);
    v->fpu_mem = (void *)(uintptr_t)pm_alloc(FR_PT, 1);
    if (!v->run_pa || !v->fpu_mem) goto no;
    v->run = (struct kvm_run *)(uintptr_t)v->run_pa;
    v->fpu = v->fpu_mem;
    vcpu_reset(v);
    v->mp_state = KVM_MP_STATE_RUNNABLE;
    kvm_tsc_set(v, 0);
    if (vm->irqs) {
        if (lapic_create(v)) goto no;
        if (id) v->mp_state = KVM_MP_STATE_UNINITIALIZED;
    }
    int r = kops->vcpu_init(v);
    if (r) goto no;
    kvm_vm_stop(vm);
    vm->refs++;
    vm->vcpu[at] = v;
    if (at >= vm->nvcpus) vm->nvcpus = at + 1;
    kvm_vm_go(vm);
    return new_fd(KF_VCPU, v);
no:
    if (v->run_pa) { pm_free(v->run_pa); pm_free(v->run_pa + 4096); }
    if (v->fpu_mem) pm_free((uint64_t)(uintptr_t)v->fpu_mem);
    kmfree(v->lapic);
    kmfree(v);
    return -ENOMEM;
}

/* ------------------------------------------------------------ a machine's ioctls */
static long set_memory(struct kvm_vm *vm, const struct kvm_userspace_memory_region *m)
{
    uint64_t gfn = m->guest_phys_addr >> 12, n = m->memory_size >> 12, *dirty = 0;
    if ((m->slot >> 16) || (m->flags & ~(uint32_t)(KVM_MEM_LOG_DIRTY_PAGES | KVM_MEM_READONLY))) return -EINVAL;
    if ((m->guest_phys_addr | m->memory_size | m->userspace_addr) & 0xFFF) return -EINVAL;
    if (n && (m->guest_phys_addr >> KVM_MAX_GPA_BITS || m->memory_size > (1ull << 40) ||
              (m->guest_phys_addr + m->memory_size) >> KVM_MAX_GPA_BITS ||
              m->userspace_addr >= USER_TOP || m->userspace_addr + m->memory_size > USER_TOP)) return -EINVAL;
    int at = -1;
    for (int i = 0; i < vm->nslots; i++) if (vm->slot[i].id == m->slot) at = i;
    if (!n && at < 0) return -EINVAL;
    if (n && at < 0 && vm->nslots >= KVM_MAX_SLOTS) return -EINVAL;
    for (int i = 0; n && i < vm->nslots; i++)
        if (i != at && gfn < vm->slot[i].gfn + vm->slot[i].npages && vm->slot[i].gfn < gfn + n) return -EEXIST;
    struct kvm_slot *s = at >= 0 ? &vm->slot[at] : 0;
    int same = s && n && s->gfn == gfn && s->npages == n && s->uaddr == m->userspace_addr;
    if (s && n && (s->npages != n || s->uaddr != m->userspace_addr)) return -EINVAL;      /* as Linux: only moved or flags */
    if (same && ((s->flags ^ m->flags) & KVM_MEM_READONLY)) return -EINVAL;
    if (n && (m->flags & KVM_MEM_LOG_DIRTY_PAGES) && !(s && s->dirty)) {
        dirty = kzalloc((size_t)((n + 63) / 64 * 8));
        if (!dirty) return -ENOMEM;
    }
    kvm_vm_stop(vm);
    if (!n) {
        npt_zap(vm, s->gfn, s->npages, 0);
        kmfree(s->dirty);
        *s = vm->slot[--vm->nslots];
        memset(&vm->slot[vm->nslots], 0, sizeof *s);
    } else if (same) {
        if (dirty) { s->dirty = dirty; npt_zap(vm, s->gfn, s->npages, 1); }
        if (!(m->flags & KVM_MEM_LOG_DIRTY_PAGES) && s->dirty) { kmfree(s->dirty); s->dirty = 0; }
        s->flags = m->flags;
    } else {
        if (s) { npt_zap(vm, s->gfn, s->npages, 0); kmfree(s->dirty); }
        else s = &vm->slot[vm->nslots++];
        s->id = m->slot; s->flags = m->flags; s->gfn = gfn; s->npages = n; s->uaddr = m->userspace_addr; s->dirty = dirty;
    }
    kvm_vm_go(vm);
    return 0;
}

static long get_dirty(struct kvm_vm *vm, const struct kvm_dirty_log *d, struct mm *mm)
{
    struct kvm_slot *s = 0;
    for (int i = 0; i < vm->nslots; i++) if (vm->slot[i].id == d->slot) s = &vm->slot[i];
    if (!s || !s->dirty) return -ENOENT;
    size_t w = (size_t)((s->npages + 63) / 64);
    uint64_t *copy = kmalloc(w * 8);
    if (!copy) return -ENOMEM;
    int any = 0;
    for (size_t i = 0; i < w && !any; i++) any = s->dirty[i] != 0;
    if (any) {
        kvm_vm_stop(vm);
        for (size_t i = 0; i < w; i++) {
            copy[i] = s->dirty[i];
            s->dirty[i] = 0;
            if (copy[i]) npt_zap(vm, s->gfn + i * 64, KMIN(64ull, s->npages - i * 64), 1);
        }
        kvm_vm_go(vm);
    } else memset(copy, 0, w * 8);
    int r = ucopy_out(mm, (uint64_t)(uintptr_t)d->dirty_bitmap, copy, w * 8, 1);
    kmfree(copy);
    return r ? -EFAULT : 0;
}

static long set_ioev(struct kvm_vm *vm, const struct kvm_ioeventfd *e)
{
    if (e->flags & ~(uint32_t)7) return -EINVAL;
    if (e->len != 0 && e->len != 1 && e->len != 2 && e->len != 4 && e->len != 8) return -EINVAL;
    int pio = (e->flags & KVM_IOEVENTFD_FLAG_PIO) != 0, any = !(e->flags & KVM_IOEVENTFD_FLAG_DATAMATCH);
    if (!e->len && !any) return -EINVAL;
    struct pfile *f = proc_fd_get(e->fd);
    void *o = 0;
    const struct kobj_ops *ops = f ? proc_pfile_ops(f, &o) : 0;
    if (!ops || ops->kind != KO_EVENTFD) { if (f) proc_pfile_put(f); return -EBADF; }
    if (!vm->ioev) vm->ioev = kzalloc(sizeof(struct ioev) * KVM_NIOEV);
    struct ioev *t = vm->ioev;
    int at = -1, r = 0;
    if (!t) { proc_pfile_put(f); return -ENOMEM; }
    uint64_t match = e->len && e->len < 8 ? e->datamatch & ((1ull << (8 * e->len)) - 1) : e->datamatch;
    kvm_vm_stop(vm);
    if (e->flags & KVM_IOEVENTFD_FLAG_DEASSIGN) {
        r = -ENOENT;
        for (int i = 0; i < KVM_NIOEV; i++)
            if (t[i].f == f && t[i].addr == e->addr && t[i].len == e->len && t[i].pio == pio && t[i].any == any &&
                (any || t[i].match == match)) {
                t[i].f = 0;
                proc_pfile_put(f);
                r = 0;
                break;
            }
        proc_pfile_put(f);
    } else {
        for (int i = 0; i < KVM_NIOEV && !r; i++) {
            if (!t[i].f) { if (at < 0) at = i; }
            else if (t[i].addr == e->addr && t[i].len == e->len && t[i].pio == pio && (any || t[i].any || t[i].match == match))
                r = -EEXIST;
        }
        if (!r && at < 0) r = -ENOSPC;
        if (r) proc_pfile_put(f);
        else { t[at].addr = e->addr; t[at].match = match; t[at].len = e->len; t[at].pio = (uint8_t)pio; t[at].any = (uint8_t)any; t[at].f = f; }
    }
    kvm_vm_go(vm);
    return r;
}

static long check_ext(uint64_t c)
{
    switch (c) {
    case KVM_CAP_USER_MEMORY: case KVM_CAP_DESTROY_MEMORY_REGION_WORKS: case KVM_CAP_JOIN_MEMORY_REGIONS_WORKS:
    case KVM_CAP_INTERNAL_ERROR_DATA: case KVM_CAP_IOEVENTFD: case KVM_CAP_IOEVENTFD_ANY_LENGTH: case KVM_CAP_IOEVENTFD_NO_LENGTH:
    case KVM_CAP_SET_TSS_ADDR: case KVM_CAP_EXT_CPUID: case KVM_CAP_MP_STATE: case KVM_CAP_DEBUGREGS: case KVM_CAP_XSAVE:
    case KVM_CAP_VCPU_EVENTS: case KVM_CAP_X86_ROBUST_SINGLESTEP: case KVM_CAP_SET_IDENTITY_MAP_ADDR:
    case KVM_CAP_USER_NMI: case KVM_CAP_IMMEDIATE_EXIT: case KVM_CAP_READONLY_MEM: case KVM_CAP_GET_TSC_KHZ:
    case KVM_CAP_GET_MSR_FEATURES: case KVM_CAP_SIGNAL_MSI: case KVM_CAP_CHECK_EXTENSION_VM:
    case KVM_CAP_NOP_IO_DELAY: return 1;
    case KVM_CAP_SYNC_MMU: return 0;            /* pages that the program gives away (madvise) stay with the guest: QEMU leaves its balloon off */
    case KVM_CAP_IRQCHIP: case KVM_CAP_SPLIT_IRQCHIP: case KVM_CAP_IRQFD: case KVM_CAP_IRQ_INJECT_STATUS:
    case KVM_CAP_TSC_DEADLINE_TIMER: return ux_park_halt != 0;
    case KVM_CAP_ADJUST_CLOCK: return KVM_CLOCK_TSC_STABLE;
    case KVM_CAP_IRQ_ROUTING: return KVM_NROUTE;
    case KVM_CAP_XCRS: return host_xcr0 != 0;
    case KVM_CAP_XSAVE2: return 4096;
    case KVM_CAP_MCE: return 32;
    case KVM_CAP_NR_VCPUS: return KMIN(smp_cpus(), KVM_MAX_VCPUS);
    case KVM_CAP_MAX_VCPUS: return KVM_MAX_VCPUS;
    case KVM_CAP_MAX_VCPU_ID: return 256;
    case KVM_CAP_NR_MEMSLOTS: return KVM_MAX_SLOTS - 3;
    case KVM_CAP_MULTI_ADDRESS_SPACE: return 1;
    case KVM_CAP_SET_GUEST_DEBUG: return 0;
    }
    return 0;
}

static long vm_ioctl(struct kvm_vm *vm, uint32_t req, uint64_t arg, struct mm *mm)
{
    int can_block = 1;
    switch (req) {
    case KVM_CHECK_EXTENSION: return check_ext(arg);
    case KVM_CREATE_VCPU: return arg >> 32 ? -EINVAL : create_vcpu(vm, (uint32_t)arg);
    case KVM_SET_USER_MEMORY_REGION: {
        struct kvm_userspace_memory_region m;
        UIN(&m, sizeof m);
        return set_memory(vm, &m); }
    case KVM_GET_DIRTY_LOG: {
        struct kvm_dirty_log d;
        UIN(&d, sizeof d);
        return get_dirty(vm, &d, mm); }
    case KVM_IOEVENTFD: {
        struct kvm_ioeventfd e;
        UIN(&e, sizeof e);
        return set_ioev(vm, &e); }
    case KVM_SET_TSS_ADDR: case KVM_SET_IDENTITY_MAP_ADDR: case KVM_SET_NR_MMU_PAGES: case KVM_SET_BOOT_CPU_ID: return 0;
    case KVM_GET_CLOCK: {
        struct kvm_clock_data c;
        memset(&c, 0, sizeof c);
        c.clock = kvm_clock_now(vm);
        c.flags = KVM_CLOCK_TSC_STABLE;
        UOUT(&c, sizeof c);
        return 0; }
    case KVM_SET_CLOCK: {
        struct kvm_clock_data c;
        UIN(&c, sizeof c);
        kvm_clock_set(vm, c.clock);
        return 0; }
    case KVM_GET_TSC_KHZ: return (long)(clock_tsc_hz() / 1000);
    case KVM_ENABLE_CAP: {
        struct kvm_enable_cap c;
        UIN(&c, sizeof c);
        if (c.cap != KVM_CAP_SPLIT_IRQCHIP || c.flags || c.args[0] > KVM_NROUTE) return -EINVAL;
        return kvm_irqs_create(vm); }
    case KVM_SET_GSI_ROUTING: return kvm_set_routes(vm, arg, mm);
    case KVM_IRQFD: {
        struct kvm_irqfd f;
        UIN(&f, sizeof f);
        return kvm_set_irqfd(vm, &f); }
    case KVM_SIGNAL_MSI: {
        struct kvm_msi m;
        if (!vm->irqs) return -ENXIO;
        UIN(&m, sizeof m);
        if (ux_cur()) msi_bind(vm, (int)ux_cur()->regs.rdi);
        return kvm_msi(vm, m.address_lo, m.address_hi, m.data); }
    case KVM_IRQ_LINE: case KVM_IRQ_LINE_STATUS: {
        uint32_t q[2];
        if (!vm->irqs) return -ENXIO;
        UIN(q, sizeof q);
        q[0] = (uint32_t)kvm_gsi(vm, q[0], q[1] != 0);
        if (req == KVM_IRQ_LINE_STATUS) UOUT(q, sizeof q);
        return 0; }
    case KVM_CREATE_IRQCHIP: case KVM_CREATE_PIT2: return -ENOTTY;
    }
    return -ENOTTY;
}

static long sys_ioctl_(uint32_t req, uint64_t arg, struct mm *mm)
{
    int can_block = 1;
    switch (req) {
    case KVM_GET_API_VERSION: return arg ? -EINVAL : KVM_API_VERSION;
    case KVM_CHECK_EXTENSION: return check_ext(arg);
    case KVM_GET_VCPU_MMAP_SIZE: return 8192;
    case KVM_CREATE_VM: return create_vm(arg, mm);
    case KVM_GET_SUPPORTED_CPUID: case KVM_GET_EMULATED_CPUID: {
        uint32_t n, have = 0;
        UIN(&n, 4);
        if (n > 256) n = 256;
        struct kvm_cpuid_entry2 *e = kzalloc(256 * sizeof *e);
        if (!e) return -ENOMEM;
        int k = req == KVM_GET_SUPPORTED_CPUID ? supported_cpuid(e, 256) : 0;
        if (k >= 0) have = (uint32_t)k;
        int r = have > n ? -E2BIG : ucopy_out(mm, arg + 8, e, have * sizeof *e, 1) || ucopy_out(mm, arg, &have, 4, 1) ? -EFAULT : 0;
        kmfree(e);
        return r; }
    case KVM_GET_MSR_INDEX_LIST: case KVM_GET_MSR_FEATURE_INDEX_LIST: {
        int feat = req == KVM_GET_MSR_FEATURE_INDEX_LIST;
        uint32_t n, have = feat ? sizeof msr_feat / sizeof msr_feat[0] : sizeof msr_list / sizeof msr_list[0];
        UIN(&n, 4);
        UOUT(&have, 4);
        if (n < have) return -E2BIG;
        arg += 4;
        if (feat) UOUT(msr_feat, sizeof msr_feat);
        else UOUT(msr_list, sizeof msr_list);
        return 0; }
    case KVM_GET_MSRS: {                        /* feature MSRs */
        uint32_t n;
        struct kvm_msr_entry e;
        UIN(&n, 4);
        if (n > 64) return -E2BIG;
        uint64_t base = arg + 8;
        for (uint32_t i = 0; i < n; i++) {
            arg = base + (uint64_t)i * sizeof e;
            UIN(&e, sizeof e);
            if (e.index != 0x8B) return (long)i;
            e.data = 0x100000000ull;
            UOUT(&e, sizeof e);
        }
        return (long)n; }
    case KVM_X86_GET_MCE_CAP_SUPPORTED: {
        uint64_t mce = 0;                       /* no banks */
        UOUT(&mce, 8);
        return 0; }
    }
    return -ENOTTY;
}

/* ------------------------------------------------------------ the files */
static int kvm_dev_ioctl(void *ctx, uint32_t req, void *p)
{
    (void)ctx;
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = p;
    return (int)sys_ioctl_(li->req, li->arg, li->mm);
}
static int kvm_dev_open(void *ctx, int flags)
{
    (void)ctx; (void)flags;
    return kops ? 0 : -ENODEV;
}
static void kvm_dev_close(void *ctx) { (void)ctx; }

static void *kvm_fd_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct kvm_file *f = fd_pending ? kzalloc(sizeof *f) : 0;
    if (!f) { *err = fd_pending ? -ENOMEM : -ENXIO; return 0; }
    f->kind = fd_pending_kind;
    if (f->kind == KF_VM) f->vm = fd_pending;
    else f->v = fd_pending;
    fd_pending = 0;
    return f;
}
static void kvm_fd_close(void *ctx)
{
    struct kvm_file *f = ctx;
    if (!f) return;
    if (f->kind == KF_VM) { msi_unbind(f->vm); vm_put(f->vm); }      /* the number may be another file's next */
    else vcpu_free(f->v);
    kmfree(f);
}
static int kvm_fd_ioctl(void *ctx, uint32_t req, void *p)
{
    struct kvm_file *f = ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = p;
        if (f->kind != KF_VCPU || m->off || m->len > 8192) { m->err = -EINVAL; return 0; }
        m->pages = kmalloc(16);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        m->pages[0] = f->v->run_pa;
        m->pages[1] = f->v->run_pa + 4096;
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = p;
    struct kvm_vm *vm = f->kind == KF_VM ? f->vm : f->v->vm;
    if (li->mm != vm->mm) return -EIO;          /* a forked child: the machine is its parent's */
    if (f->kind == KF_VM) return (int)vm_ioctl(vm, li->req, li->arg, li->mm);
    struct uthread *t = ux_cur();
    if (li->req == KVM_RUN) return t ? (int)run_slow(f->v, t) : -EIO;
    if (!kvm_claim(f->v)) return -EBUSY;
    long r = vcpu_ioctl(f->v, li->req, li->arg, li->mm, 1);
    kvm_unclaim(f->v);
    if (t && li->req == KVM_SET_REGS) bind(t, (int)t->regs.rdi, f->v);
    return (int)r;
}
static const struct vfs_node_ops kvm_dev_ops = { .open = kvm_dev_open, .ioctl = kvm_dev_ioctl, .close = kvm_dev_close };
static const struct vfs_node_ops kvm_fd_ops = { .open_priv = kvm_fd_open, .ioctl = kvm_fd_ioctl, .close = kvm_fd_close };
