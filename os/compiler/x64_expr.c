/* x64_expr.c -- expressions and inline asm at -O0: every value ends up in rax (x64.c). */
#include "x64.h"

/* ------------------------------------------------------------------ */
/* expressions */

static int is_local(Node *n) { return n->kind == N_ident && n->sym && n->sym->kind == SK_LOCAL; }

static void gen_addr(Node *n)
{
    switch (n->kind) {
    case N_ident: {
        CcSym *s = n->sym;
        if (s->kind == SK_LOCAL) lea_mem(RAX, RBP, s->frame_off);
        else if (s->is_tls) {
            /* local-exec TLS: mov %fs:0,%rax; lea sym@tpoff(%rax),%rax */
            e8(0x64); e8(0x48); e8(0x8B); e8(0x04); e8(0x25); e32(0);
            e8(0x48); e8(0x8D); e8(0x80);
            obj_reloc(cs, here(), R_X86_64_TPOFF32, sym_ref(s), 0);
            e32(0);
        }
        else lea_rip_sym(RAX, sym_ref(s), 0);
        return;
    }
    case N_deref:
        gen_expr(n->a);
        return;
    case N_member:
        gen_addr(n->a);
        if (n->field->offset) add_imm(1, (int32_t)n->field->offset);
        return;
    case N_strlit:
        lea_str(RAX, (int)n->ival);
        return;
    case N_cliteral:
        gen_local_init(n->a);
        lea_mem(RAX, RBP, n->sym->frame_off);
        return;
    case N_assign: case N_call: case N_ternary: case N_comma:
        if (n->type && n->type->kind == T_struct) { gen_expr(n); return; }
        break;
    default:
        break;
    }
    xerr(n, "cannot take the address of this expression", 0, 0);
}

/* rax = rax <op> rcx in the floating type t; comparisons give
 * 0 / 1 with gcc's NaN rules (ucomis: unordered is false but for !=) */
static void flt_op(int op, Type *t, Node *where)
{
    uint32_t sz = tsize(t);
    movq_xr(0, RAX);
    movq_xr(1, RCX);
    switch (op) {
    case OP_ADD: sse_rr(sz, 0, 0x58, 0, 1); break;
    case OP_SUB: sse_rr(sz, 0, 0x5C, 0, 1); break;
    case OP_MUL: sse_rr(sz, 0, 0x59, 0, 1); break;
    case OP_DIV: sse_rr(sz, 0, 0x5E, 0, 1); break;
    case OP_GT: ucomi(sz, 0, 1); setcc_rax(CC_A); return;
    case OP_GE: ucomi(sz, 0, 1); setcc_rax(CC_AE); return;
    case OP_LT: ucomi(sz, 1, 0); setcc_rax(CC_A); return;
    case OP_LE: ucomi(sz, 1, 0); setcc_rax(CC_AE); return;
    case OP_EQ: ucomi(sz, 0, 1); set_feq(0); return;
    case OP_NE: ucomi(sz, 0, 1); set_feq(1); return;
    default: xerr(where, "internal error: bad floating operator", 0, 0); return;
    }
    movq_rx(RAX, 0, sz);
}

/* rax = rax <op> rcx, in type t (both operands already of type t) */
static void arith_op(int op, Type *t, Node *where)
{
    if (is_flt(t)) { flt_op(op, t, where); return; }
    int w = tsize(t) == 8;
    int sg = cc64_is_signed(t);
    switch (op) {
    case OP_ADD: op_rr(w, 0x01, RCX, RAX); break;
    case OP_SUB: op_rr(w, 0x29, RCX, RAX); break;
    case OP_MUL: rex(w, RAX, 0, RCX, 0); e8(0x0F); e8(0xAF); e8(0xC1); break;
    case OP_BAND: op_rr(w, 0x21, RCX, RAX); break;
    case OP_BOR: op_rr(w, 0x09, RCX, RAX); break;
    case OP_XOR: op_rr(w, 0x31, RCX, RAX); break;
    case OP_DIV: case OP_MOD:
        if (sg) { if (w) e8(0x48); e8(0x99); grp(w, 0xF7, 7, RCX); }
        else { op_rr(0, 0x31, RDX, RDX); grp(w, 0xF7, 6, RCX); }
        if (op == OP_MOD) op_rr(w, 0x89, RDX, RAX);
        break;
    case OP_SHL: grp(w, 0xD3, 4, RAX); break;
    case OP_SHR: grp(w, 0xD3, sg ? 7 : 5, RAX); break;
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: {
        op_rr(w, 0x39, RCX, RAX);
        int cc;
        if (op == OP_EQ) cc = CC_E;
        else if (op == OP_NE) cc = CC_NE;
        else if (op == OP_LT) cc = sg ? CC_L : CC_B;
        else if (op == OP_LE) cc = sg ? CC_LE : CC_BE;
        else if (op == OP_GT) cc = sg ? CC_G : CC_A;
        else cc = sg ? CC_GE : CC_AE;
        setcc_rax(cc);
        break;
    }
    default:
        xerr(where, "internal error: bad binary operator", 0, 0);
    }
}

/* rdx:rax = rdx:rax <op> r8:rcx (shifts: by cl), in the 128-bit type t */
static void arith128(int op, Type *t, Node *where)
{
    int sg = cc64_is_signed(t);
    switch (op) {
    case OP_ADD: op_rr(1, 0x01, RCX, RAX); op_rr(1, 0x11, R8, RDX); return;     /* add; adc */
    case OP_SUB: op_rr(1, 0x29, RCX, RAX); op_rr(1, 0x19, R8, RDX); return;     /* sub; sbb */
    case OP_BAND: op_rr(1, 0x21, RCX, RAX); op_rr(1, 0x21, R8, RDX); return;
    case OP_BOR: op_rr(1, 0x09, RCX, RAX); op_rr(1, 0x09, R8, RDX); return;
    case OP_XOR: op_rr(1, 0x31, RCX, RAX); op_rr(1, 0x31, R8, RDX); return;
    case OP_MUL:
        mov_rr(R9, RDX);
        rex(1, R9, 0, RCX, 0); e8(0x0F); e8(0xAF); e8(0xC0 | ((R9 & 7) << 3) | (RCX & 7));   /* imul r9, rcx */
        mov_rr(R10, RAX);
        rex(1, R10, 0, R8, 0); e8(0x0F); e8(0xAF); e8(0xC0 | ((R10 & 7) << 3) | (R8 & 7));  /* imul r10, r8 */
        op_rr(1, 0x01, R10, R9);                                                          /* add r9, r10 */
        grp(1, 0xF7, 4, RCX);                                                             /* mul rcx */
        op_rr(1, 0x01, R9, RDX);                                                          /* add rdx, r9 */
        return;
    case OP_SHL: case OP_SHR: {
        int done = new_label();
        if (op == OP_SHL) {
            e8(0x48); e8(0x0F); e8(0xA5); e8(0xC2);      /* shld rdx, rax, cl */
            grp(1, 0xD3, 4, RAX);                        /* shl rax, cl */
        } else {
            e8(0x48); e8(0x0F); e8(0xAD); e8(0xD0);      /* shrd rax, rdx, cl */
            grp(1, 0xD3, sg ? 7 : 5, RDX);               /* sar / shr rdx, cl */
        }
        e8(0xF6); e8(0xC1); e8(0x40);                    /* test cl, 64 */
        jcc_to(CC_E, done);
        if (op == OP_SHL) { mov_rr(RDX, RAX); op_rr(0, 0x31, RAX, RAX); }
        else {
            mov_rr(RAX, RDX);
            if (sg) { e8(0x48); e8(0xC1); e8(0xFA); e8(63); }            /* sar rdx, 63 */
            else op_rr(0, 0x31, RDX, RDX);
        }
        place(done);
        return;
    }
    case OP_EQ: case OP_NE:
        op_rr(1, 0x31, RCX, RAX);
        op_rr(1, 0x31, R8, RDX);
        op_rr(1, 0x09, RDX, RAX);
        setcc_rax(op == OP_EQ ? CC_E : CC_NE);
        return;
    case OP_LT: case OP_GE:                              /* a - b: the borrow / sign of the high half */
        op_rr(1, 0x39, RCX, RAX);                        /* cmp rax, rcx */
        mov_rr(R9, RDX);
        op_rr(1, 0x19, R8, R9);                          /* sbb r9, r8 */
        setcc_rax(op == OP_LT ? (sg ? CC_L : CC_B) : (sg ? CC_GE : CC_AE));
        return;
    case OP_GT: case OP_LE:                              /* b - a */
        op_rr(1, 0x39, RAX, RCX);                        /* cmp rcx, rax */
        mov_rr(R9, R8);
        op_rr(1, 0x19, RDX, R9);                         /* sbb r9, rdx */
        setcc_rax(op == OP_GT ? (sg ? CC_L : CC_B) : (sg ? CC_GE : CC_AE));
        return;
    default:
        xerr(where, "this operator is not supported on __int128", 0, 0);
    }
}
/* the value of type t in rax (rdx:rax) to the stack, and back as the second operand */
static void push_val(Type *t) { if (is128(t)) push(RDX); push(RAX); }
static void pop_b(Type *t) { pop(RCX); if (is128(t)) pop(R8); }


static void gen_binop(Node *n)
{
    if (n->op == OP_LAND || n->op == OP_LOR) {
        int lx = new_label(), le = new_label();
        int land = n->op == OP_LAND;
        gen_expr(n->a);
        test_rax(n->a->type);
        jcc_to(land ? CC_E : CC_NE, lx);
        gen_expr(n->b);
        test_rax(n->b->type);
        jcc_to(land ? CC_E : CC_NE, lx);
        mov_imm(RAX, land ? 1 : 0, 0);
        jmp_to(le);
        place(lx);
        mov_imm(RAX, land ? 0 : 1, 0);
        place(le);
        return;
    }
    Type *t = n->a->type;
    int w = tsize(t) == 8;
    if (is128(t)) {
        gen_expr(n->b);
        push_val(n->b->type);
        gen_expr(n->a);
        pop_b(n->b->type);
        arith128(n->op, t, n);
        return;
    }
    if (n->b->kind == N_intlit && (!w || fits32((long long)n->b->val64))) {
        gen_expr(n->a);
        mov_imm(RCX, (long long)n->b->val64, w);
    } else if (is_local(n->b) && !is_aggr(n->b->type)) {
        gen_expr(n->a);
        load_mem(n->b->type, RCX, RBP, n->b->sym->frame_off);
    } else {
        gen_expr(n->b);
        push(RAX);
        gen_expr(n->a);
        pop(RCX);
    }
    arith_op(n->op, t, n);
}

static void gen_assign(Node *n)
{
    Node *a = n->a;
    Type *t = a->type;
    Field *bf = bitfield_of(a);
    if (bf) {
        gen_addr(a);
        push(RAX);
        if (n->op == OP_ASSIGN) {
            gen_expr(n->b);
        } else if (is128(n->optype) || is128(n->b->type)) {
            /* done in __int128 (or by an __int128 shift count), as below */
            gen_expr(n->b);
            push_val(n->b->type);
            e8(0x48); e8(0x8B); e8(0x44); e8(0x24); e8(is128(n->b->type) ? 0x10 : 0x08);   /* mov rax, [rsp+8/16] */
            load_bits(bf, RAX);
            cast(t, n->optype);
            pop_b(n->b->type);
            if (is128(n->optype)) arith128(n->op, n->optype, n);
            else arith_op(n->op, n->optype, n);
            cast(n->optype, t);
        } else {
            gen_expr(n->b);
            push(RAX);
            e8(0x48); e8(0x8B); e8(0x44); e8(0x24); e8(0x08);      /* mov rax, [rsp+8] */
            load_bits(bf, RAX);
            cast(t, n->optype);
            pop(RCX);
            arith_op(n->op, n->optype, n);
            cast(n->optype, t);
        }
        pop(RDI);
        store_bits(bf);
        return;
    }
    if (n->op == OP_ASSIGN) {
        if (t->kind == T_struct) {
            gen_addr(a);
            push(RAX);
            gen_expr(n->b);
            pop(RDI);
            copy_bytes(tsize(t));
            return;
        }
        if (is_local(a)) {
            gen_expr(n->b);
            store_mem(tsize(t), RAX, RBP, a->sym->frame_off);
            return;
        }
        gen_addr(a);
        push(RAX);
        gen_expr(n->b);
        pop(RDI);
        store(t);
        return;
    }
    if (is128(t) || is128(n->optype)) {
        gen_addr(a);
        push(RAX);
        gen_expr(n->b);
        push_val(n->b->type);
        e8(0x48); e8(0x8B); e8(0x44); e8(0x24); e8(is128(n->b->type) ? 0x10 : 0x08);   /* mov rax, [rsp+8/16] */
        load(t);
        cast(t, n->optype);
        pop_b(n->b->type);
        if (is128(n->optype)) arith128(n->op, n->optype, n);
        else arith_op(n->op, n->optype, n);
        cast(n->optype, t);
        pop(RDI);
        store(t);
        return;
    }
    gen_addr(a);
    push(RAX);
    gen_expr(n->b);
    push(RAX);
    /* mov rax, [rsp+8] */
    e8(0x48); e8(0x8B); e8(0x44); e8(0x24); e8(0x08);
    load(t);
    cast(t, n->optype);
    pop(RCX);
    arith_op(n->op, n->optype, n);
    cast(n->optype, t);
    pop(RDI);
    store(t);
}

/* the new value of ++ / -- in rax: + step; a _Bool's is 1 for ++ and !old
 * for -- (C11 6.5.2.4: b = (_Bool)(b + 1), (_Bool)(b - 1)) */
static void incdec_step(Type *t, int w, int32_t step)
{
    if (t->is_bool) {
        if (step > 0) mov_imm(RAX, 1, 0);
        else { e8(0x83); e8(0xF0); e8(0x01); }                     /* xor eax, 1 */
        return;
    }
    add_imm(w, step);
}

static void gen_incdec(Node *n, int post)
{
    Type *t = n->a->type;
    int w = tsize(t) == 8;
    int32_t step = (int32_t)n->ival;
    if (n->op == OP_SUB) step = -step;
    if (is_flt(t)) {
        /* x +/- 1.0 */
        gen_addr(n->a);
        mov_rr(RDI, RAX);
        load(t);
        if (post) mov_rr(R8, RAX);
        mov_imm(RCX, w ? 0x3FF0000000000000LL : 0x3F800000LL, w);
        flt_op(n->op == OP_SUB ? OP_SUB : OP_ADD, t, n);
        store(t);
        if (post) mov_rr(RAX, R8);
        return;
    }
    Field *bf = bitfield_of(n->a);
    if (bf) {
        gen_addr(n->a);
        mov_rr(RDI, RAX);
        load_bits(bf, RDI);
        if (post) mov_rr(R8, RAX);
        incdec_step(t, w, step);
        store_bits(bf);
        if (post) mov_rr(RAX, R8);
        return;
    }
    if (is128(t)) {
        gen_addr(n->a);
        mov_rr(RDI, RAX);
        load(t);
        if (post) { mov_rr(RCX, RAX); mov_rr(R8, RDX); }
        add_imm(1, step);
        e8(0x48); e8(0x83); e8(0xD2); e8(step < 0 ? 0xFF : 0);          /* adc rdx, 0 / -1 */
        store(t);
        if (post) { mov_rr(RAX, RCX); mov_rr(RDX, R8); }
        return;
    }
    if (is_local(n->a)) {
        int32_t off = n->a->sym->frame_off;
        load_mem(t, RAX, RBP, off);
        if (post) mov_rr(RCX, RAX);
        incdec_step(t, w, step);
        narrow(t);
        store_mem(tsize(t), RAX, RBP, off);
        if (post) mov_rr(RAX, RCX);
        return;
    }
    gen_addr(n->a);
    mov_rr(RDI, RAX);
    load(t);
    if (post) mov_rr(RCX, RAX);
    incdec_step(t, w, step);
    narrow(t);
    store(t);
    if (post) mov_rr(RAX, RCX);
}

/* push an argument's eightbytes, the last one first (a struct is copied
 * without reading past its end) */
static void push_arg(Node *a)
{
    gen_expr(a);
    if (is128(a->type)) { push(RDX); push(RAX); return; }
    if (a->type->kind != T_struct) { push(RAX); return; }
    uint32_t sz = tsize(a->type);
    mov_rr(RSI, RAX);
    for (int k = (int)((sz + 7) / 8) - 1; k >= 0; k--) {
        uint32_t m = sz - 8 * (uint32_t)k;
        load_part(RAX, RSI, 8 * k, m > 8 ? 8 : m);
        push(RAX);
    }
}

static void gen_call(Node *n)
{
    Node *args[64];
    int cls[64], c0[64], c1[64];
    int na = 0;
    for (Node *a = n->params; a; a = a->next) {
        if (na >= 64) { xerr(n, "too many call arguments", 0, 0); return; }
        args[na++] = a;
    }
    Type *rt = n->type;
    int big_ret = rt && rt->kind == T_struct && !cc64_arg_regs(rt);
    /* System V: each argument in registers while all its eightbytes fit:
     * INTEGER ones in rdi..r9, SSE ones in xmm0..7 */
    /* a stack argument is at an offset aligned to its alignment (16 for
     * __int128 and the like, 32 in a realigned frame), as gcc */
    int gp = big_ret, sse = 0, nstack = 0, slot[64], sal = 2;
    for (int i = 0; i < na; i++) {
        int c[2], ni, ns;
        int nr = cc64_classify(args[i]->type, c, &ni, &ns);
        if (nr && gp + ni <= 6 && sse + ns <= 8) { cls[i] = nr; c0[i] = c[0]; c1[i] = c[1]; gp += ni; sse += ns; }
        else {
            int a = (int)(cc64_align(args[i]->type) / 8);
            cls[i] = 0;
            if (a > 1) { nstack = (nstack + a - 1) / a * a; if (a > sal) sal = a; }
            slot[i] = nstack;
            nstack += (int)((tsize(args[i]->type) + 7) / 8);
        }
    }
    if (sal > 2 && fn_realign < 8 * sal) sal = 2;      /* not realigned (parse64 does it): 16 */
    int pad = ((depth + nstack) % sal) ? sal - (depth + nstack) % sal : 0;
    if (pad) { add_rsp(-8 * pad); depth += pad; }
    for (int i = na - 1, top = nstack; i >= 0; i--) {
        if (cls[i]) continue;
        int gap = top - slot[i] - (int)((tsize(args[i]->type) + 7) / 8);
        if (gap > 0) { add_rsp(-8 * gap); depth += gap; }
        push_arg(args[i]);
        top = slot[i];
    }
    for (int i = na - 1; i >= 0; i--) if (cls[i]) push_arg(args[i]);
    if (big_ret) { lea_mem(RAX, RBP, n->frame_aux); push(RAX); }
    Node *f = n->a;
    int direct = f->kind == N_ident && f->sym && f->sym->kind == SK_FUNC && f->type->kind == T_func;
    if (!direct) { gen_expr(f); mov_rr(R11, RAX); }
    {
        int g = 0, x = 0;
        if (big_ret) pop(argreg[g++]);
        for (int i = 0; i < na; i++)
            for (int k = 0; k < cls[i]; k++) {
                if ((k ? c1[i] : c0[i]) == CC64_SSE) { pop(R10); movq_xr(x++, R10); }
                else if (!(k ? c1[i] : c0[i])) pop(R10);  /* C++: it has no class and does not travel */
                else pop(argreg[g++]);
            }
    }
    if (n->op) mov_imm(RAX, sse, 0);                  /* al = the vector registers used */
    uint32_t eh_at = here();
    if (direct) {
        e8(0xE8);
        obj_reloc(cs, here(), R_X86_64_PLT32, sym_ref(f->sym), -4);
        e32(0);
    } else {
        e8(0x41); e8(0xFF); e8(0xD3);                 /* call r11 */
    }
    if (cc_unwind) {
        CcPad *ep = cc_cxx ? (CcPad *)(void *)n->sval : 0;
        eh_call(eh_at, here(), ep ? ep->label : 0, ep, cc_cxx ? (int)n->slen : CALL_PASS);
    }
    if (pad + nstack) { add_rsp(8 * (pad + nstack)); depth -= pad + nstack; }
    if (rt && rt->kind == T_struct) {
        if (!big_ret) {
            /* INTEGER eightbytes come in rax, rdx; SSE ones in xmm0, xmm1 */
            int c[2], ni, ns, gi = 0, xi = 0;
            int nr = cc64_classify(rt, c, &ni, &ns);
            for (int k = 0; k < nr; k++) {
                int src;
                if (!c[k]) continue;
                if (c[k] == CC64_SSE) { movq_rx(R10, xi++, 8); src = R10; }
                else src = gi++ ? RDX : RAX;
                store_mem(8, src, RBP, n->frame_aux + 8 * k);
            }
        }
        lea_mem(RAX, RBP, n->frame_aux);
        return;
    }
    if (rt && is_flt(rt)) { movq_rx(RAX, 0, tsize(rt)); return; }
    if (rt && (tsize(rt) == 1 || tsize(rt) == 2) && rt->kind != T_void) cast(rt, rt);
}

/* size prefix + REX.W for an s-byte operation on [rdi] with register reg */
static void atomic_pfx(uint32_t s)
{
    if (s == 2) e8(0x66);
    if (s == 8) e8(0x48);
}

static void gen_atomic(Node *n)
{
    if (n->op == AT_FENCE) { e8(0x0F); e8(0xAE); e8(0xF0); return; }   /* mfence */
    Type *t = n->a->type->ptr_to;
    uint32_t s = tsize(t);
    int w = s == 8;
    if (n->op == AT_LOAD) {                       /* an aligned load is atomic; x86 orders it */
        gen_expr(n->a);
        load_mem(t, RAX, RAX, 0);
        return;
    }
    if (n->op == AT_CAS) {
        gen_expr(n->c);                           /* expected */
        push(RAX);
        gen_expr(n->b);                           /* desired */
        push(RAX);
        gen_expr(n->a);
        mov_rr(RDI, RAX);
        pop(RCX);
        pop(RAX);
        e8(0xF0); atomic_pfx(s); e8(0x0F); e8(s == 1 ? 0xB0 : 0xB1); e8(0x0F);   /* lock cmpxchg [rdi], rcx */
        if (n->ival) setcc_rax(CC_E);
        else narrow(t);
        return;
    }
    gen_expr(n->b);
    push(RAX);
    gen_expr(n->a);
    mov_rr(RDI, RAX);
    pop(RAX);
    if (n->op == AT_STORE || n->op == AT_XCHG) {
        atomic_pfx(s); e8(s == 1 ? 0x86 : 0x87); e8(0x07);                 /* xchg [rdi], rax */
        if (n->op == AT_XCHG) narrow(t);
        return;
    }
    mov_rr(RCX, RAX);
    if (n->op == OP_ADD || n->op == OP_SUB) {
        if (n->op == OP_SUB) grp(w, 0xF7, 3, RAX);    /* neg */
        e8(0xF0);                                     /* lock */
        atomic_pfx(s);
        e8(0x0F);
        e8(s == 1 ? 0xC0 : 0xC1);
        e8(0x07);                                     /* xadd [rdi], al/ax/eax/rax */
        if (!n->ival) op_rr(w, n->op == OP_SUB ? 0x29 : 0x01, RCX, RAX);
        narrow(t);
        return;
    }
    /* and / or / xor: a cmpxchg loop; rax = old, rdx = new */
    int top = new_label(), done = new_label();
    load_mem(t, RAX, RDI, 0);
    place(top);
    mov_rr(RDX, RAX);
    op_rr(w, n->op == OP_BAND ? 0x21 : n->op == OP_BOR ? 0x09 : 0x31, RCX, RDX);
    e8(0xF0); atomic_pfx(s); e8(0x0F); e8(s == 1 ? 0xB0 : 0xB1); e8(0x17);     /* lock cmpxchg [rdi], rdx */
    jcc_to(CC_E, done);
    jmp_to(top);
    place(done);
    if (!n->ival) mov_rr(RAX, RDX);
    narrow(t);
}

/* the floating-point builtins: the operand(s) of type n->a->type */
static void gen_fintrin(Node *n)
{
    int op = n->op;
    uint32_t sz = tsize(n->a->type);
    int w = sz == 8;
    if (n->b) {
        gen_expr(n->b);
        push(RAX);
        gen_expr(n->a);
        pop(RCX);
    } else gen_expr(n->a);
    switch (op) {
    case INTR_FABS:
        if (w) { e8(0x48); e8(0x0F); e8(0xBA); e8(0xF0); e8(63); }             /* btr rax, 63 */
        else { e8(0x25); e32(0x7FFFFFFFu); }                                    /* and eax, ~sign */
        return;
    case INTR_COPYSIGN:
        if (w) {
            mov_imm(RDX, (long long)0x8000000000000000ULL, 1);
            op_rr(1, 0x21, RDX, RCX);                                             /* and rcx, rdx */
            grp(1, 0xF7, 2, RDX);                                                 /* not rdx */
            op_rr(1, 0x21, RDX, RAX);                                             /* and rax, rdx */
        } else {
            e8(0x81); e8(0xE1); e32(0x80000000u);                                 /* and ecx, sign */
            e8(0x25); e32(0x7FFFFFFFu);                                           /* and eax, ~sign */
        }
        op_rr(w, 0x09, RCX, RAX);                                                 /* or rax, rcx */
        return;
    case INTR_SQRT:
        movq_xr(0, RAX);
        sse_rr(sz, 0, 0x51, 0, 0);                                                /* sqrts? xmm0, xmm0 */
        movq_rx(RAX, 0, sz);
        return;
    case INTR_ISNAN: case INTR_ISINF: case INTR_ISFINITE:
        /* |x| against infinity's bits: above = NaN, equal = inf, below = finite */
        if (w) { e8(0x48); e8(0x0F); e8(0xBA); e8(0xF0); e8(63); mov_imm(RCX, 0x7FF0000000000000LL, 1); }
        else { e8(0x25); e32(0x7FFFFFFFu); mov_imm(RCX, 0x7F800000LL, 0); }
        op_rr(w, 0x39, RCX, RAX);                                                 /* cmp rax, rcx */
        setcc_rax(op == INTR_ISNAN ? CC_A : op == INTR_ISINF ? CC_E : CC_B);
        return;
    case INTR_SIGNBIT:
        if (w) { e8(0x48); e8(0xC1); e8(0xE8); e8(63); }                          /* shr rax, 63 */
        else { e8(0xC1); e8(0xE8); e8(31); }                                      /* shr eax, 31 */
        return;
    default:
        break;
    }
    movq_xr(0, RAX);
    movq_xr(1, RCX);
    switch (op) {
    case INTR_ISGREATER: ucomi(sz, 0, 1); setcc_rax(CC_A); return;
    case INTR_ISGREATEREQUAL: ucomi(sz, 0, 1); setcc_rax(CC_AE); return;
    case INTR_ISLESS: ucomi(sz, 1, 0); setcc_rax(CC_A); return;
    case INTR_ISLESSEQUAL: ucomi(sz, 1, 0); setcc_rax(CC_AE); return;
    case INTR_ISLESSGREATER:                                                      /* !ZF && !PF */
        ucomi(sz, 0, 1);
        e8(0x0F); e8(0x95); e8(0xC0); e8(0x0F); e8(0x9B); e8(0xC1);               /* setne al; setnp cl */
        e8(0x20); e8(0xC8); e8(0x0F); e8(0xB6); e8(0xC0);                         /* and al, cl; movzx eax, al */
        return;
    case INTR_ISUNORDERED: ucomi(sz, 0, 1); setcc_rax(CC_P); return;
    default:
        xerr(n, "internal error: unknown floating intrinsic", 0, 0);
    }
}

/* alloca and the stack pointer of blocks with variable length arrays.
 * The function's frame keeps rsp 16-byte aligned without pushes outstanding; the
 * pushes outstanding (depth) move down below new storage, so the expression
 * evaluation around it is not disturbed. */
static void gen_stackop(Node *n)
{
    fn_stackop = 1;
    if (n->op == INTR_STACKSAVE) { lea_mem(RAX, RSP, 8 * depth); return; }
    gen_expr(n->a);
    if (n->op == INTR_STACKRESTORE) {
        if (depth) { xerr(n, "internal error: stack restore inside an expression", 0, 0); return; }
        mov_rr(RSP, RAX);
        return;
    }
    add_imm(1, 15);
    e8(0x48); e8(0x83); e8(0xE0); e8(0xF0);                         /* and rax, -16 */
    mov_rr(RCX, RSP);
    op_rr(1, 0x29, RAX, RSP);                                       /* sub rsp, rax */
    for (int k = 0; k < depth; k++) {
        load_zx(RDX, RCX, 8 * k, 8);
        store_mem(8, RDX, RSP, 8 * k);
    }
    lea_mem(RAX, RSP, 8 * depth);
}

static void gen_intrin(Node *n)
{
    int op = n->op;
    if (op >= INTR_ALLOCA) { gen_stackop(n); return; }
    if (op == INTR_TRAP) { e8(0x0F); e8(0x0B); return; }            /* ud2 */
    if (op >= INTR_FABS) { gen_fintrin(n); return; }
    gen_expr(n->a);
    switch (op) {
    case INTR_BSWAP16: e8(0x66); e8(0xC1); e8(0xC0); e8(8); cast(n->type, n->type); return;   /* rol ax, 8 */
    case INTR_BSWAP32: e8(0x0F); e8(0xC8); return;                                         /* bswap eax */
    case INTR_BSWAP64: e8(0x48); e8(0x0F); e8(0xC8); return;                               /* bswap rax */
    case INTR_CTZ32: e8(0x0F); e8(0xBC); e8(0xC0); return;                                 /* bsf eax, eax */
    case INTR_CTZ64: e8(0x48); e8(0x0F); e8(0xBC); e8(0xC0); return;                       /* bsf rax, rax */
    case INTR_CLZ32: e8(0x0F); e8(0xBD); e8(0xC0); e8(0x83); e8(0xF0); e8(31); return;     /* bsr; xor 31 */
    case INTR_CLZ64: e8(0x48); e8(0x0F); e8(0xBD); e8(0xC0); e8(0x83); e8(0xF0); e8(63); return;
    case INTR_POPCNT32: case INTR_POPCNT64: {
        int top = new_label(), done = new_label();
        if (op == INTR_POPCNT32) { e8(0x89); e8(0xC0); }                                    /* mov eax, eax */
        mov_rr(RCX, RAX);
        op_rr(0, 0x31, RAX, RAX);
        place(top);
        op_rr(1, 0x85, RCX, RCX);
        jcc_to(CC_E, done);
        mov_rr(RDX, RCX);
        e8(0x83); e8(0xE2); e8(1);                    /* and edx, 1 */
        op_rr(0, 0x01, RDX, RAX);                     /* add eax, edx */
        e8(0x48); e8(0xD1); e8(0xE9);                 /* shr rcx, 1 */
        jmp_to(top);
        place(done);
        return;
    }
    default:
        xerr(n, "internal error: unknown intrinsic", 0, 0);
    }
}

void gen_expr(Node *n)
{
    if (is_aggr(n->type) && (n->kind == N_ident || n->kind == N_deref || n->kind == N_member || n->kind == N_strlit)) {
        gen_addr(n);
        return;
    }
    switch (n->kind) {
    case N_stmtexpr:                             /* the statements, then the value in rax */
        for (Node *s = n->a->decls; s; s = s->next) gen_stmt(s);
        if (n->b) gen_expr(n->b);
        return;
    case N_intlit: case N_charlit:
        mov_imm(RAX, (long long)n->val64, tsize(n->type) >= 8);
        if (is128(n->type)) {
            if (cc64_is_signed(n->type)) { e8(0x48); e8(0x99); }        /* cqo */
            else op_rr(0, 0x31, RDX, RDX);
        }
        return;
    case N_ident:
        if (n->sym->kind == SK_LOCAL) { load_mem(n->type, RAX, RBP, n->sym->frame_off); return; }
        gen_addr(n);
        load(n->type);
        return;
    case N_deref: case N_member:
        gen_addr(n);
        if (bitfield_of(n)) { load_bits(n->field, RAX); return; }
        load(n->type);
        return;
    case N_addr:
        gen_addr(n->a);
        return;
    case N_cast:
        gen_expr(n->a);
        cast(n->a->type, n->type);
        return;
    case N_unop:
        gen_expr(n->a);
        if (is128(n->type) && n->op == U_NEG) {
            grp(1, 0xF7, 3, RAX);                                         /* neg rax */
            e8(0x48); e8(0x83); e8(0xD2); e8(0);                          /* adc rdx, 0 */
            grp(1, 0xF7, 3, RDX);                                         /* neg rdx */
            return;
        }
        if (is128(n->type) && n->op == U_BNOT) { grp(1, 0xF7, 2, RAX); grp(1, 0xF7, 2, RDX); return; }
        if (is_flt(n->type) && n->op == U_NEG) {
            if (tsize(n->type) == 8) { e8(0x48); e8(0x0F); e8(0xBA); e8(0xF8); e8(63); }   /* btc rax, 63 */
            else { e8(0x35); e32(0x80000000u); }                                         /* xor eax, sign */
            return;
        }
        if (n->op == U_NEG) grp(tsize(n->type) == 8, 0xF7, 3, RAX);
        else if (n->op == U_BNOT) grp(tsize(n->type) == 8, 0xF7, 2, RAX);
        else { test_rax(n->a->type); setcc_rax(CC_E); }
        return;
    case N_binop:
        gen_binop(n);
        return;
    case N_assign:
        gen_assign(n);
        return;
    case N_preinc:
        gen_incdec(n, 0);
        return;
    case N_postinc:
        gen_incdec(n, 1);
        return;
    case N_ternary: {
        int le = new_label(), lx = new_label();
        gen_expr(n->a);
        test_rax(n->a->type);
        jcc_to(CC_E, le);
        gen_expr(n->b);
        jmp_to(lx);
        place(le);
        gen_expr(n->c);
        place(lx);
        return;
    }
    case N_comma:
        gen_expr(n->a);
        gen_expr(n->b);
        return;
    case N_call:
        gen_call(n);
        return;
    case N_atomic:
        gen_atomic(n);
        return;
    case N_intrin:
        gen_intrin(n);
        return;
    case N_cliteral:
        gen_addr(n);
        load(n->type);
        return;
    case N_ehsel: mov_imm(RAX, eh_type(n->sym), 0); return;
    case N_frameaddr:               /* the frame pointer is always kept */
        if (n->op == 1 && fn_realign) load_zx(RAX, RBP, 0, 8);   /* the incoming frame: [rbp] */
        else mov_rr(RAX, RBP);
        return;
    case N_strlit:
        lea_str(RAX, (int)n->ival);
        return;
    default:
        xerr(n, "internal error: unexpected expression node", 0, 0);
    }
}

/* ------------------------------------------------------------------ */
/* inline asm */
#define MAXASMOPS 10
static const int rpool[9] = { RAX, RCX, RDX, RSI, RDI, R8, R9, R10, R11 };

/* constraint c offers one of the letters in set */
static int cons_alt(const char *c, const char *set)
{
    for (; *c; c++)
        for (const char *q = set; *q; q++)
            if (*c == *q) return 1;
    return 0;
}

static int pick(int *used, const int *pool, int n)
{
    for (int i = 0; i < n; i++)
        if (!(*used & (1 << pool[i]))) { *used |= 1 << pool[i]; return pool[i]; }
    return -1;
}

void gen_asm(Node *n)
{
    const char *file = n->file;
    int line = n->line;
    int kind[MAXASMOPS], reg[MAXASMOPS], size[MAXASMOPS], is_out[MAXASMOPS];
    int inout[MAXASMOPS], match[MAXASMOPS], isconst[MAXASMOPS];
    long long imm[MAXASMOPS];
    Node *ex[MAXASMOPS];
    int nops = 0, used = (1 << RSP) | (1 << RBP), saved = 0, fixed_out = 0, fixed_in = 0;

    for (Node *c = n->asm_clobbers; c; c = c->next) {
        int r = cc_asm_clobber_reg(c->name);
        if (r == -2) { cc_error(file, line, "unknown asm clobber '", c->name, "'"); return; }
        if (r == RSP || r == RBP) { cc_error(file, line, "asm cannot clobber '", c->name, "'"); return; }
        if (r >= 0) {
            used |= 1 << r;
            if (r == RBX || r >= R12) saved |= 1 << r;
        }
    }
    for (Node *o = n->params; o; o = o->next) {
        if (nops >= MAXASMOPS) { cc_error(file, line, "too many asm operands", 0, 0); return; }
        int k = nops++;
        const char *c = o->name ? o->name : "";
        is_out[k] = (o->op == 1); inout[k] = 0; match[k] = -1; isconst[k] = 0;
        kind[k] = 0; reg[k] = -1; imm[k] = 0; ex[k] = o->a;
        size[k] = (int)tsize(o->a->type);
        while (*c == '=' || *c == '+' || *c == '&') { if (*c == '+') inout[k] = 1; c++; }
        if (o->a->kind == N_intlit) { isconst[k] = 1; imm[k] = (long long)o->a->val64; }
        int fixed = -1;
        if (c[0] >= '0' && c[0] <= '9' && !c[1]) {
            if (is_out[k] || c[0] - '0' >= k) { cc_error(file, line, "bad matching asm constraint '", o->name, "'"); return; }
            match[k] = c[0] - '0'; kind[k] = 1;
        } else if (c[0] == 'N') {
            if (isconst[k] && imm[k] >= 0 && imm[k] <= 255 && !is_out[k]) kind[k] = 2;
            else if (c[1] == 'd' && !c[2]) { kind[k] = 1; fixed = RDX; }
            else { cc_error(file, line, "asm operand needs a constant 0..255: '", o->name, "'"); return; }
        } else if ((c[0] == 'i' || c[0] == 'n') && !c[1]) {
            if (!isconst[k] || is_out[k]) { cc_error(file, line, "asm operand needs a constant: '", o->name, "'"); return; }
            kind[k] = 2;
        } else if (c[0] == 'm' && !c[1]) {
            kind[k] = 3;
            if (!(o->a->kind == N_ident || o->a->kind == N_deref || o->a->kind == N_member)) {
                cc_error(file, line, "asm \"m\" operand is not in memory", 0, 0);
                return;
            }
        } else if ((c[0] == 'r' || c[0] == 'q') && !c[1]) {
            kind[k] = 1;
        } else if (c[0] && c[1] && cons_alt(c, "rqg")) {
            /* alternatives ("=qm", "rm", "g", "ri"): a constant input as $imm
             * when allowed, else a register */
            if (cons_alt(c, "in") && isconst[k] && !is_out[k]) kind[k] = 2;
            else kind[k] = 1;
        } else if (c[0] == 'g' && !c[1]) {
            if (isconst[k] && !is_out[k]) kind[k] = 2;
            else kind[k] = 1;
        } else if (!c[1] && (c[0] == 'a' || c[0] == 'b' || c[0] == 'c' || c[0] == 'd' || c[0] == 'S' || c[0] == 'D')) {
            kind[k] = 1;
            fixed = (c[0] == 'a') ? RAX : (c[0] == 'b') ? RBX : (c[0] == 'c') ? RCX :
                    (c[0] == 'd') ? RDX : (c[0] == 'S') ? RSI : RDI;
        } else {
            cc_error(file, line, "unsupported asm constraint '", o->name, "'");
            return;
        }
        if (kind[k] == 1 && is_aggr(o->a->type)) { cc_error(file, line, "asm register operand has aggregate type", 0, 0); return; }
        /* a register variable (register long r10 __asm__("r10")) */
        if (kind[k] == 1 && fixed < 0 && match[k] < 0 && o->a->kind == N_ident && o->a->sym && o->a->sym->asmreg > 0)
            fixed = o->a->sym->asmreg - 1;
        if (fixed >= 0) {
            /* an input may share its register with an output; two outputs
             * or two inputs may not */
            int *side = is_out[k] ? &fixed_out : &fixed_in;
            if (*side & (1 << fixed)) { cc_error(file, line, "asm register used twice: '", o->name, "'"); return; }
            *side |= 1 << fixed;
            used |= 1 << fixed;
            reg[k] = fixed;
            if (fixed == RBX || fixed >= R12) saved |= 1 << fixed;
        }
    }
    for (int k = 0; k < nops; k++)
        if ((kind[k] == 1 && reg[k] < 0 && match[k] < 0) || kind[k] == 3) {
            reg[k] = pick(&used, rpool, 9);
            if (reg[k] < 0) { cc_error(file, line, "asm statement needs too many registers", 0, 0); return; }
        }
    for (int k = 0; k < nops; k++)
        if (match[k] >= 0) {
            int j = match[k];
            if (kind[j] != 1) { cc_error(file, line, "matching asm constraint names a non-register operand", 0, 0); return; }
            reg[k] = reg[j];
        }

    static const int csave[5] = { RBX, R12, R13, R14, R15 };
    for (int i = 0; i < 5; i++) if (saved & (1 << csave[i])) push(csave[i]);
    for (int k = 0; k < nops; k++)
        if (is_out[k] && kind[k] == 1) { gen_addr(ex[k]); push(RAX); }
    int pregs[MAXASMOPS], np = 0;
    for (int k = 0; k < nops; k++) {
        if (kind[k] == 3) { gen_addr(ex[k]); push(RAX); pregs[np++] = reg[k]; }
        else if (kind[k] == 1 && !is_out[k] && !isconst[k]) { gen_expr(ex[k]); push(RAX); pregs[np++] = reg[k]; }
        else if (kind[k] == 1 && is_out[k] && inout[k]) { gen_expr(ex[k]); push(RAX); pregs[np++] = reg[k]; }
    }
    for (int i = np - 1; i >= 0; i--) pop(pregs[i]);
    for (int k = 0; k < nops; k++)
        if (kind[k] == 1 && !is_out[k] && isconst[k]) mov_imm(reg[k], imm[k], size[k] == 8);

    uint8_t code[512];
    int nb = cc_asm_template(n->sval ? n->sval : "", n->slen, n->op == 0, nops, kind, reg, size, imm, 1,
                             code, sizeof code, file, line);
    if (nb < 0) return;
    for (int i = 0; i < nb; i++) e8(code[i]);

    int outregs = 0;
    for (int k = 0; k < nops; k++) if (is_out[k] && kind[k] == 1) outregs |= 1 << reg[k];
    static const int spool[9] = { R11, R10, R9, R8, RDI, RSI, RCX, RDX, RAX };
    int scratch = pick(&outregs, spool, 9);
    for (int k = nops - 1; k >= 0; k--) {
        if (!is_out[k] || kind[k] != 1) continue;
        pop(scratch);
        store_mem((uint32_t)size[k], reg[k], scratch, 0);
    }
    for (int i = 4; i >= 0; i--) if (saved & (1 << csave[i])) pop(csave[i]);
}
