/* gas_out.c -- the AT&T assembler's second half: items laid out (short or long branches, alignment), fixups
 * resolved or turned into relocations, the symbols. */
#include "gas.h"

/* ------------------------------------------------------------------ */
/* layout, fixups, output */
static const uint8_t g_nopb[] = {
    0x90,
    0x66, 0x90,
    0x0f, 0x1f, 0x00,
    0x0f, 0x1f, 0x40, 0x00,
    0x0f, 0x1f, 0x44, 0x00, 0x00,
    0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00,
    0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x66, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t g_nopo[12] = { 0, 0, 1, 3, 6, 10, 15, 21, 28, 36, 45, 55 };

/* GNU as's padding in code: after data one 0x90 first, then the (size mod
 * 11)-byte NOP, then 11-byte NOPs */
void g_nops(uint8_t *b, uint32_t n, int afterdata)
{
    uint32_t k = 0;
    if (afterdata && n) b[k++] = 0x90;
    uint32_t left = n - k, r = left % 11;
    if (r) { for (uint32_t q = 0; q < r; q++) b[k + q] = g_nopb[g_nopo[r] + q]; k += r; }
    while (k < n) { for (uint32_t q = 0; q < 11; q++) b[k + q] = g_nopb[g_nopo[11] + q]; k += 11; }
}

/* the branch's target: symbol + offset; 0 if it is not of that form */
static int g_target(int e, int final, int *sym, long long *off)
{
    GVal v;
    int st = g_eval(e, final, &v);
    if (st == 1 || v.minus >= 0 || v.plus < 0) return 0;
    *sym = v.plus; *off = v.off;
    return 1;
}

static int g_islocal(GSym *g) { return g->bind != GB_GLOBAL && g->bind != GB_WEAK && !(g->csym && !g->clocal); }

/* may this jmp / jCC / call be resolved here (no relocation)? */
static int g_branch_local(GItem *it, int final)
{
    int si;
    long long off;
    if (gx[it->target].mod) return 0;
    if (!g_target(it->target, final, &si, &off)) return 0;
    GSym *g = &gs[si];
    if (g->kind != GS_LABEL || g->sec != it->sec || g->bind == GB_WEAK) return 0;
    if (it->bop == 1 && !g_islocal(g)) return 0;
    return 1;
}

static uint32_t g_pad(GItem *it, uint32_t at)
{
    uint32_t pad = (it->align - (at & (it->align - 1))) & (it->align - 1);
    if (it->max && pad > it->max) pad = 0;
    return pad;
}

/* GNU as's relaxation (write.c relax_segment / relax_frag), item by item:
 * every branch to a label it may resolve starts short; each pass walks the
 * items in order, moving each by the growth so far ("stretch"); a target
 * not reached yet in this pass is assumed to move by the stretch too unless
 * an alignment lies between (a positive stretch then counts for nothing);
 * a branch grows when its target is out of reach; alignments are padded
 * anew.  Passes repeat until nothing grows. */
void g_layout(void)
{
    uint32_t off[GMAXSEC];
    long long stretch[GMAXSEC];
    int region[GMAXSEC];
    for (int s = 0; s < GMAXSEC; s++) { off[s] = g_base[s]; region[s] = 0; }
    for (int k = g_unit_item; k < ngi; k++) {
        GItem *it = &gi[k];
        if (it->kind == IT_BRANCH) {
            it->relax = it->bop != 1 && g_branch_local(it, 0);
            it->big = !it->relax;
            it->size = it->big ? (it->bop == 2 ? 6 : 5) : 2;
        }
        it->off = off[it->sec];
        it->region = region[it->sec];
        if (it->kind == IT_ALIGN) { it->size = g_pad(it, it->off); region[it->sec]++; }
        off[it->sec] += it->size;
    }
    for (int pass = 0; pass < 10000; pass++) {
        int grew = 0;
        for (int s = 0; s < GMAXSEC; s++) stretch[s] = 0;
        for (int k = g_unit_item; k < ngi; k++) {
            GItem *it = &gi[k];
            uint32_t was = it->off;
            it->off = (uint32_t)((long long)was + stretch[it->sec]);
            long long growth = 0;
            if (it->kind == IT_ALIGN) {
                uint32_t np = g_pad(it, it->off);
                growth = (long long)np - (long long)g_pad(it, was);
                it->size = np;
            } else if (it->kind == IT_BRANCH && !it->big) {
                int si;
                long long o;
                if (!g_target(it->target, 1, &si, &o)) { it->big = 1; growth = it->bop == 2 ? 4 : 3; }
                else {
                    GSym *t = &gs[si];
                    long long target = g_pos(t) + o, addr = (long long)it->off + 1;
                    int later = t->item > k;
                    int stuck = 0;
                    if (later && stretch[it->sec] != 0) {
                        if (stretch[it->sec] < 0 || gi[t->item].region == it->region) target += stretch[it->sec];
                        else if (target < addr) stuck = 1;
                    }
                    long long aim = target - addr;
                    if (!stuck && (aim < 0 ? aim < -127 : aim > 128)) {
                        it->big = 1;
                        growth = it->bop == 2 ? 4 : 3;
                        it->size = it->bop == 2 ? 6 : 5;
                    }
                }
            }
            if (growth) { stretch[it->sec] += growth; grew = 1; }
        }
        if (!grew) break;
    }
}

static void g_put(uint8_t *b, long long v, int size)
{
    for (int q = 0; q < size; q++) b[q] = (uint8_t)((unsigned long long)v >> (8 * q));
}

static int g_fits(long long v, int size, int sgn)
{
    if (size >= 8) return 1;
    long long lim = 1LL << (8 * size);
    if (sgn) return v >= -(lim / 2) && v < lim / 2;
    return v >= -(lim / 2) && v < lim;
}

/* the object symbol and addend for a reference to symbol si + *add */
static int g_relsym(int si, long long *add)
{
    GSym *g = &gs[si];
    if (g->kind == GS_LABEL && g_islocal(g) && !g->csym) {
        if (obj_section_flags(g->sec) & OBJ_MERGE) {
            /* as keeps the label (even a .L one) for a mergeable section */
            if (g->objsym < 0) {
                static const char numname[] = ".L.num";
                g->objsym = obj_symbol(g->name ? g->name : numname, OBJ_LOCAL, OBJ_NOTYPE, 0, 0, 0);
                g->temp = 0;
            }
            return g->objsym;
        }
        *add += g_pos(g);
        return obj_section_symbol(g->sec);
    }
    if (g->temp || g->objsym < 0) {
        g_error("undefined local label '", g->name ? g->name : "(numeric)", "'");
        return -1;
    }
    return g->objsym;
}

void g_resolve_fix(GFix *f)
{
    GItem *it = &gi[f->item];
    const char *sf = g_file;
    int sl = g_line;
    g_file = f->file; g_line = f->line;
    GVal v;
    if (g_eval(f->expr, 1, &v) != 0) { g_file = sf; g_line = sl; return; }
    int mod = gx[f->expr].mod;
    long long P = (long long)it->off + f->at;
    long long end = P + f->tail;
    uint8_t *field = it->b ? it->b + f->at : 0;
    if (!field) { g_error("relocation in a nobits section", 0, 0); goto out; }
    if (v.minus >= 0) {
        GSym *m = &gs[v.minus];
        if (m->kind != GS_LABEL || m->sec != it->sec || f->pcrel || mod || v.plus < 0) {
            g_error("cannot resolve a difference of symbols here", 0, 0);
            goto out;
        }
        long long add = v.off + (P - g_pos(m));
        int rs = g_relsym(v.plus, &add);
        if (rs < 0) goto out;
        int ty = f->size == 8 ? R_X86_64_PC64 : f->size == 4 ? R_X86_64_PC32 : f->size == 2 ? R_X86_64_PC16 : R_X86_64_PC8;
        obj_reloc(it->sec, (uint32_t)P, ty, rs, add);
        g_put(field, 0, f->size);
        goto out;
    }
    if (v.plus < 0) {
        if (mod) { g_error("symbol modifier on a constant", 0, 0); goto out; }
        if (!g_fits(v.off, f->size, 0)) g_error("value does not fit in its field", 0, 0);
        g_put(field, v.off, f->size);
        goto out;
    }
    GSym *t = &gs[v.plus];
    if (f->pcrel) {
        if (!mod && t->kind == GS_LABEL && t->sec == it->sec && g_islocal(t)) {
            long long d = g_pos(t) + v.off - end;
            if (!g_fits(d, 4, 1)) g_error("pc-relative value out of range", 0, 0);
            g_put(field, d, 4);
            goto out;
        }
        long long add = v.off - (end - P);
        int rs = g_relsym(v.plus, &add);
        if (rs < 0) goto out;
        int ty = R_X86_64_PC32;
        if (mod == GM_GOTTPOFF) ty = R_X86_64_GOTTPOFF;
        else if (mod == GM_GOTPCREL) ty = f->rex ? R_X86_64_REX_GOTPCRELX : R_X86_64_GOTPCRELX;
        else if (mod) { g_error("unsupported modifier in a %rip-relative operand", 0, 0); goto out; }
        obj_reloc(it->sec, (uint32_t)P, ty, rs, add);
        g_put(field, 0, 4);
        goto out;
    }
    {
        long long add = v.off;
        int ty;
        if (mod == GM_TPOFF) ty = f->size == 8 ? R_X86_64_TPOFF64 : R_X86_64_TPOFF32;
        else if (mod) { g_error("unsupported symbol modifier here", 0, 0); goto out; }
        else if (f->size == 8) ty = R_X86_64_64;
        else if (f->size == 4) ty = (f->disp || f->sx) ? R_X86_64_32S : R_X86_64_32;
        else if (f->size == 2) ty = R_X86_64_16;
        else ty = R_X86_64_8;
        if ((mod == GM_TPOFF && f->size != 4 && f->size != 8)) { g_error("bad @tpoff field", 0, 0); goto out; }
        int rs = mod == GM_TPOFF ? t->objsym : g_relsym(v.plus, &add);
        if (rs < 0) { g_error("bad @tpoff symbol", 0, 0); goto out; }
        obj_reloc(it->sec, (uint32_t)P, ty, rs, add);
        g_put(field, 0, f->size);
    }
out:
    g_file = sf; g_line = sl;
}

/* a branch's bytes (its fixup, too) */
void g_branch_bytes(GItem *it)
{
    const char *sf = g_file;
    int sl = g_line;
    g_file = it->file; g_line = it->line;
    uint8_t b[8];
    uint32_t n = 0;
    if (!it->big) {
        int si;
        long long o;
        g_target(it->target, 1, &si, &o);
        long long d = g_pos(&gs[si]) + o - (long long)(it->off + 2);
        b[0] = (uint8_t)(it->bop == 0 ? 0xEB : 0x70 + it->cc);
        b[1] = (uint8_t)d;
        n = 2;
    } else {
        if (it->bop == 0) b[n++] = 0xE9;
        else if (it->bop == 1) b[n++] = 0xE8;
        else { b[n++] = 0x0F; b[n++] = (uint8_t)(0x80 + it->cc); }
        long long P = (long long)it->off + n;
        long long end = P + 4;
        int si;
        long long o;
        long long d = 0;
        if (!g_target(it->target, 1, &si, &o)) {
            g_error("bad branch target", 0, 0);
        } else if (g_branch_local(it, 1)) {
            d = g_pos(&gs[si]) + o - end;
        } else {
            GSym *t = &gs[si];
            long long add = o - 4;
            int local = (t->kind == GS_LABEL && g_islocal(t)) || (t->csym && t->clocal);
            int ty = (gx[it->target].mod == GM_PLT || (!local && o == 0)) ? R_X86_64_PLT32 : R_X86_64_PC32;
            if (g_cctx && it->bop == 1 && t->csym && o == 0) ty = R_X86_64_PLT32;
            int rs = (t->kind == GS_LABEL && g_islocal(t) && !t->csym) ? g_relsym(si, &add) : t->objsym;
            if (rs < 0) {
                if (t->temp) g_error("undefined local label in a branch", 0, 0);
                else g_error("bad branch target", 0, 0);
            } else obj_reloc(it->sec, (uint32_t)P, ty, rs, add);
        }
        g_put(b + n, d, 4);
        n += 4;
    }
    it->b = (uint8_t *)heap_alloc(8);
    for (uint32_t q = 0; q < n; q++) it->b[q] = b[q];
    g_file = sf; g_line = sl;
}

/* the object symbols of everything this assembly named */
void g_symbols(void)
{
    for (int k = 0; k < ngs; k++) {
        GSym *g = &gs[k];
        if (g->temp || g->objsym < 0) continue;
        int vis = g->vis >= 0 ? g->vis : 0;
        if (g->csym && g->kind == GS_NONE) {
            if (g->bind == GB_WEAK) obj_symbol_bind(g->objsym, OBJ_WEAK);
            if (g->vis >= 0) obj_symbol_vis(g->objsym, vis);
            continue;
        }
        int bind = g->bind == GB_WEAK ? OBJ_WEAK : g->bind == GB_GLOBAL ? OBJ_GLOBAL : OBJ_LOCAL;
        int type = g->type >= 0 ? g->type : OBJ_NOTYPE;
        int sec = 0;
        long long value = 0, size = 0;
        if (g->size_expr >= 0) {
            GVal v;
            const char *sf = g_file;
            if (g_eval(g->size_expr, 1, &v) == 0 && v.plus < 0 && v.minus < 0) size = v.off;
            else g_error(".size of '", g->name, "' is not a constant");
            g_file = sf;
        }
        if (g->common) {
            sec = OBJ_SEC_COMMON; value = g->value; size = g->csize;
            if (bind == OBJ_LOCAL) bind = OBJ_GLOBAL;
        } else if (g->kind == GS_LABEL) {
            sec = g->sec; value = g_pos(g);
            if ((type == OBJ_NOTYPE || type == OBJ_OBJECT) && (obj_section_flags(sec) & OBJ_TLS)) type = OBJ_TLSOBJ;
        } else if (g->kind == GS_ABS) {
            sec = OBJ_SEC_ABS; value = g->value;
        } else if (g->kind == GS_EQU) {
            GVal v;
            if (g_eval(g->equ, 1, &v) != 0) continue;
            if (v.plus < 0 && v.minus < 0) { sec = OBJ_SEC_ABS; value = v.off; }
            else if (v.minus < 0 && gs[v.plus].kind == GS_LABEL) {
                GSym *t = &gs[v.plus];
                sec = t->sec; value = g_pos(t) + v.off;
                if (g->type < 0) type = t->type >= 0 ? t->type : (obj_section_flags(sec) & OBJ_TLS) ? OBJ_TLSOBJ : OBJ_NOTYPE;
                if (g->size_expr < 0 && t->size_expr >= 0) {
                    /* as gives an alias its target's size */
                    GVal z;
                    if (g_eval(t->size_expr, 1, &z) == 0 && z.plus < 0 && z.minus < 0) size = z.off;
                }
            } else { g_error("'", g->name, "' is set to an expression that is not a label or constant"); continue; }
        } else {
            /* undefined: global (weak if .weak) */
            if (bind == OBJ_LOCAL) bind = OBJ_GLOBAL;
            if (g->type < 0 && g->tls) type = OBJ_TLSOBJ;
        }
        obj_symbol_define(g->objsym, bind, type, sec, (uint32_t)value, (uint32_t)size);
        obj_symbol_vis(g->objsym, vis);
    }
}
