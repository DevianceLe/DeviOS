/* font_tt.c -- the toolkit's font engine (docs/fonts.md): one face of an installed TrueType or OpenType
 * font, drawn anti-aliased at the size it is shown at.  Written for DeviOS (no outside code): integer arithmetic only,
 * as the OS compiler has no floating point (docs/c-dialect.md), and nothing beyond plain x86-64.
 *
 * - The file: .ttf, .otf or a .ttc collection, mapped read-only (read whole when mapping fails, up to 32 MiB).  Every
 *   read is checked against its length: a damaged font gives missing glyphs, never a fault.
 * - Characters: cmap formats 4 and 12 (Unicode subtables).  Advances: hmtx.
 * - Outlines: glyf (simple and composite glyphs with their transforms) and CFF (Type 2 charstrings with local and
 *   global subroutines, CID-keyed fonts with FDArray and FDSelect, as Noto Sans CJK).  No hinting.
 * - Drawing: curves flattened to lines (an error under 0.1 px), then exact area coverage per pixel (the "signed area"
 *   method: each line adds its covered height and area to the cells it crosses; one sweep per row sums them), in
 *   1/256 px.  Non-zero winding (overlapping contours count once).  The coverage goes through the same gamma (0.9) as
 *   tools/mkfont.py's packs, so fallback glyphs have the weight of the interface faces.
 * - Colour emoji: CBLC/CBDT (index formats 1-5, image formats 17-19: PNGs, lib/ui/img_png.c), the largest strike,
 *   scaled to the em with an area filter in premultiplied colour.
 * - GSUB: ligatures (lookup type 4, also inside type 7) of the features ccmp, liga and rlig, in lookup order: emoji
 *   ZWJ sequences, skin tones, keycaps, flags.  Contextual lookups and positioning (GPOS) are not done. */
#include "font_tt.h"
#include "klib.h"
#include "image.h"
#include "vfs.h"
#include "dvsys.h"

int br_png_decode(const uint8_t *p, size_t len, struct image *out);     /* img_png.c */

#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define TT_MAX_FILE (32u << 20)          /* read whole only up to this when mapping fails */

struct tt_face {
    const uint8_t *d;
    size_t n;
    int mapped;
    int upem, locfmt, nglyphs, nhm, bold;
    uint32_t cmap_sub; int cmap_fmt;
    uint32_t hmtx, loca, glyf, glyf_len;
    /* CFF: absolute offsets of the INDEXes' first data byte - 1 (offsets in an INDEX count from 1) */
    int cff;
    uint32_t cs_off, cs_data; int cs_n, cs_os;
    uint32_t gs_off, gs_data; int gs_n, gs_os;
    uint32_t ls_off, ls_data; int ls_n, ls_os;           /* the Private DICT's subrs (not CID-keyed) */
    uint32_t fda_off, fda_data; int fda_n, fda_os;       /* CID-keyed: FDArray */
    uint32_t fdsel;
    uint32_t cff_base;
    /* CBLC/CBDT */
    uint32_t cblc, cbdt, strike; int ppem;
    uint32_t gsub;
};

/* ------------------------------------------------------------------ checked reads */
static inline uint32_t r8(const struct tt_face *f, uint32_t o) { return (size_t)o < f->n ? f->d[o] : 0; }
static inline uint32_t r16(const struct tt_face *f, uint32_t o)
{
    return (size_t)o + 2 <= f->n ? (uint32_t)f->d[o] << 8 | f->d[o + 1] : 0;
}
static inline uint32_t r32(const struct tt_face *f, uint32_t o)
{
    return (size_t)o + 4 <= f->n ? (uint32_t)f->d[o] << 24 | (uint32_t)f->d[o + 1] << 16 | (uint32_t)f->d[o + 2] << 8 | f->d[o + 3] : 0;
}
static inline int s16(const struct tt_face *f, uint32_t o) { return (int16_t)r16(f, o); }
static inline int in_file(const struct tt_face *f, uint32_t o, uint32_t len) { return (size_t)o + len <= f->n; }

/* ------------------------------------------------------------------ open */
static int cmap_pick(struct tt_face *f, uint32_t cmap)
{
    int nsub = (int)r16(f, cmap + 2), best = 0;
    for (int i = 0; i < nsub; i++) {
        uint32_t pid = r16(f, cmap + 4 + 8 * i), eid = r16(f, cmap + 6 + 8 * i), sub = cmap + r32(f, cmap + 8 + 8 * i);
        int fmt = (int)r16(f, sub), score = 0;
        if (fmt == 12 && (pid == 3 && eid == 10)) score = 4;
        else if (fmt == 12 && pid == 0) score = 3;
        else if (fmt == 4 && pid == 3 && eid == 1) score = 2;
        else if (fmt == 4 && pid == 0) score = 1;
        if (score > best) { best = score; f->cmap_sub = sub; f->cmap_fmt = fmt; }
    }
    return best;
}

/* an INDEX at o: its count, offset size, the offsets' start and the data's base (offset 1 = first byte); the end */
static uint32_t cff_index(const struct tt_face *f, uint32_t o, int *count, int *os, uint32_t *offs, uint32_t *data)
{
    int n = (int)r16(f, o);
    *count = n;
    if (!n) { *os = 0; *offs = *data = o + 2; return o + 2; }
    int s = (int)r8(f, o + 2);
    if (s < 1 || s > 4) { *count = 0; return o + 3; }
    *os = s;
    *offs = o + 3;
    *data = o + 3 + (uint32_t)(n + 1) * (uint32_t)s - 1;
    uint32_t last = 0;
    for (int k = 0; k < s; k++) last = last << 8 | r8(f, *offs + (uint32_t)n * (uint32_t)s + (uint32_t)k);
    return *data + last;
}

static uint32_t cff_off(const struct tt_face *f, uint32_t offs, int os, int i)
{
    uint32_t v = 0;
    for (int k = 0; k < os; k++) v = v << 8 | r8(f, offs + (uint32_t)i * (uint32_t)os + (uint32_t)k);
    return v;
}

/* element i of an INDEX: 0 and its place, or -1 */
static int cff_item(const struct tt_face *f, uint32_t offs, uint32_t data, int count, int os, int i, uint32_t *at, uint32_t *len)
{
    if (i < 0 || i >= count) return -1;
    uint32_t a = cff_off(f, offs, os, i), b = cff_off(f, offs, os, i + 1);
    if (b < a || !in_file(f, data + a, b - a)) return -1;
    *at = data + a;
    *len = b - a;
    return 0;
}

/* a DICT's operands of operator op (12 x is 1200 + x): their number (up to max, integers), or -1 */
static int cff_dict(const struct tt_face *f, uint32_t o, uint32_t len, int op, int32_t *out, int max)
{
    int32_t st[48];
    int sp = 0;
    uint32_t e = o + len;
    while (o < e) {
        int b0 = (int)r8(f, o++);
        if (b0 <= 21) {
            int cur = b0;
            if (b0 == 12) cur = 1200 + (int)r8(f, o++);
            if (cur == op) {
                int k = sp < max ? sp : max;
                for (int i = 0; i < k; i++) out[i] = st[i];
                return k;
            }
            sp = 0;
            continue;
        }
        int32_t v;
        if (b0 >= 32 && b0 <= 246) v = b0 - 139;
        else if (b0 >= 247 && b0 <= 250) v = (b0 - 247) * 256 + (int)r8(f, o++) + 108;
        else if (b0 >= 251 && b0 <= 254) v = -(b0 - 251) * 256 - (int)r8(f, o++) - 108;
        else if (b0 == 28) { v = (int16_t)r16(f, o); o += 2; }
        else if (b0 == 29) { v = (int32_t)r32(f, o); o += 4; }
        else if (b0 == 30) {                     /* a real: its nibbles up to 0xf; only its integer part is kept (0) */
            while (o < e) { int b = (int)r8(f, o++); if ((b & 15) == 15 || (b >> 4) == 15) break; }
            v = 0;
        } else return -1;
        if (sp < 48) st[sp++] = v;
    }
    return -1;
}

/* the subrs INDEX of a Private DICT at (o, len) */
static void cff_private(const struct tt_face *f, uint32_t o, uint32_t len, uint32_t *offs, uint32_t *data, int *n, int *os)
{
    int32_t a[2];
    *n = 0;
    if (cff_dict(f, o, len, 19, a, 1) == 1 && a[0] > 0) {
        int count, s;
        uint32_t of, da;
        cff_index(f, o + (uint32_t)a[0], &count, &s, &of, &da);
        *offs = of; *data = da; *n = count; *os = s;
    }
}

static int cff_open(struct tt_face *f, uint32_t base, uint32_t len)
{
    if (len < 4) return -1;
    f->cff_base = base;
    uint32_t o = base + r8(f, base + 2);                     /* hdrSize */
    int n, os;
    uint32_t offs, data, top, toplen;
    o = cff_index(f, o, &n, &os, &offs, &data);              /* names */
    o = cff_index(f, o, &n, &os, &offs, &data);              /* Top DICTs */
    if (cff_item(f, offs, data, n, os, 0, &top, &toplen)) return -1;
    o = cff_index(f, o, &n, &os, &offs, &data);              /* strings */
    cff_index(f, o, &f->gs_n, &f->gs_os, &f->gs_off, &f->gs_data);   /* global subrs */
    int32_t a[2];
    if (cff_dict(f, top, toplen, 17, a, 1) != 1) return -1;  /* CharStrings */
    cff_index(f, base + (uint32_t)a[0], &f->cs_n, &f->cs_os, &f->cs_off, &f->cs_data);
    if (f->cs_n <= 0) return -1;
    if (cff_dict(f, top, toplen, 1236, a, 1) == 1) {         /* FDArray: CID-keyed */
        cff_index(f, base + (uint32_t)a[0], &f->fda_n, &f->fda_os, &f->fda_off, &f->fda_data);
        if (cff_dict(f, top, toplen, 1237, a, 1) == 1) f->fdsel = base + (uint32_t)a[0];
    } else if (cff_dict(f, top, toplen, 18, a, 2) == 2) {    /* Private: size, offset */
        cff_private(f, base + (uint32_t)a[1], (uint32_t)a[0], &f->ls_off, &f->ls_data, &f->ls_n, &f->ls_os);
    }
    f->cff = 1;
    return 0;
}

static int face_dir(struct tt_face *f, uint32_t off)
{
    int nt = (int)r16(f, off + 4);
    uint32_t cmap = 0, head = 0, hhea = 0, maxp = 0, cff = 0, cff_len = 0, cblc = 0, cbdt = 0;
    for (int i = 0; i < nt; i++) {
        uint32_t e = off + 12 + 16 * (uint32_t)i;
        uint32_t tag = r32(f, e), o = r32(f, e + 8), l = r32(f, e + 12);
        if (!in_file(f, o, l)) continue;
        if (tag == TAG('c', 'm', 'a', 'p')) cmap = o;
        else if (tag == TAG('h', 'e', 'a', 'd')) head = o;
        else if (tag == TAG('h', 'h', 'e', 'a')) hhea = o;
        else if (tag == TAG('h', 'm', 't', 'x')) f->hmtx = o;
        else if (tag == TAG('m', 'a', 'x', 'p')) maxp = o;
        else if (tag == TAG('l', 'o', 'c', 'a')) f->loca = o;
        else if (tag == TAG('g', 'l', 'y', 'f')) { f->glyf = o; f->glyf_len = l; }
        else if (tag == TAG('C', 'F', 'F', ' ')) { cff = o; cff_len = l; }
        else if (tag == TAG('C', 'B', 'L', 'C')) cblc = o;
        else if (tag == TAG('C', 'B', 'D', 'T')) cbdt = o;
        else if (tag == TAG('G', 'S', 'U', 'B')) f->gsub = o;
    }
    if (!cmap || !head || !hhea || !f->hmtx || !maxp || !cmap_pick(f, cmap)) return -1;
    f->upem = (int)r16(f, head + 18);
    f->locfmt = s16(f, head + 50);
    f->bold = (int)(r16(f, head + 44) & 1);
    f->nhm = (int)r16(f, hhea + 34);
    f->nglyphs = (int)r16(f, maxp + 4);
    if (f->upem < 16 || f->upem > 16384 || f->nhm < 1) return -1;
    if (cblc && cbdt) {                                      /* the largest strike */
        int ns = (int)r32(f, cblc + 4);
        for (int i = 0; i < ns && i < 64; i++) {
            uint32_t s = cblc + 8 + 48 * (uint32_t)i;
            int ppem = (int)r8(f, s + 45);
            if (ppem > f->ppem) { f->ppem = ppem; f->strike = s; }
        }
        if (f->ppem) { f->cblc = cblc; f->cbdt = cbdt; }
    }
    if (cff) cff_open(f, cff, cff_len);
    if (!f->cff && !(f->glyf && f->loca) && !f->ppem) return -1;
    return 0;
}

struct tt_face *tt_open(const char *path, int index)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) || st.size < 12 || st.size > (1ull << 31)) return 0;
    struct tt_face *f = kzalloc(sizeof *f);
    if (!f) return 0;
    size_t n = (size_t)st.size;
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    if (fd >= 0) {
        void *m = dv_mmap(0, n, DV_PROT_READ, DV_MAP_PRIVATE, fd, 0);
        dv_close(fd);
        if (m != DV_MAP_FAILED && (uintptr_t)m < (uintptr_t)-4096) { f->d = m; f->n = n; f->mapped = 1; }
    }
    if (!f->d) {
        void *b = 0;
        size_t len = 0;
        if (n > TT_MAX_FILE || vfs_read_all(path, &b, &len, TT_MAX_FILE)) { kmfree(f); return 0; }
        f->d = b;
        f->n = len;
    }
    uint32_t off = 0;
    if (r32(f, 0) == TAG('t', 't', 'c', 'f')) {
        if (index < 0 || (uint32_t)index >= r32(f, 8)) { tt_close(f); return 0; }
        off = r32(f, 12 + 4 * (uint32_t)index);
    }
    if (face_dir(f, off)) { tt_close(f); return 0; }
    return f;
}

void tt_close(struct tt_face *f)
{
    if (!f) return;
    if (f->mapped) dv_munmap((void *)f->d, f->n);
    else kmfree((void *)f->d);
    kmfree(f);
}

int tt_is_color(const struct tt_face *f) { return f && f->ppem && !f->cff && !f->glyf; }
int tt_is_bold(const struct tt_face *f) { return f && f->bold; }

/* ------------------------------------------------------------------ characters, advances */
int tt_glyph(const struct tt_face *f, uint32_t cp)
{
    if (!f) return 0;
    uint32_t s = f->cmap_sub;
    if (f->cmap_fmt == 4) {
        if (cp > 0xFFFF) return 0;
        uint32_t segx2 = r16(f, s + 6), segs = segx2 / 2;
        uint32_t ends = s + 14, starts = ends + segx2 + 2, deltas = starts + segx2, ranges = deltas + segx2;
        uint32_t lo = 0, hi = segs;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (r16(f, ends + 2 * mid) < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= segs) return 0;
        uint32_t start = r16(f, starts + 2 * lo);
        if (cp < start) return 0;
        uint32_t delta = r16(f, deltas + 2 * lo), ro = r16(f, ranges + 2 * lo);
        if (!ro) return (int)((cp + delta) & 0xFFFF);
        uint32_t g = r16(f, ranges + 2 * lo + ro + 2 * (cp - start));
        return g ? (int)((g + delta) & 0xFFFF) : 0;
    }
    if (f->cmap_fmt == 12) {
        uint32_t ng = r32(f, s + 12), lo = 0, hi = ng;
        if (!in_file(f, s + 16, ng * 12)) return 0;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2, g = s + 16 + 12 * mid;
            if (r32(f, g + 4) < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= ng) return 0;
        uint32_t g = s + 16 + 12 * lo, start = r32(f, g);
        if (cp < start) return 0;
        uint32_t gid = r32(f, g + 8) + (cp - start);
        return gid < (uint32_t)f->nglyphs ? (int)gid : 0;
    }
    return 0;
}

static int div_round(int64_t a, int64_t b)
{
    return (int)(a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b));
}

/* the CBDT image of gid: its PNG and metrics (width, height, bearing x, bearing y, advance in strike pixels) */
static int cbdt_find(const struct tt_face *f, int gid, uint32_t *png, uint32_t *plen, int *m)
{
    uint32_t ia = f->cblc + r32(f, f->strike), nsub = r32(f, f->strike + 8);
    for (uint32_t j = 0; j < nsub && j < 4096; j++) {
        uint32_t fg = r16(f, ia + 8 * j), lg = r16(f, ia + 8 * j + 2), st = ia + r32(f, ia + 8 * j + 4);
        if ((uint32_t)gid < fg || (uint32_t)gid > lg) continue;
        uint32_t ifmt = r16(f, st), imfmt = r16(f, st + 2), base = f->cbdt + r32(f, st + 4), at = 0, size = 0, k = (uint32_t)gid - fg;
        uint32_t big = 0;                                    /* metrics kept in the index (formats 2 and 5) */
        if (ifmt == 1) { uint32_t a = r32(f, st + 8 + 4 * k), b = r32(f, st + 12 + 4 * k); if (b <= a) return -1; at = base + a; size = b - a; }
        else if (ifmt == 3) { uint32_t a = r16(f, st + 8 + 2 * k), b = r16(f, st + 10 + 2 * k); if (b <= a) return -1; at = base + a; size = b - a; }
        else if (ifmt == 2) { size = r32(f, st + 8); big = st + 12; at = base + size * k; }
        else if (ifmt == 4) {
            uint32_t ng = r32(f, st + 8);
            for (uint32_t q = 0; q < ng && q < 65536; q++)
                if (r16(f, st + 12 + 4 * q) == (uint32_t)gid) { uint32_t a = r16(f, st + 14 + 4 * q), b = r16(f, st + 18 + 4 * q); if (b <= a) return -1; at = base + a; size = b - a; break; }
            if (!size) return -1;
        } else if (ifmt == 5) {
            uint32_t ng = r32(f, st + 20), q;
            size = r32(f, st + 8); big = st + 12;
            for (q = 0; q < ng && q < 65536; q++) if (r16(f, st + 24 + 2 * q) == (uint32_t)gid) break;
            if (q >= ng) return -1;
            at = base + size * q;
        } else return -1;
        if (!in_file(f, at, size)) return -1;
        uint32_t mt = at, d;
        if (imfmt == 17) { d = at + 5; }
        else if (imfmt == 18) { d = at + 8; }
        else if (imfmt == 19 && big) { mt = big; d = at; }
        else return -1;
        /* small (17) and big (18, and 19's in the index) metrics begin alike: height, width, bearing x, bearing y, advance */
        m[0] = (int)r8(f, mt + 1); m[1] = (int)r8(f, mt); m[2] = (int8_t)r8(f, mt + 2); m[3] = (int8_t)r8(f, mt + 3); m[4] = (int)r8(f, mt + 4);
        *plen = r32(f, d);
        *png = d + 4;
        if (!in_file(f, *png, *plen)) return -1;
        return 0;
    }
    return -1;
}

int tt_advance(const struct tt_face *f, int gid, int px)
{
    if (!f || gid < 0 || gid >= f->nglyphs) return 0;
    if (f->ppem && !f->cff && !f->glyf) {
        uint32_t png, plen;
        int m[5];
        if (cbdt_find(f, gid, &png, &plen, m)) return div_round((int64_t)r16(f, f->hmtx) * px, f->upem);
        return div_round((int64_t)m[4] * px, f->ppem);
    }
    int i = gid < f->nhm ? gid : f->nhm - 1;
    return div_round((int64_t)r16(f, f->hmtx + 4 * (uint32_t)i) * px, f->upem);
}

/* ------------------------------------------------------------------ outlines into lines */
struct path {
    int32_t *seg;            /* x0 y0 x1 y1, 1/256 px, y down from the baseline */
    int n, cap, err;
    int64_t mul, div;        /* font units (16.16) to 1/256 px: v * mul / div */
    int32_t cx, cy, sx, sy;  /* current point, contour start (1/256 px) */
    int open;
    int32_t minx, miny, maxx, maxy;
};

static int32_t px_of(const struct path *p, int64_t v)
{
    int64_t a = v * p->mul;
    return (int32_t)(a >= 0 ? (a + p->div / 2) / p->div : -((-a + p->div / 2) / p->div));
}

static void seg_add(struct path *p, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    if (p->err) return;
    if (p->n == p->cap) {
        int nc = p->cap ? p->cap * 2 : 256;
        if (nc > (1 << 20)) { p->err = 1; return; }
        int32_t *s = krealloc(p->seg, (size_t)nc * 16);
        if (!s) { p->err = 1; return; }
        p->seg = s;
        p->cap = nc;
    }
    int32_t *s = p->seg + 4 * p->n++;
    s[0] = x0; s[1] = y0; s[2] = x1; s[3] = y1;
    if (x1 < p->minx) p->minx = x1;
    if (x1 > p->maxx) p->maxx = x1;
    if (y1 < p->miny) p->miny = y1;
    if (y1 > p->maxy) p->maxy = y1;
    if (x0 < p->minx) p->minx = x0;
    if (x0 > p->maxx) p->maxx = x0;
    if (y0 < p->miny) p->miny = y0;
    if (y0 > p->maxy) p->maxy = y0;
}

static void p_line_px(struct path *p, int32_t x, int32_t y)
{
    if (x != p->cx || y != p->cy) seg_add(p, p->cx, p->cy, x, y);
    p->cx = x;
    p->cy = y;
}

static void p_close(struct path *p)
{
    if (p->open) p_line_px(p, p->sx, p->sy);
    p->open = 0;
}

/* points are font units in 16.16, y up */
static void p_move(struct path *p, int64_t x, int64_t y)
{
    p_close(p);
    p->cx = p->sx = px_of(p, x);
    p->cy = p->sy = -px_of(p, y);
    p->open = 1;
}

static void p_line(struct path *p, int64_t x, int64_t y) { p_line_px(p, px_of(p, x), -px_of(p, y)); }

static int64_t iabs64(int64_t v) { return v < 0 ? -v : v; }

static int tt_isqrt(int64_t v)                               /* small values (the number of pieces of a curve) */
{
    if (v <= 0) return 0;
    if (v >= 4096) return 64;
    int r = 0;
    while ((int64_t)(r + 1) * (r + 1) <= v) r++;
    return r;
}

static void p_quad(struct path *p, int64_t x1, int64_t y1, int64_t x2, int64_t y2)
{
    int64_t ax = p->cx, ay = p->cy, bx = px_of(p, x1), by = -px_of(p, y1), cx = px_of(p, x2), cy = -px_of(p, y2);
    int64_t dd = iabs64(ax - 2 * bx + cx) + iabs64(ay - 2 * by + cy);
    int n = (int)tt_isqrt(dd / 100) + 1;
    if (n > 64) n = 64;
    int64_t nn = (int64_t)n * n;
    for (int i = 1; i <= n; i++) {
        int64_t u = n - i, t = i;
        int64_t x = (ax * u * u + 2 * bx * u * t + cx * t * t), y = (ay * u * u + 2 * by * u * t + cy * t * t);
        p_line_px(p, (int32_t)(x >= 0 ? (x + nn / 2) / nn : -((-x + nn / 2) / nn)), (int32_t)(y >= 0 ? (y + nn / 2) / nn : -((-y + nn / 2) / nn)));
    }
}

static void p_cubic(struct path *p, int64_t x1, int64_t y1, int64_t x2, int64_t y2, int64_t x3, int64_t y3)
{
    int64_t ax = p->cx, ay = p->cy, bx = px_of(p, x1), by = -px_of(p, y1), cx = px_of(p, x2), cy = -px_of(p, y2);
    int64_t dx = px_of(p, x3), dy = -px_of(p, y3);
    int64_t d1 = iabs64(ax - 2 * bx + cx) + iabs64(ay - 2 * by + cy), d2 = iabs64(bx - 2 * cx + dx) + iabs64(by - 2 * cy + dy);
    int64_t dd = d1 > d2 ? d1 : d2;
    int n = (int)tt_isqrt(dd / 34) + 1;
    if (n > 64) n = 64;
    int64_t n3 = (int64_t)n * n * n;
    for (int i = 1; i <= n; i++) {
        int64_t u = n - i, t = i;
        int64_t k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
        int64_t x = ax * k0 + bx * k1 + cx * k2 + dx * k3, y = ay * k0 + by * k1 + cy * k2 + dy * k3;
        p_line_px(p, (int32_t)(x >= 0 ? (x + n3 / 2) / n3 : -((-x + n3 / 2) / n3)), (int32_t)(y >= 0 ? (y + n3 / 2) / n3 : -((-y + n3 / 2) / n3)));
    }
}

/* ------------------------------------------------------------------ glyf */
struct xform { int64_t a, b, c, d, dx, dy; };            /* 16.16; x' = a x + c y + dx, y' = b x + d y + dy */

static void xf_pt(const struct xform *t, int64_t x, int64_t y, int64_t *ox, int64_t *oy)
{
    *ox = (t->a * x + t->c * y) / 65536 + t->dx;
    *oy = (t->b * x + t->d * y) / 65536 + t->dy;
}

static int glyf_range(const struct tt_face *f, int gid, uint32_t *at, uint32_t *len)
{
    if (gid < 0 || gid >= f->nglyphs) return -1;
    uint32_t a, b;
    if (f->locfmt == 0) { a = r16(f, f->loca + 2 * (uint32_t)gid) * 2; b = r16(f, f->loca + 2 * (uint32_t)gid + 2) * 2; }
    else { a = r32(f, f->loca + 4 * (uint32_t)gid); b = r32(f, f->loca + 4 * (uint32_t)gid + 4); }
    if (b < a || b > f->glyf_len) return -1;
    *at = f->glyf + a;
    *len = b - a;
    return 0;
}

static void glyf_outline(const struct tt_face *f, int gid, struct path *p, const struct xform *t, int depth)
{
    uint32_t g, len;
    if (depth > 8 || glyf_range(f, gid, &g, &len) || len < 10) return;
    int nc = s16(f, g);
    if (nc >= 0) {
        uint32_t ep = g + 10;
        int npts = nc ? (int)r16(f, ep + 2 * (uint32_t)(nc - 1)) + 1 : 0;
        if (npts <= 0 || npts > 20000) return;
        uint32_t ins = r16(f, ep + 2 * (uint32_t)nc), o = ep + 2 * (uint32_t)nc + 2 + ins;
        uint8_t *fl = kmalloc((size_t)npts * 9 + 8);
        if (!fl) { p->err = 1; return; }
        int32_t *xs = (int32_t *)(void *)(fl + ((npts + 3) & ~3)), *ys = xs + npts;
        for (int i = 0; i < npts;) {                         /* flags with their repeats */
            uint8_t v = (uint8_t)r8(f, o++);
            fl[i++] = v;
            if (v & 8) { int r = (int)r8(f, o++); while (r-- > 0 && i < npts) fl[i++] = v; }
        }
        int32_t v = 0;
        for (int i = 0; i < npts; i++) {
            if (fl[i] & 2) { int d = (int)r8(f, o++); v += fl[i] & 16 ? d : -d; }
            else if (!(fl[i] & 16)) { v += s16(f, o); o += 2; }
            xs[i] = v;
        }
        v = 0;
        for (int i = 0; i < npts; i++) {
            if (fl[i] & 4) { int d = (int)r8(f, o++); v += fl[i] & 32 ? d : -d; }
            else if (!(fl[i] & 32)) { v += s16(f, o); o += 2; }
            ys[i] = v;
        }
        int s = 0;
        for (int c = 0; c < nc; c++) {
            int e = (int)r16(f, ep + 2 * (uint32_t)c);
            if (e < s || e >= npts) break;
            int cnt = e - s + 1, st = -1;
            for (int k = s; k <= e; k++) if (fl[k] & 1) { st = k; break; }
            int64_t X, Y, ox = 0, oy = 0;
            int have_off = 0;
            if (st < 0) {                                    /* all off the curve: start between the last and the first */
                int64_t lx, ly, fx, fy;
                xf_pt(t, (int64_t)xs[e] << 16, (int64_t)ys[e] << 16, &lx, &ly);
                xf_pt(t, (int64_t)xs[s] << 16, (int64_t)ys[s] << 16, &fx, &fy);
                int64_t sx0 = (lx + fx) / 2, sy0 = (ly + fy) / 2;
                p_move(p, sx0, sy0);
                for (int k = s; k <= e; k++) {
                    xf_pt(t, (int64_t)xs[k] << 16, (int64_t)ys[k] << 16, &X, &Y);
                    if (have_off) p_quad(p, ox, oy, (ox + X) / 2, (oy + Y) / 2);
                    ox = X; oy = Y; have_off = 1;
                }
                p_quad(p, ox, oy, sx0, sy0);
            } else {
                xf_pt(t, (int64_t)xs[st] << 16, (int64_t)ys[st] << 16, &X, &Y);
                p_move(p, X, Y);
                for (int j = 1; j <= cnt; j++) {
                    int k = s + (st - s + j) % cnt;
                    xf_pt(t, (int64_t)xs[k] << 16, (int64_t)ys[k] << 16, &X, &Y);
                    if (fl[k] & 1) {
                        if (have_off) p_quad(p, ox, oy, X, Y);
                        else p_line(p, X, Y);
                        have_off = 0;
                    } else {
                        if (have_off) p_quad(p, ox, oy, (ox + X) / 2, (oy + Y) / 2);
                        ox = X; oy = Y; have_off = 1;
                    }
                }
            }
            p_close(p);
            s = e + 1;
        }
        kmfree(fl);
        return;
    }
    /* composite: components, each with its own offset and matrix */
    uint32_t o = g + 10;
    for (int guard = 0; guard < 64; guard++) {
        uint32_t flags = r16(f, o), cg = r16(f, o + 2);
        o += 4;
        int64_t a1, a2;
        if (flags & 1) { a1 = s16(f, o); a2 = s16(f, o + 2); o += 4; }
        else { a1 = (int8_t)r8(f, o); a2 = (int8_t)r8(f, o + 1); o += 2; }
        int64_t ma = 65536, mb = 0, mc = 0, md = 65536;
        if (flags & 8) { ma = md = (int64_t)s16(f, o) * 4; o += 2; }
        else if (flags & 0x40) { ma = (int64_t)s16(f, o) * 4; md = (int64_t)s16(f, o + 2) * 4; o += 4; }
        else if (flags & 0x80) { ma = (int64_t)s16(f, o) * 4; mb = (int64_t)s16(f, o + 2) * 4; mc = (int64_t)s16(f, o + 4) * 4; md = (int64_t)s16(f, o + 6) * 4; o += 8; }
        struct xform c;
        int64_t ox = 0, oy = 0;
        if (flags & 2) { ox = a1 << 16; oy = a2 << 16; }     /* point matching (not x/y values) is not done */
        c.a = (t->a * ma + t->c * mb) / 65536;
        c.b = (t->b * ma + t->d * mb) / 65536;
        c.c = (t->a * mc + t->c * md) / 65536;
        c.d = (t->b * mc + t->d * md) / 65536;
        c.dx = (t->a * ox + t->c * oy) / 65536 + t->dx;
        c.dy = (t->b * ox + t->d * oy) / 65536 + t->dy;
        glyf_outline(f, (int)cg, p, &c, depth + 1);
        if (!(flags & 0x20)) break;
    }
}

/* ------------------------------------------------------------------ CFF charstrings */
struct cs {
    const struct tt_face *f;
    struct path *p;
    int32_t st[48];
    int sp, nstems, width_done, done, depth;
    int64_t x, y;                                            /* 16.16 */
    uint32_t ls_off, ls_data; int ls_n, ls_os;
};

static int subr_bias(int n) { return n < 1240 ? 107 : n < 33900 ? 1131 : 32768; }

static void cs_rline(struct cs *c, int32_t dx, int32_t dy)
{
    c->x += dx; c->y += dy;
    p_line(c->p, c->x, c->y);
}

static void cs_rcurve(struct cs *c, int32_t dx1, int32_t dy1, int32_t dx2, int32_t dy2, int32_t dx3, int32_t dy3)
{
    int64_t x1 = c->x + dx1, y1 = c->y + dy1, x2 = x1 + dx2, y2 = y1 + dy2, x3 = x2 + dx3, y3 = y2 + dy3;
    p_cubic(c->p, x1, y1, x2, y2, x3, y3);
    c->x = x3; c->y = y3;
}

static void cs_move(struct cs *c, int32_t dx, int32_t dy)
{
    c->x += dx; c->y += dy;
    p_move(c->p, c->x, c->y);
}

/* the width before the first stack-clearing operator: drop it (`args` = what the operator takes; -1: an even count) */
static int cs_width(struct cs *c, int args)
{
    if (c->width_done) return 0;
    c->width_done = 1;
    int extra = args < 0 ? (c->sp & 1) : c->sp > args;
    return extra ? 1 : 0;
}

static int cs_run(struct cs *c, uint32_t o, uint32_t len)
{
    const struct tt_face *f = c->f;
    uint32_t e = o + len;
    if (++c->depth > 10) return -1;
    while (o < e && !c->done) {
        int b0 = (int)r8(f, o++);
        if (b0 >= 32 || b0 == 28) {                          /* a number */
            int32_t v;
            if (b0 == 28) { v = (int32_t)(int16_t)r16(f, o) << 16; o += 2; }
            else if (b0 <= 246) v = (int32_t)(b0 - 139) << 16;
            else if (b0 <= 250) { v = (int32_t)((b0 - 247) * 256 + (int)r8(f, o) + 108) << 16; o++; }
            else if (b0 <= 254) { v = (int32_t)(-(b0 - 251) * 256 - (int)r8(f, o) - 108) << 16; o++; }
            else { v = (int32_t)r32(f, o); o += 4; }
            if (c->sp >= 48) return -1;
            c->st[c->sp++] = v;
            continue;
        }
        int32_t *s = c->st;
        int i = 0, sp = c->sp;
        switch (b0) {
        case 1: case 3: case 18: case 23:                    /* hstem vstem hstemhm vstemhm */
            i = cs_width(c, -1);
            c->nstems += (sp - i) / 2;
            break;
        case 19: case 20:                                    /* hintmask cntrmask (a vstem may come first) */
            i = cs_width(c, -1);
            c->nstems += (sp - i) / 2;
            o += (uint32_t)(c->nstems + 7) / 8;
            break;
        case 21:                                             /* rmoveto */
            i = cs_width(c, 2);
            if (sp - i < 2) return -1;
            cs_move(c, s[i], s[i + 1]);
            break;
        case 22:                                             /* hmoveto */
            i = cs_width(c, 1);
            if (sp - i < 1) return -1;
            cs_move(c, s[i], 0);
            break;
        case 4:                                              /* vmoveto */
            i = cs_width(c, 1);
            if (sp - i < 1) return -1;
            cs_move(c, 0, s[i]);
            break;
        case 5:                                              /* rlineto */
            for (; i + 1 < sp; i += 2) cs_rline(c, s[i], s[i + 1]);
            break;
        case 6: case 7: {                                    /* hlineto vlineto: alternating */
            int h = b0 == 6;
            for (; i < sp; i++, h = !h) { if (h) cs_rline(c, s[i], 0); else cs_rline(c, 0, s[i]); }
            break;
        }
        case 8:                                              /* rrcurveto */
            for (; i + 5 < sp; i += 6) cs_rcurve(c, s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5]);
            break;
        case 24:                                             /* rcurveline */
            if (sp < 8) return -1;
            for (; i + 5 < sp - 2; i += 6) cs_rcurve(c, s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5]);
            cs_rline(c, s[i], s[i + 1]);
            break;
        case 25:                                             /* rlinecurve */
            if (sp < 8) return -1;
            for (; i + 1 < sp - 6; i += 2) cs_rline(c, s[i], s[i + 1]);
            cs_rcurve(c, s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5]);
            break;
        case 26: case 27: {                                  /* vvcurveto hhcurveto */
            int32_t d = 0;
            if (sp & 1) d = s[i++];
            for (; i + 3 < sp; i += 4, d = 0) {
                if (b0 == 27) cs_rcurve(c, s[i], d, s[i + 1], s[i + 2], s[i + 3], 0);
                else cs_rcurve(c, d, s[i], s[i + 1], s[i + 2], 0, s[i + 3]);
            }
            break;
        }
        case 30: case 31: {                                  /* vhcurveto hvcurveto: alternating */
            int h = b0 == 31;
            for (; i + 3 < sp; i += 4, h = !h) {
                int32_t last = sp - i == 5 ? s[i + 4] : 0;
                if (h) cs_rcurve(c, s[i], 0, s[i + 1], s[i + 2], last, s[i + 3]);
                else cs_rcurve(c, 0, s[i], s[i + 1], s[i + 2], s[i + 3], last);
            }
            break;
        }
        case 10: case 29: {                                  /* callsubr callgsubr */
            if (sp < 1) return -1;
            int idx = (s[sp - 1] >> 16);
            c->sp--;
            uint32_t at, l;
            int r;
            if (b0 == 10) r = cff_item(f, c->ls_off, c->ls_data, c->ls_n, c->ls_os, idx + subr_bias(c->ls_n), &at, &l);
            else r = cff_item(f, f->gs_off, f->gs_data, f->gs_n, f->gs_os, idx + subr_bias(f->gs_n), &at, &l);
            if (r || cs_run(c, at, l)) return -1;
            continue;                                        /* the stack stays */
        }
        case 11:                                             /* return */
            c->depth--;
            return 0;
        case 14:                                             /* endchar (seac's accent is not drawn) */
            cs_width(c, 0);
            p_close(c->p);
            c->done = 1;
            break;
        case 12: {
            int b1 = (int)r8(f, o++);
            if (b1 == 35 && sp >= 13) {                      /* flex */
                cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], s[5]);
                cs_rcurve(c, s[6], s[7], s[8], s[9], s[10], s[11]);
            } else if (b1 == 34 && sp >= 7) {                /* hflex */
                cs_rcurve(c, s[0], 0, s[1], s[2], s[3], 0);
                cs_rcurve(c, s[4], 0, s[5], -s[2], s[6], 0);
            } else if (b1 == 36 && sp >= 9) {                /* hflex1 */
                cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], 0);
                cs_rcurve(c, s[5], 0, s[6], s[7], s[8], -(s[1] + s[3] + s[7]));
            } else if (b1 == 37 && sp >= 11) {               /* flex1 */
                int64_t dx = (int64_t)s[0] + s[2] + s[4] + s[6] + s[8], dy = (int64_t)s[1] + s[3] + s[5] + s[7] + s[9];
                int32_t dx6 = s[10], dy6 = s[10];
                if (iabs64(dx) > iabs64(dy)) dy6 = (int32_t)-dy;
                else dx6 = (int32_t)-dx;
                cs_rcurve(c, s[0], s[1], s[2], s[3], s[4], s[5]);
                cs_rcurve(c, s[6], s[7], s[8], s[9], dx6, dy6);
            }
            break;                                           /* the arithmetic operators are not used by fonts today */
        }
        default:
            break;
        }
        c->sp = 0;
    }
    c->depth--;
    return 0;
}

static void cff_outline(const struct tt_face *f, int gid, struct path *p)
{
    uint32_t at, len;
    if (cff_item(f, f->cs_off, f->cs_data, f->cs_n, f->cs_os, gid, &at, &len)) return;
    struct cs c;
    memset(&c, 0, sizeof c);
    c.f = f;
    c.p = p;
    c.ls_off = f->ls_off; c.ls_data = f->ls_data; c.ls_n = f->ls_n; c.ls_os = f->ls_os;
    if (f->fda_n) {                                          /* CID-keyed: the glyph's Font DICT gives the subrs */
        int fd = 0;
        uint32_t fs = f->fdsel;
        int fmt = (int)r8(f, fs);
        if (fmt == 0) fd = (int)r8(f, fs + 1 + (uint32_t)gid);
        else if (fmt == 3) {
            int nr = (int)r16(f, fs + 1);
            for (int k = 0; k < nr; k++) {
                uint32_t first = r16(f, fs + 3 + 3 * (uint32_t)k), next = r16(f, fs + 6 + 3 * (uint32_t)k);
                if ((uint32_t)gid >= first && (uint32_t)gid < next) { fd = (int)r8(f, fs + 5 + 3 * (uint32_t)k); break; }
            }
        }
        uint32_t fdo, fdl;
        int32_t a[2];
        c.ls_n = 0;
        if (!cff_item(f, f->fda_off, f->fda_data, f->fda_n, f->fda_os, fd, &fdo, &fdl) && cff_dict(f, fdo, fdl, 18, a, 2) == 2)
            cff_private(f, f->cff_base + (uint32_t)a[1], (uint32_t)a[0], &c.ls_off, &c.ls_data, &c.ls_n, &c.ls_os);
    }
    cs_run(&c, at, len);
    p_close(p);
}

/* ------------------------------------------------------------------ coverage */
static const uint8_t gamma09[256] = {                        /* tools/mkfont.py's GAMMA: 255 * (v / 255) ** 0.9 */
    0,2,3,5,6,7,9,10,11,13,14,15,16,18,19,20,21,22,23,25,26,27,28,29,30,32,33,34,35,36,37,38,
    39,40,42,43,44,45,46,47,48,49,50,51,52,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,
    73,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,
    106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,126,127,128,129,130,131,132,133,134,135,136,
    137,138,139,140,141,142,143,144,145,146,147,148,149,150,151,152,152,153,154,155,156,157,158,159,160,161,162,163,164,165,166,167,
    168,169,170,170,171,172,173,174,175,176,177,178,179,180,181,182,183,184,185,185,186,187,188,189,190,191,192,193,194,195,196,197,
    198,198,199,200,201,202,203,204,205,206,207,208,209,210,210,211,212,213,214,215,216,217,218,219,220,221,221,222,223,224,225,226,
    227,228,229,230,231,231,232,233,234,235,236,237,238,239,240,241,241,242,243,244,245,246,247,248,249,250,250,251,252,253,254,255,
};

struct cells { int32_t *cover, *area; int w, h, cw; };    /* cw = w + 2: column 0 gathers what lies left of the bitmap */

static int64_t fdiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

static void cell_add(struct cells *r, int row, int64_t cx, int64_t fx0, int64_t fx1, int64_t dy)
{
    if (cx >= r->w) return;                                  /* right of every pixel: changes none */
    if (cx < -1) cx = -1;
    int i = row * r->cw + (int)cx + 1;
    r->cover[i] += (int32_t)dy;
    r->area[i] += (int32_t)(dy * (fx0 + fx1));
}

/* a piece of a line inside one row (y relative to the row's top, 0..256): split where it crosses cell edges */
static void cell_row(struct cells *r, int row, int64_t xa, int64_t ya, int64_t xb, int64_t yb)
{
    if (row < 0 || row >= r->h || ya == yb) return;
    int64_t dx = xb - xa, dy = yb - ya, x = xa, y = ya;
    for (int guard = 0; guard < 100000; guard++) {
        int64_t cx = dx < 0 ? fdiv(x - 1, 256) : fdiv(x, 256), nx, ny;
        int last;
        if (dx > 0) { int64_t edge = (cx + 1) * 256; last = xb <= edge; nx = last ? xb : edge; }
        else if (dx < 0) { int64_t edge = cx * 256; last = xb >= edge; nx = last ? xb : edge; }
        else { last = 1; nx = xb; }
        ny = last ? yb : ya + dy * (nx - xa) / dx;
        cell_add(r, row, cx, x - cx * 256, nx - cx * 256, ny - y);
        if (last) break;
        x = nx;
        y = ny;
    }
}

static void cell_line(struct cells *r, int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
    if (y0 == y1) return;
    int64_t dx = x1 - x0, dy = y1 - y0, xa = x0, ya = y0;
    int down = dy > 0;
    for (int guard = 0; guard < 100000 && ya != y1; guard++) {
        int64_t row = down ? fdiv(ya, 256) : fdiv(ya - 1, 256);
        int64_t edge = down ? (row + 1) * 256 : row * 256;
        int64_t yb = down ? (y1 < edge ? y1 : edge) : (y1 > edge ? y1 : edge);
        int64_t xb = yb == y1 ? x1 : x0 + dx * (yb - y0) / dy;
        cell_row(r, (int)row, xa, ya - row * 256, xb, yb - row * 256);
        xa = xb;
        ya = yb;
    }
}

static int rasterize(struct path *p, int bold, struct tt_bitmap *out)
{
    memset(out, 0, sizeof *out);
    if (p->err) return -12;
    if (!p->n) return 0;                                     /* a space */
    int x0 = (int)fdiv(p->minx, 256), y0 = (int)fdiv(p->miny, 256);
    int x1 = (int)fdiv(p->maxx + 255, 256), y1 = (int)fdiv(p->maxy + 255, 256);
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return 0;
    if (w > 1024 || h > 1024) return -27;                    /* EFBIG */
    struct cells r;
    r.w = w; r.h = h; r.cw = w + 2;
    size_t nc = (size_t)r.cw * (size_t)h;
    r.cover = kzalloc(nc * 8);
    if (!r.cover) return -12;
    r.area = r.cover + nc;
    for (int i = 0; i < p->n; i++) {
        const int32_t *s = p->seg + 4 * i;
        cell_line(&r, (int64_t)s[0] - x0 * 256, (int64_t)s[1] - y0 * 256, (int64_t)s[2] - x0 * 256, (int64_t)s[3] - y0 * 256);
    }
    int ow = w + (bold ? 1 : 0);
    uint8_t *cov = kzalloc((size_t)ow * (size_t)h);
    if (!cov) { kmfree(r.cover); return -12; }
    for (int y = 0; y < h; y++) {
        const int32_t *cv = r.cover + y * r.cw, *ar = r.area + y * r.cw;
        int64_t run = (int64_t)cv[0] * 256;
        uint8_t *o = cov + (size_t)y * (size_t)ow;
        for (int x = 0; x < w; x++) {
            int64_t v = run + (int64_t)cv[x + 1] * 256 - ar[x + 1] / 2;
            run += (int64_t)cv[x + 1] * 256;
            if (v < 0) v = -v;
            int a = (int)(v * 255 / 65536);
            o[x] = gamma09[a > 255 ? 255 : a];
        }
        if (bold)                                            /* a pixel heavier: the darker of each pixel and its left one */
            for (int x = ow - 1; x > 0; x--) if (o[x - 1] > o[x]) o[x] = o[x - 1];
    }
    kmfree(r.cover);
    out->w = ow;
    out->h = h;
    out->bx = x0;
    out->by = y0;
    out->cov = cov;
    return 0;
}

/* ------------------------------------------------------------------ colour bitmaps */
static int render_cbdt(const struct tt_face *f, int gid, int px, struct tt_bitmap *out)
{
    uint32_t png, plen;
    int m[5];
    if (cbdt_find(f, gid, &png, &plen, m)) return -2;
    struct image img;
    memset(&img, 0, sizeof img);
    if (br_png_decode(f->d + png, plen, &img) || !img.px || img.w <= 0 || img.h <= 0) { kmfree(img.px); return -22; }
    int sw = img.w, sh = img.h, pp = f->ppem;
    int tw = div_round((int64_t)sw * px, pp), th = div_round((int64_t)sh * px, pp);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if (tw > 512 || th > 512) { kmfree(img.px); return -27; }
    uint32_t *o = kmalloc((size_t)tw * (size_t)th * 4);
    if (!o) { kmfree(img.px); return -12; }
    for (int ty = 0; ty < th; ty++) {                        /* each target pixel: the mean of its source pixels, premultiplied */
        int ya = ty * sh / th, yb = (ty + 1) * sh / th;
        if (yb <= ya) yb = ya + 1;
        for (int tx = 0; tx < tw; tx++) {
            int xa = tx * sw / tw, xb = (tx + 1) * sw / tw;
            if (xb <= xa) xb = xa + 1;
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = ya; y < yb && y < sh; y++) {
                const uint32_t *row = img.px + (size_t)y * (size_t)img.stride;
                for (int x = xa; x < xb && x < sw; x++) {
                    uint32_t v = row[x], a = v >> 24;
                    sa += a;
                    sr += (v >> 16 & 255) * a;
                    sg += (v >> 8 & 255) * a;
                    sb += (v & 255) * a;
                    cnt++;
                }
            }
            uint32_t pxv = 0;
            if (cnt && sa) {
                uint32_t a = (sa + cnt / 2) / cnt;
                pxv = a << 24 | ((sr + sa / 2) / sa) << 16 | ((sg + sa / 2) / sa) << 8 | ((sb + sa / 2) / sa);
            }
            o[(size_t)ty * (size_t)tw + (size_t)tx] = pxv;
        }
    }
    kmfree(img.px);                                          /* (image_free is image.c's, which dv-recovery does not link) */
    memset(out, 0, sizeof *out);
    out->w = tw;
    out->h = th;
    out->bx = div_round((int64_t)m[2] * px, pp);
    out->by = -div_round((int64_t)m[3] * px, pp);
    out->adv = div_round((int64_t)m[4] * px, pp);
    out->color = 1;
    out->px = o;
    return 0;
}

int tt_render(const struct tt_face *f, int gid, int px, int bold, struct tt_bitmap *out)
{
    memset(out, 0, sizeof *out);
    if (!f || gid < 0 || gid >= f->nglyphs || px < 1 || px > 512) return -22;
    if (tt_is_color(f)) return render_cbdt(f, gid, px, out);
    struct path p;
    memset(&p, 0, sizeof p);
    p.mul = (int64_t)px * 256;
    p.div = (int64_t)f->upem * 65536;
    p.minx = p.miny = 0x7FFFFFFF;
    p.maxx = p.maxy = -0x7FFFFFFF;
    if (f->cff) cff_outline(f, gid, &p);
    else {
        struct xform t = { 65536, 0, 0, 65536, 0, 0 };
        glyf_outline(f, gid, &p, &t, 0);
        p_close(&p);
    }
    int e = rasterize(&p, bold, out);
    kmfree(p.seg);
    out->adv = tt_advance(f, gid, px) + (bold ? 1 : 0);
    return e;
}

void tt_bitmap_free(struct tt_bitmap *b)
{
    if (!b) return;
    kmfree(b->cov);
    kmfree(b->px);
    b->cov = 0;
    b->px = 0;
}

/* ------------------------------------------------------------------ GSUB ligatures */
static int cov_index(const struct tt_face *f, uint32_t c, int g)
{
    int fmt = (int)r16(f, c), n = (int)r16(f, c + 2);
    if (fmt == 1) {
        int lo = 0, hi = n;
        while (lo < hi) {
            int mid = (lo + hi) / 2, v = (int)r16(f, c + 4 + 2 * (uint32_t)mid);
            if (v == g) return mid;
            if (v < g) lo = mid + 1;
            else hi = mid;
        }
    } else if (fmt == 2) {
        int lo = 0, hi = n;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            uint32_t r = c + 4 + 6 * (uint32_t)mid;
            int s = (int)r16(f, r), e = (int)r16(f, r + 2);
            if (g < s) hi = mid;
            else if (g > e) lo = mid + 1;
            else return (int)r16(f, r + 4) + g - s;
        }
    }
    return -1;
}

static int liga_sub(const struct tt_face *f, uint32_t st, uint16_t *g, uint8_t *src, int n)
{
    uint32_t cov = st + r16(f, st + 2);
    int nsets = (int)r16(f, st + 4);
    for (int i = 0; i < n; i++) {
        int ci = cov_index(f, cov, g[i]);
        if (ci < 0 || ci >= nsets) continue;
        uint32_t ls = st + r16(f, st + 6 + 2 * (uint32_t)ci);
        int cnt = (int)r16(f, ls);
        for (int q = 0; q < cnt; q++) {
            uint32_t lg = ls + r16(f, ls + 2 + 2 * (uint32_t)q);
            int comp = (int)r16(f, lg + 2), z;
            if (comp < 1 || i + comp > n) continue;
            for (z = 1; z < comp; z++) if (g[i + z] != r16(f, lg + 4 + 2 * (uint32_t)(z - 1))) break;
            if (z < comp) continue;
            g[i] = (uint16_t)r16(f, lg);
            for (int k = i + 1; k + comp - 1 < n; k++) {
                g[k] = g[k + comp - 1];
                if (src) src[k] = src[k + comp - 1];
            }
            n -= comp - 1;
            break;
        }
    }
    return n;
}

int tt_liga(const struct tt_face *f, uint16_t *g, uint8_t *src, int n)
{
    if (!f || !f->gsub || n < 2) return n;
    uint32_t gs = f->gsub, fl = gs + r16(f, gs + 6), ll = gs + r16(f, gs + 8);
    int nl = (int)r16(f, ll), nf = (int)r16(f, fl);
    uint8_t want[512];
    memset(want, 0, sizeof want);
    for (int k = 0; k < nf; k++) {                           /* the lookups of ccmp, liga, rlig */
        uint32_t tag = r32(f, fl + 2 + 6 * (uint32_t)k), fo = fl + r16(f, fl + 6 + 6 * (uint32_t)k);
        if (tag != TAG('c', 'c', 'm', 'p') && tag != TAG('l', 'i', 'g', 'a') && tag != TAG('r', 'l', 'i', 'g')) continue;
        int cnt = (int)r16(f, fo + 2);
        for (int i = 0; i < cnt; i++) { int li = (int)r16(f, fo + 4 + 2 * (uint32_t)i); if (li < 4096) want[li >> 3] |= (uint8_t)(1 << (li & 7)); }
    }
    for (int li = 0; li < nl && li < 4096; li++) {
        if (!(want[li >> 3] & (1 << (li & 7)))) continue;
        uint32_t lo = ll + r16(f, ll + 2 + 2 * (uint32_t)li);
        int type = (int)r16(f, lo), ns = (int)r16(f, lo + 4);
        for (int k = 0; k < ns; k++) {
            uint32_t st = lo + r16(f, lo + 6 + 2 * (uint32_t)k);
            int t = type;
            if (t == 7) { t = (int)r16(f, st + 2); st += r32(f, st + 4); }
            if (t == 4 && r16(f, st) == 1) n = liga_sub(f, st, g, src, n);
        }
    }
    return n;
}
