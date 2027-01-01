/* kgdb_insn.c -- the kernel debugger's x86-64 instruction lengths (kgdb.ko).
 *
 * Only as much decoding as the debugger needs: how long an instruction is, and what kind it is for three
 * questions -- does it take a spinlock (an exchange with memory, the way kspin_lock does), where does a direct
 * call go (a call of a function with "lock" in its name), and is it pushfq (a single step over it leaves the trap
 * flag in the pushed copy).  Long mode only, the code the kernel's compilers emit (gcc and DeviOS's cc, with
 * -mgeneral-regs-only); an opcode it does not know is -1, and the caller then assumes the worst.
 *
 * Plain C with no includes. */

#define KGI_LOCK   1                    /* xchg with a memory operand (kspin_lock, kspin_trylock) */
#define KGI_CALL   2                    /* call rel32: target is set */
#define KGI_PUSHF  4                    /* pushfq */
#define KGI_POPF   8                    /* popfq */
#define KGI_IRET   16                   /* iretq */
#define KGI_INT3   32                   /* int3 */

struct kg_insn {
    int len;
    int kind;                           /* KGI_* */
    uint64_t target;                    /* KGI_CALL: where it goes */
};

/* the one-byte opcodes: bit 0 ModRM, bits 1-3 the immediate (0 none, 1 imm8, 2 imm16, 3 imm16/32 (66), 4
 * imm16/32/64 (B8-BF), 5 imm16+imm8 (enter), 6 moffs, 7 rel32), bit 4 invalid in long mode, bit 5 a prefix */
#define M_  0x01
#define I8_ (1 << 1)
#define I16_ (2 << 1)
#define IZ_ (3 << 1)
#define IV_ (4 << 1)
#define IEN_ (5 << 1)
#define IMO_ (6 << 1)
#define R32_ (7 << 1)
#define BAD_ 0x10
#define PFX_ 0x20

static unsigned char kgi_op1(int op)
{
    if (op < 0x40) {
        int lo = op & 7;
        if ((op & 0x07) == 6 || (op & 0x07) == 7) {               /* push/pop seg, daa/das/aaa/aas, seg prefixes */
            if (op == 0x26 || op == 0x2E || op == 0x36 || op == 0x3E) return PFX_;
            if (op == 0x0F) return 0;                             /* (never asked: the two-byte map) */
            return BAD_;
        }
        if (lo < 4) return M_;
        return lo == 4 ? I8_ : IZ_;
    }
    if (op < 0x50) return PFX_;                                   /* REX */
    if (op < 0x60) return 0;                                      /* push/pop reg */
    switch (op) {
    case 0x60: case 0x61: case 0x62: case 0x82: case 0x9A: case 0xC4: case 0xC5: case 0xCE:
    case 0xD4: case 0xD5: case 0xD6: case 0xEA:
        return BAD_;                                              /* (C4/C5/62: VEX/EVEX, handled before) */
    case 0x63: return M_;
    case 0x64: case 0x65: case 0x66: case 0x67: return PFX_;
    case 0x68: return IZ_;
    case 0x69: return M_ | IZ_;
    case 0x6A: return I8_;
    case 0x6B: return M_ | I8_;
    case 0x80: case 0x83: return M_ | I8_;
    case 0x81: return M_ | IZ_;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: return IMO_;
    case 0xA8: return I8_;
    case 0xA9: return IZ_;
    case 0xC0: case 0xC1: case 0xC6: return M_ | I8_;
    case 0xC7: return M_ | IZ_;
    case 0xC2: case 0xCA: return I16_;
    case 0xC8: return IEN_;
    case 0xCD: return I8_;
    case 0xE8: case 0xE9: return R32_;
    case 0xEB: return I8_;
    case 0xF0: case 0xF2: case 0xF3: return PFX_;
    case 0xF6: case 0xF7: case 0xFE: case 0xFF: return M_;
    }
    if (op >= 0x70 && op <= 0x7F) return I8_;                     /* jcc rel8 */
    if (op >= 0x84 && op <= 0x8F) return M_;
    if (op >= 0xB0 && op <= 0xB7) return I8_;
    if (op >= 0xB8 && op <= 0xBF) return IV_;
    if (op >= 0xD0 && op <= 0xD3) return M_;
    if (op >= 0xD8 && op <= 0xDF) return M_;                      /* x87 */
    if (op >= 0xE0 && op <= 0xE7) return I8_;                     /* loop, jrcxz, in, out */
    return 0;                                                     /* 90-9F, A4-AF, C3, C9, CB, CC, CF, EC-EF, F1, F4, F5, F8-FD */
}

/* the 0F map: the same bits */
static unsigned char kgi_op2(int op)
{
    switch (op) {
    case 0x04: case 0x0A: case 0x0C: case 0x24: case 0x25: case 0x26: case 0x27: case 0x36: case 0x39:
    case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x7A: case 0x7B: case 0xA6: case 0xA7:
        return BAD_;
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0B: case 0x0E: case 0x30: case 0x31:
    case 0x32: case 0x33: case 0x34: case 0x35: case 0x37: case 0x77: case 0xA0: case 0xA1: case 0xA2:
    case 0xA8: case 0xA9: case 0xAA:
        return 0;
    case 0x0F: return M_ | I8_;                                   /* 3DNow!: its opcode is the last byte */
    case 0x70: case 0x71: case 0x72: case 0x73: case 0xA4: case 0xAC: case 0xBA: case 0xC2: case 0xC4:
    case 0xC5: case 0xC6:
        return M_ | I8_;
    }
    if (op >= 0x80 && op <= 0x8F) return R32_;                    /* jcc rel32 */
    if (op >= 0xC8 && op <= 0xCF) return 0;                       /* bswap */
    return M_;
}

/* one instruction at p (at most max bytes readable there; ip: its address, for call targets): the length, or -1 */
static int kg_insn_decode(const uint8_t *p, int max, uint64_t ip, struct kg_insn *in)
{
    int i = 0, opsz16 = 0, adsz32 = 0, rexw = 0, lock = 0;
    in->len = -1;
    in->kind = 0;
    in->target = 0;
    if (max > 15) max = 15;
    /* legacy prefixes, then at most one REX right before the opcode */
    for (;;) {
        if (i >= max) return -1;
        int b = p[i];
        if (b == 0x66) opsz16 = 1;
        else if (b == 0x67) adsz32 = 1;
        else if (b == 0xF0) lock = 1;
        else if (b == 0xF2 || b == 0xF3 || b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65) { }
        else break;
        i++;
    }
    if (i < max && (p[i] & 0xF0) == 0x40) {
        rexw = (p[i] & 8) != 0;
        i++;
    }
    if (i >= max) return -1;
    int op = p[i++], map = 1;
    unsigned char f;
    if (op == 0xC4 || op == 0xC5) {                               /* VEX (BMI and the like; no SIMD in the kernel) */
        if (op == 0xC5) {
            if (i >= max) return -1;
            i += 1;
            map = 2;
        } else {
            if (i + 1 >= max) return -1;
            int mm = p[i] & 0x1F;
            if (p[i + 1] & 0x80) rexw = 1;
            i += 2;
            map = mm == 1 ? 2 : mm == 2 ? 3 : mm == 3 ? 4 : 0;
            if (!map) return -1;
        }
        if (i >= max) return -1;
        op = p[i++];
        f = map == 2 ? kgi_op2(op) : map == 3 ? M_ : M_ | I8_;
        if (f & (BAD_ | PFX_)) return -1;
        if (map == 2 && (f & 0x0E) == R32_) return -1;
        f |= M_;
    } else if (op == 0x0F) {
        if (i >= max) return -1;
        op = p[i++];
        if (op == 0x38) {
            if (i >= max) return -1;
            i++;
            f = M_;
            map = 3;
        } else if (op == 0x3A) {
            if (i >= max) return -1;
            i++;
            f = M_ | I8_;
            map = 4;
        } else {
            f = kgi_op2(op);
            map = 2;
        }
    } else {
        f = kgi_op1(op);
    }
    if (f & (BAD_ | PFX_)) return -1;
    int mod = 3, reg = 0;
    if (f & M_) {
        if (i >= max) return -1;
        int m = p[i++];
        mod = m >> 6;
        reg = (m >> 3) & 7;
        int rm = m & 7;
        if (mod != 3) {
            if (rm == 4) {                                        /* SIB */
                if (i >= max) return -1;
                int sib = p[i++];
                if ((sib & 7) == 5 && mod == 0) i += 4;
            } else if (rm == 5 && mod == 0) {
                i += 4;                                           /* rip-relative (or disp32 with 67) */
            }
            if (mod == 1) i += 1;
            else if (mod == 2) i += 4;
        }
    }
    int imm = 0;
    switch (f & 0x0E) {
    case I8_: imm = 1; break;
    case I16_: imm = 2; break;
    case IZ_: imm = opsz16 ? 2 : 4; break;
    case IV_: imm = rexw ? 8 : opsz16 ? 2 : 4; break;
    case IEN_: imm = 3; break;
    case IMO_: imm = adsz32 ? 4 : 8; break;
    case R32_: imm = 4; break;
    }
    if (map == 1 && (op == 0xF6 || op == 0xF7) && reg <= 1)      /* test r/m, imm */
        imm = op == 0xF6 ? 1 : opsz16 ? 2 : 4;
    int at_imm = i;
    i += imm;
    if (i > max) return -1;
    in->len = i;
    if (map == 1) {
        if ((op == 0x86 || op == 0x87) && mod != 3) in->kind |= KGI_LOCK;
        else if (op == 0xE8) {
            int32_t rel = (int32_t)((uint32_t)p[at_imm] | (uint32_t)p[at_imm + 1] << 8 | (uint32_t)p[at_imm + 2] << 16 |
                                    (uint32_t)p[at_imm + 3] << 24);
            in->kind |= KGI_CALL;
            in->target = ip + (uint64_t)i + (uint64_t)(int64_t)rel;
        } else if (op == 0x9C) in->kind |= KGI_PUSHF;
        else if (op == 0x9D) in->kind |= KGI_POPF;
        else if (op == 0xCF) in->kind |= KGI_IRET;
        else if (op == 0xCC) in->kind |= KGI_INT3;
    }
    (void)lock;
    return i;
}
