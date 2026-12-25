/* ehframe.c -- the tables the unwinder reads: .eh_frame (how to leave each function) and
 * .gcc_except_table (where an exception goes on inside it).
 *
 * x64.c and opt_emit.c tell every call of a function (eh_call()) and its frame (eh_end()).
 *
 * .eh_frame: one CIE without and one with a personality ("zR", "zPLR"), then an FDE for each
 * function.  An exception only comes out of a call, so the rules are right from the end of the
 * prologue on; the epilogue has none of its own.  The start of the function is a relocation
 * against its section: the linker finds out by that that a copy was thrown away.
 *
 * .gcc_except_table (one for each function that needs it; in a COMDAT group a section of its own):
 *   call sites   from, length, landing pad, action + 1.  A call without an entry: std::terminate()
 *   actions      a chain for each landing pad: the number of a type, 0 = cleanup
 *   types        type_info objects, the first one last, 0 = catch (...)
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cc64.h"

int x64_sym_ref(CcSym *s);
int cc_unwind;

typedef struct { uint32_t from, to; int lab; CcPad *p; int how; uint32_t act; } Site;
static Site *sites;
static int nsite, sitecap;
static CcSym **types;
static int ntype, typecap;

/* a buffer of bytes */
static uint8_t *bb;
static uint32_t bn, bcap;
static void b1(int v)
{
    if (bn >= bcap) {
        uint32_t nc = bcap ? bcap * 2 : 256;
        uint8_t *nd = (uint8_t *)heap_alloc(nc);
        for (uint32_t i = 0; i < bn; i++) nd[i] = bb[i];
        bb = nd; bcap = nc;
    }
    bb[bn++] = (uint8_t)v;
}
static void b4(uint32_t v) { b1((int)(v & 0xFF)); b1((int)((v >> 8) & 0xFF)); b1((int)((v >> 16) & 0xFF)); b1((int)(v >> 24)); }
static void uleb(uint32_t v) { do { int c = (int)(v & 0x7F); v >>= 7; b1(v ? c | 0x80 : c); } while (v); }
static void sleb(int v)
{
    for (;;) {
        int c = v & 0x7F;
        v >>= 7;
        if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) { b1(c); return; }
        b1(c | 0x80);
    }
}
static uint32_t uleb_len(uint32_t v) { uint32_t n = 1; while (v >>= 7) n++; return n; }

void eh_begin(void) { nsite = 0; ntype = 0; }

int eh_type(CcSym *s)
{
    for (int i = 0; i < ntype; i++) if (types[i] == s) return i + 1;
    if (ntype >= typecap) {
        int nc = typecap ? typecap * 2 : 16;
        CcSym **nd = (CcSym **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CcSym *));
        for (int i = 0; i < ntype; i++) nd[i] = types[i];
        types = nd; typecap = nc;
    }
    types[ntype++] = s;
    return ntype;
}

void eh_call(uint32_t from, uint32_t to, int lab, CcPad *p, int how)
{
    if (!cc_unwind) return;
    if (nsite >= sitecap) {
        int nc = sitecap ? sitecap * 2 : 64;
        Site *nd = (Site *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(Site));
        for (int i = 0; i < nsite; i++) nd[i] = sites[i];
        sites = nd; sitecap = nc;
    }
    Site *s = &sites[nsite++];
    s->from = from; s->to = to; s->lab = lab; s->p = p; s->how = how; s->act = 0;
}

static const char *joined(const char *a, const char *b)
{
    uint32_t n = 0, k = 0;
    while (a[n]) n++;
    while (b[k]) k++;
    char *r = (char *)heap_alloc(n + k + 1);
    for (uint32_t i = 0; i < n; i++) r[i] = a[i];
    for (uint32_t i = 0; i <= k; i++) r[n + i] = b[i];
    return r;
}

/* the function's table; its place: *sec, the offset */
static uint32_t table(CcSym *s, uint32_t start, uint32_t (*at)(int lab), int *sec)
{
    uint32_t acts, nacts, head, off, len;
    /* the actions, each landing pad's once */
    bn = 0;
    for (int i = 0; i < nsite; i++) {
        CcPad *p = sites[i].p;
        if (!p || !p->nact) continue;
        for (int k = 0; k < i; k++) if (sites[k].p == p) { sites[i].act = sites[k].act; break; }
        if (sites[i].act) continue;
        sites[i].act = bn + 1;
        for (int k = 0; k < p->nact; k++) {
            sleb(eh_type(p->act[k]));
            b1(k + 1 < p->nact || p->cleanup ? 1 : 0);
        }
        if (p->cleanup) { b1(0); b1(0); }
    }
    uint8_t *ab = bb;
    nacts = bn;
    bb = 0; bn = 0; bcap = 0;
    /* the call sites: neighbours with the same way on are one, a call that may not throw ends it */
    for (int i = 0; i < nsite; ) {
        Site *a = &sites[i];
        int j = i + 1;
        if (a->how != CALL_PASS && !a->p) { i++; continue; }
        while (j < nsite && sites[j].p == a->p && sites[j].lab == a->lab && !(sites[j].how != CALL_PASS && !sites[j].p)) j++;
        uleb(a->from - start);
        uleb(sites[j - 1].to - a->from);
        uleb(a->p ? at(a->lab) - start : 0);
        uleb(a->p ? a->act : 0);
        i = j;
    }
    uint8_t *cb = bb;
    uint32_t ncs = bn;
    bb = 0; bn = 0; bcap = 0;
    if (s->comdat) {
        *sec = obj_new_section(joined(".gcc_except_table.", s->elfname), OBJ_PROGBITS, OBJ_ALLOC, 4);
        obj_in_group(*sec, obj_group(s->comdat, -1));
    } else *sec = obj_section(".gcc_except_table", OBJ_PROGBITS, OBJ_ALLOC, 4);
    obj_align(*sec, 4, 0);
    b1(0xFF);
    b1(ntype ? 0x1B : 0xFF);
    head = 1 + uleb_len(ncs) + ncs + nacts;             /* what stands between the types' offset and the types, without the gap */
    if (ntype) {
        for (len = 1; ; len++) {
            off = head + ((4 - ((2 + len + head) & 3)) & 3) + 4 * (uint32_t)ntype;
            if (uleb_len(off) <= len) break;
        }
        /* written with len bytes */
        for (uint32_t k = 0; k < len; k++) { b1((int)(off & 0x7F) | (k + 1 < len ? 0x80 : 0)); off >>= 7; }
    }
    b1(0x01);
    uleb(ncs);
    for (uint32_t i = 0; i < ncs; i++) b1(cb[i]);
    for (acts = 0; acts < nacts; acts++) b1(ab[acts]);
    if (ntype) {
        while (bn & 3) b1(0);
        off = bn;
        for (int i = 0; i < ntype; i++) b4(0);
    }
    uint32_t place = obj_put(*sec, bb, bn);
    for (int i = 0; i < ntype; i++) if (types[ntype - 1 - i]) obj_reloc(*sec, place + off + 4 * (uint32_t)i, R_X86_64_PC32, x64_sym_ref(types[ntype - 1 - i]), 0);
    return place;
}

/* the common part of the entries: pers = with a personality */
static int cie_sec, cie_at[2], cie_done[2], pers_sym;
void eh_unit(void) { cie_done[0] = cie_done[1] = 0; pers_sym = -1; }
static void cie(int pers)
{
    if (cie_done[pers]) return;
    cie_done[pers] = 1;
    bn = 0;
    b4(0); b4(0);
    b1(1);
    b1('z');
    if (pers) { b1('P'); b1('L'); }
    b1('R'); b1(0);
    b1(1);                      /* code: 1 byte */
    b1(0x78);                   /* data: -8 */
    b1(16);                     /* the return address */
    uint32_t p = 0;
    if (pers) { b1(7); b1(0x1B); p = bn; b4(0); b1(0x1B); } else b1(1);
    b1(0x1B);                   /* addresses: 4 bytes, relative */
    b1(0x0C); b1(7); b1(8);     /* CFA = rsp + 8 */
    b1(0x90); b1(1);            /* the return address at CFA - 8 */
    while (bn & 7) b1(0);
    uint32_t n = bn - 4;
    for (int i = 0; i < 4; i++) bb[i] = (uint8_t)(n >> (8 * i));
    uint32_t at = obj_put(cie_sec, bb, bn);
    cie_at[pers] = (int)at;
    if (pers) {
        if (pers_sym < 0) {
            /* the runtime's own source defines it */
            for (CcSym *g = cc_unit.globals; g; g = g->next_global) {
                const char *a = g->elfname, *b = "__gxx_personality_v0";
                while (a && *a && *a == *b) { a++; b++; }
                if (a && *a == *b) pers_sym = x64_sym_ref(g);
            }
            if (pers_sym < 0) pers_sym = obj_symbol("__gxx_personality_v0", OBJ_GLOBAL, OBJ_NOTYPE, 0, 0, 0);
        }
        obj_reloc(cie_sec, at + p, R_X86_64_PC32, pers_sym, 0);
    }
}
static void advance(uint32_t n)
{
    if (!n) return;
    if (n < 64) b1((int)(0x40 | n));
    else if (n < 256) { b1(2); b1((int)n); }
    else { b1(4); b4(n); }
}

void eh_end(CcSym *s, int sec, uint32_t start, uint32_t size, uint32_t body, int nsaved, const int *saved, int realigned, uint32_t (*at)(int lab))
{
    int pers = 0, tsec = 0;
    uint32_t tab = 0;
    if (!cc_unwind) return;
    for (int i = 0; i < nsite; i++) if (sites[i].p || sites[i].how == CALL_TERM) pers = 1;
    if (pers) tab = table(s, start, at, &tsec);
    cie_sec = obj_section(".eh_frame", OBJ_PROGBITS, OBJ_ALLOC, 8);
    cie(pers);
    bn = 0;
    uint32_t me = obj_size(cie_sec);
    b4(0);
    b4(me + 4 - (uint32_t)cie_at[pers]);
    b4(0);
    b4(size);
    if (pers) { b1(4); b4(0); } else b1(0);
    advance(1);                 /* push rbp */
    b1(0x0E); b1(16);
    b1(0x86); b1(2);
    advance(3);                 /* mov rbp, rsp */
    b1(0x0D); b1(6);
    if (nsaved || realigned) {
        advance(body - 4);
        for (int i = 0; i < nsaved; i++) { b1(0x80 | saved[i]); b1(3 + i); }
        if (realigned) { b1(0x0F); b1(5); b1(0x76); b1(0); b1(0x06); b1(0x23); b1(16); }        /* CFA = [rbp] + 16 */
    }
    while (bn & 7) b1(0);
    uint32_t n = bn - 4;
    for (int i = 0; i < 4; i++) bb[i] = (uint8_t)(n >> (8 * i));
    uint32_t f = obj_put(cie_sec, bb, bn);
    obj_reloc(cie_sec, f + 8, R_X86_64_PC32, obj_section_symbol(sec), (long long)start);
    if (pers) obj_reloc(cie_sec, f + 17, R_X86_64_PC32, obj_section_symbol(tsec), (long long)tab);
}
