/* kvm_emul.c -- the emulator of kvm.ko: runs one guest instruction in software.  The processor does nearly all of them;
 * what comes here touched an address with no memory behind it (a device of QEMU's), or is a string form of IN/OUT.
 *
 * HOW AN INSTRUCTION WAITS FOR A DEVICE.  Nothing of the guest changes before every byte the instruction reads is there.
 * A read from a device ends the attempt with EM_USER; the program's answer goes on e->rd[], and the instruction starts
 * again from its first byte and finds its earlier reads there, in the same order.  Then the registers change, then the
 * writes go out (to memory at once, to a device through e->wr[], one KVM_EXIT_MMIO after the other).
 * A repeated string instruction is one step after the other, rCX, rSI and rDI current after each. */

enum { X_OK, X_USER, X_NEED, X_FAULT, X_FAIL };
enum { W_NONE, W_READ, W_WRITE, W_IN, W_OUT, W_AGAIN };

struct em_piece { uint64_t gpa, val; int len; };
struct kvm_em {
    uint8_t code[16];
    int have, pos;
    int bits;                                   /* 16, 32, 64: the code segment's */
    int op, ad;                                 /* operand and address size in bytes */
    int rex, seg, f3, f2, p66;
    int mod, reg, rm;                           /* reg and rm with REX applied */
    uint64_t ea;
    int cpl;
    struct em_piece rd[8];                      /* answered device reads */
    int nrd, at;
    struct em_piece wr[8];                      /* device writes still to go out */
    int nwr, wat;
    int wait, more;
    int in_n, in_size;                          /* W_IN: items asked for */
    uint64_t in_gva;
};

int kvm_ioev_hit(struct kvm_vcpu *v, int pio, uint64_t addr, int len, uint64_t val);
static int em_run(struct kvm_vcpu *v);

static uint64_t em_mask(int n) { return n >= 8 ? ~0ull : (1ull << (8 * n)) - 1; }

/* ------------------------------------------------------------ guest addresses */
static int em_pf(struct kvm_vcpu *v, uint64_t gva, uint32_t err)
{
    v->s.cr2 = gva;
    v->dirty |= KVD_SYS;
    kvm_inject(v, 14, 1, err);
    return X_FAULT;
}

/* the guest's own page tables.  acc: 1 write, 4 user, 16 fetch */
static int em_walk(struct kvm_vcpu *v, uint64_t gva, int acc, uint64_t *gpa)
{
    struct kvm_sys *s = &v->s;
    if (!(s->cr0 & X_CR0_PG)) { *gpa = (uint32_t)gva; return X_OK; }
    int lma = (s->efer & X_EFER_LMA) != 0, pae = (s->cr4 & X_CR4_PAE) != 0;
    int lvl = lma ? 4 : pae ? 3 : 2, sz = pae ? 8 : 4, bits = pae ? 9 : 10;
    uint64_t t = lma ? s->cr3 & 0x000FFFFFFFFFF000ull : pae ? s->cr3 & 0xFFFFFFE0ull : s->cr3 & 0xFFFFF000ull;
    uint32_t err = (uint32_t)((acc & 1) << 1 | (acc & 4) | ((acc & 16) && (s->efer & X_EFER_NXE) ? 16 : 0));
    if (lma && !canon(gva)) { kvm_gp(v); return X_FAULT; }
    if (!lma) gva &= 0xFFFFFFFFull;
    int rw = 1, us = 1, nx = 0;
    for (; lvl > 0; lvl--) {
        int sh = 12 + bits * (lvl - 1);
        uint64_t idx = (gva >> sh) & ((lvl == 3 && !lma) ? 3u : (1u << bits) - 1), e = 0;
        void *p;
        int r = kvm_gpa_ptr(v, t + idx * (uint64_t)sz, 0, &p);
        if (r == KVM_MEM_NEED) return X_NEED;
        if (r) return X_FAIL;
        memcpy(&e, p, (size_t)sz);
        if (!(e & 1)) return em_pf(v, gva, err);
        int top3 = lvl == 3 && !lma;
        if (!top3) {
            rw &= (int)(e >> 1) & 1;
            us &= (int)(e >> 2) & 1;
            if (sz == 8 && (s->efer & X_EFER_NXE) && (e >> 63)) nx = 1;
        }
        int leaf = lvl == 1 || (!top3 && lvl <= 3 && (e & 0x80) && (pae || (s->cr4 & 0x10)));
        uint64_t set = top3 ? 0 : 0x20 | (leaf && (acc & 1) ? 0x40u : 0);
        if (leaf) {
            int bad = ((acc & 4) && !us) || ((acc & 1) && !rw && ((acc & 4) || (s->cr0 & X_CR0_WP))) || ((acc & 16) && nx);
            if (bad) return em_pf(v, gva, err | 1);
        }
        if ((e & set) != set) {
            r = kvm_gpa_ptr(v, t + idx * (uint64_t)sz, 1, &p);
            if (r == KVM_MEM_NEED) return X_NEED;
            if (!r) __atomic_or_fetch((uint32_t *)p, (uint32_t)set, __ATOMIC_SEQ_CST);
        }
        if (leaf) {
            uint64_t pm = (1ull << sh) - 1, base = pae ? e & 0x000FFFFFFFFFF000ull : e & 0xFFFFF000ull;
            if (!pae && lvl == 2) base = (e & 0xFFC00000ull) | ((e >> 13) & 0xFF) << 32;
            *gpa = (base & ~pm) | (gva & pm);
            return X_OK;
        }
        t = pae ? e & 0x000FFFFFFFFFF000ull : e & 0xFFFFF000ull;
    }
    return X_FAIL;
}

static uint64_t em_lin(struct kvm_vcpu *v, struct kvm_em *e, int seg, uint64_t off)
{
    if (e->bits == 64) return (seg == S_FS || seg == S_GS ? v->s.seg[seg].base : 0) + off;
    return (uint32_t)(v->s.seg[seg].base + off);
}

/* n (1..8) bytes at a linear address; a page border is two pieces */
static int em_read(struct kvm_vcpu *v, struct kvm_em *e, uint64_t lin, int n, uint64_t *out)
{
    uint64_t val = 0;
    for (int d = 0; d < n; ) {
        int c = KMIN(n - d, (int)(4096 - ((lin + (uint64_t)d) & 4095)));
        uint64_t gpa, x = 0;
        void *p;
        int r = em_walk(v, lin + (uint64_t)d, e->cpl == 3 ? 4 : 0, &gpa);
        if (r) return r;
        r = kvm_gpa_ptr(v, gpa, 0, &p);
        if (r == KVM_MEM_NEED) return X_NEED;
        if (!r) memcpy(&x, p, (size_t)c);
        else if (kvm_lapic_mmio(v, gpa, c, 0, &x)) { }
        else if (e->at < e->nrd && e->rd[e->at].gpa == gpa && e->rd[e->at].len == c) x = e->rd[e->at++].val;
        else {
            if (e->at >= 8) return X_FAIL;
            e->nrd = e->at;
            struct kvm_run *run = v->run;
            run->exit_reason = KVM_EXIT_MMIO;
            run->mmio.phys_addr = gpa;
            run->mmio.len = (uint32_t)c;
            run->mmio.is_write = 0;
            memset(run->mmio.data, 0, 8);
            e->rd[e->at].gpa = gpa;
            e->rd[e->at].len = c;
            e->wait = W_READ;
            return X_USER;
        }
        val |= x << (8 * d);
        d += c;
    }
    *out = val;
    return X_OK;
}

/* a write: found first (nothing changed when it cannot be), done with em_commit */
struct em_dst { int n; struct { void *p; uint64_t gpa; int len; } part[4]; };
static int em_dst(struct kvm_vcpu *v, struct kvm_em *e, uint64_t lin, int n, struct em_dst *t)
{
    t->n = 0;
    for (int d = 0; d < n; ) {
        int c = KMIN(KMIN(n - d, 8), (int)(4096 - ((lin + (uint64_t)d) & 4095)));
        uint64_t gpa;
        void *p = 0;
        int r = em_walk(v, lin + (uint64_t)d, 1 | (e->cpl == 3 ? 4 : 0), &gpa);
        if (r) return r;
        r = kvm_gpa_ptr(v, gpa, 1, &p);
        if (r == KVM_MEM_NEED) return X_NEED;
        t->part[t->n].p = r ? 0 : p;
        t->part[t->n].gpa = gpa;
        t->part[t->n++].len = c;
        d += c;
    }
    return X_OK;
}
static void em_commit(struct kvm_em *e, const struct em_dst *t, const void *val)
{
    const uint8_t *b = val;
    for (int i = 0; i < t->n; i++) {
        if (t->part[i].p) {
            void *p = t->part[i].p;             /* one store, as the processor does it, where it can be */
            int l = t->part[i].len;
            if (l == 8) *(volatile uint64_t *)p = *(const uint64_t *)b;
            else if (l == 4) *(volatile uint32_t *)p = *(const uint32_t *)b;
            else if (l == 2) *(volatile uint16_t *)p = *(const uint16_t *)b;
            else memcpy(p, b, (size_t)l);
        } else if (e->nwr < 8) {
            struct em_piece *w = &e->wr[e->nwr++];
            w->gpa = t->part[i].gpa;
            w->len = t->part[i].len;
            w->val = 0;
            memcpy(&w->val, b, (size_t)w->len);
        }
        b += t->part[i].len;
    }
}

/* the next device write: EM_USER, EM_NEED (an eventfd), or EM_DONE: none left */
static int em_writes(struct kvm_vcpu *v)
{
    struct kvm_em *e = v->emul;
    while (e->wat < e->nwr) {
        struct em_piece *w = &e->wr[e->wat++];
        if (kvm_lapic_mmio(v, w->gpa, w->len, 1, &w->val)) continue;
        if (kvm_ioev_hit(v, 0, w->gpa, w->len, w->val)) { e->wait = W_WRITE; return EM_NEED; }
        struct kvm_run *run = v->run;
        run->exit_reason = KVM_EXIT_MMIO;
        run->mmio.phys_addr = w->gpa;
        run->mmio.len = (uint32_t)w->len;
        run->mmio.is_write = 1;
        memcpy(run->mmio.data, &w->val, 8);
        e->wait = W_WRITE;
        return EM_USER;
    }
    e->nwr = e->wat = 0;
    e->wait = W_NONE;
    return EM_DONE;
}

/* ------------------------------------------------------------ decoding */
static int em_byte(struct kvm_vcpu *v, struct kvm_em *e, uint8_t *b)
{
    if (e->pos >= 15) return X_FAIL;
    if (e->pos >= e->have) {
        uint64_t lin = em_lin(v, e, S_CS, v->rip + (uint64_t)e->pos), gpa;
        if (e->bits == 64) lin = v->rip + (uint64_t)e->pos;
        void *p;
        int r = em_walk(v, lin, 16 | (e->cpl == 3 ? 4 : 0), &gpa);
        if (r) return r;
        r = kvm_gpa_ptr(v, gpa, 0, &p);
        if (r == KVM_MEM_NEED) return X_NEED;
        if (r) return X_FAIL;
        int c = KMIN(15 - e->pos, (int)(4096 - (gpa & 4095)));
        memcpy(e->code + e->pos, p, (size_t)c);
        e->have = e->pos + c;
    }
    *b = e->code[e->pos++];
    return X_OK;
}
static int em_imm(struct kvm_vcpu *v, struct kvm_em *e, int n, int64_t *out)   /* sign-extended */
{
    uint64_t x = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b;
        int r = em_byte(v, e, &b);
        if (r) return r;
        x |= (uint64_t)b << (8 * i);
    }
    *out = n >= 8 ? (int64_t)x : (int64_t)(x << (64 - 8 * n)) >> (64 - 8 * n);
    return X_OK;
}
#define TRY(x) do { int r_ = (x); if (r_) return r_; } while (0)

static int em_modrm(struct kvm_vcpu *v, struct kvm_em *e, int imm)      /* imm: bytes behind it (RIP-relative) */
{
    uint8_t m, sib;
    int64_t disp = 0;
    TRY(em_byte(v, e, &m));
    e->mod = m >> 6;
    e->reg = ((m >> 3) & 7) | (e->rex & 4) << 1;
    e->rm = (m & 7) | (e->rex & 1) << 3;
    if (e->mod == 3) return X_OK;
    int seg = S_DS;
    uint64_t a = 0;
    if (e->ad == 2) {
        static const int8_t b1[8] = { R_BX, R_BX, R_BP, R_BP, R_SI, R_DI, R_BP, R_BX }, b2[8] = { R_SI, R_DI, R_SI, R_DI, -1, -1, -1, -1 };
        int k = m & 7;
        if (e->mod == 0 && k == 6) { TRY(em_imm(v, e, 2, &disp)); a = 0; }
        else {
            a = v->r[b1[k]] + (b2[k] >= 0 ? v->r[b2[k]] : 0);
            if (b1[k] == R_BP) seg = S_SS;
            if (e->mod) TRY(em_imm(v, e, e->mod == 1 ? 1 : 2, &disp));
        }
        a = (uint16_t)(a + (uint64_t)disp);
    } else {
        int base = e->rm;
        if ((m & 7) == 4) {
            TRY(em_byte(v, e, &sib));
            int ix = ((sib >> 3) & 7) | (e->rex & 2) << 2;
            base = (sib & 7) | (e->rex & 1) << 3;
            if (ix != 4) a = v->r[ix] << (sib >> 6);
            if ((sib & 7) == 5 && e->mod == 0) { TRY(em_imm(v, e, 4, &disp)); base = -1; }
        } else if ((m & 7) == 5 && e->mod == 0) {
            TRY(em_imm(v, e, 4, &disp));
            base = -1;
            if (e->bits == 64) a = v->rip + (uint64_t)e->pos + (uint64_t)imm;
        }
        if (base >= 0) {
            a += v->r[base];
            if (base == R_SP || base == R_BP) seg = S_SS;
        }
        if (e->mod == 1) TRY(em_imm(v, e, 1, &disp));
        if (e->mod == 2) TRY(em_imm(v, e, 4, &disp));
        a = (a + (uint64_t)disp) & em_mask(e->ad);
    }
    e->ea = em_lin(v, e, e->seg >= 0 ? e->seg : seg, a);
    return X_OK;
}

/* ------------------------------------------------------------ registers and flags */
static uint64_t em_get(struct kvm_vcpu *v, struct kvm_em *e, int r, int n)
{
    if (n == 1 && !e->rex && r >= 4 && r < 8) return (v->r[r - 4] >> 8) & 0xFF;
    return v->r[r] & em_mask(n);
}
static void em_set(struct kvm_vcpu *v, struct kvm_em *e, int r, int n, uint64_t x)
{
    if (n == 1 && !e->rex && r >= 4 && r < 8) { v->r[r - 4] = (v->r[r - 4] & ~0xFF00ull) | (x & 0xFF) << 8; return; }
    if (n == 8) v->r[r] = x;
    else if (n == 4) v->r[r] = (uint32_t)x;
    else v->r[r] = (v->r[r] & ~em_mask(n)) | (x & em_mask(n));
    v->dirty |= KVD_REGS;
}
#define F_C 1ull
#define F_P 4ull
#define F_A 0x10ull
#define F_Z 0x40ull
#define F_S 0x80ull
#define F_D 0x400ull
#define F_O 0x800ull
static uint64_t em_szp(uint64_t r, int n)
{
    uint64_t f = 0;
    r &= em_mask(n);
    if (!r) f |= F_Z;
    if (r >> (8 * n - 1)) f |= F_S;
    uint8_t b = (uint8_t)r;
    b ^= b >> 4; b ^= b >> 2; b ^= b >> 1;
    if (!(b & 1)) f |= F_P;
    return f;
}
/* op: the group's number: ADD OR ADC SBB AND SUB XOR CMP */
static uint64_t em_alu(int op, uint64_t a, uint64_t b, int n, uint64_t *fl)
{
    uint64_t m = em_mask(n), r, f = 0, c = *fl & F_C, top = 1ull << (8 * n - 1);
    a &= m; b &= m;
    if (op == 0 || op == 2) {
        if (op == 0) c = 0;
        r = (a + b + c) & m;
        if (r < a || (c && r == a)) f |= F_C;
        if ((~(a ^ b) & (a ^ r)) & top) f |= F_O;
        f |= (a ^ b ^ r) & F_A;
    } else if (op == 5 || op == 7 || op == 3) {
        if (op != 3) c = 0;
        r = (a - b - c) & m;
        if (a < b || (c && a == b)) f |= F_C;
        if (((a ^ b) & (a ^ r)) & top) f |= F_O;
        f |= (a ^ b ^ r) & F_A;
    } else r = op == 1 ? a | b : op == 4 ? a & b : a ^ b;
    *fl = (*fl & ~(F_C | F_P | F_A | F_Z | F_S | F_O)) | f | em_szp(r, n);
    return r;
}

static void em_done(struct kvm_vcpu *v, struct kvm_em *e) 
{
    v->rip += (uint64_t)e->pos;
    if (e->bits != 64) v->rip &= 0xFFFFFFFFull;
    v->ev.shadow = 0;
    v->dirty |= KVD_REGS;
}

/* ------------------------------------------------------------ string instructions: one step */
static uint64_t em_adv(struct kvm_vcpu *v, struct kvm_em *e, int r, int n)
{
    uint64_t m = em_mask(e->ad), x = v->r[r] + ((v->rflags & F_D) ? (uint64_t)-(int64_t)n : (uint64_t)n);
    return e->ad == 4 ? x & m : (v->r[r] & ~m) | (x & m);
}
static int em_string(struct kvm_vcpu *v, struct kvm_em *e, uint8_t op)
{
    int n = (op & 1) ? e->op : 1, rep = e->f3 || e->f2, k = op & 0xFE;
    uint64_t am = em_mask(e->ad), cnt = rep ? v->r[R_CX] & am : 1, x, y = 0;
    e->more = 0;
    if (!cnt) { em_done(v, e); return X_OK; }
    uint64_t src = em_lin(v, e, e->seg >= 0 ? e->seg : S_DS, v->r[R_SI] & am), dst = em_lin(v, e, S_ES, v->r[R_DI] & am);
    struct em_dst d;
    d.n = 0;
    uint64_t left = cnt - 1, fl = v->rflags;
    if (k == 0x6C || k == 0x6E) {               /* INS, OUTS */
        if (n > 4) n = 4;
        struct kvm_run *run = v->run;
        uint16_t port = (uint16_t)v->r[R_DX];
        uint8_t *buf = (uint8_t *)run + 4096;
        /* as many as fit in the page, upwards only */
        uint64_t many = (fl & F_D) ? 1 : KMIN(cnt, (4096 - ((k == 0x6C ? dst : src) & 4095)) / (uint64_t)n);
        if (!many) many = 1;
        if (k == 0x6C) {
            TRY(em_dst(v, e, dst, n, &d));      /* the page is there and may be written */
            e->in_n = (int)many; e->in_size = n; e->in_gva = dst;
        } else {
            for (uint64_t i = 0; i < many; i++) {
                TRY(em_read(v, e, src + i * (uint64_t)n, n, &x));
                memcpy(buf + i * (uint64_t)n, &x, (size_t)n);
            }
            for (uint64_t i = 0; i < many; i++) v->r[R_SI] = em_adv(v, e, R_SI, n);
            left = cnt - many;
            if (rep) v->r[R_CX] = e->ad == 4 ? left : (v->r[R_CX] & ~am) | left;
            e->more = rep && left;
            if (!e->more) em_done(v, e);
        }
        run->exit_reason = KVM_EXIT_IO;
        run->io.direction = k == 0x6C ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
        run->io.size = (uint8_t)n;
        run->io.port = port;
        run->io.count = (uint32_t)many;
        run->io.data_offset = 4096;
        e->wait = k == 0x6C ? W_IN : W_OUT;
        return X_USER;
    }
    switch (k) {
    case 0xA4: TRY(em_read(v, e, src, n, &x)); TRY(em_dst(v, e, dst, n, &d)); break;
    case 0xAA: x = v->r[R_AX]; TRY(em_dst(v, e, dst, n, &d)); break;
    case 0xAC: TRY(em_read(v, e, src, n, &x)); break;
    case 0xA6: TRY(em_read(v, e, src, n, &x)); TRY(em_read(v, e, dst, n, &y)); (void)em_alu(7, x, y, n, &fl); break;
    case 0xAE: TRY(em_read(v, e, dst, n, &y)); (void)em_alu(7, v->r[R_AX], y, n, &fl); break;
    default: return X_FAIL;
    }
    if (d.n) em_commit(e, &d, &x);
    if (k == 0xAC) em_set(v, e, R_AX, n, x);
    if (k == 0xA4 || k == 0xAC || k == 0xA6) v->r[R_SI] = em_adv(v, e, R_SI, n);
    if (k != 0xAC) v->r[R_DI] = em_adv(v, e, R_DI, n);
    v->rflags = fl;
    v->dirty |= KVD_REGS;
    if (rep) {
        v->r[R_CX] = e->ad == 4 ? left : (v->r[R_CX] & ~am) | left;
        if ((k == 0xA6 || k == 0xAE) && ((fl & F_Z) != 0) != (e->f3 != 0)) left = 0;
        e->more = left != 0;
    }
    if (!e->more) em_done(v, e);
    return X_OK;
}

/* ------------------------------------------------------------ SSE moves of 16 bytes, and the guest's XMM registers */
static void em_fpu(struct kvm_vcpu *v, int in)
{
    if (host_xcr0) xcr0_set(host_xcr0);
    if (in) fpu_in(v->fpu); else fpu_out(v->fpu);
    if (host_xcr0) xcr0_set(v->xcr0);
}

/* ------------------------------------------------------------ one instruction */
static int em_one(struct kvm_vcpu *v, struct kvm_em *e)
{
    uint8_t b, op;
    int64_t imm = 0;
    uint64_t x, y, fl = v->rflags;
    struct em_dst d;
    int n;
    const struct kvm_seg *cs = &v->s.seg[S_CS];
    e->have = e->pos = e->rex = e->f3 = e->f2 = e->p66 = 0;
    e->seg = -1;
    e->at = 0;
    e->more = 0;
    e->cpl = !(v->s.cr0 & X_CR0_PE) ? 0 : (fl & X_FL_VM) ? 3 : (v->s.seg[S_SS].ar >> 5) & 3;
    e->bits = (v->s.efer & X_EFER_LMA) && (cs->ar & 0x2000) ? 64 : !(v->s.cr0 & X_CR0_PE) || (fl & X_FL_VM) ? 16 :
              (cs->ar & 0x4000) ? 32 : 16;
    if (!(v->s.cr0 & X_CR0_PE) && (cs->ar & 0x4000)) e->bits = 32;     /* "unreal" code never set D: be exact all the same */
    e->op = e->bits == 16 ? 2 : 4;
    e->ad = e->bits / 8;
    int ad67 = 0;
    for (;;) {
        TRY(em_byte(v, e, &b));
        if (b == 0x66) e->p66 = 1;
        else if (b == 0x67) ad67 = 1;
        else if (b == 0xF3) { e->f3 = 1; e->f2 = 0; }
        else if (b == 0xF2) { e->f2 = 1; e->f3 = 0; }
        else if (b == 0xF0) { }
        else if (b == 0x2E) e->seg = S_CS;
        else if (b == 0x36) e->seg = S_SS;
        else if (b == 0x3E) e->seg = S_DS;
        else if (b == 0x26) e->seg = S_ES;
        else if (b == 0x64) e->seg = S_FS;
        else if (b == 0x65) e->seg = S_GS;
        else if (e->bits == 64 && (b & 0xF0) == 0x40) { e->rex = b; TRY(em_byte(v, e, &b)); break; }
        else break;
    }
    if (ad67) e->ad = e->bits == 32 ? 2 : 4;
    if (e->p66) e->op = e->bits == 16 ? 4 : 2;
    if (e->rex & 8) e->op = 8;
    op = b;
    n = (op & 1) ? e->op : 1;

    if (op < 0x40 && (op & 7) < 6) {            /* ADD OR ADC SBB AND SUB XOR CMP */
        int k = op >> 3, f = op & 7;
        if (f >= 4) return X_FAIL;              /* registers only: never a device */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        y = em_get(v, e, e->reg, n);
        if (f < 2) {
            if (k != 7) TRY(em_dst(v, e, e->ea, n, &d));
            x = em_alu(k, x, y, n, &fl);
            if (k != 7) em_commit(e, &d, &x);
        } else {
            x = em_alu(k, y, x, n, &fl);
            if (k != 7) em_set(v, e, e->reg, n, x);
        }
        v->rflags = fl;
        goto done;
    }
    switch (op) {
    case 0x6C: case 0x6D: case 0x6E: case 0x6F: case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC:
    case 0xAD: case 0xAE: case 0xAF: return em_string(v, e, op);
    case 0x80: case 0x81: case 0x83:
        TRY(em_modrm(v, e, op == 0x81 ? KMIN(n, 4) : 1));
        if (e->mod == 3) return X_FAIL;
        TRY(em_imm(v, e, op == 0x81 ? KMIN(n, 4) : 1, &imm));
        TRY(em_read(v, e, e->ea, n, &x));
        if ((e->reg & 7) != 7) TRY(em_dst(v, e, e->ea, n, &d));
        x = em_alu(e->reg & 7, x, (uint64_t)imm, n, &fl);
        if ((e->reg & 7) != 7) em_commit(e, &d, &x);
        v->rflags = fl;
        goto done;
    case 0x84: case 0x85:                       /* TEST */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        (void)em_alu(4, x, em_get(v, e, e->reg, n), n, &fl);
        v->rflags = fl;
        goto done;
    case 0x86: case 0x87:                       /* XCHG */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        TRY(em_dst(v, e, e->ea, n, &d));
        y = em_get(v, e, e->reg, n);
        em_commit(e, &d, &y);
        em_set(v, e, e->reg, n, x);
        goto done;
    case 0x88: case 0x89:
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_dst(v, e, e->ea, n, &d));
        x = em_get(v, e, e->reg, n);
        em_commit(e, &d, &x);
        goto done;
    case 0x8A: case 0x8B:
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        em_set(v, e, e->reg, n, x);
        goto done;
    case 0x63:                                  /* MOVSXD */
        if (e->bits != 64) return X_FAIL;
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, 4, &x));
        em_set(v, e, e->reg, e->op, (uint64_t)(int64_t)(int32_t)x);
        goto done;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: /* MOV AL/eAX, moffs */
        TRY(em_imm(v, e, e->ad, &imm));
        x = em_lin(v, e, e->seg >= 0 ? e->seg : S_DS, (uint64_t)imm & em_mask(e->ad));
        if (op < 0xA2) {
            TRY(em_read(v, e, x, n, &y));
            em_set(v, e, R_AX, n, y);
        } else {
            TRY(em_dst(v, e, x, n, &d));
            y = em_get(v, e, R_AX, n);
            em_commit(e, &d, &y);
        }
        goto done;
    case 0xC6: case 0xC7:
        TRY(em_modrm(v, e, KMIN(n, 4)));
        if (e->mod == 3 || (e->reg & 7)) return X_FAIL;
        TRY(em_imm(v, e, KMIN(n, 4), &imm));
        TRY(em_dst(v, e, e->ea, n, &d));
        em_commit(e, &d, &imm);
        goto done;
    case 0xF6: case 0xF7: {
        int k = 0;
        /* TEST has an immediate, NOT and NEG none: look at the byte first */
        uint8_t m;
        TRY(em_byte(v, e, &m));
        e->pos--;
        k = (m >> 3) & 7;
        TRY(em_modrm(v, e, k < 2 ? KMIN(n, 4) : 0));
        if (e->mod == 3 || k > 3) return X_FAIL;
        if (k < 2) TRY(em_imm(v, e, KMIN(n, 4), &imm));
        TRY(em_read(v, e, e->ea, n, &x));
        if (k < 2) (void)em_alu(4, x, (uint64_t)imm, n, &fl);
        else {
            TRY(em_dst(v, e, e->ea, n, &d));
            y = k == 2 ? ~x : em_alu(5, 0, x, n, &fl);
            em_commit(e, &d, &y);
        }
        v->rflags = fl;
        goto done; }
    case 0xFE: case 0xFF: {                     /* INC, DEC */
        TRY(em_modrm(v, e, 0));
        int k = e->reg & 7;
        if (e->mod == 3 || k > 1) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        TRY(em_dst(v, e, e->ea, n, &d));
        uint64_t c = fl & F_C;
        x = em_alu(k ? 5 : 0, x, 1, n, &fl);
        fl = (fl & ~F_C) | c;
        em_commit(e, &d, &x);
        v->rflags = fl;
        goto done; }
    case 0x0F: break;
    default: return X_FAIL;
    }
    TRY(em_byte(v, e, &op));
    n = (op & 1) ? e->op : 1;
    switch (op) {
    case 0xB6: case 0xB7: case 0xBE: case 0xBF: {   /* MOVZX, MOVSX */
        int sn = (op & 1) ? 2 : 1;
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, sn, &x));
        if (op >= 0xBE) x = sn == 1 ? (uint64_t)(int64_t)(int8_t)x : (uint64_t)(int64_t)(int16_t)x;
        em_set(v, e, e->reg, e->op, x);
        goto done; }
    case 0xC3:                                  /* MOVNTI */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_dst(v, e, e->ea, e->op, &d));
        x = em_get(v, e, e->reg, e->op);
        em_commit(e, &d, &x);
        goto done;
    case 0xA3: case 0xAB: case 0xB3: case 0xBB: case 0xBA: {   /* BT BTS BTR BTC */
        int k;
        uint64_t bit;
        n = e->op;
        TRY(em_modrm(v, e, op == 0xBA ? 1 : 0));
        if (e->mod == 3) return X_FAIL;
        if (op == 0xBA) {
            TRY(em_imm(v, e, 1, &imm));
            k = (e->reg & 7) - 4;
            if (k < 0) return X_FAIL;
            bit = (uint64_t)imm & (uint64_t)(8 * n - 1);
        } else {
            k = (op >> 3) & 3;
            int64_t o = (int64_t)(em_get(v, e, e->reg, n) << (64 - 8 * n)) >> (64 - 8 * n);
            bit = (uint64_t)o & (uint64_t)(8 * n - 1);
            e->ea += (uint64_t)((o >> (n == 8 ? 6 : n == 4 ? 5 : 4)) * n);
            if (e->bits != 64) e->ea = (uint32_t)e->ea;
        }
        TRY(em_read(v, e, e->ea, n, &x));
        if (k) TRY(em_dst(v, e, e->ea, n, &d));
        fl = (fl & ~F_C) | ((x >> bit) & 1);
        x = k == 1 ? x | 1ull << bit : k == 2 ? x & ~(1ull << bit) : x ^ 1ull << bit;
        if (k) em_commit(e, &d, &x);
        v->rflags = fl;
        goto done; }
    case 0xB0: case 0xB1: {                     /* CMPXCHG */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        TRY(em_dst(v, e, e->ea, n, &d));
        (void)em_alu(7, em_get(v, e, R_AX, n), x, n, &fl);
        y = (fl & F_Z) ? em_get(v, e, e->reg, n) : x;
        em_commit(e, &d, &y);
        if (!(fl & F_Z)) em_set(v, e, R_AX, n, x);
        v->rflags = fl;
        goto done; }
    case 0xC0: case 0xC1:                       /* XADD */
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        TRY(em_read(v, e, e->ea, n, &x));
        TRY(em_dst(v, e, e->ea, n, &d));
        y = em_alu(0, x, em_get(v, e, e->reg, n), n, &fl);
        em_commit(e, &d, &y);
        em_set(v, e, e->reg, n, x);
        v->rflags = fl;
        goto done;
    case 0x10: case 0x11: case 0x28: case 0x29: case 0x2B: case 0x6F: case 0x7F: case 0xE7: {   /* 16 bytes, XMM */
        uint64_t q[2];
        if ((op == 0x6F || op == 0x7F || op == 0xE7) && !e->p66 && !e->f3) return X_FAIL;      /* MMX */
        if ((op == 0x10 || op == 0x11) && (e->f3 || e->f2)) return X_FAIL;
        TRY(em_modrm(v, e, 0));
        if (e->mod == 3) return X_FAIL;
        if (op == 0x10 || op == 0x28 || op == 0x6F) {
            TRY(em_read(v, e, e->ea, 8, &q[0]));
            TRY(em_read(v, e, e->ea + 8, 8, &q[1]));
            em_fpu(v, 0);
            memcpy(v->fpu + 160 + 16 * e->reg, q, 16);
            if (host_xcr0) v->fpu[512] |= 2;
            em_fpu(v, 1);
        } else {
            struct em_dst d2;
            TRY(em_dst(v, e, e->ea, 8, &d));
            TRY(em_dst(v, e, e->ea + 8, 8, &d2));
            em_fpu(v, 0);
            memcpy(q, v->fpu + 160 + 16 * e->reg, 16);
            if (host_xcr0 && !(v->fpu[512] & 2)) q[0] = q[1] = 0;
            em_commit(e, &d, &q[0]);
            em_commit(e, &d2, &q[1]);
        }
        goto done; }
    }
    return X_FAIL;
done:
    em_done(v, e);
    return X_OK;
}

static int em_run(struct kvm_vcpu *v)
{
    struct kvm_em *e = v->emul;
    for (int i = 0; i < 4096; i++) {
        int r = em_one(v, e);
        if (r == X_USER) return EM_USER;
        if (r == X_NEED) { e->wait = W_AGAIN; return EM_NEED; }     /* the same once more when the page is there */
        if (r == X_FAULT) return EM_DONE;
        if (r == X_FAIL) {
            uint64_t w = 0;
            memcpy(&w, e->code, 8);
            KLOG_KVM(KLOG_WARN, "an instruction the emulator does not know: %02x %02x %02x %02x %02x %02x %02x %02x (%d bits) at %llx, address %llx",
                     e->code[0], e->code[1], e->code[2], e->code[3], e->code[4], e->code[5], e->code[6], e->code[7], e->bits,
                     (unsigned long long)v->rip, (unsigned long long)v->x.gpa);
            v->x.hw = w;
            return EM_FAIL;
        }
        e->nrd = 0;
        r = em_writes(v);
        if (r != EM_DONE) return r;
        if (!e->more) return EM_DONE;
    }
    return EM_DONE;                             /* a long string copy: the guest runs into it again */
}

int kvm_emulate(struct kvm_vcpu *v)
{
    if (!v->emul && !(v->emul = kzalloc(sizeof(struct kvm_em)))) return EM_FAIL;
    struct kvm_em *e = v->emul;
    e->nrd = e->nwr = e->wat = e->wait = 0;
    return em_run(v);
}

int kvm_emulate_more(struct kvm_vcpu *v)
{
    struct kvm_em *e = v->emul;
    struct kvm_run *run = v->run;
    int w = e->wait;
    kops->sync(v);
    e->wait = W_NONE;
    if (w == W_READ) {
        if (e->nrd >= 8) return EM_FAIL;
        struct em_piece *p = &e->rd[e->nrd++];
        memcpy(&p->val, run->mmio.data, 8);
        p->val &= em_mask(p->len);
        return em_run(v);
    }
    if (w == W_WRITE) {
        int r = em_writes(v);
        if (r != EM_DONE) return r;
        return e->more ? em_run(v) : EM_DONE;
    }
    if (w == W_IN) {
        const uint8_t *buf = (const uint8_t *)run + 4096;
        for (int i = 0; i < e->in_n; i++) {
            struct em_dst d;
            int r = em_dst(v, e, e->in_gva + (uint64_t)i * (uint64_t)e->in_size, e->in_size, &d);
            if (r == X_NEED && !i) { e->wait = W_IN; return EM_NEED; }     /* (all of it is in one page) */
            if (r) return r == X_FAULT ? EM_DONE : EM_FAIL;
            e->nwr = 0;
            em_commit(e, &d, buf + i * e->in_size);
            v->r[R_DI] = em_adv(v, e, R_DI, e->in_size);
        }
        e->nwr = 0;                             /* a device as INS's target: nobody does that */
        uint64_t am = em_mask(e->ad), left = 0;
        if (e->f3 || e->f2) {
            left = (v->r[R_CX] & am) - (uint64_t)e->in_n;
            v->r[R_CX] = e->ad == 4 ? left : (v->r[R_CX] & ~am) | left;
        }
        if (left) return em_run(v);
        em_done(v, e);
        return EM_DONE;
    }
    if (w == W_AGAIN) return em_run(v);
    if (w == W_OUT) return e->more ? em_run(v) : EM_DONE;
    return EM_DONE;
}
