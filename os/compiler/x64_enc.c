/* x64_enc.c -- the -O0 code generator's instructions: bytes, labels and jumps, loads and stores, symbols
 * and string literals, conversions, bit-fields. */
#include "x64.h"

/* ------------------------------------------------------------------ */
/* bytes, labels */
void e8(int b) { uint8_t c = (uint8_t)b; obj_put(cs, &c, 1); }
void e32(uint32_t v) { e8((int)(v & 0xFF)); e8((int)((v >> 8) & 0xFF)); e8((int)((v >> 16) & 0xFF)); e8((int)(v >> 24)); }
uint32_t here(void) { return obj_size(cs); }

int32_t *lpos;
int nlab, labcap;
Fix *fixes;
int nfix, fixcap;

int new_label(void)
{
    if (nlab >= labcap) {
        int nc = labcap ? labcap * 2 : 64;
        int32_t *nd = (int32_t *)heap_alloc((uint32_t)nc * 4);
        for (int i = 0; i < nlab; i++) nd[i] = lpos[i];
        lpos = nd; labcap = nc;
    }
    lpos[nlab] = -1;
    return nlab++;
}
void place(int l) { lpos[l] = (int32_t)here(); }
static void add_fix(int l)
{
    if (nfix >= fixcap) {
        int nc = fixcap ? fixcap * 2 : 128;
        Fix *nd = (Fix *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(Fix));
        for (int i = 0; i < nfix; i++) nd[i] = fixes[i];
        fixes = nd; fixcap = nc;
    }
    fixes[nfix].at = here();
    fixes[nfix].lab = l;
    nfix++;
    e32(0);
}
void jmp_to(int l) { e8(0xE9); add_fix(l); }
void jcc_to(int cc, int l) { e8(0x0F); e8(0x80 | cc); add_fix(l); }

/* ------------------------------------------------------------------ */
/* instruction encoding */
/* __int128 values live in rdx:rax (rax the low half); the second operand of
 * a 128-bit operation in r8:rcx */
int is128(Type *t) { return t && t->is_i128; }

void rex(int w, int r, int x, int b, int force)
{
    int v = 0x40;
    if (w) v |= 8;
    if (r & 8) v |= 4;
    if (x & 8) v |= 2;
    if (b & 8) v |= 1;
    if (v != 0x40 || force) e8(v);
}
void modrm_mem(int reg, int base, int32_t disp)
{
    int r = reg & 7, b = base & 7;
    if (disp == 0 && b != 5) {
        e8((r << 3) | b);
        if (b == 4) e8(0x24);
    } else if (disp >= -128 && disp <= 127) {
        e8(0x40 | (r << 3) | b);
        if (b == 4) e8(0x24);
        e8(disp & 0xFF);
    } else {
        e8(0x80 | (r << 3) | b);
        if (b == 4) e8(0x24);
        e32((uint32_t)disp);
    }
}
/* op reg, rm (register form) */
void op_rr(int w, int opc, int reg, int rm)
{
    rex(w, reg, 0, rm, 0);
    e8(opc);
    e8(0xC0 | ((reg & 7) << 3) | (rm & 7));
}
void mov_rr(int dst, int src) { op_rr(1, 0x89, src, dst); }
/* F7 /ext (neg 3, not 2, div 6, idiv 7) and D3 /ext (shl 4, shr 5, sar 7) */
void grp(int w, int opc, int ext, int rm)
{
    rex(w, 0, 0, rm, 0);
    e8(opc);
    e8(0xC0 | (ext << 3) | (rm & 7));
}

void load_mem(Type *t, int dst, int base, int32_t disp)
{
    uint32_t sz = tsize(t);
    if (is128(t)) {                                /* rdx = high first: base may be rax */
        rex(1, RDX, 0, base, 0); e8(0x8B); modrm_mem(RDX, base, disp + 8);
        rex(1, dst, 0, base, 0); e8(0x8B); modrm_mem(dst, base, disp);
        return;
    }
    int sg = cc64_is_signed(t);
    if (sz == 1 || sz == 2) {
        rex(0, dst, 0, base, 0);
        e8(0x0F);
        e8(sz == 1 ? (sg ? 0xBE : 0xB6) : (sg ? 0xBF : 0xB7));
    } else {
        rex(sz == 8, dst, 0, base, 0);
        e8(0x8B);
    }
    modrm_mem(dst, base, disp);
}
void store_mem(uint32_t sz, int src, int base, int32_t disp)
{
    if (sz == 16) {                                /* __int128: src = low half, rdx = high */
        store_mem(8, src, base, disp);
        store_mem(8, RDX, base, disp + 8);
        return;
    }
    if (sz == 2) e8(0x66);
    rex(sz == 8, src, 0, base, sz == 1 && src >= 4 && src < 8);
    e8(sz == 1 ? 0x88 : 0x89);
    modrm_mem(src, base, disp);
}
void lea_mem(int dst, int base, int32_t disp)
{
    rex(1, dst, 0, base, 0);
    e8(0x8D);
    modrm_mem(dst, base, disp);
}
void mov_imm(int reg, long long v, int wide)
{
    if (!wide) v = (long long)(uint32_t)v;
    if (v == 0) { op_rr(0, 0x31, reg, reg); return; }
    if (v > 0 && v <= 0xFFFFFFFFLL) {
        rex(0, 0, 0, reg, 0);
        e8(0xB8 + (reg & 7));
        e32((uint32_t)v);
    } else if (v < 0 && v >= -2147483647LL - 1) {
        rex(1, 0, 0, reg, 0);
        e8(0xC7);
        e8(0xC0 | (reg & 7));
        e32((uint32_t)v);
    } else {
        rex(1, 0, 0, reg, 0);
        e8(0xB8 + (reg & 7));
        e32((uint32_t)v);
        e32((uint32_t)((unsigned long long)v >> 32));
    }
}
void push(int r) { if (r & 8) e8(0x41); e8(0x50 + (r & 7)); depth++; }
void pop(int r) { if (r & 8) e8(0x41); e8(0x58 + (r & 7)); depth--; }
void add_rsp(int32_t v)
{
    if (!v) return;
    e8(0x48);
    if (v >= -128 && v <= 127) { e8(0x83); e8(0xC4); e8(v & 0xFF); }
    else { e8(0x81); e8(0xC4); e32((uint32_t)v); }
}
void add_imm(int w, int32_t v)          /* add rax/eax, imm */
{
    if (!v) return;
    if (w) e8(0x48);
    if (v >= -128 && v <= 127) { e8(0x83); e8(0xC0); e8(v & 0xFF); }
    else { e8(0x05); e32((uint32_t)v); }
}
/* floating point: a float or double value lives in
 * rax as its bit pattern (a float's zero-extended), like an integer of its
 * size, so loads, stores, copies, arguments on the stack and atomics need
 * nothing new; arithmetic, comparisons and conversions move it to xmm0 /
 * xmm1 for the SSE instruction and back */
int is_flt(Type *t) { return cc64_is_flt(t); }
/* movq xmm(x), r64 */
void movq_xr(int x, int r) { e8(0x66); rex(1, x, 0, r, 0); e8(0x0F); e8(0x6E); e8(0xC0 | ((x & 7) << 3) | (r & 7)); }
/* movq r64, xmm(x) (sz 8) / movd r32, xmm(x) (sz 4: the float zero-extended) */
void movq_rx(int r, int x, uint32_t sz)
{
    e8(0x66); rex(sz == 8, x, 0, r, 0); e8(0x0F); e8(0x7E); e8(0xC0 | ((x & 7) << 3) | (r & 7));
}
/* F3 (ss, sz 4) / F2 (sd, sz 8) 0F opc  xmm(d), xmm(s) or r64 (w) */
void sse_rr(uint32_t sz, int w, int opc, int d, int s)
{
    e8(sz == 4 ? 0xF3 : 0xF2); rex(w, d, 0, s, 0); e8(0x0F); e8(opc); e8(0xC0 | ((d & 7) << 3) | (s & 7));
}
/* ucomiss / ucomisd xmm(a), xmm(b) */
void ucomi(uint32_t sz, int a, int b) { if (sz == 8) e8(0x66); e8(0x0F); e8(0x2E); e8(0xC0 | (a << 3) | b); }
/* after ucomi: eax = ZF && !PF (equal) or !ZF || PF (not equal) */
void set_feq(int ne)
{
    e8(0x0F); e8(ne ? 0x95 : 0x94); e8(0xC0);       /* setne / sete al */
    e8(0x0F); e8(ne ? 0x9A : 0x9B); e8(0xC1);       /* setp / setnp cl */
    e8(ne ? 0x08 : 0x20); e8(0xC8);                 /* or / and al, cl */
    e8(0x0F); e8(0xB6); e8(0xC0);                   /* movzx eax, al */
}

void test_rax(Type *t)
{
    if (is128(t)) { mov_rr(R9, RAX); op_rr(1, 0x09, RDX, R9); return; }   /* or r9, rdx */
    if (is_flt(t)) {
        /* false exactly for +0 and -0 (a NaN is true): ZF of bits + bits */
        int w = tsize(t) == 8;
        op_rr(w, 0x89, RAX, R9);                     /* mov r9, rax */
        op_rr(w, 0x01, R9, R9);                      /* add r9, r9 */
        return;
    }
    op_rr(tsize(t) == 8, 0x85, RAX, RAX);
}
void setcc_rax(int cc) { e8(0x0F); e8(0x90 | cc); e8(0xC0); e8(0x0F); e8(0xB6); e8(0xC0); }
static void rep_movsb(void) { e8(0xF3); e8(0xA4); }

/* dst = the 1, 2, 4 or 8 bytes at [base + disp], zero-extended */
void load_zx(int dst, int base, int32_t disp, uint32_t n)
{
    rex(n == 8, dst, 0, base, 0);
    if (n == 1) { e8(0x0F); e8(0xB6); }
    else if (n == 2) { e8(0x0F); e8(0xB7); }
    else e8(0x8B);
    modrm_mem(dst, base, disp);
}
/* dst = the n (1..8) bytes at [base + disp], zero-extended, reading no byte
 * past them; base must not be dst or r10 */
void load_part(int dst, int base, int32_t disp, uint32_t n)
{
    uint32_t off[4], len[4];
    int np = 0;
    uint32_t at = 0;
    while (at < n) {
        uint32_t l = n - at >= 8 ? 8 : n - at >= 4 ? 4 : n - at >= 2 ? 2 : 1;
        off[np] = at; len[np] = l; np++;
        at += l;
    }
    load_zx(dst, base, disp + (int32_t)off[np - 1], len[np - 1]);
    for (int k = np - 2; k >= 0; k--) {
        rex(1, 0, 0, dst, 0); e8(0xC1); e8(0xE0 | (dst & 7)); e8((uint8_t)(len[k] * 8));   /* shl dst, bits */
        load_zx(R10, base, disp + (int32_t)off[k], len[k]);
        op_rr(1, 0x09, R10, dst);                                                       /* or dst, r10 */
    }
}

/* ------------------------------------------------------------------ */
/* symbols and strings */
int sym_get(CcSym *s)
{
    if (s->objsym < 0) {
        int bind = s->is_static ? OBJ_LOCAL : s->is_weak ? OBJ_WEAK : OBJ_GLOBAL;
        s->objsym = obj_symbol(s->elfname, bind, s->is_tls ? OBJ_TLSOBJ : OBJ_NOTYPE, 0, 0, 0);
        if (s->visibility) obj_symbol_vis(s->objsym, s->visibility);
    }
    return s->objsym;
}
int sym_ref(CcSym *s) { s->referenced = 1; return sym_get(s); }

/* "<prefix><name>": a section name for -ffunction-sections / -fdata-sections */
const char *sec_name(const char *prefix, const char *name)
{
    uint32_t a = 0, b = 0;
    while (prefix[a]) a++;
    while (name[b]) b++;
    char *r = (char *)heap_alloc(a + b + 1);
    for (uint32_t i = 0; i < a; i++) r[i] = prefix[i];
    for (uint32_t i = 0; i < b; i++) r[a + i] = name[i];
    r[a + b] = 0;
    return r;
}

static uint32_t str_addr(int id)
{
    if (str_off[id] < 0) {
        Node *s = cc_unit.strings[id];
        int nul = 0;
        uint32_t esz = cc64_size(s->type->elem);       /* wide strings: 2 or 4 */
        if (cc_data_sections && esz == 1)
            for (uint32_t i = 0; i < s->slen; i++) if (!s->sval[i]) { nul = 1; break; }
        int sec;
        if (cc_data_sections && !nul && esz == 1) {
            /* gcc: string literals in a mergeable section of their own */
            if (!sec_str) sec_str = obj_section(".rodata.str1.1", OBJ_PROGBITS, OBJ_ALLOC | OBJ_MERGE | OBJ_STRINGS, 1);
            sec = sec_str;
        } else {
            if (!sec_rodata) sec_rodata = obj_section(".rodata", OBJ_PROGBITS, OBJ_ALLOC, 1);
            sec = sec_rodata;
            if (esz > 1) obj_align(sec, esz, 0);
        }
        str_sec[id] = sec;
        str_off[id] = (int32_t)obj_put(sec, (const uint8_t *)s->sval, s->slen);
        uint8_t z[4] = { 0, 0, 0, 0 };
        obj_put(sec, z, esz);
    }
    return (uint32_t)str_off[id];
}

/* String literal id as a relocation target: returns the symbol, and adds to
 * *add (the addend relative to the string's first byte) what the symbol
 * needs.  A string in .rodata.str1.1 is referenced the way gas does it, so a
 * linker that merges the section (GNU ld, the OS's ld) maps every reference
 * to its own string: from data with addend 0 as .rodata.str1.1 + offset (a
 * linker maps a section offset to the string holding it), otherwise (code,
 * whose rip-relative addends hold the -4, or any non-zero addend) through a
 * local NOTYPE label .LC<n> at the string, numbered in the order they are
 * first needed.  Every other string is its section's symbol + offset, as it
 * always was. */
int str_target(int id, long long *add, int code)
{
    uint32_t off = str_addr(id);
    if (sec_str && str_sec[id] == sec_str && (code || *add != 0)) {
        if (str_lc[id] < 0) {
            char *nm = (char *)heap_alloc(16);
            char d[12];
            int k = 0, j = 3;
            uint32_t v = (uint32_t)nlc++;
            nm[0] = '.'; nm[1] = 'L'; nm[2] = 'C';
            do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            while (k) nm[j++] = d[--k];
            nm[j] = 0;
            str_lc[id] = obj_symbol(nm, OBJ_LOCAL, OBJ_NOTYPE, sec_str, off, 0);
        }
        return str_lc[id];
    }
    *add += off;
    return obj_section_symbol(str_sec[id]);
}

/* lea reg, [rip + target] */
void lea_rip_sym(int reg, int objsym, long long addend)
{
    rex(1, reg, 0, 0, 0);
    e8(0x8D);
    e8(0x05 | ((reg & 7) << 3));
    obj_reloc(cs, here(), R_X86_64_PC32, objsym, addend - 4);
    e32(0);
}
void lea_str(int reg, int id)
{
    long long add = 0;
    int sym = str_target(id, &add, 1);
    lea_rip_sym(reg, sym, add);
}

/* ------------------------------------------------------------------ */
/* conversions */
/* conversions to, from and between floating types (gcc's
 * sequences for the unsigned 64-bit ones) */
static void cast_flt(Type *from, Type *to)
{
    uint32_t fs = tsize(from), ts = tsize(to);
    if (is_flt(from) && is_flt(to)) {
        if (fs == ts) return;
        movq_xr(0, RAX);
        sse_rr(fs, 0, 0x5A, 0, 0);                    /* cvtss2sd / cvtsd2ss xmm0, xmm0 */
        movq_rx(RAX, 0, ts);
        return;
    }
    if (is_flt(to)) {                                 /* an integer -> floating */
        if (fs == 8 && !cc64_is_signed(from)) {
            int big = new_label(), done = new_label();
            op_rr(1, 0x85, RAX, RAX);                 /* test rax, rax */
            jcc_to(CC_S, big);
            sse_rr(ts, 1, 0x2A, 0, RAX);              /* cvtsi2s? xmm0, rax */
            jmp_to(done);
            place(big);                               /* (x >> 1 | x & 1) * 2 */
            mov_rr(RCX, RAX);
            e8(0x48); e8(0xD1); e8(0xE9);             /* shr rcx, 1 */
            e8(0x83); e8(0xE0); e8(0x01);             /* and eax, 1 */
            op_rr(1, 0x09, RAX, RCX);                 /* or rcx, rax */
            sse_rr(ts, 1, 0x2A, 0, RCX);              /* cvtsi2s? xmm0, rcx */
            sse_rr(ts, 0, 0x58, 0, 0);                /* adds? xmm0, xmm0 */
            place(done);
        } else if (fs == 8 || (fs == 4 && !cc64_is_signed(from))) {
            if (fs == 4) { e8(0x89); e8(0xC0); }      /* mov eax, eax */
            sse_rr(ts, 1, 0x2A, 0, RAX);              /* cvtsi2s? xmm0, rax */
        } else {
            sse_rr(ts, 0, 0x2A, 0, RAX);              /* cvtsi2s? xmm0, eax (a smaller type: extended) */
        }
        movq_rx(RAX, 0, ts);
        return;
    }
    /* floating -> an integer: truncation */
    if (to->is_bool) { test_rax(from); setcc_rax(CC_NE); return; }
    movq_xr(0, RAX);
    if (ts == 8 && !cc64_is_signed(to)) {
        int big = new_label(), done = new_label();
        mov_imm(RCX, fs == 8 ? 0x43E0000000000000LL : 0x5F000000LL, fs == 8);   /* 2^63 */
        movq_xr(1, RCX);
        ucomi(fs, 0, 1);
        jcc_to(CC_AE, big);
        sse_rr(fs, 1, 0x2C, RAX, 0);                  /* cvtts?2si rax, xmm0 */
        jmp_to(done);
        place(big);
        sse_rr(fs, 0, 0x5C, 0, 1);                    /* subs? xmm0, xmm1 */
        sse_rr(fs, 1, 0x2C, RAX, 0);
        e8(0x48); e8(0x0F); e8(0xBA); e8(0xF8); e8(63);   /* btc rax, 63 */
        place(done);
    } else if (ts == 8 || (ts == 4 && !cc64_is_signed(to))) {
        sse_rr(fs, 1, 0x2C, RAX, 0);                  /* cvtts?2si rax, xmm0 */
        if (ts == 4) { e8(0x89); e8(0xC0); }          /* mov eax, eax */
    } else {
        sse_rr(fs, 0, 0x2C, RAX, 0);                  /* cvtts?2si eax, xmm0 */
        if (ts < 4) cast(to, to);
    }
}

void cast(Type *from, Type *to)
{
    if (!from || !to || to->kind == T_void) return;
    if (is_aggr(from) || to->kind == T_struct) return;
    if (is_flt(from) || is_flt(to)) { cast_flt(from, to); return; }
    if (to->is_bool && !from->is_bool) { test_rax(from); setcc_rax(CC_NE); return; }
    if (is128(to)) {
        if (is128(from)) return;
        int fsg = cc64_is_signed(from);
        if (tsize(from) < 8) {
            if (fsg) { e8(0x48); e8(0x63); e8(0xC0); }                   /* movsxd rax, eax */
            else { e8(0x89); e8(0xC0); }                                 /* mov eax, eax */
        }
        if (fsg) { e8(0x48); e8(0x99); }                                 /* cqo */
        else op_rr(0, 0x31, RDX, RDX);
        return;
    }
    uint32_t fs = tsize(from), ts = tsize(to);
    int sg = cc64_is_signed(to);
    if (ts == 1) { e8(0x0F); e8(sg ? 0xBE : 0xB6); e8(0xC0); }
    else if (ts == 2) { e8(0x0F); e8(sg ? 0xBF : 0xB7); e8(0xC0); }
    else if (ts == 8 && fs < 8) {
        if (cc64_is_signed(from)) { e8(0x48); e8(0x63); e8(0xC0); }      /* movsxd rax, eax */
        else { e8(0x89); e8(0xC0); }                                     /* mov eax, eax */
    }
}
/* narrow the value in rax to a 1- or 2-byte type (after arithmetic) */
void narrow(Type *t)
{
    uint32_t s = tsize(t);
    if (s == 1 || s == 2) cast(t, t);
}


void load(Type *t) { if (!is_aggr(t) && t->kind != T_void) load_mem(t, RAX, RAX, 0); }
void store(Type *t) { store_mem(tsize(t), RAX, RDI, 0); }

/* copy n bytes from [rax] to [rdi]; leaves the destination in rax */
void copy_bytes(uint32_t n)
{
    mov_rr(RSI, RAX);
    mov_rr(RAX, RDI);
    mov_imm(RCX, n, 0);
    rep_movsb();
}

/* ------------------------------------------------------------------ */
/* bit-fields: the unit (f->bit_unit bytes at the member's address) is read
 * whole; the value is extracted with shifts (sign-extended for a signed
 * declared type).  A store reads the unit, merges the bits and writes it. */
static void shift_imm(int w, int ext, int reg, int cnt)     /* shl 4 / shr 5 / sar 7 */
{
    if (!cnt) return;
    rex(w, 0, 0, reg, 0);
    e8(0xC1); e8(0xC0 | (ext << 3) | (reg & 7)); e8(cnt);
}
static int bf_signed(Field *f) { return cc64_is_signed(f->type) && !f->type->is_bool; }

/* rax = the bit-field f in the unit at [base] */
void load_bits(Field *f, int base)
{
    if (f->bit_unit == 9) {
        /* a packed field over 9 bytes: shrd rax, r11, bit_off brings it down */
        load_zx(R11, base, 8, 1);
        load_zx(RAX, base, 0, 8);
        rex(1, R11, 0, RAX, 0); e8(0x0F); e8(0xAC); e8(0xC0 | ((R11 & 7) << 3)); e8(f->bit_off);
        shift_imm(1, 4, RAX, 64 - f->bit_width);
        shift_imm(1, bf_signed(f) ? 7 : 5, RAX, 64 - f->bit_width);
        return;
    }
    load_zx(RAX, base, 0, (uint32_t)f->bit_unit);
    int top = 64 - f->bit_off - f->bit_width;
    shift_imm(1, 4, RAX, top);
    shift_imm(1, bf_signed(f) ? 7 : 5, RAX, 64 - f->bit_width);
}
/* store rax's low bits into the bit-field f in the unit at [rdi]; rax then
 * holds the stored value as read back (truncated, sign-extended).
 * Uses rcx, rdx, r9. */
void store_bits(Field *f)
{
    int w = f->bit_width, bo = f->bit_off;
    unsigned long long low = w >= 64 ? ~0ULL : ((1ULL << w) - 1);
    mov_rr(RCX, RAX);
    mov_imm(R9, (long long)low, 1);
    op_rr(1, 0x21, R9, RAX);                        /* and rax, r9 */
    if (f->bit_unit == 9) {
        /* a packed field over 9 bytes: its top bits go to the 9th byte (via r11) */
        mov_rr(R11, RAX);
        shift_imm(1, 5, R11, 64 - bo);
        load_zx(RDX, RDI, 8, 1);
        mov_imm(R9, (long long)~(low >> (64 - bo)), 1);
        op_rr(1, 0x21, R9, RDX);
        op_rr(1, 0x09, R11, RDX);
        store_mem(1, RDX, RDI, 8);
    }
    shift_imm(1, 4, RAX, bo);
    load_zx(RDX, RDI, 0, f->bit_unit == 9 ? 8 : (uint32_t)f->bit_unit);
    mov_imm(R9, (long long)~(low << bo), 1);
    op_rr(1, 0x21, R9, RDX);                        /* and rdx, r9 */
    op_rr(1, 0x09, RAX, RDX);                       /* or rdx, rax */
    store_mem(f->bit_unit == 9 ? 8 : (uint32_t)f->bit_unit, RDX, RDI, 0);
    mov_rr(RAX, RCX);
    shift_imm(1, 4, RAX, 64 - w);
    shift_imm(1, bf_signed(f) ? 7 : 5, RAX, 64 - w);
}
Field *bitfield_of(Node *n)
{
    return (n->kind == N_member && n->field && n->field->is_bitfield) ? n->field : 0;
}
