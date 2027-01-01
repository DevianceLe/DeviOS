/* opt_emit.c -- x86-64 code for the allocated IR.
 *
 * Every operand may sit in a register or in a frame slot; r11 is the
 * scratch register (never allocated).  When an instruction needs a second
 * scratch, one register the instruction does not use is borrowed with
 * push / pop (only rbp-based addressing is used, so pushes are harmless).
 *
 * Code goes to a private buffer first.  Branches are recorded apart from the
 * bytes and laid out afterwards with the shortest encoding that reaches
 * (rel8 where it fits, iterated until stable).  Only then are the bytes, the
 * relocations and the jump tables written to the object, so a function that
 * fails here (an asm template error) leaves nothing behind and x64.c's -O0
 * code compiles it instead.
 *
 * Frame: push rbp; mov rbp, rsp; push the callee-saved registers in use;
 * sub rsp, N.  Slots live below the saved registers; rsp stays 16-aligned,
 * so calls need no padding except for an odd number of stack arguments.
 *
 * Plain C (the round-start compiler's subset), freestanding. */
#include "opt.h"


/* ------------------------------------------------------------------ */
/* the code buffer, branches, labels, relocations */
static uint8_t *cb;
static int cn, ccap;

typedef struct { int pos; int cc; int target; int lng; } OJmp;     /* cc -1: jmp */
/* cc -2: no jump but padding before a loop's first block (-O2), lng bytes of
 * nops: the loop starts on a 16-byte boundary (or 8, padding at most 10) */
#define J_PAD (-2)
static uint32_t ebase;    /* the section offset the function starts at */
static OJmp *jm;
static int njm, jmcap;

typedef struct { int off; int nj; int type; int sym; long long add; } ORel;
static ORel *rl;
static int nrl, rlcap;

typedef struct { int off; int nj; int table; } OIRef;              /* rip-relative to a jump table */
static OIRef *ir;
static int nir, ircap;

typedef struct { int *blocks; int n; int off; int nj; } OTab;
static OTab *tabs;
static int ntab, tabcap;

/* the call instructions, for the unwinder's tables (ehframe.c) */
typedef struct { int off, end, nj; OIns *x; } OSite;
static OSite *site;
static int nsite, sitecap;
static void add_site(int from, OIns *x)
{
    if (!cc_unwind) return;
    if (nsite >= sitecap) {
        int nc = sitecap ? sitecap * 2 : 32;
        OSite *nd = (OSite *)oalloc((uint32_t)nc * (uint32_t)sizeof(OSite));
        for (int i = 0; i < nsite; i++) nd[i] = site[i];
        site = nd;
        sitecap = nc;
    }
    site[nsite].off = from;
    site[nsite].end = cn;
    site[nsite].nj = njm;
    site[nsite].x = x;
    nsite++;
}

/* (cc-dwarf) -g: where each line's code starts and where each ret is, as (buffer offset, jumps before) */
typedef struct { int off, nj; int line; const char *file; } ODRow;
static ODRow *drow;
static int ndrow, drowcap;
typedef struct { int off, nj; } ODRet;
static ODRet *dret;
static int ndret, dretcap;
static void add_drow(int line, const char *file)
{
    if (!cc_debug || line <= 0) return;
    if (ndrow && drow[ndrow - 1].line == line && drow[ndrow - 1].file == file) return;
    drow = (ODRow *)cc_grow(drow, ndrow, &drowcap, (uint32_t)sizeof(ODRow));
    drow[ndrow].off = cn;
    drow[ndrow].nj = njm;
    drow[ndrow].line = line;
    drow[ndrow].file = file;
    ndrow++;
}

static int *blkoff, *blknj;       /* per block: buffer offset and jumps before it */
static int emit_err;

static void b8(int x)
{
    if (cn >= ccap) {
        int nc = ccap ? ccap * 2 : 4096;
        uint8_t *nd = (uint8_t *)oalloc((uint32_t)nc);
        for (int i = 0; i < cn; i++) nd[i] = cb[i];
        cb = nd;
        ccap = nc;
    }
    cb[cn++] = (uint8_t)x;
}
static void b16(uint32_t v) { b8((int)(v & 0xFF)); b8((int)((v >> 8) & 0xFF)); }
static void b32(uint32_t v) { b8((int)(v & 0xFF)); b8((int)((v >> 8) & 0xFF)); b8((int)((v >> 16) & 0xFF)); b8((int)(v >> 24)); }

static void add_rel(int type, int sym, long long add)
{
    if (nrl >= rlcap) {
        int nc = rlcap ? rlcap * 2 : 64;
        ORel *nd = (ORel *)oalloc((uint32_t)nc * (uint32_t)sizeof(ORel));
        for (int i = 0; i < nrl; i++) nd[i] = rl[i];
        rl = nd;
        rlcap = nc;
    }
    rl[nrl].off = cn;
    rl[nrl].nj = njm;
    rl[nrl].type = type;
    rl[nrl].sym = sym;
    rl[nrl].add = add;
    nrl++;
}

static void add_jmp(int cc, int target)
{
    if (njm >= jmcap) {
        int nc = jmcap ? jmcap * 2 : 64;
        OJmp *nd = (OJmp *)oalloc((uint32_t)nc * (uint32_t)sizeof(OJmp));
        for (int i = 0; i < njm; i++) nd[i] = jm[i];
        jm = nd;
        jmcap = nc;
    }
    jm[njm].pos = cn;
    jm[njm].cc = cc;
    jm[njm].target = target;
    jm[njm].lng = 0;
    njm++;
}


/* ------------------------------------------------------------------ */
/* operand encoding */
typedef struct { int base; int index; int scale; long long disp; int sym; int rtype; } ORM;
#define RM_RIP (-2)

static void modrm_mem(int regf, ORM *m, int immsz)
{
    int r = regf & 7;
    int ss = m->scale == 8 ? 3 : m->scale == 4 ? 2 : m->scale == 2 ? 1 : 0;
    if (m->base == RM_RIP) {
        b8(0x05 | (r << 3));
        add_rel(R_X86_64_PC32, m->sym, m->disp - 4 - immsz);
        b32(0);
        return;
    }
    if (m->base < 0) {
        b8(0x04 | (r << 3));
        b8((ss << 6) | ((m->index >= 0 ? (m->index & 7) : 4) << 3) | 5);
        if (m->sym >= 0) { add_rel(R_X86_64_32S, m->sym, m->disp); b32(0); }
        else b32((uint32_t)m->disp);
        return;
    }
    int b = m->base & 7;
    int sib = m->index >= 0 || b == 4;
    int mod;
    if (m->disp == 0 && b != 5) mod = 0;
    else if (fits8(m->disp)) mod = 1;
    else mod = 2;
    if (sib) {
        b8((mod << 6) | (r << 3) | 4);
        b8((ss << 6) | ((m->index >= 0 ? (m->index & 7) : 4) << 3) | b);
    } else b8((mod << 6) | (r << 3) | b);
    if (mod == 1) b8((int)(m->disp & 0xFF));
    else if (mod == 2) b32((uint32_t)m->disp);
}

/* [66] [REX] opcode(s) modrm: reg field regf, r/m = register rmreg or memory m */
static void enc(int p66, int w, int nop, int o1, int o2, int o3, int regf, int bytereg, int rmreg, int byterm,
                ORM *m, int immsz)
{
    int rex = 0x40;
    if (w) rex |= 8;
    if (regf & 8) rex |= 4;
    if (m) {
        if (m->base >= 0 && (m->base & 8)) rex |= 1;
        if (m->index >= 0 && (m->index & 8)) rex |= 2;
    } else if (rmreg & 8) rex |= 1;
    int force = (bytereg && regf >= 4 && regf < 8) || (!m && byterm && rmreg >= 4 && rmreg < 8);
    if (p66) b8(0x66);
    if (rex != 0x40 || force) b8(rex);
    b8(o1);
    if (nop > 1) b8(o2);
    if (nop > 2) b8(o3);
    if (!m) b8(0xC0 | ((regf & 7) << 3) | (rmreg & 7));
    else modrm_mem(regf, m, immsz);
}

/* ------------------------------------------------------------------ */
/* locations */
static int32_t slot_off(int s) { return of.slot[s].off; }

static int vreg_reg(int v) { return v >= 0 ? of.vloc[v] : -1; }

static void slot_rm(int v, ORM *m)
{
    m->base = O_RBP;
    m->index = -1;
    m->scale = 1;
    m->disp = slot_off(of.vslot[v]);
    m->sym = -1;
    m->rtype = 0;
}

/* registers this instruction's operands occupy, and the scratch registers taken */
static uint32_t ins_regs;
static uint32_t scr_taken;
static int borrowed[8];
static int nborrowed;

static void push_r(int r) { if (r & 8) b8(0x41); b8(0x50 + (r & 7)); }
static void pop_r(int r) { if (r & 8) b8(0x41); b8(0x58 + (r & 7)); }

static int get_scratch(void)
{
    if (!((scr_taken >> O_SCRATCH) & 1)) {
        scr_taken |= 1u << O_SCRATCH;
        return O_SCRATCH;
    }
    static const int pool[13] = { O_R10, O_R9, O_R8, O_RDI, O_RSI, O_RDX, O_RCX, O_RAX, O_RBX, O_R12, O_R13, O_R14, O_R15 };
    for (int i = 0; i < 13; i++) {
        int r = pool[i];
        if (((ins_regs | scr_taken) >> r) & 1) continue;
        scr_taken |= 1u << r;
        push_r(r);
        borrowed[nborrowed++] = r;
        return r;
    }
    emit_err = 1;
    return O_SCRATCH;
}

static void begin_ins(OIns *x)
{
    int buf[80];
    ins_regs = 0;
    int n = ins_uses(x, buf);
    for (int i = 0; i < n; i++) if (of.vloc[buf[i]] >= 0) ins_regs |= 1u << of.vloc[buf[i]];
    n = ins_defs(x, buf);
    for (int i = 0; i < n; i++) if (of.vloc[buf[i]] >= 0) ins_regs |= 1u << of.vloc[buf[i]];
    scr_taken = 0;
    nborrowed = 0;
}

static void end_ins(void)
{
    while (nborrowed > 0) pop_r(borrowed[--nborrowed]);
}

/* 64-bit moves between registers and vreg locations */
static void mov_rr(int w, int dst, int src)
{
    if (dst == src) return;
    enc(0, w == 8, 1, 0x89, 0, 0, src, 0, dst, 0, 0, 0);
}

static void load_v(int w, int dst, int v)        /* dst = v */
{
    int r = vreg_reg(v);
    if (r >= 0) { mov_rr(w, dst, r); return; }
    ORM m;
    slot_rm(v, &m);
    enc(0, 1, 1, 0x8B, 0, 0, dst, 0, 0, 0, &m, 0);   /* slots: always 8 bytes */
}

static void store_v(int v, int src)               /* v = src (64-bit) */
{
    int r = vreg_reg(v);
    if (r >= 0) { mov_rr(8, r, src); return; }
    ORM m;
    slot_rm(v, &m);
    enc(0, 1, 1, 0x89, 0, 0, src, 0, 0, 0, &m, 0);
}

/* a register holding v's value (v's own, or a scratch loaded with it) */
static int in_reg(int v)
{
    int r = vreg_reg(v);
    if (r >= 0) return r;
    int s = get_scratch();
    load_v(8, s, v);
    return s;
}

static void resolve_mem(OMem *m, ORM *r)
{
    r->base = -1;
    r->index = -1;
    r->scale = m->scale;
    r->disp = m->disp;
    r->sym = -1;
    r->rtype = 0;
    if (m->slot >= 0) { r->base = O_RBP; r->disp += slot_off(m->slot); }
    else if (m->sym) r->sym = x64_sym_ref(m->sym);
    else if (m->str >= 0) { long long add = 0; r->sym = x64_str_target(m->str, &add); r->disp += add; }
    int b = -1, ix = -1;
    if (m->base >= 0) b = in_reg(m->base);
    if (m->index >= 0) ix = in_reg(m->index);
    if (b >= 0) {
        if (r->base == O_RBP || r->sym >= 0) {
            /* a fixed part and a base register: the register goes to the index */
            if (ix >= 0) { emit_err = 1; return; }
            ix = b;
            r->scale = 1;
            b = -1;
        } else r->base = b;
    }
    if (ix >= 0) {
        if (ix == 4) { emit_err = 1; return; }
        r->index = ix;
    }
    if (r->sym >= 0) {
        if (r->index < 0 && r->base < 0) { r->base = RM_RIP; r->rtype = R_X86_64_PC32; }
        else r->rtype = R_X86_64_32S;
    }
    if (!fits32(r->disp)) emit_err = 1;
}

/* ------------------------------------------------------------------ */
/* instruction helpers */
static void mov_imm(int reg, long long v, int w)
{
    if (w == 4) v = (long long)(uint32_t)v;
    if (v == 0) { enc(0, 0, 1, 0x31, 0, 0, reg, 0, reg, 0, 0, 0); return; }
    if (v > 0 && v <= 0xFFFFFFFFLL) {
        if (reg & 8) b8(0x41);
        b8(0xB8 + (reg & 7));
        b32((uint32_t)v);
    } else if (fits32(v)) {
        enc(0, 1, 1, 0xC7, 0, 0, 0, 0, reg, 0, 0, 4);
        b32((uint32_t)v);
    } else {
        b8(0x48 | ((reg & 8) ? 1 : 0));
        b8(0xB8 + (reg & 7));
        b32((uint32_t)v);
        b32((uint32_t)((unsigned long long)v >> 32));
    }
}

/* the ALU "r, r/m" opcodes and the 81 /ext numbers */
static int alu_rm_opc(int sub)
{
    switch (sub) {
    case A_ADD: return 0x03;
    case A_OR: return 0x0B;
    case A_AND: return 0x23;
    case A_SUB: return 0x2B;
    case A_XOR: return 0x33;
    }
    return 0x03;
}
static int alu_ext(int sub)
{
    switch (sub) {
    case A_ADD: return 0;
    case A_OR: return 1;
    case A_AND: return 4;
    case A_SUB: return 5;
    case A_XOR: return 6;
    }
    return 0;
}
static int shift_ext(int sub)
{
    switch (sub) {
    case A_ROL: return 0;
    case A_ROR: return 1;
    case A_SHL: return 4;
    case A_SHR: return 5;
    case A_SAR: return 7;
    }
    return 4;
}

/* op reg, v   (v in a register or a slot) */
static void op_r_v(int w, int opc, int reg, int v)
{
    int r = vreg_reg(v);
    if (r >= 0) { enc(0, w == 8, 1, opc, 0, 0, reg, 0, r, 0, 0, 0); return; }
    ORM m;
    slot_rm(v, &m);
    enc(0, w == 8, 1, opc, 0, 0, reg, 0, 0, 0, &m, 0);
}

/* the flags: the ALU instruction (add, sub, and, or, xor) whose result they
 * hold, when it was the last thing emitted (a compare of that result with 0,
 * or of x - 1 with -1, then needs no cmp) */
static OIns *flags_of, *flags_prev;
static int flag_op(int sub) { return sub == A_ADD || sub == A_SUB || sub == A_AND || sub == A_OR || sub == A_XOR; }

static void op_r_imm(int w, int sub, int reg, long long imm)
{
    if (fits8(imm)) { enc(0, w == 8, 1, 0x83, 0, 0, alu_ext(sub), 0, reg, 0, 0, 1); b8((int)(imm & 0xFF)); }
    else { enc(0, w == 8, 1, 0x81, 0, 0, alu_ext(sub), 0, reg, 0, 0, 4); b32((uint32_t)imm); }
}

static void cmp_ins(OIns *x)
{
    int w = x->w;
    int ra = vreg_reg(x->a);
    if (x->test) {
        int a = ra >= 0 ? ra : in_reg(x->a);
        if (x->bimm) {
            long long im = x->imm;
            if (im >= 0 && im <= 255) { enc(0, 0, 1, 0xF6, 0, 0, 0, 0, a, 1, 0, 1); b8((int)im); return; }
            enc(0, w == 8, 1, 0xF7, 0, 0, 0, 0, a, 0, 0, 4);
            b32((uint32_t)im);
            return;
        }
        int rb = in_reg(x->b);
        enc(0, w == 8, 1, 0x85, 0, 0, rb, 0, a, 0, 0, 0);
        return;
    }
    if (x->bimm) {
        if (x->imm == 0 && ra >= 0) { enc(0, w == 8, 1, 0x85, 0, 0, ra, 0, ra, 0, 0, 0); return; }
        if (ra >= 0) {
            if (fits8(x->imm)) { enc(0, w == 8, 1, 0x83, 0, 0, 7, 0, ra, 0, 0, 1); b8((int)(x->imm & 0xFF)); }
            else { enc(0, w == 8, 1, 0x81, 0, 0, 7, 0, ra, 0, 0, 4); b32((uint32_t)x->imm); }
            return;
        }
        ORM m;
        slot_rm(x->a, &m);
        if (fits8(x->imm)) { enc(0, w == 8, 1, 0x83, 0, 0, 7, 0, 0, 0, &m, 1); b8((int)(x->imm & 0xFF)); }
        else { enc(0, w == 8, 1, 0x81, 0, 0, 7, 0, 0, 0, &m, 4); b32((uint32_t)x->imm); }
        return;
    }
    int a = ra >= 0 ? ra : in_reg(x->a);
    op_r_v(w, 0x3B, a, x->b);
}

/* ------------------------------------------------------------------ */
/* parallel moves into registers (calls, parameters) */
typedef struct { int dst; int kind; int src; long long imm; int v; } OMove;   /* kind 0 reg, 1 vreg slot, 2 imm, 3 slot src */

static void par_moves(OMove *mv, int n)
{
    int done[16];
    for (int i = 0; i < n; i++) done[i] = (mv[i].kind == 0 && mv[i].src == mv[i].dst);
    for (;;) {
        int left = 0, progress = 0;
        for (int i = 0; i < n; i++) {
            if (done[i]) continue;
            left = 1;
            int blocked = 0;
            for (int j = 0; j < n; j++)
                if (!done[j] && j != i && mv[j].kind == 0 && mv[j].src == mv[i].dst) blocked = 1;
            if (blocked) continue;
            if (mv[i].kind == 0) mov_rr(8, mv[i].dst, mv[i].src);
            else if (mv[i].kind == 1) load_v(8, mv[i].dst, mv[i].v);
            else if (mv[i].kind == 3) {
                ORM m;
                m.base = O_RBP; m.index = -1; m.scale = 1; m.disp = slot_off(mv[i].src); m.sym = -1; m.rtype = 0;
                enc(0, 1, 1, 0x8B, 0, 0, mv[i].dst, 0, 0, 0, &m, 0);
            }
            else mov_imm(mv[i].dst, mv[i].imm, 8);
            done[i] = 1;
            progress = 1;
        }
        if (!left) return;
        if (progress) continue;
        /* a cycle of register moves: exchange */
        for (int i = 0; i < n; i++) {
            if (done[i] || mv[i].kind != 0) continue;
            int d = mv[i].dst, s = mv[i].src;
            enc(0, 1, 1, 0x87, 0, 0, s, 0, d, 0, 0, 0);
            done[i] = 1;
            for (int j = 0; j < n; j++) {
                if (done[j] || mv[j].kind != 0) continue;
                if (mv[j].src == d) mv[j].src = s;
                else if (mv[j].src == s) mv[j].src = d;
                if (mv[j].kind == 0 && mv[j].src == mv[j].dst) done[j] = 1;
            }
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* the frame */
static int nsaved;
static int saved_regs[5];
static int32_t frame_sz;

static void layout_frame(void)
{
    uint32_t used = oused_callee();
    static const int csr[5] = { O_RBX, O_R12, O_R13, O_R14, O_R15 };
    nsaved = 0;
    for (int i = 0; i < 5; i++) if ((used >> csr[i]) & 1) saved_regs[nsaved++] = csr[i];
    uint32_t cur = (uint32_t)nsaved * 8;
    for (int s = 0; s < of.nslot; s++) {
        if (of.slot[s].fixed) continue;
        uint32_t al = of.slot[s].align;
        if (al > 16) al = 16;
        cur += of.slot[s].size;
        cur = (cur + al - 1) / al * al;
        of.slot[s].off = -(int32_t)cur;
    }
    uint32_t tot = (cur + 15u) & ~15u;
    frame_sz = (int32_t)(tot - (uint32_t)nsaved * 8);
}

static void prologue(void)
{
    b8(0x55);                                  /* push rbp */
    b8(0x48); b8(0x89); b8(0xE5);              /* mov rbp, rsp */
    for (int i = 0; i < nsaved; i++) push_r(saved_regs[i]);
    if (frame_sz > 0) {
        if (frame_sz <= 127) { b8(0x48); b8(0x83); b8(0xEC); b8(frame_sz); }
        else { b8(0x48); b8(0x81); b8(0xEC); b32((uint32_t)frame_sz); }
    }
}

static void epilogue(void)
{
    if (nsaved == 0) {
        if (frame_sz > 0) b8(0xC9);            /* leave */
        else b8(0x5D);                         /* pop rbp */
        b8(0xC3);
        return;
    }
    if (frame_sz > 0) {
        /* lea rsp, [rbp - 8*nsaved] */
        int32_t d = -8 * nsaved;
        b8(0x48); b8(0x8D); b8(0x65); b8(d & 0xFF);
    }
    for (int i = nsaved - 1; i >= 0; i--) pop_r(saved_regs[i]);
    b8(0x5D);
    b8(0xC3);
}

/* (cc-dwarf) the epilogue just written ends in its ret */
static void note_ret(void)
{
    if (!cc_debug) return;
    dret = (ODRet *)cc_grow(dret, ndret, &dretcap, (uint32_t)sizeof(ODRet));
    dret[ndret].off = cn - 1;
    dret[ndret].nj = njm;
    ndret++;
}

/* ------------------------------------------------------------------ */
/* instructions */
static void e_mov(OIns *x)
{
    int d = vreg_reg(x->d), a = vreg_reg(x->a);
    if (d >= 0 && d == a) return;
    if (d < 0 && a < 0 && of.vslot[x->d] == of.vslot[x->a]) return;
    if (d >= 0) { load_v(x->w, d, x->a); return; }
    if (a >= 0) {
        if (x->w == 4) { int s = get_scratch(); mov_rr(4, s, a); store_v(x->d, s); return; }
        store_v(x->d, a);
        return;
    }
    int s = get_scratch();
    load_v(8, s, x->a);
    if (x->w == 4) mov_rr(4, s, s);
    store_v(x->d, s);
}

static void e_li(OIns *x)
{
    int d = vreg_reg(x->d);
    if (d >= 0) { mov_imm(d, x->imm, x->w); return; }
    long long v = x->w == 4 ? (long long)(uint32_t)x->imm : x->imm;
    if (fits32(v)) {
        ORM m;
        slot_rm(x->d, &m);
        enc(0, 1, 1, 0xC7, 0, 0, 0, 0, 0, 0, &m, 4);
        b32((uint32_t)v);
        return;
    }
    int s = get_scratch();
    mov_imm(s, x->imm, x->w);
    store_v(x->d, s);
}

static void e_lea(OIns *x)
{
    ORM m;
    resolve_mem(&x->m, &m);
    int d = vreg_reg(x->d);
    int r = d >= 0 ? d : get_scratch();
    enc(0, 1, 1, 0x8D, 0, 0, r, 0, 0, 0, &m, 0);
    if (d < 0) store_v(x->d, r);
}

static void e_load(OIns *x)
{
    ORM m;
    resolve_mem(&x->m, &m);
    int d = vreg_reg(x->d);
    int r = d >= 0 ? d : get_scratch();
    switch (x->w) {
    case 1: enc(0, 0, 2, 0x0F, x->sg ? 0xBE : 0xB6, 0, r, 0, 0, 0, &m, 0); break;
    case 2: enc(0, 0, 2, 0x0F, x->sg ? 0xBF : 0xB7, 0, r, 0, 0, 0, &m, 0); break;
    case 4: enc(0, 0, 1, 0x8B, 0, 0, r, 0, 0, 0, &m, 0); break;
    default: enc(0, 1, 1, 0x8B, 0, 0, r, 0, 0, 0, &m, 0); break;
    }
    if (d < 0) store_v(x->d, r);
}

static void e_store(OIns *x)
{
    ORM m;
    int src = -1;
    if (!x->bimm) src = in_reg(x->a);
    resolve_mem(&x->m, &m);
    int w = x->w;
    if (x->bimm) {
        long long v = x->imm;
        if (w == 1) { enc(0, 0, 1, 0xC6, 0, 0, 0, 0, 0, 0, &m, 1); b8((int)(v & 0xFF)); }
        else if (w == 2) { enc(1, 0, 1, 0xC7, 0, 0, 0, 0, 0, 0, &m, 2); b16((uint32_t)(v & 0xFFFF)); }
        else { enc(0, w == 8, 1, 0xC7, 0, 0, 0, 0, 0, 0, &m, 4); b32((uint32_t)v); }
        return;
    }
    if (w == 1) enc(0, 0, 1, 0x88, 0, 0, src, 1, 0, 0, &m, 0);
    else if (w == 2) enc(1, 0, 1, 0x89, 0, 0, src, 0, 0, 0, &m, 0);
    else enc(0, w == 8, 1, 0x89, 0, 0, src, 0, 0, 0, &m, 0);
}

static int is_shift(int sub) { return sub == A_SHL || sub == A_SHR || sub == A_SAR || sub == A_ROL || sub == A_ROR; }

static void e_alu(OIns *x)
{
    int w = x->w;
    int W = w == 8;
    int d = vreg_reg(x->d), a = vreg_reg(x->a);
    int b = x->bimm ? -1 : vreg_reg(x->b);
    int sub = x->sub;
    if (is_shift(sub) && !x->bimm) {
        if (d >= 0 && b == O_RCX && d != O_RCX) {
            if (a != d) load_v(w, d, x->a);
            enc(0, W, 1, 0xD3, 0, 0, shift_ext(sub), 0, d, 0, 0, 0);
            return;
        }
        int s = get_scratch();
        load_v(8, s, x->a);
        if (b != O_RCX) load_v(8, O_RCX, x->b);
        enc(0, W, 1, 0xD3, 0, 0, shift_ext(sub), 0, s, 0, 0, 0);
        store_v(x->d, s);
        return;
    }
    int r = d >= 0 ? d : get_scratch();
    if (x->bimm) {
        long long im = x->imm;
        if (sub == A_MUL) {
            /* imul r, a, imm */
            ORM am;
            ORM *pm = 0;
            if (a < 0) { slot_rm(x->a, &am); pm = &am; }
            if (fits8(im)) { enc(0, W, 1, 0x6B, 0, 0, r, 0, a, 0, pm, 1); b8((int)(im & 0xFF)); }
            else { enc(0, W, 1, 0x69, 0, 0, r, 0, a, 0, pm, 4); b32((uint32_t)im); }
            if (d < 0) store_v(x->d, r);
            return;
        }
        if (sub == A_ADD && a >= 0 && a != r && fits32(im)) {
            /* lea r, [a + imm] */
            ORM m;
            m.base = a; m.index = -1; m.scale = 1; m.disp = im; m.sym = -1; m.rtype = 0;
            enc(0, W, 1, 0x8D, 0, 0, r, 0, 0, 0, &m, 0);
            if (d < 0) store_v(x->d, r);
            return;
        }
        if (a != r) load_v(w, r, x->a);
        if (is_shift(sub)) {
            int c = (int)(im & (w == 8 ? 63 : 31));
            if (c == 1) enc(0, W, 1, 0xD1, 0, 0, shift_ext(sub), 0, r, 0, 0, 0);
            else { enc(0, W, 1, 0xC1, 0, 0, shift_ext(sub), 0, r, 0, 0, 1); b8(c); }
        } else {
            op_r_imm(w, sub, r, im);
            if (flag_op(sub)) flags_of = x;
        }
        if (d < 0) store_v(x->d, r);
        return;
    }
    int comm = sub == A_ADD || sub == A_AND || sub == A_OR || sub == A_XOR || sub == A_MUL;
    if (b >= 0 && b == r && x->a != x->b) {
        /* the destination register holds b */
        if (comm) {
            if (sub == A_MUL) {
                if (a >= 0) enc(0, W, 2, 0x0F, 0xAF, 0, r, 0, a, 0, 0, 0);
                else { ORM m; slot_rm(x->a, &m); enc(0, W, 2, 0x0F, 0xAF, 0, r, 0, 0, 0, &m, 0); }
            } else op_r_v(w, alu_rm_opc(sub), r, x->a);
        } else {
            int s = get_scratch();
            mov_rr(8, s, b);
            load_v(w, r, x->a);
            enc(0, W, 1, alu_rm_opc(sub), 0, 0, r, 0, s, 0, 0, 0);
        }
        if (d < 0) store_v(x->d, r);
        return;
    }
    if (sub == A_ADD && a >= 0 && b >= 0 && a != r && b != r) {
        ORM m;
        m.base = a; m.index = b; m.scale = 1; m.disp = 0; m.sym = -1; m.rtype = 0;
        if (b == 4) { m.base = b; m.index = a; }
        enc(0, W, 1, 0x8D, 0, 0, r, 0, 0, 0, &m, 0);
        if (d < 0) store_v(x->d, r);
        return;
    }
    if (a != r) load_v(w, r, x->a);
    if (sub == A_MUL) {
        if (b >= 0) enc(0, W, 2, 0x0F, 0xAF, 0, r, 0, b, 0, 0, 0);
        else { ORM m; slot_rm(x->b, &m); enc(0, W, 2, 0x0F, 0xAF, 0, r, 0, 0, 0, &m, 0); }
    } else {
        op_r_v(w, alu_rm_opc(sub), r, x->b);
        if (flag_op(sub)) flags_of = x;
    }
    if (d < 0) store_v(x->d, r);
}

static void e_div(OIns *x)
{
    int w = x->w, W = w == 8;
    int b = vreg_reg(x->b);
    int sg = x->sub == D_SDIV || x->sub == D_SMOD;
    int divisor = b;
    if (b == O_RAX || b == O_RDX) { mov_rr(8, O_SCRATCH, b); divisor = O_SCRATCH; scr_taken |= 1u << O_SCRATCH; }
    load_v(8, O_RAX, x->a);
    if (sg) { if (W) b8(0x48); b8(0x99); }
    else enc(0, 0, 1, 0x31, 0, 0, O_RDX, 0, O_RDX, 0, 0, 0);
    if (divisor >= 0) enc(0, W, 1, 0xF7, 0, 0, sg ? 7 : 6, 0, divisor, 0, 0, 0);
    else { ORM m; slot_rm(x->b, &m); enc(0, W, 1, 0xF7, 0, 0, sg ? 7 : 6, 0, 0, 0, &m, 0); }
    int res = (x->sub == D_SMOD || x->sub == D_UMOD) ? O_RDX : O_RAX;
    store_v(x->d, res);
}

static void e_un(OIns *x)
{
    int w = x->w;
    int d = vreg_reg(x->d), a = vreg_reg(x->a);
    int r = d >= 0 ? d : get_scratch();
    if (a != r) load_v(w, r, x->a);
    if (x->sub == U_BSWAP) {                   /* bswap r: [REX] 0F C8+r */
        int rex = 0x40 | (w == 8 ? 8 : 0) | (r & 8 ? 1 : 0);
        if (rex != 0x40) b8(rex);
        b8(0x0F);
        b8(0xC8 | (r & 7));
    } else enc(0, w == 8, 1, 0xF7, 0, 0, x->sub == U_NEG ? 3 : 2, 0, r, 0, 0, 0);
    if (d < 0) store_v(x->d, r);
}

static void e_ext(OIns *x)
{
    int d = vreg_reg(x->d), a = vreg_reg(x->a);
    int r = d >= 0 ? d : get_scratch();
    ORM m;
    ORM *pm = 0;
    if (a < 0) { slot_rm(x->a, &m); pm = &m; }
    switch (x->sub) {
    case X_S8: enc(0, 0, 2, 0x0F, 0xBE, 0, r, 0, a, 1, pm, 0); break;
    case X_U8: enc(0, 0, 2, 0x0F, 0xB6, 0, r, 0, a, 1, pm, 0); break;
    case X_S16: enc(0, 0, 2, 0x0F, 0xBF, 0, r, 0, a, 0, pm, 0); break;
    case X_U16: enc(0, 0, 2, 0x0F, 0xB7, 0, r, 0, a, 0, pm, 0); break;
    case X_S32: enc(0, 1, 1, 0x63, 0, 0, r, 0, a, 0, pm, 0); break;
    case X_U32: enc(0, 0, 1, 0x8B, 0, 0, r, 0, a, 0, pm, 0); break;
    }
    if (d < 0) store_v(x->d, r);
}

static void e_setcc(OIns *x)
{
    int d = vreg_reg(x->d);
    cmp_ins(x);
    int r = d >= 0 ? d : get_scratch();
    enc(0, 0, 2, 0x0F, 0x90 | x->sub, 0, 0, 0, r, 1, 0, 0);
    enc(0, 0, 2, 0x0F, 0xB6, 0, r, 0, r, 1, 0, 0);
    if (d < 0) store_v(x->d, r);
}

static void e_frameaddr(OIns *x)
{
    store_v(x->d, O_RBP);
}

static const int argreg[6] = { O_RDI, O_RSI, O_RDX, O_RCX, O_R8, O_R9 };

static void push_v(int v)
{
    int r = vreg_reg(v);
    if (r >= 0) { push_r(r); return; }
    ORM m;
    slot_rm(v, &m);
    enc(0, 0, 1, 0xFF, 0, 0, 6, 0, 0, 0, &m, 0);
}

static void pop_v(int v)
{
    int r = vreg_reg(v);
    if (r >= 0) { pop_r(r); return; }
    ORM m;
    slot_rm(v, &m);
    enc(0, 0, 1, 0x8F, 0, 0, 0, 0, 0, 0, &m, 0);
}

static void e_call(OIns *x)
{
    int na = x->nargs;
    int nstack = na > 6 ? na - 6 : 0;
    int pad = nstack & 1;
    if (pad) { b8(0x48); b8(0x83); b8(0xEC); b8(8); }
    for (int i = na - 1; i >= 6; i--) push_v(x->args[i]);
    OMove mv[8];
    int n = 0;
    int nreg = na > 6 ? 6 : na;
    for (int i = 0; i < nreg; i++) {
        int v = x->args[i];
        mv[n].dst = argreg[i];
        mv[n].imm = 0;
        mv[n].v = v;
        if (of.vloc[v] >= 0) { mv[n].kind = 0; mv[n].src = of.vloc[v]; }
        else { mv[n].kind = 1; mv[n].src = -1; }
        n++;
    }
    if (!x->callee) {
        int v = x->a;
        mv[n].dst = O_R11;
        mv[n].imm = 0;
        mv[n].v = v;
        if (of.vloc[v] >= 0) { mv[n].kind = 0; mv[n].src = of.vloc[v]; }
        else { mv[n].kind = 1; mv[n].src = -1; }
        n++;
    }
    par_moves(mv, n);
    if (x->variadic) { b8(0x31); b8(0xC0); }
    int from = cn;
    if (x->callee) {
        b8(0xE8);
        add_rel(R_X86_64_PLT32, x64_sym_ref(x->callee), -4);
        b32(0);
    } else { b8(0x41); b8(0xFF); b8(0xD3); }
    add_site(from, x);
    if (nstack + pad) {
        int k = 8 * (nstack + pad);
        if (k <= 127) { b8(0x48); b8(0x83); b8(0xC4); b8(k); }
        else { b8(0x48); b8(0x81); b8(0xC4); b32((uint32_t)k); }
    }
    if (x->d >= 0) {
        int d = vreg_reg(x->d);
        int r = d >= 0 ? d : O_RAX;
        if (x->rsz == 1) enc(0, 0, 2, 0x0F, x->sg ? 0xBE : 0xB6, 0, r, 0, O_RAX, 1, 0, 0);
        else if (x->rsz == 2) enc(0, 0, 2, 0x0F, x->sg ? 0xBF : 0xB7, 0, r, 0, O_RAX, 0, 0, 0);
        else mov_rr(8, r, O_RAX);
        if (d < 0) store_v(x->d, r);
    }
}

static void e_params(OIns *x)
{
    OMove mv[8];
    int n = 0;
    /* spilled parameters first: stores destroy no register */
    for (int i = 0; i < x->nargs; i++) {
        int v = x->args[i];
        if (of.vloc[v] < 0) store_v(v, argreg[i]);
    }
    for (int i = 0; i < x->nargs; i++) {
        int v = x->args[i];
        if (of.vloc[v] < 0) continue;
        mv[n].dst = of.vloc[v];
        mv[n].kind = 0;
        mv[n].src = argreg[i];
        mv[n].imm = 0;
        mv[n].v = -1;
        n++;
    }
    par_moves(mv, n);
}

/* an exception arrives: rax = it, rdx = the handler's number.  rsp is still where the call had it (its
 * stack arguments are there): back to the frame's end */
static void e_ehpad(OIns *x)
{
    static const int from[2] = { O_RAX, O_RDX };
    OMove mv[2];
    ORM m;
    int n = 0;
    m.base = O_RBP; m.index = -1; m.scale = 1; m.disp = -(long long)(8 * nsaved + frame_sz); m.sym = -1; m.rtype = 0;
    enc(0, 1, 1, 0x8D, 0, 0, O_RSP, 0, 0, 0, &m, 0);
    for (int i = 0; i < 2; i++) if (of.vloc[x->args[i]] < 0) store_v(x->args[i], from[i]);
    for (int i = 0; i < 2; i++) {
        int v = x->args[i];
        if (of.vloc[v] < 0) continue;
        mv[n].dst = of.vloc[v];
        mv[n].kind = 0;
        mv[n].src = from[i];
        mv[n].imm = 0;
        mv[n].v = -1;
        n++;
    }
    par_moves(mv, n);
}

static void e_xadd(OIns *x)
{
    int w = x->w;
    int s = O_SCRATCH;
    scr_taken |= 1u << O_SCRATCH;
    load_v(8, s, x->b);
    if (x->sub == OP_SUB) enc(0, w == 8, 1, 0xF7, 0, 0, 3, 0, s, 0, 0, 0);
    int p = in_reg(x->a);
    ORM m;
    m.base = p; m.index = -1; m.scale = 1; m.disp = 0; m.sym = -1; m.rtype = 0;
    b8(0xF0);
    if (w == 1) enc(0, 0, 2, 0x0F, 0xC0, 0, s, 1, 0, 0, &m, 0);
    else enc(w == 2, w == 8, 2, 0x0F, 0xC1, 0, s, 0, 0, 0, &m, 0);
    int ww = w == 8 ? 8 : 4;
    op_r_v(ww, x->sub == OP_SUB ? 0x2B : 0x03, s, x->b);
    store_v(x->d, s);
}

static void e_copy(OIns *x)
{
    uint32_t n = (uint32_t)x->imm;
    ORM m;
    if (n >= OPT_REP_MIN) {
        resolve_mem(&x->m, &m);
        enc(0, 1, 1, 0x8D, 0, 0, O_R11, 0, 0, 0, &m, 0);      /* lea r11, dst */
        load_v(8, O_RSI, x->b);
        mov_rr(8, O_RDI, O_R11);
        mov_imm(O_RCX, n, 4);
        b8(0xF3); b8(0xA4);
        return;
    }
    resolve_mem(&x->m, &m);
    int s = in_reg(x->b);
    int t = get_scratch();
    uint32_t off = 0;
    while (off < n) {
        uint32_t left = n - off;
        int sz = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
        ORM sm;
        sm.base = s; sm.index = -1; sm.scale = 1; sm.disp = off; sm.sym = -1; sm.rtype = 0;
        ORM dm = m;
        dm.disp = m.disp + off;
        if (sz == 8) { enc(0, 1, 1, 0x8B, 0, 0, t, 0, 0, 0, &sm, 0); enc(0, 1, 1, 0x89, 0, 0, t, 0, 0, 0, &dm, 0); }
        else if (sz == 4) { enc(0, 0, 1, 0x8B, 0, 0, t, 0, 0, 0, &sm, 0); enc(0, 0, 1, 0x89, 0, 0, t, 0, 0, 0, &dm, 0); }
        else if (sz == 2) { enc(0, 0, 2, 0x0F, 0xB7, 0, t, 0, 0, 0, &sm, 0); enc(1, 0, 1, 0x89, 0, 0, t, 0, 0, 0, &dm, 0); }
        else { enc(0, 0, 2, 0x0F, 0xB6, 0, t, 0, 0, 0, &sm, 0); enc(0, 0, 1, 0x88, 0, 0, t, 1, 0, 0, &dm, 0); }
        off += (uint32_t)sz;
    }
}

static void e_zero(OIns *x)
{
    uint32_t n = (uint32_t)x->imm;
    ORM m;
    resolve_mem(&x->m, &m);
    if (n >= OPT_REP_MIN) {
        enc(0, 1, 1, 0x8D, 0, 0, O_RDI, 0, 0, 0, &m, 0);      /* lea rdi, dst */
        enc(0, 0, 1, 0x31, 0, 0, O_RAX, 0, O_RAX, 0, 0, 0);
        mov_imm(O_RCX, n, 4);
        b8(0xF3); b8(0xAA);
        return;
    }
    uint32_t off = 0;
    while (off < n) {
        uint32_t left = n - off;
        int sz = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
        ORM dm = m;
        dm.disp = m.disp + off;
        if (sz == 8) { enc(0, 1, 1, 0xC7, 0, 0, 0, 0, 0, 0, &dm, 4); b32(0); }
        else if (sz == 4) { enc(0, 0, 1, 0xC7, 0, 0, 0, 0, 0, 0, &dm, 4); b32(0); }
        else if (sz == 2) { enc(1, 0, 1, 0xC7, 0, 0, 0, 0, 0, 0, &dm, 2); b16(0); }
        else { enc(0, 0, 1, 0xC6, 0, 0, 0, 0, 0, 0, &dm, 1); b8(0); }
        off += (uint32_t)sz;
    }
}

static const int asm_pool[9] = { O_RAX, O_RCX, O_RDX, O_RSI, O_RDI, O_R8, O_R9, O_R10, O_R11 };

static void e_asm(OIns *x)
{
    OAsm *a = (OAsm *)(unsigned long)x->imm;
    Node *n = x->node;
    int nops = a->nops;
    int reg[MAXASMOPS], kind[MAXASMOPS], size[MAXASMOPS];
    long long imm[MAXASMOPS];
    int used = (1 << O_RSP) | (1 << O_RBP) | (int)a->clob;
    for (int k = 0; k < nops; k++) {
        reg[k] = a->fixed[k];
        kind[k] = a->kind[k];
        size[k] = a->size[k];
        imm[k] = a->imm[k];
    }
    for (int k = 0; k < nops; k++)
        if ((kind[k] == 1 && reg[k] < 0 && a->match[k] < 0) || kind[k] == 3) {
            int r = -1;
            for (int i = 0; i < 9; i++) if (!((used >> asm_pool[i]) & 1)) { r = asm_pool[i]; break; }
            if (r < 0) { emit_err = 1; return; }
            used |= 1 << r;
            reg[k] = r;
        }
    for (int k = 0; k < nops; k++) if (a->match[k] >= 0) reg[k] = reg[a->match[k]];
    int pregs[MAXASMOPS], np = 0;
    for (int k = 0; k < nops; k++) {
        int in = x->args[2 * k];
        if (kind[k] == 3) { push_v(in); pregs[np++] = reg[k]; }
        else if (kind[k] == 1 && !a->is_out[k] && !a->isconst[k]) { push_v(in); pregs[np++] = reg[k]; }
        else if (kind[k] == 1 && a->is_out[k] && a->inout[k]) { push_v(in); pregs[np++] = reg[k]; }
    }
    for (int i = np - 1; i >= 0; i--) pop_r(pregs[i]);
    for (int k = 0; k < nops; k++)
        if (kind[k] == 1 && !a->is_out[k] && a->isconst[k]) mov_imm(reg[k], imm[k], size[k] == 8 ? 8 : 4);
    uint8_t code[512];
    int nb = cc_asm_template(n->sval ? n->sval : "", n->slen, n->op == 0, nops, kind, reg, size, imm, 1,
                             code, (uint32_t)sizeof code, n->file, n->line);
    if (nb < 0) { emit_err = 1; return; }
    for (int i = 0; i < nb; i++) b8(code[i]);
    int outs[MAXASMOPS], no = 0;
    for (int k = 0; k < nops; k++)
        if (a->is_out[k] && kind[k] == 1) { push_r(reg[k]); outs[no++] = k; }
    for (int i = no - 1; i >= 0; i--) pop_v(x->args[2 * outs[i] + 1]);
}

static void e_switch(OIns *x)
{
    /* lea r11, [rip + table]; movsxd d, [r11 + a*4]; add d, r11; jmp d */
    if (ntab >= tabcap) {
        int nc = tabcap ? tabcap * 2 : 8;
        OTab *nd = (OTab *)oalloc((uint32_t)nc * (uint32_t)sizeof(OTab));
        for (int i = 0; i < ntab; i++) nd[i] = tabs[i];
        tabs = nd;
        tabcap = nc;
    }
    int t = ntab++;
    tabs[t].blocks = x->args;
    tabs[t].n = x->nargs;
    scr_taken |= 1u << O_SCRATCH;
    b8(0x4C); b8(0x8D); b8(0x1D);
    if (nir >= ircap) {
        int nc = ircap ? ircap * 2 : 8;
        OIRef *nd = (OIRef *)oalloc((uint32_t)nc * (uint32_t)sizeof(OIRef));
        for (int i = 0; i < nir; i++) nd[i] = ir[i];
        ir = nd;
        ircap = nc;
    }
    ir[nir].off = cn;
    ir[nir].nj = njm;
    ir[nir].table = t;
    nir++;
    b32(0);
    int d = vreg_reg(x->d);
    if (d < 0) { emit_err = 1; return; }
    int a = vreg_reg(x->a);
    if (a < 0) { load_v(8, d, x->a); a = d; }
    ORM m;
    m.base = O_R11; m.index = a; m.scale = 4; m.disp = 0; m.sym = -1; m.rtype = 0;
    if (a == 4) { emit_err = 1; return; }
    enc(0, 1, 1, 0x63, 0, 0, d, 0, 0, 0, &m, 0);
    enc(0, 1, 1, 0x01, 0, 0, O_R11, 0, d, 0, 0, 0);
    enc(0, 0, 1, 0xFF, 0, 0, 4, 0, d, 0, 0, 0);
}

/* the register allocator's moves (I_PMOV): stores first, then the register
 * moves as one parallel move, loads last */
static void e_pmov(OIns *x)
{
    int n = x->nargs;
    int *a = x->args;
    OMove mv[16];
    int nm = 0;
    for (int i = 0; i < n; i++) {
        int dk = a[4 * i], dv = a[4 * i + 1], sk = a[4 * i + 2], sv = a[4 * i + 3];
        if (dk != 1) continue;
        ORM m;
        m.base = O_RBP; m.index = -1; m.scale = 1; m.disp = slot_off(dv); m.sym = -1; m.rtype = 0;
        if (sk == 0) enc(0, 1, 1, 0x89, 0, 0, sv, 0, 0, 0, &m, 0);
        else if (sv != dv) {
            ORM ms;
            ms.base = O_RBP; ms.index = -1; ms.scale = 1; ms.disp = slot_off(sv); ms.sym = -1; ms.rtype = 0;
            enc(0, 1, 1, 0x8B, 0, 0, O_R11, 0, 0, 0, &ms, 0);
            enc(0, 1, 1, 0x89, 0, 0, O_R11, 0, 0, 0, &m, 0);
        }
    }
    for (int i = 0; i < n; i++) {
        int dk = a[4 * i], dv = a[4 * i + 1], sk = a[4 * i + 2], sv = a[4 * i + 3];
        if (dk != 0) continue;
        if (nm >= 16) { emit_err = 1; return; }
        mv[nm].dst = dv;
        mv[nm].kind = sk == 0 ? 0 : 3;
        mv[nm].src = sv;
        mv[nm].imm = 0;
        mv[nm].v = -1;
        nm++;
    }
    par_moves(mv, nm);
}

/* the bytes of the epilogue: [lea rsp] pops pop-rbp ret (or leave/pop-rbp ret) */
static int epilogue_size(void)
{
    if (nsaved == 0) return 2;
    int n = (frame_sz > 0 ? 4 : 0) + 2;
    for (int i = 0; i < nsaved; i++) n += saved_regs[i] >= 8 ? 2 : 1;
    return n;
}

/* a return: the first one emits the epilogue, the others jump to it when
 * that is shorter (the pseudo block of.nblk marks it) */
static void e_ret(OIns *x)
{
    if (x->a >= 0) load_v(8, O_RAX, x->a);
    if (blkoff[of.nblk] >= 0 && epilogue_size() > 4) {
        add_jmp(-1, of.nblk);
        return;
    }
    blkoff[of.nblk] = cn;
    blknj[of.nblk] = njm;
    epilogue();
    note_ret();
}

static int next_block(int i) { return i + 1 < of.norder ? of.order[i + 1] : -1; }

static void e_branch(OIns *x, int i)
{
    int nx = next_block(i);
    if (x->op == I_JMP) {
        if (x->t != nx) add_jmp(-1, x->t);
        return;
    }
    int cc = x->sub;
    OIns *f = flags_prev;
    int fused = 0;
    if (f && f == x->prev && !x->test && x->bimm && f->d == x->a && f->w == x->w) {
        if (x->imm == 0 && (x->sub == OC_E || x->sub == OC_NE)) fused = 1;
        else if (x->imm == -1 && f->bimm && (x->sub == OC_E || x->sub == OC_NE) &&
                 ((f->sub == A_ADD && f->imm == -1) || (f->sub == A_SUB && f->imm == 1))) {
            /* x + -1 carries unless x was 0; x - 1 borrows only when it was */
            int nz = f->sub == A_ADD ? OC_B : OC_AE;     /* "the result is not -1" */
            cc = x->sub == OC_NE ? nz : nz ^ 1;
            fused = 1;
        }
    }
    if (!fused) cmp_ins(x);
    end_ins();
    if (x->t == nx) add_jmp(cc ^ 1, x->f);
    else {
        add_jmp(cc, x->t);
        if (x->f != nx) add_jmp(-1, x->f);
    }
}

static void emit_ins(OIns *x, int i)
{
    flags_prev = flags_of;
    flags_of = 0;
    if (x->dline) add_drow(x->dline, x->dfile);
    if (x->op == I_PMOV) { e_pmov(x); return; }
    oloc_at(x);
    begin_ins(x);
    switch (x->op) {
    case I_NOP: break;
    case I_MOV: e_mov(x); break;
    case I_LI: e_li(x); break;
    case I_LEA: e_lea(x); break;
    case I_LOAD: e_load(x); break;
    case I_STORE: e_store(x); break;
    case I_ALU: e_alu(x); break;
    case I_DIV: e_div(x); break;
    case I_UN: e_un(x); break;
    case I_EXT: e_ext(x); break;
    case I_SETCC: e_setcc(x); break;
    case I_CBR: case I_JMP: e_branch(x, i); return;
    case I_SWITCH: e_switch(x); break;
    case I_CALL:
        e_call(x);
        if (x->f >= 0) { end_ins(); if (x->t != next_block(i)) add_jmp(-1, x->t); return; }
        break;
    case I_RET: e_ret(x); break;
    case I_ASM: e_asm(x); break;
    case I_XADD: e_xadd(x); break;
    case I_FRAMEADDR: e_frameaddr(x); break;
    case I_COPY: e_copy(x); break;
    case I_ZERO: e_zero(x); break;
    case I_PARAMS: e_params(x); break;
    case I_EHPAD: e_ehpad(x); break;
    default: emit_err = 1; break;
    }
    end_ins();
}

/* ------------------------------------------------------------------ */
/* branch layout */
static int *pref;         /* pref[j] = bytes of the jumps before jump j */

static int jsize(OJmp *j)
{
    if (j->cc == J_PAD) return j->lng;
    if (j->cc < 0) return j->lng ? 5 : 2;
    return j->lng ? 6 : 2;
}

static int final_off(int off, int nj) { return off + pref[nj]; }

static void relax(void)
{
    pref = (int *)oalloc((uint32_t)(njm + 2) * 4);
    for (;;) {
        pref[0] = 0;
        for (int j = 0; j < njm; j++) {
            if (jm[j].cc == J_PAD) {
                int at = (int)((ebase + (uint32_t)(jm[j].pos + pref[j])) & 15);
                int pad = (16 - at) & 15;
                jm[j].lng = pad <= 10 ? pad : pad - 8;
            }
            pref[j + 1] = pref[j] + jsize(&jm[j]);
        }
        int changed = 0;
        for (int j = 0; j < njm; j++) {
            if (jm[j].lng || jm[j].cc == J_PAD) continue;
            int from = final_off(jm[j].pos, j) + jsize(&jm[j]);
            int t = jm[j].target;
            int to = final_off(blkoff[t], blknj[t]);
            if (!fits8((long long)(to - from))) { jm[j].lng = 1; changed = 1; }
        }
        if (!changed) break;
    }
}

static uint32_t lab_base;
static uint32_t lab_at(int b) { return lab_base + (uint32_t)final_off(blkoff[b], blknj[b]); }

int oemit(int sec)
{
    site = 0; nsite = 0; sitecap = 0;
    cb = 0; cn = 0; ccap = 0;
    flags_of = 0;
    flags_prev = 0;
    jm = 0; njm = 0; jmcap = 0;
    rl = 0; nrl = 0; rlcap = 0;
    ir = 0; nir = 0; ircap = 0;
    tabs = 0; ntab = 0; tabcap = 0;
    emit_err = 0;
    drow = 0; ndrow = 0; drowcap = 0;
    dret = 0; ndret = 0; dretcap = 0;
    oloc_reset();
    layout_frame();
    add_drow(of.fn->line, of.fn->file);        /* (cc-dwarf) the function's own line, at its first byte */
    blkoff = (int *)oalloc((uint32_t)(of.nblk + 1) * 4);
    blknj = (int *)oalloc((uint32_t)(of.nblk + 1) * 4);
    for (int b = 0; b <= of.nblk; b++) { blkoff[b] = -1; blknj[b] = 0; }
    prologue();
    int body = cn;
    int align_loops = cc_opt_level >= 2 && !cc_opt_size;
    int *posn = (int *)oalloc((uint32_t)(of.nblk + 1) * 4);
    for (int b = 0; b <= of.nblk; b++) posn[b] = -1;
    for (int i = 0; i < of.norder; i++) posn[of.order[i]] = i;
    for (int i = 0; i < of.norder && !emit_err; i++) {
        int b = of.order[i];
        if (align_loops && i > 0) {
            /* a loop's first block: a block placed at or after it jumps back */
            OBlk *k = &of.blk[b];
            int back = 0, sb[4];
            for (int p = 0; p < k->npred; p++) {
                int q = k->preds[p];
                if (q < 0 || q >= of.nblk || posn[q] < i || !of.blk[q].last) continue;
                OIns *l = of.blk[q].last;
                if (l->op == I_SWITCH) continue;
                int n = ins_succ(l, sb);
                for (int j = 0; j < n; j++) if (sb[j] == b) back = 1;
            }
            if (back) add_jmp(J_PAD, b);
        }
        blkoff[b] = cn;
        blknj[b] = njm;
        for (OIns *x = of.blk[b].first; x && !emit_err; x = x->next) emit_ins(x, i);
    }
    if (emit_err) return 0;
    for (int j = 0; j < njm; j++) if (blkoff[jm[j].target] < 0) return 0;
    for (int t = 0; t < ntab; t++)
        for (int k = 0; k < tabs[t].n; k++) if (blkoff[tabs[t].blocks[k]] < 0) return 0;
    /* jump tables after the code */
    int tabstart = cn;
    for (int t = 0; t < ntab; t++) {
        tabs[t].off = cn;
        tabs[t].nj = njm;
        for (int k = 0; k < tabs[t].n; k++) b32(0);
    }
    ebase = obj_size(sec);
    relax();
    int total = final_off(cn, njm);
    uint8_t *out = (uint8_t *)oalloc((uint32_t)total + 16);
    int o = 0, p = 0;
    for (int j = 0; j <= njm; j++) {
        int upto = j < njm ? jm[j].pos : cn;
        while (p < upto) out[o++] = cb[p++];
        if (j == njm) break;
        OJmp *J = &jm[j];
        if (J->cc == J_PAD) {
            /* nops of up to 8 bytes: 90, 66 90, 0F 1F 00, 0F 1F 40 00,
             * 0F 1F 44 00 00, 66 0F 1F 44 00 00, 0F 1F 80 00000000,
             * 0F 1F 84 00 00000000 */
            int left = J->lng;
            while (left > 0) {
                int n = left > 8 ? 8 : left;
                left -= n;
                if (n == 1) { out[o++] = 0x90; continue; }
                if (n == 2 || n == 6) out[o++] = 0x66;
                if (n == 2) { out[o++] = 0x90; continue; }
                out[o++] = 0x0F; out[o++] = 0x1F;
                if (n == 3) { out[o++] = 0x00; continue; }
                if (n == 4) { out[o++] = 0x40; out[o++] = 0x00; continue; }
                if (n == 5 || n == 6) { out[o++] = 0x44; out[o++] = 0x00; out[o++] = 0x00; continue; }
                out[o++] = n == 7 ? 0x80 : 0x84;
                if (n == 8) out[o++] = 0x00;
                out[o++] = 0x00; out[o++] = 0x00; out[o++] = 0x00; out[o++] = 0x00;
            }
            continue;
        }
        int from = o + jsize(J);
        int to = final_off(blkoff[J->target], blknj[J->target]);
        int disp = to - from;
        if (J->cc < 0) {
            if (J->lng) {
                out[o++] = 0xE9;
                out[o++] = (uint8_t)(disp & 0xFF); out[o++] = (uint8_t)((disp >> 8) & 0xFF);
                out[o++] = (uint8_t)((disp >> 16) & 0xFF); out[o++] = (uint8_t)((disp >> 24) & 0xFF);
            } else { out[o++] = 0xEB; out[o++] = (uint8_t)(disp & 0xFF); }
        } else {
            if (J->lng) {
                out[o++] = 0x0F; out[o++] = (uint8_t)(0x80 | J->cc);
                out[o++] = (uint8_t)(disp & 0xFF); out[o++] = (uint8_t)((disp >> 8) & 0xFF);
                out[o++] = (uint8_t)((disp >> 16) & 0xFF); out[o++] = (uint8_t)((disp >> 24) & 0xFF);
            } else { out[o++] = (uint8_t)(0x70 | J->cc); out[o++] = (uint8_t)(disp & 0xFF); }
        }
    }
    (void)tabstart;
    /* jump tables and their rip-relative references */
    for (int t = 0; t < ntab; t++) {
        int tf = final_off(tabs[t].off, tabs[t].nj);
        for (int k = 0; k < tabs[t].n; k++) {
            int b = tabs[t].blocks[k];
            int d = final_off(blkoff[b], blknj[b]) - tf;
            int at = tf + 4 * k;
            out[at] = (uint8_t)(d & 0xFF); out[at + 1] = (uint8_t)((d >> 8) & 0xFF);
            out[at + 2] = (uint8_t)((d >> 16) & 0xFF); out[at + 3] = (uint8_t)((d >> 24) & 0xFF);
        }
    }
    for (int i = 0; i < nir; i++) {
        int at = final_off(ir[i].off, ir[i].nj);
        int tf = final_off(tabs[ir[i].table].off, tabs[ir[i].table].nj);
        int d = tf - (at + 4);
        out[at] = (uint8_t)(d & 0xFF); out[at + 1] = (uint8_t)((d >> 8) & 0xFF);
        out[at + 2] = (uint8_t)((d >> 16) & 0xFF); out[at + 3] = (uint8_t)((d >> 24) & 0xFF);
    }
    uint32_t base = obj_size(sec);
    obj_put(sec, out, (uint32_t)total);
    for (int i = 0; i < nrl; i++)
        obj_reloc(sec, base + (uint32_t)final_off(rl[i].off, rl[i].nj), rl[i].type, rl[i].sym, rl[i].add);
    if (cc_debug) {
        /* (cc-dwarf) the lines and the frame, at their final offsets */
        uint32_t *rets = (uint32_t *)oalloc((uint32_t)(ndret + 1) * 4);
        for (int i = 0; i < ndrow; i++) dw_row(base + (uint32_t)final_off(drow[i].off, drow[i].nj), drow[i].file, drow[i].line);
        for (int i = 0; i < ndret; i++) rets[i] = (uint32_t)final_off(dret[i].off, dret[i].nj);
        dw_frame(sec, base, (uint32_t)total, (uint32_t)final_off(body, 0), nsaved, saved_regs, 0, rets, ndret);
    }
    if (cc_unwind) {
        lab_base = base;
        for (int i = 0; i < nsite; i++)
            eh_call(base + (uint32_t)final_off(site[i].off, site[i].nj), base + (uint32_t)final_off(site[i].end, site[i].nj), site[i].x->f, site[i].x->pad ? site[i].x->cpad : 0, site[i].x->how);
        eh_end(of.fn->sym, sec, base, (uint32_t)total, (uint32_t)body, nsaved, saved_regs, 0, lab_at);
    }
    return 1;
}
