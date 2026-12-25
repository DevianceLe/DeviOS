/* unwind.c -- the stack unwinder: finds a function's entry in .eh_frame, works out where it
 * keeps its caller's registers, and calls the functions' personalities (the Itanium C++ ABI's
 * level 1 for x86-64).
 *
 * Every frame that an exception passes needs an .eh_frame entry; where there is none, the
 * walk ends there (and a thrown exception ends the program).  Entries are looked up in the
 * .eh_frame_hdr of the program or library that the address belongs to (dl_iterate_phdr); a
 * program without one may give the start and the end of its .eh_frame as __eh_frame_start and
 * __eh_frame_end.  Plain C, no allocation except for that second way. */
#include <unwind.h>
#include <stddef.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef int s32;
typedef long s64;

#define R_RSP 7
#define R_RIP 16
#define NREG 17

void abort(void);
void *malloc(size_t);

/* how one register of the caller is found */
enum { RULE_SAME, RULE_OFFSET, RULE_VAL_OFFSET, RULE_REGISTER, RULE_EXPRESSION, RULE_VAL_EXPRESSION, RULE_UNDEFINED };
struct rule { u8 how; s64 v; };         /* an offset, a register's number, or an expression's address */
struct rows {
    struct rule r[NREG];
    int cfa_reg;                        /* -1: by the expression cfa_off */
    s64 cfa_off;
};

struct _Unwind_Context {
    u64 r[NREG];                        /* the registers in this function */
    u64 cfa;                            /* the stack pointer before the call that made this frame */
    u64 start;                          /* where the function begins */
    u64 lsda;
    _Unwind_Personality_Fn person;
    u64 args_size;                      /* bytes of arguments on the stack at this place */
    int exact;                          /* the frame was interrupted, not calling: ip is the instruction itself */
    struct rows rows;
};

struct frame_entry {                    /* an entry of .eh_frame (FDE) with what its CIE says */
    const u8 *insns, *insns_end;        /* the function's own instructions */
    const u8 *cie_insns, *cie_end;
    u64 start, end, lsda;
    u64 person;
    u64 code_align;
    s64 data_align;
    int ra_reg, signal;
};

/* ------------------------------------------------------------------ reading */
static u16 rd2(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd4(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 rd8(const u8 *p) { return (u64)rd4(p) | (u64)rd4(p + 4) << 32; }
static u64 uleb(const u8 **pp)
{
    const u8 *p = *pp;
    u64 v = 0;
    int sh = 0;
    for (;;) {
        u8 b = *p++;
        if (sh < 64) v |= (u64)(b & 0x7f) << sh;
        sh += 7;
        if (!(b & 0x80)) break;
    }
    *pp = p;
    return v;
}
static s64 sleb(const u8 **pp)
{
    const u8 *p = *pp;
    u64 v = 0;
    int sh = 0;
    u8 b;
    do {
        b = *p++;
        if (sh < 64) v |= (u64)(b & 0x7f) << sh;
        sh += 7;
    } while (b & 0x80);
    if (sh < 64 && (b & 0x40)) v |= ~(u64)0 << sh;
    *pp = p;
    return (s64)v;
}
/* a pointer in one of DWARF's forms (DW_EH_PE_*); base: what a data-relative one is relative to */
static u64 rd_enc(const u8 **pp, u8 enc, u64 base)
{
    const u8 *p = *pp;
    u64 v, at = (u64)p;
    if (enc == 0xff) return 0;
    if (enc == 0x50) {                  /* aligned */
        p = (const u8 *)((at + 7) & ~7ul);
        *pp = p + 8;
        return rd8(p);
    }
    switch (enc & 0x0f) {
    case 0x00: case 0x04: case 0x0c: v = rd8(p); p += 8; break;
    case 0x01: v = uleb(&p); break;
    case 0x02: v = rd2(p); p += 2; break;
    case 0x03: v = rd4(p); p += 4; break;
    case 0x09: v = (u64)sleb(&p); break;
    case 0x0a: v = (u64)(s64)(short)rd2(p); p += 2; break;
    case 0x0b: v = (u64)(s64)(s32)rd4(p); p += 4; break;
    default: abort();
    }
    *pp = p;
    if (!v) return 0;
    switch (enc & 0x70) {
    case 0x00: break;
    case 0x10: v += at; break;
    case 0x30: v += base; break;
    default: abort();
    }
    if (enc & 0x80) v = *(const u64 *)v;
    return v;
}

/* ------------------------------------------------------------------ .eh_frame */
/* reads the entry at p (its length field); 0 if it is not a function's */
static int read_fde(const u8 *p, struct frame_entry *f)
{
    u64 len = rd4(p), clen;
    const u8 *body = p + 4, *end, *c, *cend, *aug;
    u8 ptr_enc = 0, lsda_enc = 0xff, ver;
    u64 range;
    int has_z = 0;
    if (len == 0xffffffff) { len = rd8(p + 4); body = p + 12; }
    if (!len) return 0;
    end = body + len;
    if (rd4(body) == 0) return 0;       /* a CIE */
    c = body - rd4(body);
    clen = rd4(c);
    if (clen == 0xffffffff) { clen = rd8(c + 4); c += 12; } else c += 4;
    cend = c + clen;
    if (rd4(c) != 0) return 0;
    c += 4;
    ver = *c++;
    if (ver != 1 && ver != 3 && ver != 4) return 0;
    aug = c;
    while (*c) c++;
    c++;
    if (ver == 4) c += 2;               /* address and segment size */
    f->code_align = uleb(&c);
    f->data_align = sleb(&c);
    if (ver == 1) f->ra_reg = *c++; else f->ra_reg = (int)uleb(&c);
    f->person = 0;
    f->signal = 0;
    f->lsda = 0;
    f->cie_insns = c;
    if (*aug == 'z') {
        u64 n = uleb(&c);
        f->cie_insns = c + n;
        has_z = 1;
        for (aug++; *aug; aug++) {
            if (*aug == 'R') ptr_enc = *c++;
            else if (*aug == 'L') lsda_enc = *c++;
            else if (*aug == 'P') { u8 e = *c++; f->person = rd_enc(&c, e, 0); }
            else if (*aug == 'S') f->signal = 1;
            else break;
        }
    } else if (*aug) return 0;
    f->cie_end = cend;
    p = body + 4;
    f->start = rd_enc(&p, ptr_enc, 0);
    range = rd_enc(&p, ptr_enc & 0x0f, 0);
    f->end = f->start + range;
    if (has_z) {
        u64 n = uleb(&p);
        const u8 *q = p;
        if (n && lsda_enc != 0xff) f->lsda = rd_enc(&q, lsda_enc, 0);
        p += n;
    }
    f->insns = p;
    f->insns_end = end;
    return 1;
}

/* the way through .eh_frame_hdr: a sorted table */
static int find_in_hdr(const u8 *hdr, u64 pc, struct frame_entry *f)
{
    const u8 *p = hdr + 4;
    u64 n, lo, hi;
    if (hdr[0] != 1) return 0;
    rd_enc(&p, hdr[1], (u64)hdr);
    if (hdr[2] == 0xff || hdr[3] != 0x3b) return 0;     /* 0x3b: 4 bytes, signed, from the table's start */
    n = rd_enc(&p, hdr[2], (u64)hdr);
    if (!n) return 0;
    if (pc < (u64)hdr + (s64)(s32)rd4(p)) return 0;
    lo = 0;
    hi = n;                             /* the last entry that starts at or before pc */
    while (hi - lo > 1) {
        u64 mid = (lo + hi) / 2;
        if ((u64)hdr + (s64)(s32)rd4(p + mid * 8) <= pc) lo = mid; else hi = mid;
    }
    if (!read_fde(hdr + (s64)(s32)rd4(p + lo * 8 + 4), f)) return 0;
    return pc >= f->start && pc < f->end;
}

/* the way without a table: from the first entry to the last, in an index made at the first use.
 * An entry that starts at 0 belongs to a function the linker has thrown away (a second copy). */
extern const u8 __eh_frame_start[] __attribute__((weak));
extern const u8 __eh_frame_end[] __attribute__((weak));
struct idx { u64 start; const u8 *fde; };
static struct idx *the_index;
static u64 the_count;
static int index_state;                 /* 0 none, 1 being made, 2 there, 3 no memory for it */

static void sift(struct idx *a, u64 k, u64 n)
{
    struct idx t = a[k];
    for (;;) {
        u64 c = 2 * k + 1;
        if (c >= n) break;
        if (c + 1 < n && a[c].start < a[c + 1].start) c++;
        if (a[c].start <= t.start) break;
        a[k] = a[c];
        k = c;
    }
    a[k] = t;
}
static const u8 *next_entry(const u8 *p)
{
    u64 len = rd4(p);
    if (!len) return p + 4;             /* a gap between two files' tables, or the end of one */
    if (len == 0xffffffff) return p + 12 + rd8(p + 4);
    return p + 4 + len;
}
static void make_index(void)
{
    const u8 *p;
    struct frame_entry f;
    struct idx *a;
    u64 n = 0, k;
    int none = 0;
    if (!__atomic_compare_exchange_n(&index_state, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;     /* (someone else is at it: walk all entries) */
    for (p = __eh_frame_start; p && p < __eh_frame_end; p = next_entry(p)) if (rd4(p) && read_fde(p, &f) && f.start) n++;
    a = (struct idx *)malloc((n + 1) * sizeof(struct idx));
    if (!a) { __atomic_store_n(&index_state, 3, __ATOMIC_RELEASE); return; }
    n = 0;
    for (p = __eh_frame_start; p && p < __eh_frame_end; p = next_entry(p)) if (rd4(p) && read_fde(p, &f) && f.start) { a[n].start = f.start; a[n].fde = p; n++; }
    for (k = n / 2; k > 0; k--) sift(a, k - 1, n);
    for (k = n; k > 1; k--) { struct idx t = a[0]; a[0] = a[k - 1]; a[k - 1] = t; sift(a, 0, k - 1); }
    the_index = a;
    the_count = n;
    __atomic_store_n(&index_state, 2, __ATOMIC_RELEASE);
}
static int find_in_frame(u64 pc, struct frame_entry *f)
{
    const u8 *p;
    if (!__eh_frame_start || !__eh_frame_end) return 0;
    if (__atomic_load_n(&index_state, __ATOMIC_ACQUIRE) == 0) make_index();
    if (__atomic_load_n(&index_state, __ATOMIC_ACQUIRE) == 2) {
        u64 lo = 0, hi = the_count;
        if (!hi || pc < the_index[0].start) return 0;
        while (hi - lo > 1) {
            u64 mid = (lo + hi) / 2;
            if (the_index[mid].start <= pc) lo = mid; else hi = mid;
        }
        return read_fde(the_index[lo].fde, f) && pc >= f->start && pc < f->end;
    }
    for (p = __eh_frame_start; p && p < __eh_frame_end; p = next_entry(p)) if (rd4(p) && read_fde(p, f) && pc >= f->start && pc < f->end) return 1;
    return 0;
}

/* the C library's list of the program and its libraries.  (Not weak: a weak name would not bring it in from
 * libc.a.)  For a C library without it: -DCXXRT_NO_PHDR, then only the second way is there. */
#ifndef CXXRT_NO_PHDR
struct phdr { u32 type, flags; u64 off, vaddr, paddr, filesz, memsz, align; };
struct dl_info { u64 addr; const char *name; const struct phdr *phdr; u16 phnum; u64 adds, subs; size_t tls_modid; void *tls_data; };
int dl_iterate_phdr(int (*)(struct dl_info *, size_t, void *), void *);
struct search { u64 pc; struct frame_entry *f; int found; };
static int look_in(struct dl_info *d, size_t size, void *arg)
{
    struct search *s = (struct search *)arg;
    const struct phdr *hdr = 0;
    int k, mine = 0;
    (void)size;
    for (k = 0; k < d->phnum; k++) {
        const struct phdr *p = &d->phdr[k];
        if (p->type == 1 && s->pc >= d->addr + p->vaddr && s->pc < d->addr + p->vaddr + p->memsz) mine = 1;
        else if (p->type == 0x6474e550) hdr = p;            /* PT_GNU_EH_FRAME */
    }
    if (!mine) return 0;
    if (hdr) s->found = find_in_hdr((const u8 *)(d->addr + hdr->vaddr), s->pc, s->f);
    return 1;
}
#endif
static int find_entry(u64 pc, struct frame_entry *f)
{
#ifndef CXXRT_NO_PHDR
    struct search s;
    s.pc = pc;
    s.f = f;
    s.found = 0;
    dl_iterate_phdr(look_in, &s);
    if (s.found) return 1;
#endif
    return find_in_frame(pc, f);
}

/* ------------------------------------------------------------------ DWARF expressions (some hand-written functions need them) */
static u64 evaluate(const u8 *p, const struct _Unwind_Context *c, u64 first, int has_first)
{
    u64 st[64], n = uleb(&p), a, b;
    const u8 *end = p + n;
    int sp = 0;
    if (has_first) st[sp++] = first;
    while (p < end) {
        u8 op = *p++;
        if (sp > 60) abort();
        if (op >= 0x30 && op <= 0x4f) { st[sp++] = op - 0x30; continue; }                       /* lit0.. */
        if (op >= 0x50 && op <= 0x6f) { if (op - 0x50 >= NREG) abort(); st[sp++] = c->r[op - 0x50]; continue; }    /* reg0.. */
        if (op >= 0x70 && op <= 0x8f) { s64 o = sleb(&p); if (op - 0x70 >= NREG) abort(); st[sp++] = c->r[op - 0x70] + o; continue; }
        switch (op) {
        case 0x03: st[sp++] = rd8(p); p += 8; break;
        case 0x08: st[sp++] = *p++; break;
        case 0x09: st[sp++] = (u64)(s64)(signed char)*p++; break;
        case 0x0a: st[sp++] = rd2(p); p += 2; break;
        case 0x0b: st[sp++] = (u64)(s64)(short)rd2(p); p += 2; break;
        case 0x0c: st[sp++] = rd4(p); p += 4; break;
        case 0x0d: st[sp++] = (u64)(s64)(s32)rd4(p); p += 4; break;
        case 0x0e: case 0x0f: st[sp++] = rd8(p); p += 8; break;
        case 0x10: st[sp++] = uleb(&p); break;
        case 0x11: st[sp++] = (u64)sleb(&p); break;
        case 0x06: if (sp < 1) abort(); st[sp - 1] = *(const u64 *)st[sp - 1]; break;           /* deref */
        case 0x94:                                                                              /* deref_size */
            if (sp < 1) abort();
            { const u8 *q = (const u8 *)st[sp - 1]; u8 sz = *p++; st[sp - 1] = sz == 1 ? *q : sz == 2 ? rd2(q) : sz == 4 ? rd4(q) : rd8(q); }
            break;
        case 0x12: if (sp < 1) abort(); st[sp] = st[sp - 1]; sp++; break;                       /* dup */
        case 0x13: if (sp < 1) abort(); sp--; break;                                            /* drop */
        case 0x14: if (sp < 2) abort(); st[sp] = st[sp - 2]; sp++; break;                       /* over */
        case 0x15: { u8 k = *p++; if (k >= sp) abort(); st[sp] = st[sp - 1 - k]; sp++; break; } /* pick */
        case 0x16: if (sp < 2) abort(); a = st[sp - 1]; st[sp - 1] = st[sp - 2]; st[sp - 2] = a; break;     /* swap */
        case 0x19: if (sp < 1) abort(); if ((s64)st[sp - 1] < 0) st[sp - 1] = -st[sp - 1]; break;
        case 0x1f: if (sp < 1) abort(); st[sp - 1] = -st[sp - 1]; break;
        case 0x20: if (sp < 1) abort(); st[sp - 1] = ~st[sp - 1]; break;
        case 0x23: if (sp < 1) abort(); st[sp - 1] += uleb(&p); break;
        case 0x2f: { s64 o = (short)rd2(p); p += 2 + o; break; }                                /* skip */
        case 0x28: { s64 o = (short)rd2(p); if (sp < 1) abort(); p += 2; if (st[--sp]) p += o; break; }     /* bra */
        case 0x96: break;                                                                       /* nop */
        case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x21: case 0x22: case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x29: case 0x2a: case 0x2b: case 0x2c: case 0x2d: case 0x2e:
            if (sp < 2) abort();
            b = st[--sp];
            a = st[sp - 1];
            switch (op) {
            case 0x1a: a &= b; break;
            case 0x1b: if (!b) abort(); a = (u64)((s64)a / (s64)b); break;
            case 0x1c: a -= b; break;
            case 0x1d: if (!b) abort(); a %= b; break;
            case 0x1e: a *= b; break;
            case 0x21: a |= b; break;
            case 0x22: a += b; break;
            case 0x24: a = b < 64 ? a << b : 0; break;
            case 0x25: a = b < 64 ? a >> b : 0; break;
            case 0x26: a = (u64)((s64)a >> (b < 64 ? b : 63)); break;
            case 0x27: a ^= b; break;
            case 0x29: a = a == b; break;
            case 0x2a: a = (s64)a >= (s64)b; break;
            case 0x2b: a = (s64)a > (s64)b; break;
            case 0x2c: a = (s64)a <= (s64)b; break;
            case 0x2d: a = (s64)a < (s64)b; break;
            case 0x2e: a = a != b; break;
            }
            st[sp - 1] = a;
            break;
        default: abort();
        }
    }
    if (sp < 1) abort();
    return st[sp - 1];
}

/* ------------------------------------------------------------------ the frame instructions, up to a place in the function */
struct saved { struct rows rows; struct saved *next; };
static void run(const u8 *p, const u8 *end, u64 loc, u64 upto, const struct frame_entry *f, struct _Unwind_Context *c, const struct rows *first)
{
    struct saved keep[8];               /* remember_state; deeper than 8 does not happen in made code */
    int nkeep = 0;
    struct rows *w = &c->rows;
    while (p < end && loc <= upto) {
        u8 op = *p++, low = op & 0x3f;
        u64 r, off;
        switch (op & 0xc0) {
        case 0x40: loc += low * f->code_align; continue;
        case 0x80: off = uleb(&p); if (low < NREG) { w->r[low].how = RULE_OFFSET; w->r[low].v = (s64)off * f->data_align; } continue;
        case 0xc0: if (low < NREG) { if (first) w->r[low] = first->r[low]; else w->r[low].how = RULE_SAME; } continue;
        }
        switch (op) {
        case 0x00: break;
        case 0x01: { u64 v = rd8(p); p += 8; loc = v; break; }
        case 0x02: loc += *p++ * f->code_align; break;
        case 0x03: loc += rd2(p) * f->code_align; p += 2; break;
        case 0x04: loc += rd4(p) * f->code_align; p += 4; break;
        case 0x05: r = uleb(&p); off = uleb(&p); if (r < NREG) { w->r[r].how = RULE_OFFSET; w->r[r].v = (s64)off * f->data_align; } break;
        case 0x06: r = uleb(&p); if (r < NREG) { if (first) w->r[r] = first->r[r]; else w->r[r].how = RULE_SAME; } break;
        case 0x07: r = uleb(&p); if (r < NREG) w->r[r].how = RULE_UNDEFINED; break;
        case 0x08: r = uleb(&p); if (r < NREG) w->r[r].how = RULE_SAME; break;
        case 0x09: r = uleb(&p); off = uleb(&p); if (r < NREG) { if (off >= NREG) abort(); w->r[r].how = RULE_REGISTER; w->r[r].v = (s64)off; } break;
        case 0x0a: if (nkeep == 8) abort(); keep[nkeep++].rows = *w; break;
        case 0x0b: if (!nkeep) abort(); *w = keep[--nkeep].rows; break;
        case 0x0c: r = uleb(&p); w->cfa_off = (s64)uleb(&p); if (r >= NREG) abort(); w->cfa_reg = (int)r; break;
        case 0x0d: r = uleb(&p); if (r >= NREG) abort(); w->cfa_reg = (int)r; break;
        case 0x0e: w->cfa_off = (s64)uleb(&p); break;
        case 0x0f: w->cfa_reg = -1; w->cfa_off = (s64)p; off = uleb(&p); p += off; break;
        case 0x10: case 0x16: r = uleb(&p); if (r < NREG) { w->r[r].how = op == 0x10 ? RULE_EXPRESSION : RULE_VAL_EXPRESSION; w->r[r].v = (s64)p; } off = uleb(&p); p += off; break;
        case 0x11: r = uleb(&p); { s64 o = sleb(&p); if (r < NREG) { w->r[r].how = RULE_OFFSET; w->r[r].v = o * f->data_align; } } break;
        case 0x12: r = uleb(&p); w->cfa_off = sleb(&p) * f->data_align; if (r >= NREG) abort(); w->cfa_reg = (int)r; break;
        case 0x13: w->cfa_off = sleb(&p) * f->data_align; break;
        case 0x14: r = uleb(&p); off = uleb(&p); if (r < NREG) { w->r[r].how = RULE_VAL_OFFSET; w->r[r].v = (s64)off * f->data_align; } break;
        case 0x15: r = uleb(&p); { s64 o = sleb(&p); if (r < NREG) { w->r[r].how = RULE_VAL_OFFSET; w->r[r].v = o * f->data_align; } } break;
        case 0x2e: c->args_size = uleb(&p); break;
        case 0x2f: r = uleb(&p); off = uleb(&p); if (r < NREG) { w->r[r].how = RULE_OFFSET; w->r[r].v = -((s64)off * f->data_align); } break;
        default: abort();               /* not known: better to stop than to go to a wrong place */
        }
    }
}

/* finds out about the frame that c's registers are in; 0: nothing is known about it */
static int describe(struct _Unwind_Context *c)
{
    struct frame_entry f;
    struct rows first;
    u64 pc = c->r[R_RIP], at;
    int k;
    c->person = 0;
    c->lsda = 0;
    c->start = 0;
    c->args_size = 0;
    if (!pc) return 0;
    at = c->exact ? pc : pc - 1;        /* the call, not what follows it */
    if (!find_entry(at, &f)) return 0;
    if (f.ra_reg != R_RIP) return 0;
    if (f.signal && !c->exact) {        /* a signal's frame: pc is an instruction's start */
        c->exact = 1;
        at = pc;
    }
    c->start = f.start;
    c->lsda = f.lsda;
    c->person = (_Unwind_Personality_Fn)f.person;
    for (k = 0; k < NREG; k++) { c->rows.r[k].how = RULE_SAME; c->rows.r[k].v = 0; }
    c->rows.r[R_RIP].how = RULE_UNDEFINED;
    c->rows.cfa_reg = R_RSP;
    c->rows.cfa_off = 8;
    run(f.cie_insns, f.cie_end, 0, ~(u64)0, &f, c, 0);
    first = c->rows;
    run(f.insns, f.insns_end, f.start, at, &f, c, &first);
    if (c->rows.cfa_reg < 0) c->cfa = evaluate((const u8 *)c->rows.cfa_off, c, 0, 0);
    else c->cfa = c->r[c->rows.cfa_reg] + c->rows.cfa_off;
    return f.signal ? 2 : 1;
}

/* from the frame (described) to its caller's; 0: there is none */
static int step(struct _Unwind_Context *c, int signal)
{
    u64 n[NREG];
    int k;
    for (k = 0; k < NREG; k++) {
        const struct rule *r = &c->rows.r[k];
        switch (r->how) {
        case RULE_OFFSET: n[k] = *(const u64 *)(c->cfa + r->v); break;
        case RULE_VAL_OFFSET: n[k] = c->cfa + r->v; break;
        case RULE_REGISTER: n[k] = c->r[r->v]; break;
        case RULE_EXPRESSION: n[k] = *(const u64 *)evaluate((const u8 *)r->v, c, c->cfa, 1); break;
        case RULE_VAL_EXPRESSION: n[k] = evaluate((const u8 *)r->v, c, c->cfa, 1); break;
        case RULE_UNDEFINED: n[k] = 0; break;
        default: n[k] = k == R_RSP ? c->cfa : c->r[k]; break;
        }
    }
    if (c->rows.r[R_RIP].how == RULE_UNDEFINED || !n[R_RIP]) return 0;
    for (k = 0; k < NREG; k++) c->r[k] = n[k];
    c->exact = signal;
    return 1;
}

static void begin(struct _Unwind_Context *c, const u64 *regs)
{
    int k;
    for (k = 0; k < NREG; k++) c->r[k] = regs[k];
    c->exact = 0;
}

void __dv_unwind_go(const u64 *regs);
static void enter(struct _Unwind_Context *c)
{
    c->r[R_RSP] += c->args_size;        /* pushed arguments of the call that threw */
    __dv_unwind_go(c->r);
}

/* ------------------------------------------------------------------ the two phases */
static _Unwind_Reason_Code second_phase(struct _Unwind_Exception *e, struct _Unwind_Context *c)
{
    for (;;) {
        int known = describe(c), last;
        _Unwind_Reason_Code rc;
        if (!known) return _URC_FATAL_PHASE2_ERROR;
        last = c->cfa == e->private_2;
        if (c->person) {
            rc = c->person(1, _UA_CLEANUP_PHASE | (last ? _UA_HANDLER_FRAME : 0), e->exception_class, e, c);
            if (rc == _URC_INSTALL_CONTEXT) enter(c);
            if (rc != _URC_CONTINUE_UNWIND) return _URC_FATAL_PHASE2_ERROR;
        }
        if (last) abort();              /* the frame that said it would catch did not */
        if (!step(c, known == 2)) return _URC_FATAL_PHASE2_ERROR;
    }
}
_Unwind_Reason_Code __dv_unwind_raise(struct _Unwind_Exception *e, const u64 *regs)
{
    struct _Unwind_Context c;
    begin(&c, regs);
    for (;;) {
        int known = describe(&c);
        if (!known) return _URC_END_OF_STACK;
        if (c.person) {
            _Unwind_Reason_Code rc = c.person(1, _UA_SEARCH_PHASE, e->exception_class, e, &c);
            if (rc == _URC_HANDLER_FOUND) break;
            if (rc != _URC_CONTINUE_UNWIND) return _URC_FATAL_PHASE1_ERROR;
        }
        if (!step(&c, known == 2)) return _URC_END_OF_STACK;
    }
    e->private_1 = 0;
    e->private_2 = c.cfa;
    begin(&c, regs);
    return second_phase(e, &c);
}
static _Unwind_Reason_Code forced_phase(struct _Unwind_Exception *e, struct _Unwind_Context *c)
{
    _Unwind_Stop_Fn stop = (_Unwind_Stop_Fn)e->private_1;
    void *arg = (void *)e->private_2;
    for (;;) {
        int known = describe(c), more = 1;
        _Unwind_Action a = _UA_FORCE_UNWIND | _UA_CLEANUP_PHASE;
        if (!known) { a |= _UA_END_OF_STACK; c->cfa = 0; }
        if (stop(1, a, e->exception_class, e, c, arg) != _URC_NO_REASON) return _URC_FATAL_PHASE2_ERROR;
        if (!known) return _URC_END_OF_STACK;
        if (c->person) {
            _Unwind_Reason_Code rc = c->person(1, _UA_FORCE_UNWIND | _UA_CLEANUP_PHASE, e->exception_class, e, c);
            if (rc == _URC_INSTALL_CONTEXT) enter(c);
            if (rc != _URC_CONTINUE_UNWIND) return _URC_FATAL_PHASE2_ERROR;
        }
        more = step(c, known == 2);
        if (!more) c->r[R_RIP] = 0;     /* the next round tells stop about the end */
    }
}
_Unwind_Reason_Code __dv_unwind_forced(struct _Unwind_Exception *e, _Unwind_Stop_Fn stop, void *arg, const u64 *regs)
{
    struct _Unwind_Context c;
    e->private_1 = (_Unwind_Word)stop;
    e->private_2 = (_Unwind_Word)arg;
    begin(&c, regs);
    return forced_phase(e, &c);
}
void __dv_unwind_resume(struct _Unwind_Exception *e, const u64 *regs)
{
    struct _Unwind_Context c;
    begin(&c, regs);
    if (e->private_1) forced_phase(e, &c); else second_phase(e, &c);
    abort();
}
_Unwind_Reason_Code __dv_unwind_again(struct _Unwind_Exception *e, const u64 *regs)
{
    struct _Unwind_Context c;
    if (!e->private_1) return __dv_unwind_raise(e, regs);
    begin(&c, regs);
    forced_phase(e, &c);
    abort();
    return _URC_FATAL_PHASE2_ERROR;
}
_Unwind_Reason_Code __dv_unwind_trace(_Unwind_Trace_Fn fn, void *arg, const u64 *regs)
{
    struct _Unwind_Context c;
    begin(&c, regs);
    for (;;) {
        int known = describe(&c);
        if (!known) c.cfa = 0;
        if (fn(&c, arg) != _URC_NO_REASON) return _URC_FATAL_PHASE1_ERROR;
        if (!known || !step(&c, known == 2)) return _URC_END_OF_STACK;
    }
}
void _Unwind_DeleteException(struct _Unwind_Exception *e)
{
    if (e->exception_cleanup) e->exception_cleanup(_URC_FOREIGN_EXCEPTION_CAUGHT, e);
}

/* ------------------------------------------------------------------ what personalities ask for */
_Unwind_Word _Unwind_GetGR(struct _Unwind_Context *c, int k) { if (k < 0 || k >= NREG) abort(); return c->r[k]; }
void _Unwind_SetGR(struct _Unwind_Context *c, int k, _Unwind_Word v) { if (k < 0 || k >= NREG) abort(); c->r[k] = v; }
_Unwind_Ptr _Unwind_GetIP(struct _Unwind_Context *c) { return c->r[R_RIP]; }
_Unwind_Ptr _Unwind_GetIPInfo(struct _Unwind_Context *c, int *exact) { *exact = c->exact; return c->r[R_RIP]; }
void _Unwind_SetIP(struct _Unwind_Context *c, _Unwind_Ptr ip) { c->r[R_RIP] = ip; }
_Unwind_Word _Unwind_GetCFA(struct _Unwind_Context *c) { return c->cfa; }
_Unwind_Ptr _Unwind_GetLanguageSpecificData(struct _Unwind_Context *c) { return c->lsda; }
_Unwind_Ptr _Unwind_GetRegionStart(struct _Unwind_Context *c) { return c->start; }
_Unwind_Ptr _Unwind_GetDataRelBase(struct _Unwind_Context *c) { (void)c; return 0; }
_Unwind_Ptr _Unwind_GetTextRelBase(struct _Unwind_Context *c) { (void)c; return 0; }
void *_Unwind_FindEnclosingFunction(void *pc)
{
    struct frame_entry f;
    return find_entry((u64)pc - 1, &f) ? (void *)f.start : 0;
}
