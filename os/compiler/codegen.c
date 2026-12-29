/* codegen.c -- the assembler for inline asm: one AT&T instruction in, its bytes out.
 *
 * The code generators (x64.c at -O0, opt_emit.c at -O1 and -O2) hand it an asm statement's
 * template with the operands they have picked (cc_asm_template); gas.c, the assembler for
 * .s files and file-scope asm, hands it the instructions it does not encode itself (cc_asm_insn).
 *
 * mode64 picks the encoding.  A template is split into instructions on newlines and
 * semicolons, %0..%9 are replaced by each operand's register / $immediate /
 * (%reg) memory form first (sized by the operand's C type, or by a b/w/k/q/h
 * modifier: %b0, %w0, ...), and every instruction is encoded here.  An
 * instruction outside the subset is an error, never a silent drop:
 *
 *   nop  cli  sti  hlt  pause  rdtsc  cpuid  rdmsr  wrmsr
 *   in / out  (b/w/l; port $imm8 or %dx; value in al/ax/eax)
 *   int $n  int3    lidt m   lgdt m   invlpg m   ltr r/m16
 *   mov       (register <-> register, memory or %cr0/%cr2/%cr3/%cr4, $imm -> register)
 *
 * adds, for the x86-64 kernel:
 *   cld std ud2 ret lfence mfence sfence pushf(q/l) popf(q/l) clflush m
 *   lock / rep / repe / repne as prefixes (alone or before an instruction)
 *   movs / stos / lods / cmps / scas  (b/w/l/q)
 *   add or adc sbb and sub xor cmp test  (b/w/l/q; reg, mem, $imm forms)
 *   not neg mul imul div idiv inc dec  (one r/m operand)
 *   shl sal shr sar rol ror  ($imm, %cl or by 1)
 *   push / pop  (register, memory, push $imm)   lea m, r
 *   setCC r/m8   rdrand / rdseed r   mov $imm -> memory
 *   mov to and from %cs %ds %es %fs %gs %ss
 *   xchg   cmpxchg / xadd (reg, r/m)   bswap r32/r64
 *   bsf bsr popcnt lzcnt tzcnt (r/m, reg)   bt bts btr btc (reg or $imm8, r/m)
 *   movzbw/l/q movzwl/q movsbw/l/q movswl/q movslq movzx movsx   cmovCC
 * For the kvm add-on: sgdt sidt m   sldt str lldt verr verw smsw lmsw r/m16
 *   mov to and from %db0..%db15   xgetbv xsetbv   xsave xrstor xsaveopt xsavec xsaves
 *   xrstors (and their 64 forms, fxsave64 fxrstor64)   vmxon vmptrld vmclear vmptrst m
 *   vmread vmwrite   vmlaunch vmresume vmxoff vmcall vmfunc   invept invvpid invpcid
 *   vmrun vmload vmsave vmmcall clgi stgi skinit invlpga   .byte in an asm statement; asm_enc.sh checks each
 * against GNU as, byte for byte. */
#include "cc64.h"

/* ------------------------------------------------------------------ */
/* names */
static uint32_t cstr_len(const char *s){ uint32_t n=0; while (s && s[n]) n++; return n; }

static const char *const asm_r64[16] = {
    "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
    "r8","r9","r10","r11","r12","r13","r14","r15" };
static const char *const asm_r32[16] = {
    "eax","ecx","edx","ebx","esp","ebp","esi","edi",
    "r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d" };
static const char *const asm_r16[16] = {
    "ax","cx","dx","bx","sp","bp","si","di",
    "r8w","r9w","r10w","r11w","r12w","r13w","r14w","r15w" };
static const char *const asm_r8[16] = {
    "al","cl","dl","bl","spl","bpl","sil","dil",
    "r8b","r9b","r10b","r11b","r12b","r13b","r14b","r15b" };
static const char *const asm_r8h[4] = { "ah","ch","dh","bh" };

static int sl_eq(const char *s, uint32_t n, const char *z)
{
    uint32_t k = cstr_len(z);
    return k == n && p_eqn(s, z, n);
}

/* the register's name at a given size (1/2/4/8 bytes) */
const char *cc_asm_regname(int reg, int size)
{
    if (reg < 0 || reg > 15) return "?";
    if (size == 1) return asm_r8[reg];
    if (size == 2) return asm_r16[reg];
    if (size == 8) return asm_r64[reg];
    return asm_r32[reg];
}

/* register number of a name at any size (sets *size, *high8, *rex8), or -1 */
static int asm_reg_lookup(const char *s, uint32_t n, int *size, int *high8, int *rex8)
{
    *high8 = 0; *rex8 = 0;
    for (int r = 0; r < 16; r++) {
        if (sl_eq(s, n, asm_r64[r])) { *size = 8; return r; }
        if (sl_eq(s, n, asm_r32[r])) { *size = 4; return r; }
        if (sl_eq(s, n, asm_r16[r])) { *size = 2; return r; }
        if (sl_eq(s, n, asm_r8[r]))  { *size = 1; if (r >= 4 && r < 8) *rex8 = 1; return r; }
    }
    for (int r = 0; r < 4; r++)
        if (sl_eq(s, n, asm_r8h[r])) { *size = 1; *high8 = 1; return r + 4; }
    return -1;
}

/* a clobber name: its register number, -1 for "memory" / "cc", -2 if unknown */
int cc_asm_clobber_reg(const char *nm)
{
    if (!nm) return -2;
    if (nm[0] == '%') nm++;
    uint32_t n = cstr_len(nm);
    if (sl_eq(nm, n, "memory") || sl_eq(nm, n, "cc")) return -1;
    int sz, h, x;
    int r = asm_reg_lookup(nm, n, &sz, &h, &x);
    if (r < 0) return -2;
    return h ? r - 4 : r;
}

enum { AK_NONE = 0, AK_REG, AK_IMM, AK_MEM, AK_CREG, AK_SREG, AK_XMM, AK_DREG };
typedef struct {
    int kind;
    int reg, size, high8, rex8;           /* AK_REG / AK_CREG / AK_XMM / AK_DREG */
    long long imm;                        /* AK_IMM */
    int base, index, scale;               /* AK_MEM: -1 = absent */
    long long disp;
    /* the assembler (gas.c) */
    int sym;                              /* disp / imm is a symbolic expression: always 32 bits */
    int rip;                              /* AK_MEM: sym(%rip) */
    int seg;                              /* AK_MEM: a segment-override prefix byte, 0 = none */
} AOp;

/* the assembler's hooks.  While cc_asm_xhook is set
 * (gas.c, one instruction at a time), a displacement or $immediate is parsed
 * by it as an expression: it returns 1 and *val = the value to encode, with
 * *symbolic = 1 when the value is only known at link (or layout) time -- the
 * encoder then always uses a 32-bit field.  ctx: 1 displacement, 2 immediate.
 * After an instruction, cc_asm_disp_at / cc_asm_imm_at are the offsets of its
 * displacement / immediate field (-1 = none) and cc_asm_imm_len the
 * immediate's size, so the assembler can place relocations. */
int (*cc_asm_xhook)(const char *s, uint32_t n, uint32_t *ip, int ctx, long long *val, int *symbolic);
int cc_asm_disp_at, cc_asm_imm_at, cc_asm_imm_len, cc_asm_disp_rip;

static int asm_isdig(char c) { return c >= '0' && c <= '9'; }
static int asm_isal(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || asm_isdig(c) || c == '_'; }

/* a C integer literal (decimal, 0x hex or 0 octal), optionally negative */
static int asm_parse_int(const char *s, uint32_t n, uint32_t *ip, long long *out)
{
    uint32_t i = *ip;
    int neg = 0;
    if (i < n && (s[i] == '-' || s[i] == '+')) { neg = (s[i] == '-'); i++; }
    if (i >= n || !asm_isdig(s[i])) return 0;
    unsigned long long v = 0;
    if (s[i] == '0' && i + 1 < n && (s[i+1] == 'x' || s[i+1] == 'X')) {
        i += 2;
        int any = 0;
        for (;;) {
            char c = i < n ? s[i] : 0;
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) break;
            v = v * 16 + (unsigned long long)d; i++; any = 1;
        }
        if (!any) return 0;
    } else if (s[i] == '0') {
        while (i < n && s[i] >= '0' && s[i] <= '7') { v = v * 8 + (unsigned long long)(s[i] - '0'); i++; }
    } else {
        while (i < n && asm_isdig(s[i])) { v = v * 10 + (unsigned long long)(s[i] - '0'); i++; }
    }
    if (i < n && asm_isal(s[i])) return 0;
    *ip = i;
    *out = neg ? -(long long)v : (long long)v;
    return 1;
}

static uint32_t asm_skipws(const char *s, uint32_t n, uint32_t i)
{ while (i < n && (s[i] == ' ' || s[i] == '\t')) i++; return i; }

/* %reg -> register number etc; returns 0 if not a register */
static int asm_parse_reg(const char *s, uint32_t n, uint32_t *ip, AOp *o)
{
    uint32_t i = *ip;
    if (i >= n || s[i] != '%') return 0;
    i++;
    uint32_t st = i;
    while (i < n && asm_isal(s[i])) i++;
    uint32_t l = i - st;
    if (l >= 3 && s[st] == 'c' && s[st+1] == 'r') {
        uint32_t k = st + 2;
        long long v = 0;
        if (asm_parse_int(s, i, &k, &v) && k == i && v >= 0 && v <= 15) {
            o->kind = AK_CREG; o->reg = (int)v; o->size = 8;
            *ip = i;
            return 1;
        }
    }
    if (l >= 3 && s[st] == 'd' && (s[st+1] == 'b' || s[st+1] == 'r')) {
        /* debug registers %db0..%db15 (also spelled %dr0..) */
        uint32_t k = st + 2;
        long long v = 0;
        if (asm_isdig(s[k]) && (l == 3 || s[k] != '0') && asm_parse_int(s, i, &k, &v) && k == i && v <= 15) {
            o->kind = AK_DREG; o->reg = (int)v; o->size = 8;
            *ip = i;
            return 1;
        }
    }
    if (l == 2 && s[st + 1] == 's') {
        /* segment registers, in their encoding order */
        static const char sregs[6] = { 'e', 'c', 's', 'd', 'f', 'g' };
        for (int k = 0; k < 6; k++)
            if (s[st] == sregs[k]) {
                o->kind = AK_SREG; o->reg = k; o->size = 2;
                *ip = i;
                return 1;
            }
    }
    int sz, h, x;
    int r = asm_reg_lookup(s + st, l, &sz, &h, &x);
    if (r < 0) return 0;
    o->kind = AK_REG; o->reg = r; o->size = sz; o->high8 = h; o->rex8 = x;
    *ip = i;
    return 1;
}

/* %xmm0..%xmm15 */
static int asm_parse_xmm(const char *s, uint32_t n, uint32_t *ip, AOp *o)
{
    uint32_t i = *ip;
    if (i + 4 > n || s[i] != '%' || s[i + 1] != 'x' || s[i + 2] != 'm' || s[i + 3] != 'm') return 0;
    i += 4;
    if (i >= n || !asm_isdig(s[i])) return 0;
    int r = s[i++] - '0';
    if (i < n && asm_isdig(s[i])) r = r * 10 + (s[i++] - '0');
    if (r > 15 || (i < n && asm_isal(s[i]))) return 0;
    o->kind = AK_XMM; o->reg = r; o->size = 16;
    *ip = i;
    return 1;
}

/* one operand: %reg, $imm, or [disp](%base[,%index[,scale]]) */
static int asm_parse_op(const char *s, uint32_t n, AOp *o)
{
    uint32_t i = asm_skipws(s, n, 0);
    o->kind = AK_NONE; o->reg = -1; o->size = 0; o->high8 = 0; o->rex8 = 0;
    o->imm = 0; o->base = -1; o->index = -1; o->scale = 1; o->disp = 0;
    o->sym = 0; o->rip = 0; o->seg = 0;
    /* a segment override: %fs:mem */
    if (i + 4 <= n && s[i] == '%' && s[i + 2] == 's' && s[i + 3] == ':') {
        static const char sl[6] = { 'e', 'c', 's', 'd', 'f', 'g' };
        static const uint8_t sp[6] = { 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65 };
        for (int k = 0; k < 6; k++) if (s[i + 1] == sl[k]) o->seg = sp[k];
        if (!o->seg) return 0;
        i = asm_skipws(s, n, i + 4);
        if (i >= n || s[i] == '%' || s[i] == '$') return 0;
    }
    if (i < n && s[i] == '%') {
        if (asm_parse_xmm(s, n, &i, o)) { }
        else if (!asm_parse_reg(s, n, &i, o)) return 0;
    } else if (i < n && s[i] == '$') {
        i++;
        if (cc_asm_xhook) {
            if (!cc_asm_xhook(s, n, &i, 2, &o->imm, &o->sym)) return 0;
        } else if (!asm_parse_int(s, n, &i, &o->imm)) return 0;
        o->kind = AK_IMM;
    } else {
        if (cc_asm_xhook && i < n) {
            /* an expression unless a '(' opens the register part */
            uint32_t q = i;
            if (s[q] == '(') q = asm_skipws(s, n, q + 1);
            if (s[i] != '(' || (q < n && s[q] != '%')) {
                if (!cc_asm_xhook(s, n, &i, 1, &o->disp, &o->sym)) return 0;
                i = asm_skipws(s, n, i);
            }
        } else if (i < n && s[i] != '(') {
            if (!asm_parse_int(s, n, &i, &o->disp)) return 0;
        }
        o->kind = AK_MEM;
        if (i < n && s[i] == '(') {
            AOp r;
            i++;
            i = asm_skipws(s, n, i);
            if (i + 4 <= n && s[i] == '%' && s[i + 1] == 'r' && s[i + 2] == 'i' && s[i + 3] == 'p' &&
                (i + 4 == n || !asm_isal(s[i + 4]))) {
                /* sym(%rip) */
                o->rip = 1; o->size = 8;
                i = asm_skipws(s, n, i + 4);
                if (i >= n || s[i] != ')') return 0;
                i++;
                i = asm_skipws(s, n, i);
                return i == n;
            }
            if (i < n && s[i] == '%') {
                if (!asm_parse_reg(s, n, &i, &r) || r.kind != AK_REG || r.size < 4 || r.high8) return 0;
                o->base = r.reg; o->size = r.size;
            }
            i = asm_skipws(s, n, i);
            if (i < n && s[i] == ',') {
                i = asm_skipws(s, n, i + 1);
                if (!asm_parse_reg(s, n, &i, &r) || r.kind != AK_REG || r.size < 4 || r.reg == 4) return 0;
                o->index = r.reg;
                i = asm_skipws(s, n, i);
                if (i < n && s[i] == ',') {
                    long long sc = 0;
                    i = asm_skipws(s, n, i + 1);
                    if (!asm_parse_int(s, n, &i, &sc)) return 0;
                    if (sc != 1 && sc != 2 && sc != 4 && sc != 8) return 0;
                    o->scale = (int)sc;
                }
            }
            i = asm_skipws(s, n, i);
            if (i >= n || s[i] != ')') return 0;
            i++;
        } else if (o->disp == 0 && !o->sym && i == asm_skipws(s, n, 0)) {
            return 0;
        }
    }
    i = asm_skipws(s, n, i);
    return i == n;
}

/* encoder output */
typedef struct { uint8_t *b; int n, cap, bad; } AE;
static void ae(AE *e, int v) { if (e->n < e->cap) e->b[e->n++] = (uint8_t)v; else e->bad = 1; }
static void ae32(AE *e, uint32_t v) { ae(e, (int)(v & 0xFF)); ae(e, (int)((v >> 8) & 0xFF)); ae(e, (int)((v >> 16) & 0xFF)); ae(e, (int)(v >> 24)); }


/* opcode(s) + ModRM for reg field `regf` and r/m operand `rm` (register or
 * memory), with the operand-size prefix and REX the operands need.  w = REX.W.
 * pfx66: 1 = the 66 prefix; a byte above 1 (66, F2, F3) is a mandatory prefix,
 * placed where GNU as puts it: after a segment override and 67, before REX. */
static int ae_rm(AE *e, int mode64, int w, int pfx66, const uint8_t *opc, int nopc,
                 int regf, int regf_rex8, AOp *rm)
{
    int rex = 0, force = regf_rex8;
    if (w) rex |= 8;
    if (regf & 8) rex |= 4;
    if (rm->kind == AK_MEM && rm->seg) ae(e, rm->seg);          /* segment override */
    if (rm->kind == AK_REG || rm->kind == AK_XMM) {
        if (rm->reg & 8) rex |= 1;
        if (rm->rex8) force = 1;
    } else {
        if (rm->index >= 0 && (rm->index & 8)) rex |= 2;
        if (rm->base >= 0 && (rm->base & 8)) rex |= 1;
        if (!mode64 && rm->base >= 0 && rm->size == 8) return 0;
        if (mode64 && rm->base >= 0 && rm->size == 4) ae(e, 0x67);   /* 32-bit address */
    }
    if (!mode64 && (rex || force)) return 0;
    if (pfx66) ae(e, pfx66 == 1 ? 0x66 : pfx66);
    if (rex || force) ae(e, 0x40 | rex);
    for (int i = 0; i < nopc; i++) ae(e, opc[i]);
    int rf = regf & 7;
    if (rm->kind == AK_REG || rm->kind == AK_XMM) {
        ae(e, 0xC0 | (rf << 3) | (rm->reg & 7));
        return 1;
    }
    /* memory */
    if (rm->rip) {                                         /* disp32(%rip) */
        if (!mode64 || !fits32(rm->disp)) return 0;
        ae(e, (rf << 3) | 5);
        cc_asm_disp_at = e->n; cc_asm_disp_rip = 1;
        ae32(e, (uint32_t)rm->disp);
        return 1;
    }
    if (rm->base < 0 && rm->index < 0) {                 /* absolute disp32 */
        if (!fits32(rm->disp)) return 0;
        if (mode64) { ae(e, (rf << 3) | 4); ae(e, 0x25); }
        else ae(e, (rf << 3) | 5);
        cc_asm_disp_at = e->n;
        ae32(e, (uint32_t)rm->disp);
        return 1;
    }
    if (!fits32(rm->disp)) return 0;
    int base = rm->base, need_sib = (rm->index >= 0) || (base >= 0 && (base & 7) == 4);
    int mod;
    if (base < 0) mod = 0;                                /* [index*scale + disp32] */
    else if (rm->sym) mod = 2;                            /* a symbol: disp32 */
    else if (rm->disp == 0 && (base & 7) != 5) mod = 0;
    else if (fits8(rm->disp)) mod = 1;
    else mod = 2;
    if (need_sib) {
        int sc = rm->scale == 8 ? 3 : rm->scale == 4 ? 2 : rm->scale == 2 ? 1 : 0;
        int idx = rm->index >= 0 ? (rm->index & 7) : 4;
        ae(e, (mod << 6) | (rf << 3) | 4);
        ae(e, (sc << 6) | (idx << 3) | (base < 0 ? 5 : (base & 7)));
    } else {
        ae(e, (mod << 6) | (rf << 3) | (base & 7));
    }
    if (base < 0 || mod == 2) { cc_asm_disp_at = e->n; ae32(e, (uint32_t)rm->disp); }
    else if (mod == 1) ae(e, (int)(rm->disp & 0xFF));
    return 1;
}

static void asm_err(const char *file, int line, const char *a, const char *m, uint32_t ml, const char *c)
{
    char buf[40];
    uint32_t k = 0;
    while (k < ml && k < sizeof(buf) - 1) { buf[k] = m[k]; k++; }
    buf[k] = 0;
    cc_error(file, line, a, buf, c);
}

/* mn is base, or base plus a b/w/l/q size suffix (*sfx = 1/2/4/8, 0 = none) */
static int asm_mn_sfx(const char *mn, uint32_t ml, const char *base, int *sfx)
{
    uint32_t bl = cstr_len(base);
    *sfx = 0;
    if (ml == bl && p_eqn(mn, base, bl)) return 1;
    if (ml == bl + 1 && p_eqn(mn, base, bl)) {
        char c = mn[bl];
        *sfx = c == 'b' ? 1 : c == 'w' ? 2 : c == 'l' ? 4 : c == 'q' ? 8 : 0;
        return *sfx != 0;
    }
    return 0;
}

/* a high-byte register (ah..bh) cannot be used with any REX prefix */
static int asm_rex_clash(int w, const AOp *a, const AOp *b)
{
    int hi = (a && a->kind == AK_REG && a->high8) || (b && b->kind == AK_REG && b->high8);
    if (!hi) return 0;
    if (w) return 1;
    if (a && a->kind == AK_REG && (a->rex8 || (a->reg & 8))) return 1;
    if (b && b->kind == AK_REG && (b->rex8 || (b->reg & 8))) return 1;
    if (a && a->kind == AK_MEM && ((a->base >= 0 && (a->base & 8)) || (a->index >= 0 && (a->index & 8)))) return 1;
    if (b && b->kind == AK_MEM && ((b->base >= 0 && (b->base & 8)) || (b->index >= 0 && (b->index & 8)))) return 1;
    return 0;
}

/* the operation size from a suffix and the register operands (0 = unknown or a mismatch) */
static int asm_opsize(int sfx, const AOp *a, const AOp *b)
{
    int sz = sfx;
    if (a && a->kind == AK_REG) { if (sz && sz != a->size) return 0; sz = a->size; }
    if (b && b->kind == AK_REG) { if (sz && sz != b->size) return 0; sz = b->size; }
    return sz;
}

static void ae_imm(AE *e, long long v, int bytes)
{
    cc_asm_imm_at = e->n; cc_asm_imm_len = bytes;
    if (bytes == 1) ae(e, (int)(v & 0xFF));
    else if (bytes == 2) { ae(e, (int)(v & 0xFF)); ae(e, (int)((v >> 8) & 0xFF)); }
    else ae32(e, (uint32_t)v);
}

/* the condition code of a setCC / jCC / cmovCC suffix, or -1 */
static int asm_cc(const char *c, uint32_t n)
{
    static const char *const names[] = {
        "o", "no", "b", "c", "nae", "ae", "nb", "nc", "e", "z", "ne", "nz", "be", "na", "a", "nbe",
        "s", "ns", "p", "pe", "np", "po", "l", "nge", "ge", "nl", "le", "ng", "g", "nle" };
    static const int codes[] = { 0, 1, 2, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
                                 8, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15 };
    for (uint32_t k = 0; k < sizeof(codes) / sizeof(codes[0]); k++)
        if (sl_eq(c, n, names[k])) return codes[k];
    return -1;
}

/* for the assembler: the condition code of a jCC suffix, or -1 */
int cc_asm_condcode(const char *c, uint32_t n) { return asm_cc(c, n); }

/* encode one instruction (text without the trailing newline).  Returns the
 * byte count, or -1 after reporting an error. */
static int asm_insn(const char *s, uint32_t n, int mode64, AE *e, const char *file, int line)
{
    uint32_t i = asm_skipws(s, n, 0);
    uint32_t ms = i;
    while (i < n && asm_isal(s[i])) i++;
    const char *mn = s + ms;
    uint32_t ml = i - ms;
    if (ml == 0) { asm_err(file, line, "malformed asm instruction '", s, n, "'"); return -1; }
    /* prefixes, alone ("lock; addl ...") or before the instruction they modify */
    {
        int pfx = -1;
        if (sl_eq(mn, ml, "lock")) pfx = 0xF0;
        else if (sl_eq(mn, ml, "rep") || sl_eq(mn, ml, "repe") || sl_eq(mn, ml, "repz")) pfx = 0xF3;
        else if (sl_eq(mn, ml, "repne") || sl_eq(mn, ml, "repnz")) pfx = 0xF2;
        if (pfx >= 0) {
            int start0 = e->n;
            ae(e, pfx);
            uint32_t r = asm_skipws(s, n, i);
            if (r < n) {
                int k = asm_insn(s + r, n - r, mode64, e, file, line);
                if (k < 0) { e->n = start0; return -1; }
            }
            return e->n - start0;
        }
    }
    /* call / jmp *operand: FF /2, FF /4 (64-bit operand size by default) */
    {
        uint32_t r = asm_skipws(s, n, i);
        if (r < n && s[r] == '*' && (sl_eq(mn, ml, "call") || sl_eq(mn, ml, "jmp") ||
                                     (mode64 && (sl_eq(mn, ml, "callq") || sl_eq(mn, ml, "jmpq"))) ||
                                     (!mode64 && (sl_eq(mn, ml, "calll") || sl_eq(mn, ml, "jmpl"))))) {
            AOp t;
            int start0 = e->n;
            if (!asm_parse_op(s + r + 1, n - r - 1, &t)) goto bad_ind;
            if (t.kind == AK_REG) { if (t.size != (mode64 ? 8 : 4) || t.high8) goto bad_ind; }
            else if (t.kind != AK_MEM) goto bad_ind;
            uint8_t opc[1];
            opc[0] = 0xFF;
            if (!ae_rm(e, mode64, 0, 0, opc, 1, mn[0] == 'c' ? 2 : 4, 0, &t)) goto bad_ind;
            return e->n - start0;
        bad_ind:
            e->n = start0;
            asm_err(file, line, "invalid operand in asm instruction '", s, n, "'");
            return -1;
        }
    }
    /* operands, split on commas outside parentheses */
    AOp op[3];
    int nop = 0, depth = 0;
    uint32_t st = i;
    i = asm_skipws(s, n, i);
    if (i < n) {
        st = i;
        for (uint32_t k = i; k <= n; k++) {
            if (k < n && s[k] == '(') depth++;
            if (k < n && s[k] == ')') depth--;
            if (k == n || (s[k] == ',' && depth == 0)) {
                if (nop >= 3 || !asm_parse_op(s + st, k - st, &op[nop])) {
                    asm_err(file, line, "bad operand in asm instruction '", s, n, "'");
                    return -1;
                }
                nop++;
                st = k + 1;
            }
        }
    }
    int start = e->n;
    char last = mn[ml - 1];

    /* no-operand instructions */
    static const struct { const char *m; uint8_t b[3]; int n; } simple[] = {
        {"nop",{0x90},1}, {"cli",{0xFA},1}, {"sti",{0xFB},1}, {"hlt",{0xF4},1},
        {"pause",{0xF3,0x90},2}, {"rdtsc",{0x0F,0x31},2}, {"rdtscp",{0x0F,0x01,0xF9},3}, {"cpuid",{0x0F,0xA2},2},
        {"rdmsr",{0x0F,0x32},2}, {"wrmsr",{0x0F,0x30},2}, {"syscall",{0x0F,0x05},2},
        {"cld",{0xFC},1}, {"std",{0xFD},1}, {"clc",{0xF8},1}, {"stc",{0xF9},1}, {"ud2",{0x0F,0x0B},2},
        {"ret",{0xC3},1}, {"leave",{0xC9},1}, {"lfence",{0x0F,0xAE,0xE8},3}, {"mfence",{0x0F,0xAE,0xF0},3},
        {"sfence",{0x0F,0xAE,0xF8},3}, {"wbinvd",{0x0F,0x09},2}, {"iretq",{0x48,0xCF},2},
        {"movsb",{0xA4},1}, {"movsw",{0x66,0xA5},2}, {"movsl",{0xA5},1}, {"movsq",{0x48,0xA5},2},
        {"insb",{0x6C},1}, {"insw",{0x66,0x6D},2}, {"insl",{0x6D},1},            /* ata.c */
        {"stosb",{0xAA},1}, {"stosw",{0x66,0xAB},2}, {"stosl",{0xAB},1}, {"stosq",{0x48,0xAB},2},
        {"lodsb",{0xAC},1}, {"lodsw",{0x66,0xAD},2}, {"lodsl",{0xAD},1}, {"lodsq",{0x48,0xAD},2},
        {"cmpsb",{0xA6},1}, {"cmpsw",{0x66,0xA7},2}, {"cmpsl",{0xA7},1}, {"cmpsq",{0x48,0xA7},2},
        {"scasb",{0xAE},1}, {"scasw",{0x66,0xAF},2}, {"scasl",{0xAF},1}, {"scasq",{0x48,0xAF},2},
        /* sign extensions of the accumulator, x87 control, wait */
        {"cltq",{0x48,0x98},2}, {"cdqe",{0x48,0x98},2}, {"cqto",{0x48,0x99},2}, {"cqo",{0x48,0x99},2},
        {"cltd",{0x99},1}, {"cdq",{0x99},1}, {"cwtl",{0x98},1}, {"cwde",{0x98},1},
        {"cbtw",{0x66,0x98},2}, {"cbw",{0x66,0x98},2}, {"cwtd",{0x66,0x99},2}, {"cwd",{0x66,0x99},2},
        {"fnclex",{0xDB,0xE2},2}, {"fclex",{0x9B,0xDB,0xE2},3}, {"fninit",{0xDB,0xE3},2},
        {"finit",{0x9B,0xDB,0xE3},3}, {"fwait",{0x9B},1}, {"wait",{0x9B},1}, {"emms",{0x0F,0x77},2},
        /* the extended control register; Intel VT-x; AMD-V (the kvm add-on) */
        {"xgetbv",{0x0F,0x01,0xD0},3}, {"xsetbv",{0x0F,0x01,0xD1},3},
        {"vmcall",{0x0F,0x01,0xC1},3}, {"vmlaunch",{0x0F,0x01,0xC2},3}, {"vmresume",{0x0F,0x01,0xC3},3},
        {"vmxoff",{0x0F,0x01,0xC4},3}, {"vmfunc",{0x0F,0x01,0xD4},3},
        {"vmmcall",{0x0F,0x01,0xD9},3}, {"stgi",{0x0F,0x01,0xDC},3}, {"clgi",{0x0F,0x01,0xDD},3},
    };
    /* AMD-V with the accumulator as an implicit operand that may be written out:
     * vmrun / vmload / vmsave [%rax], skinit [%eax], invlpga [%rax, %ecx]
     * (a 32-bit address in long mode takes the 67 prefix) */
    {
        static const struct { const char *m; uint8_t b; int k; } svm[] = {
            {"vmrun",0xD8,0}, {"vmload",0xDA,0}, {"vmsave",0xDB,0}, {"skinit",0xDE,1}, {"invlpga",0xDF,2} };
        for (uint32_t k = 0; k < sizeof(svm) / sizeof(svm[0]); k++) {
            if (!sl_eq(mn, ml, svm[k].m)) continue;
            int a32 = 0;
            if (nop) {
                if (nop != (svm[k].k == 2 ? 2 : 1) || op[0].kind != AK_REG || op[0].reg != 0) goto bad_ops;
                if (svm[k].k == 1) { if (op[0].size != 4) goto bad_ops; }
                else if (op[0].size != (mode64 ? 8 : 4)) { if (!mode64 || op[0].size != 4) goto bad_ops; a32 = 1; }
                if (svm[k].k == 2 && (op[1].kind != AK_REG || op[1].reg != 1 || op[1].size != 4)) goto bad_ops;
            }
            if (a32) ae(e, 0x67);
            ae(e, 0x0F); ae(e, 0x01); ae(e, svm[k].b);
            return e->n - start;
        }
    }
    /* pushf / popf: 64-bit forms in long mode, 32-bit ones on i386 */
    if (sl_eq(mn, ml, "pushf") || sl_eq(mn, ml, "popf") || sl_eq(mn, ml, mode64 ? "pushfq" : "pushfl") ||
        sl_eq(mn, ml, mode64 ? "popfq" : "popfl")) {
        if (nop) goto bad_ops;
        ae(e, mn[1] == 'u' ? 0x9C : 0x9D);
        return e->n - start;
    }
    for (uint32_t k = 0; k < sizeof(simple) / sizeof(simple[0]); k++)
        if (sl_eq(mn, ml, simple[k].m)) {
            if (nop && (sl_eq(mn, ml, "ret") || sl_eq(mn, ml, "nop"))) break;    /* ret $n, nop r/m */
            if (nop) goto bad_ops;
            for (int b = 0; b < simple[k].n; b++) ae(e, simple[k].b[b]);
            return e->n - start;
        }

    /* x87 / SSE control: one memory operand (fnstsw also %ax) */
    {
        static const struct { const char *m; uint8_t w9b; uint8_t o0, o1; int no, dig; } ctl[] = {
            {"fldenv",0,0xD9,0,1,4}, {"fnstenv",0,0xD9,0,1,6}, {"fstenv",1,0xD9,0,1,6},
            {"fldcw",0,0xD9,0,1,5}, {"fnstcw",0,0xD9,0,1,7}, {"fstcw",1,0xD9,0,1,7},
            {"fnstsw",0,0xDD,0,1,7}, {"fstsw",1,0xDD,0,1,7}, {"frstor",0,0xDD,0,1,4},
            {"fnsave",0,0xDD,0,1,6}, {"fsave",1,0xDD,0,1,6},
            {"stmxcsr",0,0x0F,0xAE,2,3}, {"ldmxcsr",0,0x0F,0xAE,2,2},
            {"fxsave",0,0x0F,0xAE,2,0}, {"fxrstor",0,0x0F,0xAE,2,1} };
        for (uint32_t k = 0; k < sizeof(ctl) / sizeof(ctl[0]); k++) {
            if (!sl_eq(mn, ml, ctl[k].m)) continue;
            if (nop != 1) goto bad_ops;
            if (ctl[k].w9b) ae(e, 0x9B);
            if (op[0].kind == AK_REG && ctl[k].o0 == 0xDD && ctl[k].dig == 7) {
                if (op[0].reg != 0 || op[0].size != 2) goto bad_ops;           /* fnstsw %ax */
                ae(e, 0xDF); ae(e, 0xE0);
                return e->n - start;
            }
            if (op[0].kind != AK_MEM) goto bad_ops;
            uint8_t opc[2];
            opc[0] = ctl[k].o0; opc[1] = ctl[k].o1;
            if (!ae_rm(e, mode64, 0, 0, opc, ctl[k].no, ctl[k].dig, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
        /* nopw / nopl / nop with an operand: 0F 1F /0 */
        int sfx;
        if (nop == 1 && asm_mn_sfx(mn, ml, "nop", &sfx) && (op[0].kind == AK_MEM || op[0].kind == AK_REG)) {
            int sz = asm_opsize(sfx, &op[0], 0);
            if (sz < 2) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = 0x1F;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, 0, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
    }

    /* ret $imm16 */
    if ((sl_eq(mn, ml, "ret") || (mode64 && sl_eq(mn, ml, "retq")) || (!mode64 && sl_eq(mn, ml, "retl"))) && nop == 1) {
        if (op[0].kind != AK_IMM || op[0].imm < 0 || op[0].imm > 0xFFFF || op[0].sym) goto bad_ops;
        ae(e, 0xC2);
        ae_imm(e, op[0].imm, 2);
        return e->n - start;
    }
    if (sl_eq(mn, ml, "int")) {
        if (nop != 1 || op[0].kind != AK_IMM || op[0].imm < 0 || op[0].imm > 255) goto bad_ops;
        if (op[0].imm == 3) ae(e, 0xCC);              /* as spells int $3 as int3 */
        else { ae(e, 0xCD); ae(e, (int)op[0].imm); }
        return e->n - start;
    }
    if (sl_eq(mn, ml, "int3")) {
        if (nop) goto bad_ops;
        ae(e, 0xCC);
        return e->n - start;
    }

    /* in / out: size from the b/w/l suffix, else from the accumulator */
    if (((ml == 2 && p_eqn(mn, "in", 2)) || (ml == 3 && p_eqn(mn, "in", 2) && (last == 'b' || last == 'w' || last == 'l'))) ||
        ((ml == 3 && p_eqn(mn, "out", 3)) || (ml == 4 && p_eqn(mn, "out", 3) && (last == 'b' || last == 'w' || last == 'l')))) {
        int is_out = (mn[0] == 'o');
        int sz = (ml == (uint32_t)(is_out ? 4 : 3)) ? (last == 'b' ? 1 : last == 'w' ? 2 : 4) : 0;
        AOp *port, *acc = 0;
        if (nop == 1) { port = &op[0]; }
        else if (nop == 2) { port = is_out ? &op[1] : &op[0]; acc = is_out ? &op[0] : &op[1]; }
        else goto bad_ops;
        if (acc) {
            if (acc->kind != AK_REG || acc->reg != 0 || acc->high8) goto bad_ops;
            if (!sz) sz = acc->size;
        }
        if (!sz || sz == 8) goto bad_ops;
        if (sz == 2) ae(e, 0x66);
        if (port->kind == AK_IMM) {
            if (port->imm < 0 || port->imm > 255) goto bad_ops;
            ae(e, (is_out ? 0xE6 : 0xE4) | (sz > 1));
            ae(e, (int)port->imm);
        } else if (port->kind == AK_REG && port->reg == 2 && port->size == 2) {
            ae(e, (is_out ? 0xEE : 0xEC) | (sz > 1));
        } else goto bad_ops;
        return e->n - start;
    }

    /* lidt / lgdt / sidt / sgdt / invlpg m, ltr r/m16 */
    {
        int digit = -1, two = 1;
        if (sl_eq(mn, ml, "lidt") || (mode64 && sl_eq(mn, ml, "lidtq")) || (!mode64 && sl_eq(mn, ml, "lidtl"))) digit = 3;
        else if (sl_eq(mn, ml, "lgdt") || (mode64 && sl_eq(mn, ml, "lgdtq")) || (!mode64 && sl_eq(mn, ml, "lgdtl"))) digit = 2;
        else if (sl_eq(mn, ml, "sidt") || (mode64 && sl_eq(mn, ml, "sidtq")) || (!mode64 && sl_eq(mn, ml, "sidtl"))) digit = 1;
        else if (sl_eq(mn, ml, "sgdt") || (mode64 && sl_eq(mn, ml, "sgdtq")) || (!mode64 && sl_eq(mn, ml, "sgdtl"))) digit = 0;
        else if (sl_eq(mn, ml, "invlpg")) digit = 7;
        else if (sl_eq(mn, ml, "ltr") || sl_eq(mn, ml, "ltrw")) { digit = 3; two = 0; }
        if (digit >= 0) {
            if (nop != 1) goto bad_ops;
            if (two && op[0].kind != AK_MEM) goto bad_ops;
            if (!two && !(op[0].kind == AK_MEM || (op[0].kind == AK_REG && op[0].size >= 2 && !op[0].high8))) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = two ? 0x01 : 0x00;
            AOp rm = op[0];
            if (rm.kind == AK_REG) rm.rex8 = 0;
            if (!ae_rm(e, mode64, 0, 0, opc, 2, digit, 0, &rm)) goto bad_ops;
            return e->n - start;
        }
    }
    /* selectors and the machine status word, r/m16: 0F 00 /0 sldt, /1 str, /2 lldt, /4 verr,
     * /5 verw; 0F 01 /4 smsw, /6 lmsw.  A register may be wider (not for lmsw); a suffix
     * gives its size (w for memory).  The stores write a 16-bit register with 66 and a
     * 64-bit one with REX.W only for smsw, as GNU as encodes them. */
    {
        static const struct { const char *m; uint8_t o1, dig, st; } sel[] = {
            {"sldt",0x00,0,1}, {"str",0x00,1,1}, {"lldt",0x00,2,0}, {"verr",0x00,4,0}, {"verw",0x00,5,0},
            {"smsw",0x01,4,2}, {"lmsw",0x01,6,0} };
        int sfx;
        for (uint32_t k = 0; k < sizeof(sel) / sizeof(sel[0]); k++) {
            if (!asm_mn_sfx(mn, ml, sel[k].m, &sfx)) continue;
            if (nop != 1) goto bad_ops;
            AOp *o = &op[0];
            if (o->kind == AK_MEM) { if (sfx && sfx != 2) goto bad_ops; }
            else if (o->kind != AK_REG || o->size < 2 || (sfx && sfx != o->size) ||
                     (o->size == 8 && !mode64) || (sel[k].dig == 6 && o->size != 2)) goto bad_ops;
            int st = o->kind == AK_REG ? sel[k].st : 0;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = sel[k].o1;
            if (!ae_rm(e, mode64, st == 2 && o->size == 8, st && o->size == 2, opc, 2, sel[k].dig, 0, o)) goto bad_ops;
            return e->n - start;
        }
    }
    /* Intel VT-x: vmxon (F3) / vmptrld / vmclear (66) / vmptrst m64: 0F C7 /6 /6 /6 /7 */
    {
        static const struct { const char *m; uint8_t pfx, dig; } vmm[] = {
            {"vmxon",0xF3,6}, {"vmptrld",0,6}, {"vmclear",0x66,6}, {"vmptrst",0,7} };
        for (uint32_t k = 0; k < sizeof(vmm) / sizeof(vmm[0]); k++) {
            if (!sl_eq(mn, ml, vmm[k].m)) continue;
            if (nop != 1 || op[0].kind != AK_MEM) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = 0xC7;
            if (!ae_rm(e, mode64, 0, vmm[k].pfx, opc, 2, vmm[k].dig, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
    }
    /* vmread %field, r/m (0F 78 /r) and vmwrite r/m, %field (0F 79 /r): the long mode's
     * 64-bit operands with no REX.W, 32-bit ones on i386; a q / l suffix may say so */
    {
        int sfx, rd = asm_mn_sfx(mn, ml, "vmread", &sfx);
        if (rd || asm_mn_sfx(mn, ml, "vmwrite", &sfx)) {
            int want = mode64 ? 8 : 4;
            AOp *f = rd ? &op[0] : &op[1], *rm = rd ? &op[1] : &op[0];
            if (nop != 2 || (sfx && sfx != want) || f->kind != AK_REG || f->size != want ||
                (rm->kind != AK_MEM && (rm->kind != AK_REG || rm->size != want))) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = rd ? 0x78 : 0x79;
            if (!ae_rm(e, mode64, 0, 0, opc, 2, f->reg, 0, rm)) goto bad_ops;
            return e->n - start;
        }
    }
    /* invept / invvpid / invpcid m128, %reg: 66 0F 38 80 / 81 / 82 /r */
    if (sl_eq(mn, ml, "invept") || sl_eq(mn, ml, "invvpid") || sl_eq(mn, ml, "invpcid")) {
        if (nop != 2 || op[0].kind != AK_MEM || op[1].kind != AK_REG || op[1].size != (mode64 ? 8 : 4)) goto bad_ops;
        uint8_t opc[3];
        opc[0] = 0x0F; opc[1] = 0x38; opc[2] = mn[3] == 'e' ? 0x80 : mn[3] == 'v' ? 0x81 : 0x82;
        if (!ae_rm(e, mode64, 0, 0x66, opc, 3, op[1].reg, 0, &op[0])) goto bad_ops;
        return e->n - start;
    }
    /* the processor state, m: xsave / xrstor / xsaveopt 0F AE /4 /5 /6, xsavec / xsaves /
     * xrstors 0F C7 /4 /5 /3; with a 64 ending (and fxsave64 / fxrstor64) REX.W, long mode only */
    {
        static const struct { const char *m; uint8_t o1, dig; } xs[] = {
            {"xsave",0xAE,4}, {"xrstor",0xAE,5}, {"xsaveopt",0xAE,6}, {"xsavec",0xC7,4},
            {"xsaves",0xC7,5}, {"xrstors",0xC7,3}, {"fxsave",0xAE,0}, {"fxrstor",0xAE,1} };
        int w = ml > 2 && mn[ml - 2] == '6' && mn[ml - 1] == '4';
        for (uint32_t k = 0; k < sizeof(xs) / sizeof(xs[0]); k++) {
            if (!sl_eq(mn, w ? ml - 2 : ml, xs[k].m)) continue;
            if (nop != 1 || op[0].kind != AK_MEM || (w && !mode64)) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = xs[k].o1;
            if (!ae_rm(e, mode64, w, 0, opc, 2, xs[k].dig, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
    }

    {
        int sfx;
        /* two-operand ALU: add or adc sbb and sub xor cmp (group index) and test */
        static const char *const alu[9] = { "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp", "test" };
        for (int a = 0; a < 9; a++) {
            if (!asm_mn_sfx(mn, ml, alu[a], &sfx)) continue;
            if (nop != 2) goto bad_ops;
            AOp *src = &op[0], *dst = &op[1];
            int sz = asm_opsize(sfx, src, dst);
            if (!sz || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, src, dst)) goto bad_ops;
            int w = sz == 8, p66 = sz == 2;
            uint8_t opc[1];
            if (src->kind == AK_IMM && (dst->kind == AK_REG || dst->kind == AK_MEM)) {
                int ib = sz == 1 ? 1 : sz == 2 ? 2 : 4;
                if (sz == 8 && !fits32(src->imm)) goto bad_ops;
                if (dst->kind == AK_REG && dst->reg == 0 && !dst->high8 && (sz == 1 || a == 8 || !fits8(src->imm) || src->sym)) {
                    /* the accumulator's short forms, as GNU as picks them */
                    if (sz == 2) ae(e, 0x66);
                    if (sz == 8) ae(e, 0x48);
                    ae(e, a == 8 ? (sz == 1 ? 0xA8 : 0xA9) : a * 8 + (sz == 1 ? 4 : 5));
                    ae_imm(e, src->imm, ib);
                    return e->n - start;
                }
                if (a == 8) { opc[0] = sz == 1 ? 0xF6 : 0xF7; if (!ae_rm(e, mode64, w, p66, opc, 1, 0, 0, dst)) goto bad_ops; }
                else if (sz == 1) { opc[0] = 0x80; if (!ae_rm(e, mode64, w, p66, opc, 1, a, 0, dst)) goto bad_ops; }
                else if (fits8(src->imm) && !src->sym) { opc[0] = 0x83; ib = 1; if (!ae_rm(e, mode64, w, p66, opc, 1, a, 0, dst)) goto bad_ops; }
                else { opc[0] = 0x81; if (!ae_rm(e, mode64, w, p66, opc, 1, a, 0, dst)) goto bad_ops; }
                ae_imm(e, src->imm, ib);
                return e->n - start;
            }
            if (src->kind == AK_REG && (dst->kind == AK_REG || dst->kind == AK_MEM)) {
                opc[0] = a == 8 ? (sz == 1 ? 0x84 : 0x85) : (uint8_t)(a * 8 + (sz == 1 ? 0 : 1));
                if (!ae_rm(e, mode64, w, p66, opc, 1, src->reg, src->rex8, dst)) goto bad_ops;
                return e->n - start;
            }
            if (src->kind == AK_MEM && dst->kind == AK_REG) {
                opc[0] = a == 8 ? (sz == 1 ? 0x84 : 0x85) : (uint8_t)(a * 8 + (sz == 1 ? 2 : 3));
                if (!ae_rm(e, mode64, w, p66, opc, 1, dst->reg, dst->rex8, src)) goto bad_ops;
                return e->n - start;
            }
            goto bad_ops;
        }
        /* one r/m operand: F6/F7 group (not neg mul imul div idiv), FE/FF (inc dec) */
        /* imul r/m, reg (0F AF) and imul $imm, r/m, reg (6B / 69) */
        if (asm_mn_sfx(mn, ml, "imul", &sfx) && (nop == 2 || nop == 3)) {
            if (nop == 2 && op[0].kind == AK_IMM) { op[2] = op[1]; nop = 3; }   /* imul $i, r = imul $i, r, r */
            AOp *src = &op[nop - 2], *dst = &op[nop - 1];
            if (dst->kind != AK_REG || dst->high8 || (src->kind != AK_REG && src->kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, src, dst);
            if (sz < 2 || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, src, dst)) goto bad_ops;
            uint8_t opc[2];
            if (nop == 2) {
                opc[0] = 0x0F; opc[1] = 0xAF;
                if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, dst->reg, dst->rex8, src)) goto bad_ops;
                return e->n - start;
            }
            if (op[0].kind != AK_IMM) goto bad_ops;
            int small = fits8(op[0].imm) && !op[0].sym;
            opc[0] = small ? 0x6B : 0x69;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, dst->reg, dst->rex8, src)) goto bad_ops;
            ae_imm(e, op[0].imm, small ? 1 : sz == 2 ? 2 : 4);
            return e->n - start;
        }
        static const char *const un[8] = { "inc", "dec", "not", "neg", "mul", "imul", "div", "idiv" };
        static const int undig[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
        for (int u = 0; u < 8; u++) {
            if (!asm_mn_sfx(mn, ml, un[u], &sfx)) continue;
            if (nop != 1 || (op[0].kind != AK_REG && op[0].kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, &op[0], 0);
            if (!sz || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, &op[0], 0)) goto bad_ops;
            uint8_t opc[1];
            opc[0] = u < 2 ? (sz == 1 ? 0xFE : 0xFF) : (sz == 1 ? 0xF6 : 0xF7);
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, undig[u], 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
        /* shifts and rotates: $imm, %cl or by one */
        static const char *const sh[7] = { "rol", "ror", "shl", "sal", "shr", "sar", "rcl" };
        static const int shdig[7] = { 0, 1, 4, 4, 5, 7, 2 };
        for (int k = 0; k < 7; k++) {
            if (!asm_mn_sfx(mn, ml, sh[k], &sfx)) continue;
            AOp *dst = nop == 2 ? &op[1] : &op[0];
            if (nop < 1 || nop > 2 || (dst->kind != AK_REG && dst->kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, dst, 0);
            if (!sz || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, dst, 0)) goto bad_ops;
            uint8_t opc[1];
            long long cnt = 1;
            int by_cl = 0;
            if (nop == 2) {
                if (op[0].kind == AK_REG && op[0].reg == 1 && op[0].size == 1 && !op[0].high8) by_cl = 1;
                else if (op[0].kind == AK_IMM && op[0].imm >= 0 && op[0].imm < 64) cnt = op[0].imm;
                else goto bad_ops;
            }
            if (by_cl) opc[0] = sz == 1 ? 0xD2 : 0xD3;
            else if (cnt == 1) opc[0] = sz == 1 ? 0xD0 : 0xD1;
            else opc[0] = sz == 1 ? 0xC0 : 0xC1;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, shdig[k], 0, dst)) goto bad_ops;
            if (!by_cl && cnt != 1) ae(e, (int)cnt);
            return e->n - start;
        }
        /* push / pop */
        int is_push = asm_mn_sfx(mn, ml, "push", &sfx);
        if (is_push || asm_mn_sfx(mn, ml, "pop", &sfx)) {
            int want = mode64 ? 8 : 4;
            if (nop != 1 || (sfx && sfx != want && sfx != 2)) goto bad_ops;
            AOp *o = &op[0];
            if (o->kind == AK_REG) {
                if ((o->size != want && o->size != 2) || o->high8 || (sfx && sfx != o->size)) goto bad_ops;
                if (!mode64 && (o->reg & 8)) goto bad_ops;
                if (o->size == 2) ae(e, 0x66);
                if (o->reg & 8) ae(e, 0x41);
                ae(e, (is_push ? 0x50 : 0x58) + (o->reg & 7));
                return e->n - start;
            }
            if (o->kind == AK_MEM) {
                uint8_t opc[1];
                opc[0] = is_push ? 0xFF : 0x8F;
                if (!ae_rm(e, mode64, 0, sfx == 2, opc, 1, is_push ? 6 : 0, 0, o)) goto bad_ops;
                return e->n - start;
            }
            if (o->kind == AK_IMM && is_push) {
                if (fits8(o->imm) && !o->sym) { ae(e, 0x6A); ae(e, (int)(o->imm & 0xFF)); }
                else { if (!fits32(o->imm)) goto bad_ops; ae(e, 0x68); ae_imm(e, o->imm, 4); }
                return e->n - start;
            }
            goto bad_ops;
        }
        /* lea m, r */
        if (asm_mn_sfx(mn, ml, "lea", &sfx)) {
            if (nop != 2 || op[0].kind != AK_MEM || op[1].kind != AK_REG || op[1].size == 1) goto bad_ops;
            int sz = asm_opsize(sfx, &op[1], 0);
            if (!sz || (sz == 8 && !mode64)) goto bad_ops;
            uint8_t opc[1];
            opc[0] = 0x8D;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, op[1].reg, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
        /* xchg: 90+r with the accumulator (not 8-bit, and not %eax,%eax in
         * 64-bit code, where 90 is nop), otherwise 86/87 /r with the register
         * operand in the reg field, as GNU as encodes them */
        if (asm_mn_sfx(mn, ml, "xchg", &sfx)) {
            if (nop != 2) goto bad_ops;
            AOp *xr = &op[0], *xm = &op[1];
            if (xr->kind == AK_MEM && xm->kind == AK_REG) { xr = &op[1]; xm = &op[0]; }
            if (xr->kind != AK_REG || (xm->kind != AK_REG && xm->kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, xr, xm);
            if (!sz || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, xr, xm)) goto bad_ops;
            if (sz != 1 && xm->kind == AK_REG && (xr->reg == 0 || xm->reg == 0) &&
                !(mode64 && sz == 4 && xr->reg == 0 && xm->reg == 0)) {
                int r = xr->reg == 0 ? xm->reg : xr->reg;
                if (sz == 8 && r == 0) { ae(e, 0x90); return e->n - start; }   /* %rax,%rax: nop */
                if (sz == 2) ae(e, 0x66);
                if (sz == 8 || (r & 8)) ae(e, 0x40 | (sz == 8 ? 8 : 0) | ((r & 8) ? 1 : 0));
                ae(e, 0x90 + (r & 7));
                return e->n - start;
            }
            uint8_t opc[1];
            opc[0] = sz == 1 ? 0x86 : 0x87;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, xr->reg, xr->rex8, xm)) goto bad_ops;
            return e->n - start;
        }
        /* bsf bsr, and with an F3 prefix popcnt lzcnt tzcnt: r/m, reg (16/32/64-bit) */
        static const char *const bsn[5] = { "bsf", "bsr", "popcnt", "lzcnt", "tzcnt" };
        static const int bsop[5] = { 0xBC, 0xBD, 0xB8, 0xBD, 0xBC };
        for (int k = 0; k < 5; k++) {
            if (!asm_mn_sfx(mn, ml, bsn[k], &sfx)) continue;
            if (nop != 2 || op[1].kind != AK_REG || (op[0].kind != AK_REG && op[0].kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, &op[0], &op[1]);
            if (sz < 2 || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, &op[0], &op[1])) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = (uint8_t)bsop[k];
            if (k >= 2) { if (sz == 2) ae(e, 0x66); ae(e, 0xF3); }
            if (!ae_rm(e, mode64, sz == 8, sz == 2 && k < 2, opc, 2, op[1].reg, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
        /* bt bts btr btc: reg, r/m (0F A3..) or $imm8, r/m (0F BA /4../7) */
        static const char *const btn[4] = { "bt", "bts", "btr", "btc" };
        for (int k = 0; k < 4; k++) {
            if (!asm_mn_sfx(mn, ml, btn[k], &sfx)) continue;
            if (nop != 2 || (op[1].kind != AK_REG && op[1].kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, &op[0], &op[1]);
            if (sz < 2 || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, &op[0], &op[1])) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F;
            if (op[0].kind == AK_IMM) {
                opc[1] = 0xBA;
                if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, 4 + k, 0, &op[1])) goto bad_ops;
                ae(e, (int)(op[0].imm & 0xFF));
                return e->n - start;
            }
            if (op[0].kind != AK_REG) goto bad_ops;
            opc[1] = (uint8_t)(0xA3 + 8 * k);
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, op[0].reg, 0, &op[1])) goto bad_ops;
            return e->n - start;
        }
        /* cmpxchg xadd: reg, r/m */
        int is_cx = asm_mn_sfx(mn, ml, "cmpxchg", &sfx);
        if (is_cx || asm_mn_sfx(mn, ml, "xadd", &sfx)) {
            if (nop != 2 || op[0].kind != AK_REG || (op[1].kind != AK_REG && op[1].kind != AK_MEM)) goto bad_ops;
            int sz = asm_opsize(sfx, &op[0], &op[1]);
            if (!sz || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, &op[0], &op[1])) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = (uint8_t)((is_cx ? 0xB0 : 0xC0) + (sz == 1 ? 0 : 1));
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, op[0].reg, op[0].rex8, &op[1])) goto bad_ops;
            return e->n - start;
        }
        /* bswap reg32/64 */
        if (asm_mn_sfx(mn, ml, "bswap", &sfx)) {
            if (nop != 1 || op[0].kind != AK_REG || op[0].size < 4 || (sfx && sfx != op[0].size)) goto bad_ops;
            if (op[0].size == 8 && !mode64) goto bad_ops;
            if (op[0].size == 8 || (op[0].reg & 8)) ae(e, 0x40 | (op[0].size == 8 ? 8 : 0) | ((op[0].reg & 8) ? 1 : 0));
            ae(e, 0x0F);
            ae(e, 0xC8 + (op[0].reg & 7));
            return e->n - start;
        }
        /* movz / movs with sizes (movzbl movzwq movsbw movslq ...) or from the
         * source register (movzx movsx): r/m, reg */
        if (ml >= 5 && (p_eqn(mn, "movz", 4) || p_eqn(mn, "movs", 4)) && nop == 2 &&
            op[1].kind == AK_REG && (op[0].kind == AK_REG || op[0].kind == AK_MEM)) {
            int sx = mn[3] == 's', ssz = 0, dsz = 0;
            if (ml == 5 && mn[4] == 'x') {
                if (op[0].kind != AK_REG) goto bad_ops;
                ssz = op[0].size; dsz = op[1].size;
            } else if (ml == 6) {
                ssz = mn[4] == 'b' ? 1 : mn[4] == 'w' ? 2 : mn[4] == 'l' ? 4 : 0;
                dsz = mn[5] == 'w' ? 2 : mn[5] == 'l' ? 4 : mn[5] == 'q' ? 8 : 0;
            }
            if (ssz && dsz) {
                if (dsz <= ssz || op[1].size != dsz || (op[0].kind == AK_REG && op[0].size != ssz)) goto bad_ops;
                if ((dsz == 8 && !mode64) || (ssz == 4 && (!sx || dsz != 8))) goto bad_ops;
                if (asm_rex_clash(dsz == 8, &op[0], &op[1])) goto bad_ops;
                uint8_t opc[2];
                int no = 2;
                if (ssz == 4) { opc[0] = 0x63; no = 1; }
                else { opc[0] = 0x0F; opc[1] = (uint8_t)((sx ? 0xBE : 0xB6) + (ssz == 2)); }
                if (!ae_rm(e, mode64, dsz == 8, dsz == 2, opc, no, op[1].reg, 0, &op[0])) goto bad_ops;
                return e->n - start;
            }
        }
        /* cmovCC r/m, reg (16/32/64-bit; an l/q/w suffix may follow the condition) */
        if (ml > 4 && p_eqn(mn, "cmov", 4)) {
            int cc = asm_cc(mn + 4, ml - 4), csfx = 0;
            if (cc < 0 && ml > 5) {
                char lc = mn[ml - 1];
                csfx = lc == 'w' ? 2 : lc == 'l' ? 4 : lc == 'q' ? 8 : 0;
                if (csfx) cc = asm_cc(mn + 4, ml - 5);
            }
            if (cc >= 0) {
                if (nop != 2 || op[1].kind != AK_REG || (op[0].kind != AK_REG && op[0].kind != AK_MEM)) goto bad_ops;
                int sz = asm_opsize(csfx, &op[0], &op[1]);
                if (sz < 2 || (sz == 8 && !mode64) || asm_rex_clash(sz == 8, &op[0], &op[1])) goto bad_ops;
                uint8_t opc[2];
                opc[0] = 0x0F; opc[1] = (uint8_t)(0x40 + cc);
                if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, op[1].reg, 0, &op[0])) goto bad_ops;
                return e->n - start;
            }
        }
        /* setCC r/m8 */
        if (ml > 3 && p_eqn(mn, "set", 3)) {
            int cc = asm_cc(mn + 3, ml - 3);
            if (cc >= 0) {
                if (nop != 1 || (op[0].kind != AK_REG && op[0].kind != AK_MEM)) goto bad_ops;
                if (op[0].kind == AK_REG && op[0].size != 1) goto bad_ops;
                if (asm_rex_clash(0, &op[0], 0)) goto bad_ops;
                uint8_t opc[2];
                opc[0] = 0x0F; opc[1] = (uint8_t)(0x90 + cc);
                if (!ae_rm(e, mode64, 0, 0, opc, 2, 0, 0, &op[0])) goto bad_ops;
                return e->n - start;
            }
        }
        /* clflush m */
        if (sl_eq(mn, ml, "clflush")) {
            if (nop != 1 || op[0].kind != AK_MEM) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = 0xAE;
            if (!ae_rm(e, mode64, 0, 0, opc, 2, 7, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
        /* rdrand / rdseed r16/32/64 */
        if (asm_mn_sfx(mn, ml, "rdrand", &sfx) || asm_mn_sfx(mn, ml, "rdseed", &sfx)) {
            if (nop != 1 || op[0].kind != AK_REG || op[0].size == 1) goto bad_ops;
            int sz = asm_opsize(sfx, &op[0], 0);
            if (!sz || (sz == 8 && !mode64)) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = 0xC7;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 2, mn[2] == 'r' ? 6 : 7, 0, &op[0])) goto bad_ops;
            return e->n - start;
        }
    }

    /* mov (movabs / movabsq, a 64-bit immediate to a register) */
    int movabs = sl_eq(mn, ml, "movabs") || sl_eq(mn, ml, "movabsq");
    if (sl_eq(mn, ml, "mov") || sl_eq(mn, ml, "movb") || sl_eq(mn, ml, "movw") ||
        sl_eq(mn, ml, "movl") || sl_eq(mn, ml, "movq") || movabs) {
        int sfx = (ml == 4) ? (last == 'b' ? 1 : last == 'w' ? 2 : last == 'l' ? 4 : 8) : 0;
        if (movabs) sfx = 8;
        if (nop != 2) goto bad_ops;
        if (movabs && (op[0].kind != AK_IMM || op[1].kind != AK_REG || !mode64)) goto bad_ops;
        AOp *src = &op[0], *dst = &op[1];
        if (src->kind == AK_CREG || dst->kind == AK_CREG) {
            /* mov %crN, %reg (0F 20 /r) / mov %reg, %crN (0F 22 /r) */
            AOp *cr = (src->kind == AK_CREG) ? src : dst;
            AOp *g = (src->kind == AK_CREG) ? dst : src;
            int want = mode64 ? 8 : 4;
            if (g->kind != AK_REG || g->size != want || g->high8) goto bad_ops;
            if (sfx && sfx != want) goto bad_ops;
            if (cr->reg != 0 && cr->reg != 2 && cr->reg != 3 && cr->reg != 4 && cr->reg != 8) goto bad_ops;
            if (!mode64 && cr->reg >= 8) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = (src->kind == AK_CREG) ? 0x20 : 0x22;
            AOp rm = *g;
            if (!ae_rm(e, mode64, 0, 0, opc, 2, cr->reg, 0, &rm)) goto bad_ops;
            return e->n - start;
        }
        if (src->kind == AK_DREG || dst->kind == AK_DREG) {
            /* mov %dbN, %reg (0F 21 /r) / mov %reg, %dbN (0F 23 /r) */
            AOp *dr = (src->kind == AK_DREG) ? src : dst;
            AOp *g = (src->kind == AK_DREG) ? dst : src;
            int want = mode64 ? 8 : 4;
            if (g->kind != AK_REG || g->size != want || (sfx && sfx != want)) goto bad_ops;
            uint8_t opc[2];
            opc[0] = 0x0F; opc[1] = (src->kind == AK_DREG) ? 0x21 : 0x23;
            if (!ae_rm(e, mode64, 0, 0, opc, 2, dr->reg, 0, g)) goto bad_ops;
            return e->n - start;
        }
        if (src->kind == AK_SREG || dst->kind == AK_SREG) {
            /* mov %sreg, r/m (8C /r) / mov r/m, %sreg (8E /r); 16-bit, or a 32/64-bit register */
            AOp *sr = (src->kind == AK_SREG) ? src : dst;
            AOp *g = (src->kind == AK_SREG) ? dst : src;
            if (g->kind == AK_REG) { if (g->size == 1 || g->high8 || (sfx && sfx != g->size)) goto bad_ops; }
            else if (g->kind != AK_MEM || (sfx && sfx != 2)) goto bad_ops;
            if (dst->kind == AK_SREG && sr->reg == 1) goto bad_ops;           /* no mov to %cs */
            uint8_t opc[1];
            opc[0] = (src->kind == AK_SREG) ? 0x8C : 0x8E;
            AOp rm = *g;
            int p66 = g->kind == AK_REG && g->size == 2 && src->kind == AK_SREG;
            if (!ae_rm(e, mode64, 0, p66, opc, 1, sr->reg, 0, &rm)) goto bad_ops;
            return e->n - start;
        }
        if (src->kind == AK_IMM && dst->kind == AK_MEM) {
            /* C6 /0 ib, C7 /0 iw / id (a quad sign-extends imm32): needs a suffix */
            if (!sfx || (sfx == 8 && (!mode64 || !fits32(src->imm)))) goto bad_ops;
            uint8_t opc[1];
            opc[0] = sfx == 1 ? 0xC6 : 0xC7;
            if (!ae_rm(e, mode64, sfx == 8, sfx == 2, opc, 1, 0, 0, dst)) goto bad_ops;
            ae_imm(e, src->imm, sfx == 1 ? 1 : sfx == 2 ? 2 : 4);
            return e->n - start;
        }
        if (src->kind == AK_IMM && dst->kind == AK_REG) {
            int sz = dst->size;
            if (sfx && sfx != sz) goto bad_ops;
            if (sz == 8 && !mode64) goto bad_ops;
            if (!mode64 && (dst->reg & 8)) goto bad_ops;
            if (sz == 8 && fits32(src->imm) && !movabs) {
                uint8_t opc[1]; opc[0] = 0xC7;
                if (!ae_rm(e, mode64, 1, 0, opc, 1, 0, 0, dst)) goto bad_ops;
                ae_imm(e, src->imm, 4);
                return e->n - start;
            }
            int rex = (sz == 8 ? 8 : 0) | ((dst->reg & 8) ? 1 : 0);
            if (sz == 2) ae(e, 0x66);
            if (rex || dst->rex8) ae(e, 0x40 | rex);
            ae(e, (sz == 1 ? 0xB0 : 0xB8) + (dst->reg & 7));
            if (sz == 1) ae_imm(e, src->imm, 1);
            else if (sz == 2) ae_imm(e, src->imm, 2);
            else if (sz == 4) ae_imm(e, src->imm, 4);
            else {
                cc_asm_imm_at = e->n; cc_asm_imm_len = 8;
                ae32(e, (uint32_t)src->imm); ae32(e, (uint32_t)((unsigned long long)src->imm >> 32));
            }
            return e->n - start;
        }
        if (src->kind == AK_REG && (dst->kind == AK_REG || dst->kind == AK_MEM)) {
            /* 88/89 /r: reg = source */
            int sz = src->size;
            if (dst->kind == AK_REG && dst->size != sz) goto bad_ops;
            if (sfx && sfx != sz) goto bad_ops;
            if ((src->high8 || (dst->kind == AK_REG && dst->high8)) && (src->rex8 || (dst->kind == AK_REG && dst->rex8) || (src->reg & 8) || (dst->kind == AK_REG && (dst->reg & 8)))) goto bad_ops;
            uint8_t opc[1]; opc[0] = (sz == 1) ? 0x88 : 0x89;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, src->high8 ? src->reg : src->reg, src->rex8, dst)) goto bad_ops;
            return e->n - start;
        }
        if (src->kind == AK_MEM && dst->kind == AK_REG) {
            int sz = dst->size;
            if (sfx && sfx != sz) goto bad_ops;
            uint8_t opc[1]; opc[0] = (sz == 1) ? 0x8A : 0x8B;
            if (!ae_rm(e, mode64, sz == 8, sz == 2, opc, 1, dst->reg, dst->rex8, src)) goto bad_ops;
            return e->n - start;
        }
        goto bad_ops;
    }

    asm_err(file, line, "unsupported asm mnemonic '", mn, ml, "'");
    return -1;
bad_ops:
    e->n = start;
    asm_err(file, line, "invalid operands in asm instruction '", s, n, "'");
    return -1;
}

/* encode one instruction for the assembler (gas.c):
 * returns its length or -1 after an error; cc_asm_disp_at / cc_asm_imm_at
 * locate its displacement and immediate fields (-1 = none). */
int cc_asm_insn(const char *s, uint32_t n, int mode64, uint8_t *out, uint32_t cap, const char *file, int line)
{
    AE e;
    e.b = out; e.n = 0; e.cap = (int)cap; e.bad = 0;
    cc_asm_disp_at = -1; cc_asm_imm_at = -1; cc_asm_imm_len = 0; cc_asm_disp_rip = 0;
    int k = asm_insn(s, n, mode64, &e, file, line);
    if (k < 0) return -1;
    if (e.bad) { cc_error(file, line, "asm instruction too long", 0, 0); return -1; }
    return e.n;
}

/* a ".byte n, n, ..." line of an asm statement: its bytes (the assembler, gas.c,
 * has its own directives).  1 = done, 0 = not .byte, -1 after an error. */
static int asm_dot_byte(const char *s, uint32_t n, AE *e, const char *file, int line)
{
    if (n < 6 || !p_eqn(s, ".byte", 5) || (s[5] != ' ' && s[5] != '\t')) return 0;
    uint32_t i = 5;
    for (;;) {
        long long v;
        i = asm_skipws(s, n, i);
        if (!asm_parse_int(s, n, &i, &v) || v < -128 || v > 255) break;
        ae(e, (int)(v & 0xFF));
        i = asm_skipws(s, n, i);
        if (i == n) return 1;
        if (s[i] != ',') break;
        i++;
    }
    asm_err(file, line, "bad .byte in asm statement '", s, n, "'");
    return -1;
}

/* substitute the operands into a template (unless it is basic asm), split
 * it into instructions and encode them.  kind[k]: 1 = register reg[k] (size[k] bytes), 2 = immediate
 * imm[k], 3 = memory at the address in register reg[k].  Returns the byte
 * count written to out, or -1 after reporting an error. */
int cc_asm_template(const char *tpl, uint32_t tl, int basic, int nops, const int *kind, const int *reg,
                    const int *size, const long long *imm, int mode64,
                    uint8_t *out, uint32_t cap, const char *file, int line)
{
    char txt[1024];
    uint32_t n = 0;
    for (uint32_t i = 0; i < tl; i++) {
        char c = tpl[i];
        /* basic asm (no ':' sections) has no operands: '%' is literal */
        if (c != '%' || basic) { if (n + 1 < sizeof txt) txt[n++] = c; continue; }
        if (i + 1 < tl && tpl[i + 1] == '%') { if (n + 1 < sizeof txt) txt[n++] = '%'; i++; continue; }
        int mod = 0;
        if (i + 2 < tl && asm_isdig(tpl[i + 2]) &&
            (tpl[i+1] == 'b' || tpl[i+1] == 'w' || tpl[i+1] == 'k' || tpl[i+1] == 'q' ||
             tpl[i+1] == 'h' || tpl[i+1] == 'c')) { mod = tpl[i + 1]; i++; }
        if (i + 1 >= tl || !asm_isdig(tpl[i + 1])) {
            cc_error(file, line, "bad %-operand in asm template", 0, 0);
            return -1;
        }
        int k = tpl[i + 1] - '0';
        i++;
        if (k >= nops) { cc_error(file, line, "asm operand number out of range", 0, 0); return -1; }
        char tmp[32];
        uint32_t tn = 0;
        if (kind[k] == 1) {
            int sz = size[k];
            if (mod == 'b') sz = 1; else if (mod == 'w') sz = 2; else if (mod == 'k') sz = 4; else if (mod == 'q') sz = 8;
            const char *rn = cc_asm_regname(reg[k], sz);
            if (mod == 'h') {
                if (reg[k] > 3) { cc_error(file, line, "no high-byte register for an asm operand", 0, 0); return -1; }
                rn = asm_r8h[reg[k]];
            }
            if (sz == 8 && !mode64) { cc_error(file, line, "64-bit asm operand on i386", 0, 0); return -1; }
            if (!mode64 && sz == 1 && reg[k] >= 4) {
                cc_error(file, line, "asm operand has no 8-bit register on i386", 0, 0);
                return -1;
            }
            tmp[tn++] = '%';
            while (*rn) tmp[tn++] = *rn++;
        } else if (kind[k] == 2) {
            long long v = imm[k];
            if (mod != 'c') tmp[tn++] = '$';
            unsigned long long u = (unsigned long long)v;
            if (v < 0) { tmp[tn++] = '-'; u = 0 - u; }
            /* hex, so no 64-bit division (no libgcc in the freestanding image) */
            tmp[tn++] = '0'; tmp[tn++] = 'x';
            int sh = 60;
            while (sh > 0 && !((u >> sh) & 15)) sh -= 4;
            for (; sh >= 0; sh -= 4) tmp[tn++] = "0123456789abcdef"[(int)((u >> sh) & 15)];
        } else {
            const char *rn = cc_asm_regname(reg[k], mode64 ? 8 : 4);
            tmp[tn++] = '('; tmp[tn++] = '%';
            while (*rn) tmp[tn++] = *rn++;
            tmp[tn++] = ')';
        }
        for (uint32_t t = 0; t < tn; t++) if (n + 1 < sizeof txt) txt[n++] = tmp[t];
    }
    if (n + 1 >= sizeof txt) { cc_error(file, line, "asm template too long", 0, 0); return -1; }
    AE e;
    e.b = out; e.n = 0; e.cap = (int)cap; e.bad = 0;
    uint32_t st = 0;
    for (uint32_t i = 0; i <= n; i++) {
        if (i < n && txt[i] != '\n' && txt[i] != ';') continue;
        uint32_t a = st, b = i;
        st = i + 1;
        while (a < b && (txt[a] == ' ' || txt[a] == '\t' || txt[a] == '\r')) a++;
        while (b > a && (txt[b-1] == ' ' || txt[b-1] == '\t' || txt[b-1] == '\r')) b--;
        if (a == b) continue;
        int d = asm_dot_byte(txt + a, b - a, &e, file, line);
        if (d < 0) return -1;
        if (!d && asm_insn(txt + a, b - a, mode64, &e, file, line) < 0) return -1;
    }
    if (e.bad) { cc_error(file, line, "asm statement too long", 0, 0); return -1; }
    return e.n;
}
