/* x64.c -- the x86-64 code generator: typed AST (parse64.c) -> ELF64 object.
 * Statements, data and functions; x64_expr.c has expressions, x64_enc.c the instructions.
 *
 * codegen_obj() walks the N_prog of parse() and emits System V AMD64
 * code through elf64.c.  The scheme is a simple accumulator machine: every
 * expression leaves its value in rax (a 4-byte or narrower value in eax,
 * extended to 32 bits by its signedness; the upper half of rax is only
 * meaningful for 8-byte types), binary operators park the right operand on
 * the stack.  The frame pointer is kept (push rbp; mov rbp, rsp); locals and
 * the six register parameters live at fixed negative rbp offsets, stack
 * parameters at rbp+16+8k.  No red zone is used.  rsp is 16-byte aligned at
 * every call: the generator counts its own pushes and pads the stack before
 * argument pushes when needed.  Only caller-saved registers carry values;
 * an asm statement that names rbx / r12-r15 saves and restores them.
 *
 * Relocations: rip-relative R_X86_64_PC32 for every global object, function
 * address and string literal; R_X86_64_PLT32 for calls; R_X86_64_64 for
 * pointers in initialized data.
 *
 * Emission follows gcc -O0: every non-inline function and every file-scope
 * object is emitted; a static inline function only if something emitted
 * refers to it; a C99 inline definition (inline in every declaration, never
 * extern) is not emitted.  Undefined symbols are exactly the ones the emitted
 * code and data refer to.
 *
 * Sections (for live patches).
 * Without -ffunction-sections / -fdata-sections everything goes where it
 * always has: code in .text, objects in .data / .bss / .rodata, string
 * literals in .rodata -- the output is byte for byte what it was.  With them
 * the names are gcc's:
 *   -ffunction-sections  a function in .text.<name> (a static one too;
 *                        __attribute__((section)) wins; file-scope asm stays
 *                        in .text, or wherever its own directives put it)
 *   -fdata-sections      an object in .data.<name> (initialized, not const),
 *                        .bss.<name> (all zero, not const) or .rodata.<name>
 *                        (const), <name> its symbol: a static local's is
 *                        "name.N" (parse64.c numbers them across the file, as
 *                        gcc does), a file-scope compound literal's
 *                        "__compound_literal.N"; __attribute__((section))
 *                        wins.  String literals go to .rodata.str1.1
 *                        (SHF_MERGE | SHF_STRINGS, entsize 1, as gcc), except
 *                        one with a NUL inside, which stays in .rodata (a
 *                        linker would split it).  The compiler makes no other
 *                        anonymous constants (no floating point, and switch
 *                        tables live in the function's own code), so there
 *                        is no .rodata.cst<N>.  References to a string in
 *                        .rodata.str1.1 are gas's: see str_target().
 * The sections are created in the order the code and data are emitted, so
 * the object stays deterministic.  Every reference between functions and
 * objects is a relocation against the target's symbol (calls PLT32, addresses
 * PC32 / 64), never a displacement resolved here, so splitting sections moves
 * nothing that is not relocated; string literals are referenced as their
 * section's symbol + offset, or, in .rodata.str1.1, through a .LC<n> label
 * wherever gas keeps one (str_target()).
 * .note.dvlayout (cc_dvlayout, on by default with -ffunction-sections): a
 * non-allocated PROGBITS section with parse64_decl.c's cc64_layout_note() text,
 * the last section the compiler creates.
 *
 * Freestanding (heap_alloc only). */
#include "x64.h"

/* -ffunction-sections, -fdata-sections, -f[no-]dvlayout (cc.h section 7) */
int cc_func_sections;
int cc_data_sections;
int cc_dvlayout;

int sec_text, sec_data, sec_bss, sec_rodata;
int cs;                 /* the section the current function goes to */
int depth;              /* 8-byte pushes outstanding in this function */
int fn_realign;         /* this function's frame is realigned to this, 0 = not */
static int ret_lab;
static uint32_t fn_frame;      /* the size of its frame */
int fn_stackop;         /* it moves rsp itself: alloca, variable length arrays */
static int32_t ret_aux;              /* rbp offset of the saved struct-return pointer, 0 = none */
int32_t *str_off;       /* per string literal: .rodata offset, -1 = not yet */
int *str_sec;           /* per string literal: its section (.rodata, or .rodata.str1.1) */
int *str_lc;            /* per string literal in .rodata.str1.1: its .LC<n> symbol, -1 = none yet */
int sec_str;            /* -fdata-sections: .rodata.str1.1, 0 = not yet */
int nlc;                /* .LC<n> symbols made */
const int argreg[6] = { RDI, RSI, RDX, RCX, R8, R9 };

void xerr(Node *n, const char *a, const char *b, const char *c)
{
    cc_error(n ? n->file : 0, n ? n->line : 0, a, b, c);
}

/* ------------------------------------------------------------------ */
/* statements */
static int brk_st[128], cont_st[128];
static int nbrk, ncont;

void gen_local_init(Node *n)
{
    CcSym *s = n->sym;
    int32_t off = s->frame_off;
    if (n->op) {
        lea_mem(RDI, RBP, off);
        op_rr(0, 0x31, RAX, RAX);
        mov_imm(RCX, cc64_size(s->type), 0);
        e8(0xF3); e8(0xAA);                           /* rep stosb */
    }
    for (Node *it = n->a; it; it = it->next) {
        Type *lt = it->type;
        int32_t io = off + (int32_t)it->ival;
        if (lt->kind == T_array) {
            uint32_t len = cc64_size(it->b->type);      /* the string and its zero unit */
            if (len > cc64_size(lt)) len = cc64_size(lt);
            lea_str(RAX, (int)it->b->ival);
            lea_mem(RDI, RBP, io);
            copy_bytes(len);
        } else if (lt->kind == T_struct) {
            gen_expr(it->b);
            lea_mem(RDI, RBP, io);
            copy_bytes(cc64_size(lt));
        } else if (it->field && it->field->is_bitfield) {
            gen_expr(it->b);
            lea_mem(RDI, RBP, io);
            store_bits(it->field);
        } else {
            gen_expr(it->b);
            store_mem(tsize(lt), RAX, RBP, io);
        }
    }
}

static void cond_false(Node *c, int lab)
{
    gen_expr(c);
    test_rax(c->type);
    jcc_to(CC_E, lab);
}

/* (cc-dwarf) -g: a row of the line program where this code starts */
static void dline(Node *n) { if (cc_debug && n) dw_row(here(), n->file, n->line); }

void gen_stmt(Node *n)
{
    if (!n) return;
    if (n->kind != N_block) dline(n);
    switch (n->kind) {
    case N_block: {
        uint32_t lo = here();
        for (Node *s = n->decls; s; s = s->next) gen_stmt(s);
        if (cc_debug) dw_blk_code(n, lo, here());
        return;
    }
    case N_vardecl:
        if (n->sym && n->sym->kind == SK_LOCAL) gen_local_init(n);
        return;
    case N_exprstmt:
        if (n->a) gen_expr(n->a);
        return;
    case N_nullstmt:
        return;
    case N_ehpad:
        /* rsp is where it was at the call: what an expression had pushed there goes */
        place((int)n->ival);
        if (fn_stackop) { e8(0x48); e8(0x83); e8(0xE4); e8(0xF0); }        /* and rsp, -16: alloca()'s memory stays */
        else lea_mem(RSP, RBP, -(int32_t)fn_frame);
        store_mem(8, RAX, RBP, n->a->sym->frame_off);
        store_mem(4, RDX, RBP, n->b->sym->frame_off);
        return;
    case N_return:
        if (n->a) gen_expr(n->a);
        if (n->a && n->a->type->kind == T_struct) {
            uint32_t sz = tsize(n->a->type);
            if (ret_aux) {                            /* copy to the caller's buffer */
                load_zx(RDI, RBP, ret_aux, 8);
                copy_bytes(sz);
            } else {
                mov_rr(RSI, RAX);
                if (sz > 8) load_part(RDX, RSI, 8, sz - 8);
                load_part(RAX, RSI, 0, sz > 8 ? 8 : sz);
                /* SSE eightbytes go in xmm0 / xmm1, INTEGER ones in rax / rdx */
                int c[2], ni, ns;
                int nr = cc64_classify(n->a->type, c, &ni, &ns);
                if (!c[0] && ni) mov_rr(RAX, RDX);        /* C++: the first one has no class */
                else if (!c[0]) movq_xr(0, RDX);
                else if (ns) {
                    if (c[0] == CC64_SSE) movq_xr(0, RAX);
                    if (nr > 1 && c[1] == CC64_SSE) movq_xr(c[0] == CC64_SSE ? 1 : 0, RDX);
                    else if (nr > 1) mov_rr(RAX, RDX);
                }
            }
        } else if (n->a && is_flt(n->a->type)) movq_xr(0, RAX);
        jmp_to(ret_lab);
        return;
    case N_if: {
        int le = new_label();
        cond_false(n->a, le);
        gen_stmt(n->b);
        if (n->c) {
            int lx = new_label();
            jmp_to(lx);
            place(le);
            gen_stmt(n->c);
            place(lx);
        } else place(le);
        return;
    }
    case N_while: {
        int lc = new_label(), lb = new_label();
        place(lc);
        dline(n->a);
        cond_false(n->a, lb);
        brk_st[nbrk++] = lb; cont_st[ncont++] = lc;
        gen_stmt(n->b);
        nbrk--; ncont--;
        jmp_to(lc);
        place(lb);
        return;
    }
    case N_do: {
        int lt = new_label(), lc = new_label(), lb = new_label();
        place(lt);
        brk_st[nbrk++] = lb; cont_st[ncont++] = lc;
        gen_stmt(n->b);
        nbrk--; ncont--;
        place(lc);
        dline(n->a);
        gen_expr(n->a);
        test_rax(n->a->type);
        jcc_to(CC_NE, lt);
        place(lb);
        return;
    }
    case N_for: {
        int lt = new_label(), lc = new_label(), lb = new_label();
        uint32_t lo = here();                       /* (cc-dwarf) the scope of what its first clause declares */
        for (Node *s = n->decls; s; s = s->next) gen_stmt(s);
        place(lt);
        dline(n->a);
        if (n->a) cond_false(n->a, lb);
        brk_st[nbrk++] = lb; cont_st[ncont++] = lc;
        gen_stmt(n->c);
        nbrk--; ncont--;
        place(lc);
        dline(n->b);
        if (n->b) gen_expr(n->b);
        jmp_to(lt);
        place(lb);
        if (cc_debug) dw_blk_code(n, lo, here());
        return;
    }
    case N_switch: {
        int lb = new_label();
        int w = tsize(n->a->type) == 8;
        gen_expr(n->a);
        /* the cases in source order (the chain is newest first) */
        int ncase = 0;
        for (Node *c = n->case_next; c; c = c->case_next) { c->op = new_label(); ncase++; }
        Node **cv = (Node **)heap_alloc((uint32_t)(ncase + 1) * (uint32_t)sizeof(Node *));
        int k = ncase;
        for (Node *c = n->case_next; c; c = c->case_next) cv[--k] = c;
        for (int i = 0; i < ncase; i++) {
            long long v = (long long)cv[i]->val64;
            if (cv[i]->b) {                                   /* a range: (x - lo) <= (hi - lo), unsigned */
                mov_rr(RCX, RAX);
                mov_imm(RDX, v, w);
                op_rr(w, 0x29, RDX, RCX);                     /* sub rcx, rdx */
                mov_imm(RDX, (long long)(cv[i]->b->val64 - cv[i]->val64), w);
                op_rr(w, 0x39, RDX, RCX);                     /* cmp rcx, rdx */
                jcc_to(CC_BE, cv[i]->op);
                continue;
            }
            if (w && !fits32(v)) {
                mov_imm(RCX, v, 1);
                op_rr(1, 0x39, RCX, RAX);
            } else {
                if (w) e8(0x48);
                e8(0x3D);
                e32((uint32_t)v);
            }
            jcc_to(CC_E, cv[i]->op);
        }
        if (n->default_case) { n->default_case->op = new_label(); jmp_to(n->default_case->op); }
        else jmp_to(lb);
        brk_st[nbrk++] = lb;
        gen_stmt(n->b);
        nbrk--;
        place(lb);
        return;
    }
    case N_case: case N_default:
        place(n->op);
        gen_stmt(n->a);
        return;
    case N_label:
        place((int)n->ival);
        gen_stmt(n->a);
        return;
    case N_goto:
        jmp_to((int)n->ival);
        return;
    case N_break:
        if (!nbrk) { xerr(n, "break outside a loop or switch", 0, 0); return; }
        jmp_to(brk_st[nbrk - 1]);
        return;
    case N_continue:
        if (!ncont) { xerr(n, "continue outside a loop", 0, 0); return; }
        jmp_to(cont_st[ncont - 1]);
        return;
    case N_asm:
        gen_asm(n);
        return;
    default:
        xerr(n, "internal error: unexpected statement node", 0, 0);
    }
}

/* ------------------------------------------------------------------ */
/* data */
typedef struct { uint32_t off; int sym; long long add; } DRel;

static int caddr(Node *n, CcSym **sym, int *str, long long *off);

static int clv(Node *n, CcSym **sym, int *str, long long *off)
{
    switch (n->kind) {
    case N_ident:
        if (n->sym->is_tls) return 0;           /* not a link-time constant */
        if (n->sym->kind == SK_OBJ || n->sym->kind == SK_FUNC) { *sym = n->sym; return 1; }
        return 0;
    case N_strlit:
        *str = (int)n->ival;
        return 1;
    case N_member:
        if (!clv(n->a, sym, str, off)) return 0;
        *off += n->field->offset;
        return 1;
    case N_deref:
        return caddr(n->a, sym, str, off);
    default:
        return 0;
    }
}

static int caddr(Node *n, CcSym **sym, int *str, long long *off)
{
    long long v;
    switch (n->kind) {
    case N_cast:
        if (is_aggr(n->a->type)) return clv(n->a, sym, str, off);
        if (tsize(n->type) != 8) return 0;
        if (!(n->a->type->kind == T_ptr || tsize(n->a->type) == 8)) return 0;
        return caddr(n->a, sym, str, off);
    case N_addr:
        return clv(n->a, sym, str, off);
    case N_binop:
        if (n->op == OP_ADD || n->op == OP_SUB) {
            if (cc64_ceval(n->b, &v) && caddr(n->a, sym, str, off)) {
                *off += n->op == OP_ADD ? v : 0 - v;
                return 1;
            }
            if (n->op == OP_ADD && cc64_ceval(n->a, &v) && caddr(n->b, sym, str, off)) {
                *off += v;
                return 1;
            }
        }
        return 0;
    case N_ident: case N_strlit: case N_member: case N_deref:
        if (is_aggr(n->type)) return clv(n, sym, str, off);
        return 0;
    case N_ternary:                              /* c ? &a : &b, c constant (CPython) */
        if (!cc64_ceval(n->a, &v)) return 0;
        return caddr(v ? n->b : n->c, sym, str, off);
    default:
        return 0;
    }
}

static int group_section(CcSym *s, const char *pre, int type, int flags, uint32_t al);

static int is_const_obj(Type *t)
{
    while (t->kind == T_array) {
        if (t->is_const) return 1;
        t = t->elem;
    }
    return t->is_const;
}

static void emit_object(CcSym *s)
{
    if (s->emitted) return;
    s->emitted = 1;
    Type *t = s->type;
    if (t->kind == T_struct && !t->strct->complete) {
        cc_error(s->file, s->line, "storage size of '", s->name, "' is not known");
        return;
    }
    uint32_t sz = cc64_size(t), al = cc64_align(t);
    if (s->flex_size > sz) sz = s->flex_size;      /* an initialized flexible array member */
    if (t->kind == T_array && sz >= 16 && al < 16) al = 16;
    /* as gcc does, which makes the shipped add-ons: a new version of a live one takes the variables over where they lie (kernel/module.c, live_layout) */
    uint32_t want = sz >= 32 ? 32 : sz >= 16 ? 16 : sz >= 8 ? 8 : 1;
    if (cc_data_sections && !s->section && !s->align_attr && !s->is_tls && (t->kind == T_array || t->kind == T_struct) && al < want) al = want;
    if (s->align_attr > al) al = s->align_attr;
    uint8_t *img = (uint8_t *)heap_alloc(sz ? sz : 1);
    for (uint32_t i = 0; i < sz; i++) img[i] = 0;
    DRel *rel = 0;
    int nrel = 0, relcap = 0, nonzero = 0;
    for (Node *it = s->init; it; it = it->next) {
        Type *lt = it->type;
        uint32_t off = it->ival;
        Node *v = it->b;
        if (lt->kind == T_array) {
            uint32_t len = cc64_size(v->type), cap = cc64_size(lt);
            if (len > cap) len = cap;
            for (uint32_t i = 0; i < len; i++) {
                img[off + i] = i < v->slen ? (uint8_t)v->sval[i] : 0;
                if (img[off + i]) nonzero = 1;
            }
            continue;
        }
        if (lt->kind == T_struct) { xerr(v, "initializer element is not constant", 0, 0); return; }
        long long val;
        uint32_t ls = tsize(lt);
        if (it->field && it->field->is_bitfield) {
            if (!cc64_ceval(v, &val)) { xerr(v, "initializer element is not constant", 0, 0); return; }
            uint32_t bo = (uint32_t)it->field->bit_off;
            for (int bi = 0; bi < it->field->bit_width; bi++) {
                uint32_t p = off * 8 + bo + (uint32_t)bi;
                if (((unsigned long long)val >> bi) & 1) { img[p / 8] |= (uint8_t)(1u << (p % 8)); nonzero = 1; }
                else img[p / 8] &= (uint8_t)~(1u << (p % 8));
            }
            continue;
        }
        if (is128(lt)) {                         /* folded in 128 bits */
            unsigned long long lo, hi;
            if (!cc64_ceval128(v, &lo, &hi)) { xerr(v, "initializer element is not constant", 0, 0); return; }
            for (uint32_t i = 0; i < 16; i++) {
                img[off + i] = (uint8_t)((i < 8 ? lo : hi) >> (8 * (i & 7)));
                if (img[off + i]) nonzero = 1;
            }
            continue;
        }
        if (cc64_ceval(v, &val)) {
            for (uint32_t i = 0; i < ls; i++) {
                img[off + i] = (uint8_t)((unsigned long long)val >> (8 * i));
                if (img[off + i]) nonzero = 1;
            }
            continue;
        }
        CcSym *rs = 0;
        int str = -1;
        long long add = 0;
        if (ls == 8 && caddr(v, &rs, &str, &add)) {
            if (nrel >= relcap) {
                int nc = relcap ? relcap * 2 : 16;
                DRel *nd = (DRel *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(DRel));
                for (int i = 0; i < nrel; i++) nd[i] = rel[i];
                rel = nd; relcap = nc;
            }
            rel[nrel].off = off;
            if (rs) rel[nrel].sym = sym_ref(rs);
            else {
                rel[nrel].sym = str_target(str, &add, 0);
            }
            rel[nrel].add = add;
            nrel++;
            continue;
        }
        xerr(v, "initializer element is not constant", 0, 0);
        return;
    }
    int sec;
    if (s->comdat || s->cosect) {
        int z = !nonzero && !nrel && !s->cosect;
        int f = OBJ_ALLOC | (s->is_tls ? OBJ_WRITE | OBJ_TLS : (s->cosect ? nrel != 0 : !is_const_obj(t)) ? OBJ_WRITE : 0);
        const char *pre = s->is_tls ? (z ? ".tbss." : ".tdata.") : !(f & OBJ_WRITE) ? ".rodata." : z ? ".bss." : ".data.";
        int ty = z && (f & OBJ_WRITE) && !s->section ? OBJ_NOBITS : OBJ_PROGBITS;
        sec = s->comdat ? group_section(s, pre, ty, f, al) : obj_section(s->cosect, ty, f, al);
    } else if (s->is_tls) {
        /* .tdata (initialized) / .tbss (zero), SHF_TLS; STT_TLS symbol */
        if (s->section) sec = obj_section(s->section, OBJ_PROGBITS, OBJ_ALLOC | OBJ_WRITE | OBJ_TLS, al);
        else if (!nonzero && !nrel) sec = obj_section(".tbss", OBJ_NOBITS, OBJ_ALLOC | OBJ_WRITE | OBJ_TLS, al);
        else sec = obj_section(".tdata", OBJ_PROGBITS, OBJ_ALLOC | OBJ_WRITE | OBJ_TLS, al);
    } else if (s->section) {                     /* const: not writable, as gcc has it; the kernel takes a live add-on's writable sections, .modinfo too, for variables that stay */
        int ini = cc_cxx && p_streq(s->section, ".init_array");
        sec = obj_section(s->section, ini ? 14 : OBJ_PROGBITS, OBJ_ALLOC | (is_const_obj(t) && !ini ? 0 : OBJ_WRITE), al);      /* 14 = SHT_INIT_ARRAY */
    }
    else if (cc_data_sections) {                 /* gcc -fdata-sections: one section per object */
        if (is_const_obj(t)) sec = obj_section(sec_name(".rodata.", s->elfname), OBJ_PROGBITS, OBJ_ALLOC, al);
        else if (!nonzero && !nrel) sec = obj_section(sec_name(".bss.", s->elfname), OBJ_NOBITS, OBJ_ALLOC | OBJ_WRITE, al);
        else sec = obj_section(sec_name(".data.", s->elfname), OBJ_PROGBITS, OBJ_ALLOC | OBJ_WRITE, al);
    } else if (is_const_obj(t)) {                /* gcc: const data is .rodata, zero or not */
        if (!sec_rodata) sec_rodata = obj_section(".rodata", OBJ_PROGBITS, OBJ_ALLOC, 1);
        sec = sec_rodata;
    } else if (!nonzero && !nrel) sec = sec_bss;
    else sec = sec_data;
    obj_align(sec, al, 0);
    uint32_t at = obj_put(sec, img, sz);
    for (int i = 0; i < nrel; i++) obj_reloc(sec, at + rel[i].off, R_X86_64_64, rel[i].sym, rel[i].add);
    int bind = s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL;
    obj_symbol_define(sym_get(s), bind, s->is_tls ? OBJ_TLSOBJ : OBJ_OBJECT, sec, at, sz);
}

/* ------------------------------------------------------------------ */
/* functions */
/* C++: a section of its own in the COMDAT group s->comdat */
static int group_section(CcSym *s, const char *pre, int type, int flags, uint32_t al)
{
    const char *a = s->comdat, *b = s->elfname;
    int sec = obj_new_section(s->section ? s->section : s->cosect ? s->cosect : sec_name(pre, s->elfname), type, flags, al);
    while (*a && *a == *b) { a++; b++; }
    obj_in_group(sec, obj_group(s->comdat, *a == *b ? sym_get(s) : -1));
    return sec;
}
/* more names for the function just written (C1 and C2) */
static void define_also(CcSym *s, uint32_t start)
{
    for (CcSym *a = s->also; a; a = a->also) {
        a->emitted = 1;
        obj_symbol_define(sym_get(a), a->is_static ? OBJ_LOCAL : a->is_weak ? OBJ_WEAK : OBJ_GLOBAL, OBJ_FUNC, cs, start, here() - start);
    }
}
/* this += adj; this += *(long *)(*(char **)this + vcall); jmp to */
static void gen_thunk(CcSym *s)
{
    CcThunk *k = s->thunk;
    int r = k->mem ? RSI : RDI;
    if (s->emitted) return;
    s->emitted = 1;
    if (s->comdat) cs = group_section(s, ".text.", OBJ_PROGBITS, OBJ_ALLOC | OBJ_EXEC, 2);
    else cs = sec_text;
    obj_align(cs, 2, 0xCC);
    uint32_t start = here();
    if (k->adj) { rex(1, 0, 0, r, 0); e8(0x81); e8(0xC0 | (r & 7)); e32((uint32_t)k->adj); }
    if (k->vcall) {
        load_zx(R10, r, 0, 8);
        rex(1, r, 0, R10, 0); e8(0x03); modrm_mem(r, R10, (int32_t)k->vcall);
    }
    e8(0xE9);
    obj_reloc(cs, here(), R_X86_64_PLT32, sym_ref(k->to), -4);
    e32(0);
    obj_symbol_define(sym_get(s), s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL, OBJ_FUNC, cs, start, here() - start);
}

static uint32_t lab_at(int l) { return (uint32_t)lpos[l]; }
static void gen_func(Node *fn)
{
    CcSym *s = fn->sym;
    if (s->emitted) return;
    s->emitted = 1;
    if (s->comdat) cs = group_section(s, ".text.", OBJ_PROGBITS, OBJ_ALLOC | OBJ_EXEC, 1);
    else if (s->section) cs = obj_section(s->section, OBJ_PROGBITS, OBJ_ALLOC | OBJ_EXEC, 1);
    else if (cc_func_sections) cs = obj_section(sec_name(".text.", s->elfname), OBJ_PROGBITS, OBJ_ALLOC | OBJ_EXEC, 1);
    else cs = sec_text;
    /* -O2 starts functions on 16-byte boundaries (their loops align) */
    if (cc_opt_level >= 2 && !cc_opt_size) obj_align(cs, 16, 0xCC);
    else if (cc_cxx) obj_align(cs, 2, 0xCC);           /* a pointer to a member function: an odd one is a virtual slot */
    uint32_t start = here();
    /* -O1 / -O2 try the optimizing back end first (opt_*.c); it writes
     * nothing and returns 0 for a function it does not handle */
    eh_begin();
    if (cc_debug) dw_fn_begin(fn);
    if (cc_opt_level > 0 && opt_func(fn, cs)) {
        int obind = s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL;
        obj_symbol_define(sym_get(s), obind, OBJ_FUNC, cs, start, here() - start);
        define_also(s, start);
        if (cc_debug) dw_fn_end(fn, cs, start, here() - start, 1, 0);
        for (Node *v = fn->decls; v; v = v->next) emit_object(v->sym);
        return;
    }
    eh_begin();
    if (cc_debug) { dw_fn_begin(fn); dw_row(start, fn->file, fn->line); }
    fn_frame = fn->ival;
    fn_stackop = 0;
    nlab = 0;
    nfix = 0;
    nbrk = 0;
    ncont = 0;
    depth = 0;
    for (uint32_t i = 0; i < fn->slen; i++) new_label();
    ret_lab = new_label();

    e8(0x55);                                          /* push rbp */
    e8(0x48); e8(0x89); e8(0xE5);                      /* mov rbp, rsp */
    fn_realign = (int)fn->align_attr;
    if (fn_realign) {
        /* a local aligned to more than 16: a second frame at rbp' = an
         * aligned address below, holding the old rbp, the return address and a
         * copy of the stack arguments ([rbp'+16+8k]); the epilogue leaves twice */
        int32_t nargs = 0;
        for (Node *p = fn->params; p; p = p->next)
            if (!p->op) {
                int32_t e = (p->sym->frame_off + (int32_t)((tsize(p->type) + 7) & ~7u) - 16) / 8;
                if (e > nargs) nargs = e;
            }
        lea_mem(R10, RBP, -(16 + 8 * nargs));
        rex(1, 0, 0, R10, 0); e8(0x81); e8(0xE0 | (R10 & 7)); e32((uint32_t)-(int32_t)fn_realign);   /* and r10, -A */
        mov_rr(RSP, R10);
        store_mem(8, RBP, R10, 0);
        for (int32_t k = 1; k <= 1 + nargs; k++) { load_zx(RAX, RBP, 8 * k, 8); store_mem(8, RAX, R10, 8 * k); }
        mov_rr(RBP, R10);
    }
    uint32_t body = here() - start;
    if (fn->ival) { e8(0x48); e8(0x81); e8(0xEC); e32(fn->ival); }
    ret_aux = fn->frame_aux;
    if (ret_aux) store_mem(8, RDI, RBP, ret_aux);        /* the hidden struct-return pointer */
    for (Node *p = fn->params; p; p = p->next) {
        if (!p->op) continue;                             /* passed on the stack */
        /* val64: the first xmm register | the SSE eightbytes << 8 */
        int x = (int)(p->val64 & 0xFF), ssem = (int)(p->val64 >> 8), g = (int)p->ival;
        if (p->type->kind == T_struct || is128(p->type))
            for (int k = 0; k < p->op; k++) {
                if (ssem & (4 << k)) continue;            /* C++: no class, in no register */
                if (ssem & (1 << k)) { movq_rx(R10, x++, 8); store_mem(8, R10, RBP, p->sym->frame_off + 8 * k); }
                else store_mem(8, argreg[g++], RBP, p->sym->frame_off + 8 * k);
            }
        else if (ssem) { movq_rx(R10, x, tsize(p->type)); store_mem(tsize(p->type), R10, RBP, p->sym->frame_off); }
        else store_mem(tsize(p->type), argreg[p->ival], RBP, p->sym->frame_off);
    }
    if (fn->op == 1) {                                  /* variadic: the register save area */
        int32_t sa = (int32_t)(long long)fn->val64;
        for (int k = 0; k < 6; k++) store_mem(8, argreg[k], RBP, sa + 8 * k);
        if (!cc_no_sse)                                   /* xmm0..7: movq [rbp+sa+48+16k], xmmk */
            for (int k = 0; k < 8; k++) { e8(0x66); e8(0x0F); e8(0xD6); modrm_mem(k, RBP, sa + 48 + 16 * k); }
    }
    gen_stmt(fn->a);
    if (cc_debug && fn->a) dw_row(here(), fn->a->file, dw_blk_eline(fn->a));   /* the closing brace: the way out */
    if (p_is_main(s)) op_rr(0, 0x31, RAX, RAX);
    place(ret_lab);
    e8(0xC9);                                          /* leave */
    if (fn_realign) e8(0xC9);                          /* and the realigned frame's */
    e8(0xC3);                                          /* ret */
    for (int k = 0; k < nfix; k++) {
        int32_t to = lpos[fixes[k].lab];
        if (to < 0) { xerr(fn, "internal error: unplaced label", 0, 0); continue; }
        obj_patch32(cs, fixes[k].at, (uint32_t)(to - (int32_t)(fixes[k].at + 4)));
    }
    int bind = s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL;
    obj_symbol_define(sym_get(s), bind, OBJ_FUNC, cs, start, here() - start);
    define_also(s, start);
    eh_end(s, cs, start, here() - start, body, 0, 0, fn_realign != 0, lab_at);
    if (cc_debug) {
        uint32_t ret = here() - start - 1;                  /* leave; [leave;] ret: the last byte */
        dw_frame(cs, start, here() - start, body, 0, 0, fn_realign != 0, &ret, 1);
        dw_fn_end(fn, cs, start, here() - start, 0, fn_realign != 0);
    }
    for (Node *v = fn->decls; v; v = v->next) emit_object(v->sym);
}

/* ------------------------------------------------------------------ */
/* file-scope asm: the assembler, gas.c.  A name the C file
 * declares is its C symbol (made on first use, as before); call / jmp to
 * one is a PLT32 / PC32 relocation. */
static int x64_gas_csym(const char *name, uint32_t n, int *local)
{
    for (CcSym *g = cc_unit.globals; g; g = g->next_global) {
        if (!g->elfname) continue;
        uint32_t i = 0;
        while (i < n && g->elfname[i] == name[i]) i++;
        if (i == n && g->elfname[n] == 0) {
            *local = g->is_static;
            return sym_ref(g);
        }
    }
    return -1;
}

static void gen_top_asm(Node *n)
{
    gas_unit(n->sval ? n->sval : "", n->slen, n->file, n->line);
}

/* what the optimizer (opt_*.c) shares with this file */
int x64_sym_ref(CcSym *s) { return sym_ref(s); }
int x64_str_target(int id, long long *add) { return str_target(id, add, 1); }
void x64_emit_object(CcSym *s) { emit_object(s); }

/* alias("target"): the file-scope symbol named target */
static CcSym *alias_target(CcSym *s)
{
    for (CcSym *g = cc_unit.globals; g; g = g->next_global)
        if (!g->is_local_static && (g->kind == SK_FUNC || g->kind == SK_OBJ) && g->elfname) {
            const char *a = g->elfname, *b = s->alias;
            while (*a && *a == *b) { a++; b++; }
            if (*a == *b) return g;
        }
    return 0;
}

/* each alias gets its target's section, value, size and type (gcc's .set) */
static void define_aliases(void)
{
    for (CcSym *s = cc_unit.globals; s; s = s->next_global) {
        if (!s->alias) continue;
        CcSym *t = alias_target(s);
        int tb, tt, tsec;
        uint32_t tv, tsz;
        if (!t || t->objsym < 0 || !obj_symbol_info(t->objsym, &tb, &tt, &tsec, &tv, &tsz)) {
            cc_error(s->file, s->line, "'", s->name, "' aliased to an undefined symbol");
            continue;
        }
        int bind = s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL;
        obj_symbol_define(sym_get(s), bind, tt, tsec, tv, tsz);
    }
}

/* gcc -O0: emitted unless static inline (then only when referenced) or a
 * C99 inline definition */
static int emit_now(CcSym *s)
{
    if (s->is_used) return 1;
    /* -O1/-O2: a static function only when something refers to it
     * (calls it inlines everywhere do not) */
    if (s->is_static) return !s->is_inline && cc_opt_level == 0;
    return !(s->is_inline && !s->ext_decl);
}

uint8_t *codegen_obj(Node *prog, uint32_t *size)
{
    int nerr0 = cc_nerrors;
    if (!prog || prog->kind != N_prog) return 0;
    obj_reset(cc_src_name);
    sec_text = obj_section(".text", OBJ_PROGBITS, OBJ_ALLOC | OBJ_EXEC, 1);
    sec_data = obj_section(".data", OBJ_PROGBITS, OBJ_ALLOC | OBJ_WRITE, 1);
    sec_bss = obj_section(".bss", OBJ_NOBITS, OBJ_ALLOC | OBJ_WRITE, 1);
    sec_rodata = 0;
    sec_str = 0;
    str_off = (int32_t *)heap_alloc((uint32_t)(cc_unit.nstrings + 1) * 4);
    str_sec = (int *)heap_alloc((uint32_t)(cc_unit.nstrings + 1) * (uint32_t)sizeof(int));
    str_lc = (int *)heap_alloc((uint32_t)(cc_unit.nstrings + 1) * (uint32_t)sizeof(int));
    for (int i = 0; i < cc_unit.nstrings; i++) { str_off[i] = -1; str_sec[i] = 0; str_lc[i] = -1; }
    nlc = 0;
    cs = sec_text;

    if (cc_cxx) cc_unwind = 1;
    eh_unit();
    if (cc_debug) dw_unit();
    gas_begin(1);
    gas_csym = x64_gas_csym;
    /* an alias's target is referenced: a static target is emitted */
    for (CcSym *s = cc_unit.globals; s; s = s->next_global)
        if (s->alias) {
            CcSym *t = alias_target(s);
            if (t) t->referenced = 1;
        }
    for (Node *fn = prog->decls; fn; fn = fn->next) {
        if (fn->kind == N_func && emit_now(fn->sym)) gen_func(fn);
        else if (fn->kind == N_asm && fn->op == 2) gen_top_asm(fn);
    }
    if (cc_cxx) for (CcSym *s = cc_unit.globals; s; s = s->next_global) if (s->thunk && s->defined) gen_thunk(s);
    for (CcSym *s = cc_unit.globals; s; s = s->next_global)
        if (s->kind == SK_OBJ && !s->is_local_static && !s->alias && (s->defined || s->tentative)) emit_object(s);
    for (;;) {
        int more = 0;
        for (Node *fn = prog->decls; fn; fn = fn->next)
            if (fn->kind == N_func && !fn->sym->emitted && (fn->sym->referenced || (fn->sym->also && fn->sym->also->referenced)) && fn->sym->is_static) {
                gen_func(fn);
                more = 1;
            }
        if (!more) break;
    }
    define_aliases();
    if (cc_nerrors != nerr0) return 0;
    if (cc_dvlayout > 0 || (cc_dvlayout == 0 && cc_func_sections)) {
        /* the type layouts dvpatch compares (parse64_decl.c): not allocated, so no
         * section symbol; kernel/linker.ld's /DISCARD/ *(.note*) drops it */
        uint32_t nl = 0;
        char *note = cc64_layout_note(&nl);
        int ns = obj_section(".note.dvlayout", OBJ_PROGBITS, 0, 1);
        obj_put(ns, (const uint8_t *)note, nl);
    }
    if (cc_nerrors != nerr0) return 0;
    if (cc_cxx) {
        /* a mistake of the compiler: it must not become an object that crashes when it runs */
        const char *u = obj_undefined_local();
        if (u) { cc_error(cc_src_name, 1, "internal error: '", u, "' was never written"); return 0; }
    }
    if (cc_debug) dw_finish();                     /* (cc-dwarf) the .debug_* sections: not allocated, the last ones */
    return obj_write(size);
}
