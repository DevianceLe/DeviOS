/* as_enc.c -- operand matching and x86 encoding.
 *
 * An instruction is laid out as nasm 3.02 does it:
 *   [segment] [67] [F0] [66] [F2/F3] [REX] opcode [ModRM] [SIB] [disp] [imm]
 * (an F2/F3 that is part of the opcode sits in the F2/F3 slot too).
 * Short/near jumps are relaxed like nasm's optimizer: a jump to a label not
 * yet defined is assumed short, and the passes repeat until no label moves.
 * Values that point into a section or at an external symbol become
 * relocations in the output pass (ELF), or absolute addresses (bin). */
#include "as_tab.h"

extern int as_default_rel;
extern u64 as_org;
extern Section *as_sec(int i);

typedef struct ROp ROp;
struct ROp {
    int type;
    int size;
    int reg;
    Val v;
    Val segv;
    int base, index, scale;
    int asize;
    int segovr;
    int rip;
    int dispsize;
    int jk;
    int strict;
};

typedef struct Fix Fix;
struct Fix {
    int pos;
    int size;
    int pcrel;
    int sgn;
    Val v;
};

typedef struct Enc Enc;
struct Enc {
    int seg;            /* segment override byte or 0 */
    int a67, lock, o66, rep;
    int rexw, rexr, rexx, rexb, rex40, norex;
    u8  op[8];
    int nop;
    int has_modrm;
    int modrm;
    int has_sib;
    int sib;
    int dsize;          /* displacement bytes */
    int dpcrel, dsgn;
    Val disp;
    int nimm;
    int isize[3];
    int isgn[3];
    int ipcrel[3];
    Val iv[3];
};

static int is_gpr(int r)
{
    int c = as_regs[r].cls;
    return c == RC_GPR8 || c == RC_GPR8H || c == RC_GPR16 || c == RC_GPR32 || c == RC_GPR64;
}

static int fits_s8(i64 v)
{
    return v >= -128 && v <= 127;
}

static int defbits(void)
{
    return as_bits;
}

/* ------------------------------------------------------------------ */
/* fixups: write the value of a field, or record a relocation */
static int reloc_type(int size, int pcrel, int sgn)
{
    if (pcrel) {
        if (size == 4) return R_X86_64_PC32;
        if (size == 2) return R_X86_64_PC16;
        if (size == 1) return R_X86_64_PC8;
        return R_X86_64_PC64;
    }
    if (size == 8) return R_X86_64_64;
    if (size == 4) return sgn ? R_X86_64_32S : R_X86_64_32;
    if (size == 2) return R_X86_64_16;
    return R_X86_64_8;
}

/* write field [pos, pos+size) of the item at section offset `start`, `len`
 * bytes long */
static void apply_fix(u8 *out, int pos, int size, Val *v, int pcrel, int sgn, u64 start, int len)
{
    i64 val = 0;
    if (v->bad || v->r1 >= 0) {
        if (as_final) as_error("invalid effective address or expression", "", "");
        put_le(out + pos, 0, size);
        return;
    }
    if (v->unknown) {
        put_le(out + pos, 0, size);
        return;
    }
    if (!as_fmt_elf) {
        if (v->ext) {
            if (as_final) as_error("binary output format does not support external references", "", "");
            put_le(out + pos, 0, size);
            return;
        }
        val = v->off;
        if (v->scoef && v->seg >= 0) val += (i64)as_org;
        if (pcrel) val -= (i64)(as_org + start + (u64)len);
    } else {
        int cur = as_cur_section();
        int relocatable = (v->scoef && v->seg >= 0) || v->ext;
        if (pcrel && !v->ext && v->scoef && v->seg == cur) {
            val = v->off - (i64)(start + (u64)len);
        } else if (pcrel && !relocatable) {
            if (as_final) as_error("relative reference to an absolute address is not supported", "", "");
        } else if (relocatable) {
            if (v->ext && v->scoef && v->seg >= 0) {
                if (as_final) as_error("expression is not representable as a relocation", "", "");
            } else if (as_final) {
                i64 add = v->off;
                if (pcrel) add -= (i64)(len - pos);
                sec_add_reloc(as_sec(cur), start + (u64)pos, reloc_type(size, pcrel, sgn), v->ext,
                              v->ext ? -1 : v->seg, add);
            }
            val = 0;
        } else {
            val = v->off;
        }
    }
    if (pcrel && size == 1 && as_final && !(val >= -128 && val <= 127))
        as_error("short jump is out of range", "", "");
    put_le(out + pos, (u64)val, size);
}

void emit_value(u8 *out, Val *v, int n, u64 at, int pcrel, int signed_reloc, u64 pcbase)
{
    (void)pcbase;
    apply_fix(out, 0, n, v, pcrel, signed_reloc, at, n);
}

/* ------------------------------------------------------------------ */
/* operands */
static int resolve_mem(Stmt *st, Opnd *o, ROp *r)
{
    Val v;
    int regs[2], scales[2], n = 0, i, asz = 0;
    eval_expr(o->e, &v);
    r->type = OP_MEM;
    r->size = o->size;
    r->segovr = o->segovr;
    r->dispsize = o->dispsize;
    r->base = -1;
    r->index = -1;
    r->scale = 0;
    r->rip = 0;
    if (v.bad) { as_error("invalid effective address", "", ""); return -1; }
    if (v.r1 >= 0) { regs[n] = v.r1; scales[n] = v.s1; n++; }
    if (v.r2 >= 0) { regs[n] = v.r2; scales[n] = v.s2; n++; }
    for (i = 0; i < n; i++) {
        int rg = regs[i], s = scales[i], sz;
        if (as_regs[rg].cls == RC_RIP) {
            if (s != 1 || r->rip) { as_error("invalid use of rip", "", ""); return -1; }
            r->rip = 1;
            continue;
        }
        if (!is_gpr(rg) || as_regs[rg].cls == RC_GPR8 || as_regs[rg].cls == RC_GPR8H) {
            as_error("invalid effective address: impossible register", "", "");
            return -1;
        }
        sz = as_regs[rg].size * 8;
        if (asz && asz != sz) { as_error("invalid effective address: mixed register sizes", "", ""); return -1; }
        asz = sz;
        if (s == 1 && r->base < 0) r->base = rg;
        else if (r->index < 0) { r->index = rg; r->scale = s; }
        else if (s == 1 && r->index >= 0 && r->scale == 1 && r->base < 0) r->base = rg;
        else { as_error("invalid effective address: too many registers", "", ""); return -1; }
    }
    if (r->index >= 0 && r->base < 0 && !o->nosplit) {
        int s = r->scale;
        if (s == 1 || s == 2 || s == 3 || s == 5 || s == 9) {
            r->base = r->index;
            r->scale = s - 1;
            if (r->scale == 0) r->index = -1;
        }
    }
    if (r->index >= 0) {
        int s = r->scale;
        if (s != 1 && s != 2 && s != 4 && s != 8) { as_error("invalid effective address: bad scale", "", ""); return -1; }
        if (as_regs[r->index].num == 4) {
            if (s == 1 && r->base >= 0 && as_regs[r->base].num != 4) {
                int t = r->base;
                r->base = r->index;
                r->index = t;
            } else { as_error("invalid effective address: esp/rsp as an index", "", ""); return -1; }
        }
    }
    if (!asz) {
        int i2;
        asz = as_bits;
        for (i2 = 0; i2 < st->nprefix; i2++) {
            if (st->prefix[i2] == PF_A16) asz = 16;
            if (st->prefix[i2] == PF_A32) asz = 32;
            if (st->prefix[i2] == PF_A64) asz = 64;
        }
        if (o->dispsize == 4 && as_bits == 16) asz = 32;
        if (o->dispsize == 2 && as_bits == 32) asz = 16;
    }
    r->asize = asz;
    if (asz == 16 && as_bits == 64) { as_error("16-bit addressing is not supported in 64-bit mode", "", ""); return -1; }
    if (asz == 64 && as_bits != 64) { as_error("64-bit addressing is only supported in 64-bit mode", "", ""); return -1; }
    v.r1 = -1;
    v.r2 = -1;
    v.s1 = 0;
    v.s2 = 0;
    r->v = v;
    if (!r->rip && r->base < 0 && r->index < 0 && as_bits == 64) {
        int wantrel = o->rel == 1 || (o->rel == -1 && as_default_rel && r->segovr < 0);
        if (o->rel == -1 && as_default_rel && r->segovr >= 0) {
            int sn = as_regs[r->segovr].num;
            if (sn != 4 && sn != 5) wantrel = 1;
        }
        if (wantrel && ((v.scoef && v.seg >= 0) || v.ext || v.unknown)) r->rip = 1;
    }
    if (r->rip && as_bits != 64) { as_error("rip-relative addressing is only supported in 64-bit mode", "", ""); return -1; }
    return 0;
}

static int resolve_ops(Stmt *st, ROp *ops)
{
    int i;
    for (i = 0; i < st->nop; i++) {
        Opnd *o = &st->op[i];
        ROp *r = &ops[i];
        xmemset(r, 0, sizeof(ROp));
        r->type = o->type;
        r->jk = o->jk;
        r->strict = o->strict;
        r->segovr = -1;
        r->base = -1;
        r->index = -1;
        r->reg = -1;
        if (o->type == OP_REG) {
            r->reg = o->reg;
            r->size = as_regs[o->reg].size;
            if (o->size && is_gpr(o->reg) && o->size != r->size) {
                as_error("invalid size for operand", "", "");
                return -1;
            }
        } else if (o->type == OP_MEM) {
            if (resolve_mem(st, o, r) != 0) return -1;
        } else if (o->type == OP_IMM) {
            eval_expr(o->e, &r->v);
            r->size = o->size;
            if (r->v.r1 >= 0) { as_error("invalid use of a register in an expression", "", ""); return -1; }
        } else if (o->type == OP_FAR) {
            eval_expr(o->e, &r->v);
            eval_expr(o->seg, &r->segv);
            r->size = o->size;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* matching */
static int tmpl_opsize(CTmpl *t)
{
    int i;
    for (i = 0; i < t->ncode; i++) {
        int c = t->code[i];
        if (c == CO_O16) return 2;
        if (c == CO_O32) return 4;
        if (c == CO_O64 || c == CO_O64NW) return 8;
        if (c == CO_BYTE || c == CO_PLUSR || c == CO_MODRM_D) i++;
    }
    for (i = 0; i < t->nops; i++) {
        int k = t->op[i].kind;
        if ((k == K_REG || k == K_RM || k == K_SPEC) && t->op[i].size) return t->op[i].size;
    }
    return 0;
}

static int sm_size(ROp *ops, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (ops[i].type == OP_REG && is_gpr(ops[i].reg)) return ops[i].size;
        if ((ops[i].type == OP_MEM || ops[i].type == OP_IMM) && ops[i].size) return ops[i].size;
    }
    return 0;
}

static int memsize_ok(ROp *a, int size, CTmpl *t, int sm)
{
    if (a->size) return a->size == size;
    if ((t->flags & TF_SM) && sm == size) return 1;
    if ((t->flags & TF_DEFSZ) && size * 8 == defbits()) return 1;
    return 0;
}

static int sbyte_ok(Val *v, int size)
{
    i64 x = v->off;
    if (!val_is_abs(v)) return 0;
    if (size == 2) x = (i16)x;
    else if (size == 4) x = (i32)x;
    return fits_s8(x);
}

static int match_op(ROp *a, TOp *t, CTmpl *tp, int osz, int sm)
{
    if (t->kind == K_MEMFAR) return a->type == OP_MEM && a->jk == JK_FAR && a->size == t->size;
    if (a->jk == JK_FAR) return 0;
    switch (t->kind) {
    case K_REG:
        return a->type == OP_REG && is_gpr(a->reg) && a->size == t->size;
    case K_REGNA:
        return a->type == OP_REG && is_gpr(a->reg) && a->size == t->size && as_regs[a->reg].num != 0;
    case K_SPEC:
        return a->type == OP_REG && a->reg == t->reg;
    case K_SREG:
        return a->type == OP_REG && as_regs[a->reg].cls == RC_SEG;
    case K_CREG:
        return a->type == OP_REG && as_regs[a->reg].cls == RC_CR;
    case K_DREG:
        return a->type == OP_REG && as_regs[a->reg].cls == RC_DR;
    case K_RM:
        if (a->type == OP_REG) return is_gpr(a->reg) && a->size == t->size;
        if (a->type == OP_MEM) return memsize_ok(a, t->size, tp, sm);
        return 0;
    case K_MEM:
        if (a->type != OP_MEM) return 0;
        if (!t->size) return 1;
        return memsize_ok(a, t->size, tp, sm);
    case K_MOFFS:
        if (a->type != OP_MEM || a->base >= 0 || a->index >= 0 || a->rip || as_bits == 64) return 0;
        if (a->size && sm && a->size != sm) return 0;
        return 1;
    case K_IMM:
        if (a->type != OP_IMM) return 0;
        if (a->size) return !osz || a->size == osz;
        if (tp->flags & TF_DEFSZ) return osz * 8 == defbits();
        return 1;
    case K_IMMN:
        return a->type == OP_IMM && (a->size == 0 || a->size == t->size);
    case K_IBYTE:
        return a->type == OP_IMM && a->size == 1;
    case K_SBYTE:
        if (a->type != OP_IMM) return 0;
        if (a->size) { if (a->size != t->size) return 0; }
        else if ((tp->flags & TF_DEFSZ) && t->size * 8 != defbits()) return 0;
        return sbyte_ok(&a->v, t->size);
    case K_UDWORD:
        return a->type == OP_IMM && a->size == 0 && val_is_abs(&a->v) && a->v.off >= 0 && a->v.off <= 0xFFFFFFFFLL;
    case K_SDWORD:
        return a->type == OP_IMM && a->size == 0 && val_is_abs(&a->v) && a->v.off >= -2147483648LL &&
               a->v.off <= 2147483647LL;
    case K_UNITY:
        return a->type == OP_IMM && (a->size == 0 || a->size == 1) && val_is_abs(&a->v) && a->v.off == 1;
    }
    return 0;
}

static int match_tmpl(CTmpl *t, ROp *ops, int n)
{
    int i, osz, sm;
    if (t->nops != n) return 0;
    if ((t->flags & TF_NOLONG) && as_bits == 64) return 0;
    if ((t->flags & TF_LONG) && as_bits != 64) return 0;
    osz = tmpl_opsize(t);
    sm = (t->flags & TF_SM) ? sm_size(ops, n) : 0;
    for (i = 0; i < n; i++)
        if (!match_op(&ops[i], &t->op[i], t, osz, sm)) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* ModRM, SIB and displacement */
static void use_reg_rex(Enc *E, int r)
{
    if (as_regs[r].cls == RC_GPR8 && as_regs[r].num >= 4) E->rex40 = 1;
    if (as_regs[r].cls == RC_GPR8H) E->norex = 1;
}

static void set_disp(Enc *E, ROp *m, int size)
{
    E->dsize = size;
    E->disp = m->v;
    E->dsgn = m->asize == 64;
}

static int disp_mode(ROp *m, int needs_disp)
{
    Val *v = &m->v;
    int known = val_is_abs(v);
    if (m->dispsize == 1) return 1;
    if (m->dispsize >= 2) return 2;
    if (known && v->off == 0 && !needs_disp) return 0;
    if (known && fits_s8(v->off)) return 1;
    return 2;
}

static int enc_rm(Enc *E, ROp *m, int regfield)
{
    int mod, rm;
    E->has_modrm = 1;
    E->rexr = (regfield >> 3) & 1;
    regfield &= 7;
    if (m->type == OP_REG) {
        int n = as_regs[m->reg].num;
        use_reg_rex(E, m->reg);
        E->rexb = (n >> 3) & 1;
        E->modrm = 0xC0 | (regfield << 3) | (n & 7);
        return 0;
    }
    if (m->segovr >= 0) {
        static const int segb[6] = { 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65 };
        E->seg = segb[as_regs[m->segovr].num];
    }
    if (m->asize != (as_bits == 64 ? 64 : as_bits)) E->a67 = 1;
    if (m->asize == 16) {
        int b = m->base >= 0 ? as_regs[m->base].num : -1;
        int x = m->index >= 0 ? as_regs[m->index].num : -1;
        int has_bx = b == 3 || x == 3, has_bp = b == 5 || x == 5, has_si = b == 6 || x == 6, has_di = b == 7 || x == 7;
        int nregs = (b >= 0) + (x >= 0);
        if (m->index >= 0 && m->scale != 1) { as_error("invalid 16-bit effective address", "", ""); return -1; }
        if (nregs == 0) {
            E->modrm = (regfield << 3) | 6;
            set_disp(E, m, 2);
            return 0;
        }
        if (nregs == 2 && has_bx && has_si) rm = 0;
        else if (nregs == 2 && has_bx && has_di) rm = 1;
        else if (nregs == 2 && has_bp && has_si) rm = 2;
        else if (nregs == 2 && has_bp && has_di) rm = 3;
        else if (nregs == 1 && has_si) rm = 4;
        else if (nregs == 1 && has_di) rm = 5;
        else if (nregs == 1 && has_bp) rm = 6;
        else if (nregs == 1 && has_bx) rm = 7;
        else { as_error("invalid 16-bit effective address", "", ""); return -1; }
        mod = disp_mode(m, rm == 6);
        E->modrm = (mod << 6) | (regfield << 3) | rm;
        if (mod == 1) set_disp(E, m, 1);
        if (mod == 2) set_disp(E, m, 2);
        return 0;
    }
    /* 32/64-bit addressing */
    if (m->rip) {
        E->modrm = (regfield << 3) | 5;
        E->dsize = 4;
        E->disp = m->v;
        E->dpcrel = 1;
        return 0;
    }
    if (m->base < 0 && m->index < 0) {
        if (as_bits == 64) {
            E->modrm = (regfield << 3) | 4;
            E->has_sib = 1;
            E->sib = 0x25;
        } else {
            E->modrm = (regfield << 3) | 5;
        }
        set_disp(E, m, 4);
        return 0;
    }
    {
        int b = m->base >= 0 ? as_regs[m->base].num : -1;
        int x = m->index >= 0 ? as_regs[m->index].num : -1;
        if (b >= 8) E->rexb = 1;
        if (x >= 8) E->rexx = 1;
        if (x >= 0 || (b & 7) == 4 || b < 0) {
            int ss = 0;
            if (x >= 0) ss = m->scale == 1 ? 0 : (m->scale == 2 ? 1 : (m->scale == 4 ? 2 : 3));
            E->has_sib = 1;
            if (b < 0) {
                E->modrm = (regfield << 3) | 4;
                E->sib = (ss << 6) | ((x & 7) << 3) | 5;
                set_disp(E, m, 4);
                return 0;
            }
            mod = disp_mode(m, (b & 7) == 5);
            E->modrm = (mod << 6) | (regfield << 3) | 4;
            E->sib = (ss << 6) | ((x >= 0 ? (x & 7) : 4) << 3) | (b & 7);
        } else {
            mod = disp_mode(m, (b & 7) == 5);
            E->modrm = (mod << 6) | (regfield << 3) | (b & 7);
        }
        if (mod == 1) set_disp(E, m, 1);
        if (mod == 2) set_disp(E, m, 4);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* the final layout */
static void add_imm(Enc *E, int size, Val *v, int sgn, int pcrel)
{
    E->isize[E->nimm] = size;
    E->iv[E->nimm] = *v;
    E->isgn[E->nimm] = sgn;
    E->ipcrel[E->nimm] = pcrel;
    E->nimm++;
}

static void user_prefixes(Enc *E, Stmt *st)
{
    int i;
    static const int segb[6] = { 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65 };
    for (i = 0; i < st->nprefix; i++) {
        switch (st->prefix[i]) {
        case PF_LOCK: E->lock = 1; break;
        case PF_REP: case PF_REPE: E->rep = 0xF3; break;
        case PF_REPNE: E->rep = 0xF2; break;
        case PF_O16: if (as_bits != 16) E->o66 = 1; break;
        case PF_O32: if (as_bits == 16) E->o66 = 1; break;
        case PF_O64: E->rexw = 1; break;
        case PF_A16: if (as_bits != 16) E->a67 = 1; break;
        case PF_A32: if (as_bits != 32) E->a67 = 1; break;
        case PF_A64: break;
        case PF_ES: E->seg = segb[0]; break;
        case PF_CS: E->seg = segb[1]; break;
        case PF_SS: E->seg = segb[2]; break;
        case PF_DS: E->seg = segb[3]; break;
        case PF_FS: E->seg = segb[4]; break;
        case PF_GS: E->seg = segb[5]; break;
        }
    }
}

static int layout(Enc *E, u8 *out)
{
    int n = 0, i, dpos = -1, ipos[3];
    u64 start = as_cur_off;
    if (E->seg) out[n++] = (u8)E->seg;
    if (E->a67) out[n++] = 0x67;
    if (E->lock) out[n++] = 0xF0;
    if (E->o66) out[n++] = 0x66;
    if (E->rep) out[n++] = (u8)E->rep;
    if (E->rexw || E->rexr || E->rexx || E->rexb || E->rex40) {
        if (as_bits != 64) { as_error("instruction not supported in this mode (needs REX)", "", ""); return -1; }
        if (E->norex) { as_error("cannot use high byte register in rex instruction", "", ""); return -1; }
        out[n++] = (u8)(0x40 | (E->rexw << 3) | (E->rexr << 2) | (E->rexx << 1) | E->rexb);
    }
    for (i = 0; i < E->nop; i++) out[n++] = E->op[i];
    if (E->has_modrm) out[n++] = (u8)E->modrm;
    if (E->has_sib) out[n++] = (u8)E->sib;
    if (E->dsize) { dpos = n; n += E->dsize; }
    for (i = 0; i < E->nimm; i++) { ipos[i] = n; n += E->isize[i]; }
    if (E->dsize) apply_fix(out, dpos, E->dsize, &E->disp, E->dpcrel, E->dsgn, start, n);
    for (i = 0; i < E->nimm; i++) apply_fix(out, ipos[i], E->isize[i], &E->iv[i], E->ipcrel[i], E->isgn[i], start, n);
    return n;
}

static ROp *role_op(CTmpl *t, ROp *ops, int which)
{
    int i;
    for (i = 0; i < t->nops; i++)
        if (t->role[i] == which || (t->role[i] == 'b' && (which == 'r' || which == 'm'))) return &ops[i];
    return 0;
}

static int encode_tmpl(Stmt *st, CTmpl *t, ROp *ops, u8 *out)
{
    Enc E;
    int i, opsize = tmpl_opsize(t), immno = 0;
    xmemset(&E, 0, sizeof(E));
    user_prefixes(&E, st);
    for (i = 0; i < t->nops; i++) if (ops[i].type == OP_REG) use_reg_rex(&E, ops[i].reg);
    for (i = 0; i < t->ncode; i++) {
        int c = t->code[i];
        ROp *r, *imm;
        switch (c) {
        case CO_O16: if (as_bits != 16) E.o66 = 1; break;
        case CO_O32: if (as_bits == 16) E.o66 = 1; break;
        case CO_O64: E.rexw = 1; break;
        case CO_O64NW: break;
        case CO_A16: if (as_bits != 16) E.a67 = 1; break;
        case CO_A32: if (as_bits != 32) E.a67 = 1; break;
        case CO_PF3: E.rep = 0xF3; break;
        case CO_PF2: E.rep = 0xF2; break;
        case CO_P66: E.o66 = 1; break;
        case CO_BYTE:
            E.op[E.nop++] = (u8)t->code[++i];
            break;
        case CO_PLUSR:
            r = role_op(t, ops, 'r');
            {
                int num = r ? as_regs[r->reg].num : 0;
                if (num >= 8) E.rexb = 1;
                E.op[E.nop++] = (u8)(t->code[++i] + (num & 7));
            }
            break;
        case CO_MODRM_R:
        case CO_MODRM_D:
            {
                int regf;
                ROp *m = role_op(t, ops, 'm');
                if (c == CO_MODRM_R) {
                    r = role_op(t, ops, 'r');
                    regf = r ? as_regs[r->reg].num : 0;
                } else {
                    regf = t->code[++i];
                }
                if (!m) { as_error("internal: template without an rm operand", "", ""); return -1; }
                if (enc_rm(&E, m, regf) != 0) return -1;
            }
            break;
        default:
            {
                int sz = 0, sgn = 0;
                imm = role_op(t, ops, immno == 0 ? 'i' : 'j');
                immno++;
                if (!imm) { as_error("internal: template without an immediate", "", ""); return -1; }
                switch (c) {
                case CO_IB: case CO_IBS: case CO_IBU: sz = 1; break;
                case CO_IW: sz = 2; break;
                case CO_ID: sz = 4; break;
                case CO_IDS: sz = 4; sgn = 1; break;
                case CO_IQ: sz = 8; break;
                case CO_IWD: sz = opsize == 2 ? 2 : 4; break;
                case CO_IWDQ:
                    sz = imm->asize / 8;
                    if (imm->segovr >= 0) {
                        static const int segb[6] = { 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65 };
                        E.seg = segb[as_regs[imm->segovr].num];
                    }
                    if (imm->asize != (as_bits == 64 ? 64 : as_bits)) E.a67 = 1;
                    break;
                }
                add_imm(&E, sz, &imm->v, sgn, 0);
            }
            break;
        }
    }
    return layout(&E, out);
}

/* ------------------------------------------------------------------ */
/* jumps, calls and loops with an immediate target */
static int encode_branch(Stmt *st, ROp *op, u8 *out)
{
    Enc E;
    int kind = as_mnem_branch[st->mnem], cc = as_mnem_ccode[st->mnem];
    int npre, shortsz, can_short = 0;
    Val *t = &op->v;
    xmemset(&E, 0, sizeof(E));
    user_prefixes(&E, st);
    if (op->type == OP_FAR) {
        int osz = op->size ? op->size * 8 : as_bits;
        if (kind != BR_JMP && kind != BR_CALL) { as_error("invalid far target", "", ""); return -1; }
        if (as_bits == 64) { as_error("far immediate jumps are not supported in 64-bit mode", "", ""); return -1; }
        if (osz != as_bits) E.o66 = 1;
        E.op[E.nop++] = kind == BR_JMP ? 0xEA : 0x9A;
        add_imm(&E, osz == 16 ? 2 : 4, &op->v, 0, 0);
        add_imm(&E, 2, &op->segv, 0, 0);
        return layout(&E, out);
    }
    /* prefix bytes before the opcode */
    npre = (E.seg != 0) + E.a67 + E.lock + E.o66 + (E.rep != 0);
    if (kind == BR_JCXZ || kind == BR_JECXZ || kind == BR_JRCXZ || kind == BR_LOOP || kind == BR_LOOPE ||
        kind == BR_LOOPNE) {
        int op8 = kind == BR_LOOP ? 0xE2 : (kind == BR_LOOPE ? 0xE1 : (kind == BR_LOOPNE ? 0xE0 : 0xE3));
        if (kind == BR_JCXZ) {
            if (as_bits == 64) { as_error("jcxz is not supported in 64-bit mode", "", ""); return -1; }
            if (as_bits != 16) E.a67 = 1;
        } else if (kind == BR_JECXZ) {
            if (as_bits != 32) E.a67 = 1;
        } else if (kind == BR_JRCXZ) {
            if (as_bits != 64) { as_error("jrcxz is only supported in 64-bit mode", "", ""); return -1; }
        }
        E.op[E.nop++] = (u8)op8;
        add_imm(&E, 1, t, 0, 1);
        return layout(&E, out);
    }
    shortsz = npre + 2;
    {
        int cur = as_cur_section();
        if (!t->ext && !t->bad && t->r1 < 0 && !t->unknown) {
            i64 d = 0;
            int ok = 0;
            if (t->scoef && t->seg == cur) { d = t->off - (i64)(as_cur_off + (u64)shortsz); ok = 1; }
            else if (!as_fmt_elf && !(t->scoef && t->seg >= 0)) {
                d = t->off - (i64)(as_org + as_cur_off + (u64)shortsz);
                ok = 1;
            }
            if (ok && fits_s8(d)) can_short = 1;
        } else if (t->unknown) {
            can_short = 1;
        }
    }
    if (kind == BR_CALL) {
        if (op->jk == JK_SHORT) { as_error("short call is not possible", "", ""); return -1; }
    } else if (op->jk == JK_SHORT || (op->jk != JK_NEAR && !op->strict && can_short)) {
        E.op[E.nop++] = (u8)(kind == BR_JMP ? 0xEB : 0x70 + cc);
        add_imm(&E, 1, t, 0, 1);
        return layout(&E, out);
    }
    {
        int osz = as_bits == 64 ? 32 : as_bits;
        if (op->size == 4 && as_bits == 16) { osz = 32; E.o66 = 1; }
        if (op->size == 2 && as_bits == 32) { osz = 16; E.o66 = 1; }
        if (kind == BR_JCC) {
            E.op[E.nop++] = 0x0F;
            E.op[E.nop++] = (u8)(0x80 + cc);
        } else {
            E.op[E.nop++] = kind == BR_JMP ? 0xE9 : 0xE8;
        }
        add_imm(&E, osz / 8, t, 0, 1);
    }
    return layout(&E, out);
}

/* the first template that matches with operand um given this size (kept
 * on success), or -1 */
static int try_size(ROp *ops, int n, int um, int size, int mnem)
{
    int ti;
    ops[um].size = size;
    for (ti = as_mnem_first[mnem]; ti >= 0; ti = as_tmpl[ti].next)
        if (match_tmpl(&as_tmpl[ti], ops, n)) return ti;
    ops[um].size = 0;
    return -1;
}

/* ------------------------------------------------------------------ */
int encode_insn(Stmt *st, u8 *out)
{
    ROp ops[4];
    int ti, br;
    if (resolve_ops(st, ops) != 0) return -1;
    br = as_mnem_branch[st->mnem];
    if (br && st->nop == 1 && (ops[0].type == OP_IMM || ops[0].type == OP_FAR) && ops[0].jk != JK_FAR)
        return encode_branch(st, &ops[0], out);
    if (br == BR_JCC || (br >= BR_LOOP && br <= BR_JRCXZ)) {
        as_error("invalid combination of opcode and operands", "", "");
        return -1;
    }
    for (ti = as_mnem_first[st->mnem]; ti >= 0; ti = as_tmpl[ti].next) {
        if (match_tmpl(&as_tmpl[ti], ops, st->nop)) return encode_tmpl(st, &as_tmpl[ti], ops, out);
    }
    {
        /* An unsized memory operand, as nasm 3 sizes it: a near jmp/call
         * and push/pop take the mode's size; otherwise the size of another
         * sized operand; otherwise the smallest size that fits. */
        int i, um = -1, sm, k;
        for (i = 0; i < st->nop; i++)
            if (ops[i].type == OP_MEM && !ops[i].size && ops[i].jk != JK_FAR) um = i;
        if (um >= 0) {
            const char *nm = mnem_name(st->mnem);
            if (br == BR_JMP || br == BR_CALL || !xstrcmp(nm, "push") || !xstrcmp(nm, "pop")) {
                ti = try_size(ops, st->nop, um, as_bits / 8, st->mnem);
                if (ti >= 0) return encode_tmpl(st, &as_tmpl[ti], ops, out);
            } else if ((sm = sm_size(ops, st->nop)) != 0) {
                ti = try_size(ops, st->nop, um, sm, st->mnem);
                if (ti >= 0) return encode_tmpl(st, &as_tmpl[ti], ops, out);
                as_error("invalid operand sizes for instruction", "", "");
                return -1;
            } else {
                for (k = 1; k <= 8; k *= 2) {
                    ti = try_size(ops, st->nop, um, k, st->mnem);
                    if (ti >= 0) return encode_tmpl(st, &as_tmpl[ti], ops, out);
                }
            }
            as_error("operation size not specified", "", "");
            return -1;
        }
        as_error("invalid combination of opcode and operands", "", "");
    }
    return -1;
}
