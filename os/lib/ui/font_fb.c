/* font_fb.c -- the toolkit's fallback chain (docs/fonts.md): for a character the interface face lacks,
 * the first installed font that has it, by coverage (cmap); for an emoji (and what joins it) the colour emoji font.
 *
 * The chain: /etc/devios/fonts.conf (this computer's own), else /usr/share/devios/fonts.conf (package data-fonts),
 * else the list built in below, which is the same.  One font per line, in the order they are tried:
 *     [mono] [bold] [emoji] PATH [INDEX]      mono: only for monospace faces; bold: only for bold faces;
 *                                             emoji: the colour emoji font; INDEX: the face in a .ttc (default 0)
 *     scan DIR                                the other fonts in DIR and its folders, by name, after the listed ones
 * A file that is not there is skipped.  Fonts are opened (mapped) when a character first needs them, once per program.
 *
 * Clusters (fx_cluster_end): what is measured, drawn and cut as one character: a code point with its combining marks,
 * variation selectors, emoji skin tones, ZWJ joins and tags, a pair of regional indicators (a flag), CR LF.
 * Drawn (fx_resolve): an emoji cluster (an emoji by default, or with U+FE0F, a keycap, a skin tone, a ZWJ sequence, a
 * flag; not with U+FE0E) from the emoji font through its GSUB ligatures, else piece by piece: the face's own glyph,
 * else the chain's, else the emoji font's, else a box; joiners, variation selectors and tags draw nothing.  No
 * shaping: Arabic, Indic and Thai text is drawn left to right with each character's own glyph (docs/fonts.md).
 *
 * Caches: which font draws a code point (per face kind: regular, bold, mono, mono bold), and the drawn glyphs
 * (FIFO, at most GC_N glyphs and GC_BUDGET bytes).  One lock: ui_gfx.c holds it while it copies a glyph. */
#include "font_tt.h"
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

#define FB_MAX     48
#define FBQ_MONO   1
#define FBQ_BOLD   2
#define FBQ_EMOJI  4
#define FBQ_SCAN   8
#define GC_N       1024                  /* drawn glyphs kept at most */
#define GC_HASH    512
#define GC_BUDGET  (3u << 20)            /* and their bytes */
#define CP_CACHE   2048

struct fb_font {
    char path[120];
    int index;
    uint8_t qual;
    int8_t state;                        /* 0 not tried, 1 open, -1 not usable */
    uint8_t isbold;
    struct tt_face *face;
};

static struct fb_font fb[FB_MAX];
static int fb_n, fb_loaded;
static struct dv_mutex fb_mx;

static const char fb_builtin[] =
    "mono bold /usr/share/fonts/noto/NotoSansMono-Bold.ttf\n"
    "mono      /usr/share/fonts/noto/NotoSansMono-Regular.ttf\n"
    "bold      /usr/share/fonts/noto/NotoSans-Bold.ttf\n"
    "          /usr/share/fonts/noto/NotoSans-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansSymbols-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansMath-Regular.ttf\n"
    "mono      /usr/share/fonts/noto/NotoSansCJK-Regular.ttc 7\n"
    "bold      /usr/share/fonts/noto/NotoSansCJK-Bold.ttc 2\n"
    "          /usr/share/fonts/noto/NotoSansCJK-Regular.ttc 2\n"
    "bold      /usr/share/fonts/noto/NotoSansArabic-Bold.ttf\n"
    "          /usr/share/fonts/noto/NotoSansArabic-Regular.ttf\n"
    "bold      /usr/share/fonts/noto/NotoSansHebrew-Bold.ttf\n"
    "          /usr/share/fonts/noto/NotoSansHebrew-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansThai-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansDevanagari-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansBengali-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansTamil-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansArmenian-Regular.ttf\n"
    "          /usr/share/fonts/noto/NotoSansGeorgian-Regular.ttf\n"
    "emoji     /usr/share/fonts/noto/NotoColorEmoji.ttf\n"
    "emoji     /usr/lib/dv-debian/fonts/NotoColorEmoji.ttf\n"
    "scan      /usr/share/fonts\n";

/* ------------------------------------------------------------------ the list */
static int listed(const char *path, int index)
{
    for (int i = 0; i < fb_n; i++) if (fb[i].index == index && !strcmp(fb[i].path, path)) return 1;
    return 0;
}

static void add_font(const char *path, int index, int qual)
{
    if (fb_n >= FB_MAX || strlen(path) >= sizeof fb[0].path || listed(path, index)) return;
    struct fb_font *e = &fb[fb_n++];
    memset(e, 0, sizeof *e);
    strlcpy(e->path, path, sizeof e->path);
    e->index = index;
    e->qual = (uint8_t)qual;
}

static int ends_with(const char *s, const char *t)
{
    size_t a = strlen(s), b = strlen(t);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) if (k_tolower(s[a - b + i]) != t[i]) return 0;
    return 1;
}

/* a font file that is a family's plain face: .ttf .otf .ttc, not bold, italic, light ... */
static int plain_face(const char *name)
{
    static const char *const style[] = { "Bold", "Italic", "Light", "Thin", "Black", "Medium", "Condensed", "Oblique",
                                         "Semi", "Extra", "Heavy", "Narrow", "Display" };
    if (!ends_with(name, ".ttf") && !ends_with(name, ".otf") && !ends_with(name, ".ttc")) return 0;
    for (unsigned i = 0; i < sizeof style / sizeof style[0]; i++) if (strstr(name, style[i])) return 0;
    return 1;
}

struct scanned { char p[120]; };

static int cmp_scan(const void *a, const void *b) { return strcmp(((const struct scanned *)a)->p, ((const struct scanned *)b)->p); }

static void scan_dir(const char *dir)
{
    struct scanned *got = kmalloc(sizeof *got * FB_MAX);
    if (!got) return;
    int n = 0;
    char sub[8][120];
    int nsub = 0, e = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY, 0, &e);
    struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) == 1) {
        if (de.name[0] == '.') continue;
        if (de.type == VFS_DT_DIR) {
            if (nsub < 8) ksnprintf(sub[nsub++], sizeof sub[0], "%s/%s", dir, de.name);
        } else if (plain_face(de.name) && n < FB_MAX)
            ksnprintf(got[n++].p, sizeof got[0].p, "%s/%s", dir, de.name);
    }
    if (d) vfs_close(d);
    for (int s = 0; s < nsub; s++) {
        d = vfs_open(sub[s], O_RDONLY, 0, &e);
        while (d && vfs_readdir(d, &de) == 1)
            if (de.name[0] != '.' && de.type != VFS_DT_DIR && plain_face(de.name) && n < FB_MAX)
                ksnprintf(got[n++].p, sizeof got[0].p, "%s/%s", sub[s], de.name);
        if (d) vfs_close(d);
    }
    if (n > 1) kqsort(got, (size_t)n, sizeof *got, cmp_scan);
    for (int i = 0; i < n; i++) if (!strstr(got[i].p, "Emoji")) add_font(got[i].p, 0, FBQ_SCAN);
    kmfree(got);
}

static void parse_conf(const char *t)
{
    while (*t) {
        const char *e = strchr(t, '\n');
        size_t len = e ? (size_t)(e - t) : strlen(t);
        char ln[200];
        if (len >= sizeof ln) len = sizeof ln - 1;
        memcpy(ln, t, len);
        ln[len] = 0;
        t += len + (e ? 1 : 0);
        char *h = strchr(ln, '#');
        if (h) *h = 0;
        char *w[6];
        int nw = 0;
        for (char *p = ln; *p && nw < 6;) {
            while (*p == ' ' || *p == '\t' || *p == '\r') p++;
            if (!*p) break;
            w[nw++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
            if (*p) *p++ = 0;
        }
        if (nw == 2 && !strcmp(w[0], "scan")) { scan_dir(w[1]); continue; }
        int q = 0, i = 0;
        for (; i < nw && w[i][0] != '/'; i++) {
            if (!strcmp(w[i], "mono")) q |= FBQ_MONO;
            else if (!strcmp(w[i], "bold")) q |= FBQ_BOLD;
            else if (!strcmp(w[i], "emoji")) q |= FBQ_EMOJI;
        }
        if (i >= nw) continue;
        int index = 0;
        if (i + 1 < nw) index = (int)kstrtol(w[i + 1], 0, 10);
        add_font(w[i], index, q);
    }
}

static void load_conf(void)
{
    if (fb_loaded) return;
    fb_loaded = 1;
    void *data = 0;
    size_t len = 0;
    const char *env = 0;
#ifdef UI_BACKEND_WAYLAND
    env = dv_getenv("DV_FONTS_CONF");                        /* a test's own list */
#endif
    if ((env && !vfs_read_all(env, &data, &len, 65536)) || !vfs_read_all("/etc/devios/fonts.conf", &data, &len, 65536) ||
        !vfs_read_all("/usr/share/devios/fonts.conf", &data, &len, 65536)) {
        parse_conf((const char *)data);
        kmfree(data);
    } else parse_conf(fb_builtin);
}

static struct tt_face *slot_face(int s)
{
    if (s < 1 || s > fb_n) return 0;
    struct fb_font *e = &fb[s - 1];
    if (!e->state) {
        e->face = tt_open(e->path, e->index);
        e->state = e->face ? 1 : -1;
        if (e->face) e->isbold = (uint8_t)((e->qual & FBQ_BOLD) || tt_is_bold(e->face));
    }
    return e->state > 0 ? e->face : 0;
}

/* ------------------------------------------------------------------ which font has a code point */
static struct { uint32_t key; uint8_t slot; uint16_t gid; } cpc[CP_CACHE];

static int face_class(const struct font *f) { return (f->flags & FONT_MONO ? 1 : 0) | (f->flags & (FONT_BOLD | 0x80) ? 2 : 0); }

static int chain_find(uint32_t cp, int cls, int *gid)
{
    uint32_t key = (cp << 2 | (uint32_t)cls) + 1, h = (key * 2654435761u) >> 21 & (CP_CACHE - 1);
    if (cpc[h].key == key) { *gid = cpc[h].gid; return cpc[h].slot; }
    int slot = 0, g = 0;
    for (int pass = 0; pass < 2 && !slot; pass++)            /* the text fonts, then the emoji fonts */
        for (int s = 1; s <= fb_n; s++) {
            struct fb_font *e = &fb[s - 1];
            if (!(e->qual & FBQ_EMOJI) != !pass) continue;
            if (((e->qual & FBQ_MONO) && !(cls & 1)) || ((e->qual & FBQ_BOLD) && !(cls & 2))) continue;
            struct tt_face *t = slot_face(s);
            if (t && (g = tt_glyph(t, cp)) > 0) { slot = s; break; }
        }
    cpc[h].key = key;
    cpc[h].slot = (uint8_t)slot;
    cpc[h].gid = (uint16_t)(slot ? g : 0);
    *gid = slot ? g : 0;
    return slot;
}

static int emoji_slot(void)
{
    for (int s = 1; s <= fb_n; s++) if ((fb[s - 1].qual & FBQ_EMOJI) && slot_face(s)) return s;
    return 0;
}

/* ------------------------------------------------------------------ clusters */
static int in(uint32_t c, uint32_t a, uint32_t b) { return c >= a && c <= b; }

/* joins the character before it: combining marks, Indic and Thai vowel signs, variation selectors, skin tones, tags */
static int is_extend(uint32_t c)
{
    if (c < 0x300) return 0;
    return in(c, 0x300, 0x36F) || in(c, 0x483, 0x489) || in(c, 0x591, 0x5BD) || c == 0x5BF || in(c, 0x5C1, 0x5C2) ||
           in(c, 0x5C4, 0x5C5) || c == 0x5C7 || in(c, 0x610, 0x61A) || in(c, 0x64B, 0x65F) || c == 0x670 ||
           in(c, 0x6D6, 0x6DC) || in(c, 0x6DF, 0x6E4) || in(c, 0x6E7, 0x6E8) || in(c, 0x6EA, 0x6ED) ||
           in(c, 0x900, 0x903) || (in(c, 0x93A, 0x94F) && c != 0x93D) || in(c, 0x951, 0x957) || in(c, 0x962, 0x963) ||
           in(c, 0x981, 0x983) || c == 0x9BC || (in(c, 0x9BE, 0x9CD) && c != 0x9CE) || c == 0x9D7 || in(c, 0x9E2, 0x9E3) ||
           in(c, 0xB82, 0xB83) || in(c, 0xBBE, 0xBCD) || c == 0xBD7 ||
           c == 0xE31 || in(c, 0xE34, 0xE3A) || in(c, 0xE47, 0xE4E) ||
           in(c, 0x1AB0, 0x1AFF) || in(c, 0x1DC0, 0x1DFF) || c == 0x200C || in(c, 0x20D0, 0x20FF) ||
           in(c, 0xFE00, 0xFE0F) || in(c, 0xFE20, 0xFE2F) || in(c, 0x1F3FB, 0x1F3FF) || in(c, 0xE0020, 0xE007F) ||
           in(c, 0xE0100, 0xE01EF);
}

static int is_ri(uint32_t c) { return in(c, 0x1F1E6, 0x1F1FF); }

/* draws nothing when no font has it: joiners, variation selectors, direction marks, tags */
static int is_ignorable(uint32_t c)
{
    return in(c, 0x200B, 0x200F) || in(c, 0x202A, 0x202E) || in(c, 0x2060, 0x2064) || in(c, 0x2066, 0x206F) ||
           c == 0xFEFF || in(c, 0xFE00, 0xFE0F) || in(c, 0xE0000, 0xE0FFF) || c == 0x34F || c == 0x180E;
}

static int emoji_default(uint32_t c)
{
    static const uint32_t r[][2] = {
        { 0x231A, 0x231B }, { 0x23E9, 0x23EC }, { 0x23F0, 0x23F0 }, { 0x23F3, 0x23F3 }, { 0x25FD, 0x25FE }, { 0x2614, 0x2615 },
        { 0x2648, 0x2653 }, { 0x267F, 0x267F }, { 0x2693, 0x2693 }, { 0x26A1, 0x26A1 }, { 0x26AA, 0x26AB }, { 0x26BD, 0x26BE },
        { 0x26C4, 0x26C5 }, { 0x26CE, 0x26CE }, { 0x26D4, 0x26D4 }, { 0x26EA, 0x26EA }, { 0x26F2, 0x26F3 }, { 0x26F5, 0x26F5 },
        { 0x26FA, 0x26FA }, { 0x26FD, 0x26FD }, { 0x2705, 0x2705 }, { 0x270A, 0x270B }, { 0x2728, 0x2728 }, { 0x274C, 0x274C },
        { 0x274E, 0x274E }, { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2795, 0x2797 }, { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF },
        { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 }, { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF },
        { 0x1F18E, 0x1F18E }, { 0x1F191, 0x1F19A }, { 0x1F1E6, 0x1F1FF }, { 0x1F201, 0x1F201 }, { 0x1F21A, 0x1F21A },
        { 0x1F22F, 0x1F22F }, { 0x1F232, 0x1F236 }, { 0x1F238, 0x1F23A }, { 0x1F250, 0x1F251 }, { 0x1F300, 0x1F64F },
        { 0x1F680, 0x1F6FF }, { 0x1F7E0, 0x1F7EB }, { 0x1F7F0, 0x1F7F0 }, { 0x1F90C, 0x1F9FF }, { 0x1FA70, 0x1FAFF },
    };
    if (c < 0x231A) return 0;
    for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++) if (c >= r[i][0] && c <= r[i][1]) return 1;
    return 0;
}

#define CL_MAX 32

int fx_cluster_end(const char *s, int n, int i)
{
    if (i >= n) return n;
    uint32_t c0, c;
    int j = i + utf8_decode(s + i, (size_t)(n - i), &c0), cps = 1;
    if (c0 == '\r' && j < n && s[j] == '\n') return j + 1;
    if (c0 < 0x20 || c0 == 0x7F) return j;
    if (is_ri(c0)) {                                         /* a flag: two regional indicators */
        if (j < n) { int k = utf8_decode(s + j, (size_t)(n - j), &c); if (is_ri(c)) j += k; }
        return j;
    }
    while (j < n && cps < CL_MAX) {
        int k = utf8_decode(s + j, (size_t)(n - j), &c);
        if (c == 0x200D) {                                   /* ZWJ: it and the character after it */
            j += k;
            cps++;
            if (j < n) { j += utf8_decode(s + j, (size_t)(n - j), &c); cps++; }
            continue;
        }
        if (!is_extend(c)) break;
        j += k;
        cps++;
    }
    return j;
}

/* ------------------------------------------------------------------ pieces */
static int want_emoji(const uint32_t *cp, int n)
{
    int yes = emoji_default(cp[0]);
    for (int i = 1; i < n; i++) {
        if (cp[i] == 0xFE0E) return 0;
        if (cp[i] == 0xFE0F || cp[i] == 0x20E3 || in(cp[i], 0x1F3FB, 0x1F3FF)) yes = 1;
        if (cp[i] == 0x200D && i + 1 < n && emoji_default(cp[i + 1])) yes = 1;
    }
    return yes;
}

static int text_piece(const struct font *f, uint32_t c, int cls, struct fx_piece *p)
{
    memset(p, 0, sizeof *p);
    p->cp = c;
    if (font_glyph(f, c)) { p->kind = FXP_PACK; return 1; }
    if (c == '\t' || c == '\n' || c == '\r') { p->kind = FXP_PACK; return 1; }
    int gid = 0, s = c >= 0x20 && c != 0x7F && !in(c, 0x80, 0x9F) ? chain_find(c, cls, &gid) : 0;
    if (s) {
        p->kind = FXP_FONT;
        p->slot = (uint8_t)s;
        p->gid = (uint16_t)gid;
        p->color = (uint8_t)(tt_is_color(fb[s - 1].face) ? 1 : 0);
        p->bold = (uint8_t)((cls & 2) && !p->color && !fb[s - 1].isbold);
        return 1;
    }
    p->kind = is_ignorable(c) ? FXP_NONE : FXP_BOX;
    return 1;
}

static int emoji_pieces(const struct font *f, const uint32_t *cp, int n, int cls, struct fx_piece *out)
{
    int es = emoji_slot();
    struct tt_face *t = es ? fb[es - 1].face : 0;
    if (!t || !tt_glyph(t, cp[0])) return 0;
    uint16_t g[CL_MAX];
    uint8_t src[CL_MAX];
    uint32_t keep[CL_MAX];
    int m = 0;
    for (int i = 0; i < n && m < CL_MAX; i++) {
        if (cp[i] == 0xFE0F || cp[i] == 0xFE0E) continue;      /* not in the emoji font's cmap: its ligatures leave them out */
        g[m] = (uint16_t)tt_glyph(t, cp[i]);
        keep[m] = cp[i];
        src[m] = (uint8_t)m;
        m++;
    }
    int k = tt_liga(t, g, src, m), np = 0;
    for (int i = 0; i < k && np < FX_PIECES; i++) {
        uint32_t c = keep[src[i]];
        int joined = (i + 1 < k ? src[i + 1] : m) - src[i] > 1;          /* a ligature of several */
        if (!joined && (c == 0x200D || is_ignorable(c))) continue;   /* a joiner left over: nothing */
        if (!g[i]) {                                                 /* not an emoji: the text fonts' */
            text_piece(f, c, cls, &out[np]);
            if (out[np].kind != FXP_NONE) np++;
            continue;
        }
        struct fx_piece *p = &out[np++];
        memset(p, 0, sizeof *p);
        p->kind = FXP_FONT;
        p->slot = (uint8_t)es;
        p->gid = g[i];
        p->cp = c;
        p->color = (uint8_t)(tt_is_color(t) ? 1 : 0);
    }
    return np;
}

int fx_resolve(const struct font *f, const char *s, int len, struct fx_piece *out)
{
    uint32_t cp[CL_MAX];
    int n = 0, i = 0;
    while (i < len && n < CL_MAX) i += utf8_decode(s + i, (size_t)(len - i), &cp[n++]);
    if (!n) return 0;
    int cls = face_class(f), np = 0;
    if (font_glyph(f, cp[0]) && n == 1) return text_piece(f, cp[0], cls, out);
    dv_mutex_lock(&fb_mx);
    load_conf();
    if (want_emoji(cp, n)) np = emoji_pieces(f, cp, n, cls, out);
    if (!np)
        for (int k = 0; k < n && np < FX_PIECES; k++) {
            text_piece(f, cp[k], cls, &out[np]);
            if (out[np].kind != FXP_NONE) np++;
        }
    dv_mutex_unlock(&fb_mx);
    return np;
}

int fx_advance(const struct font *f, const struct fx_piece *p, int *dx)
{
    if (dx) *dx = 0;
    if (p->kind != FXP_FONT) return 0;
    dv_mutex_lock(&fb_mx);
    struct tt_face *t = slot_face(p->slot);
    int a = t ? tt_advance(t, p->gid, f->px) + (p->bold ? 1 : 0) : 0;
    dv_mutex_unlock(&fb_mx);
    if (f->flags & FONT_MONO) {                              /* whole cells: one, or two for a wide character */
        const struct font_glyph *z = font_glyph(f, '0');
        int cell = z && z->adv ? z->adv : f->px * 6 / 10;
        int w = a > cell * 3 / 2 ? 2 * cell : cell;
        if (dx) *dx = (w - a) / 2;
        return w;
    }
    return a;
}

/* ------------------------------------------------------------------ drawn glyphs */
struct gent { uint32_t key, gid; int next, used; struct tt_bitmap bm; };
static struct gent gc[GC_N];
static int gc_head[GC_HASH], gc_ring, gc_count;
static size_t gc_bytes;

static size_t bm_bytes(const struct tt_bitmap *b) { return (size_t)b->w * (size_t)b->h * (b->color ? 4 : 1) + sizeof(struct gent); }

static int gc_hash(uint32_t key, uint32_t gid) { return (int)(((key * 2654435761u) ^ (gid * 40503u)) >> 7 & (GC_HASH - 1)); }

static void gc_evict(int i)
{
    struct gent *e = &gc[i];
    if (!e->used) return;
    int h = gc_hash(e->key, e->gid), *pp = &gc_head[h];
    while (*pp && *pp != i + 1) pp = &gc[*pp - 1].next;
    if (*pp) *pp = e->next;
    gc_bytes -= bm_bytes(&e->bm);
    tt_bitmap_free(&e->bm);
    e->used = 0;
    gc_count--;
}

void fx_lock(void) { dv_mutex_lock(&fb_mx); }
void fx_unlock(void) { dv_mutex_unlock(&fb_mx); }

const struct tt_bitmap *fx_glyph(const struct fx_piece *p, int px)
{
    if (p->kind != FXP_FONT || px < 1 || px > 400) return 0;
    uint32_t key = (uint32_t)p->slot << 24 | (uint32_t)(p->bold & 1) << 23 | (uint32_t)px, gid = p->gid;
    int h = gc_hash(key, gid);
    for (int i = gc_head[h]; i; i = gc[i - 1].next)
        if (gc[i - 1].key == key && gc[i - 1].gid == gid) return &gc[i - 1].bm;
    struct tt_face *t = slot_face(p->slot);
    if (!t) return 0;
    struct tt_bitmap bm;
    if (tt_render(t, (int)gid, px, p->bold, &bm)) memset(&bm, 0, sizeof bm);   /* kept empty: not tried again */
    size_t need = bm_bytes(&bm);
    while (gc_count && gc_bytes + need > GC_BUDGET) {        /* FIFO: the oldest go until it fits */
        int i = gc_ring;
        for (int k = 0; k < GC_N && !gc[i].used; k++) i = (i + 1) % GC_N;
        gc_evict(i);
    }
    struct gent *e = &gc[gc_ring];
    if (e->used) gc_evict(gc_ring);
    int idx = gc_ring;
    gc_ring = (gc_ring + 1) % GC_N;
    e->key = key;
    e->gid = gid;
    e->bm = bm;
    e->used = 1;
    e->next = gc_head[h];
    gc_head[h] = idx + 1;
    gc_bytes += need;
    gc_count++;
    return &e->bm;
}

void fx_stats(int *fonts, int *open, int *glyphs, int *bytes)
{
    dv_mutex_lock(&fb_mx);
    load_conf();
    int o = 0;
    for (int i = 0; i < fb_n; i++) if (fb[i].state > 0) o++;
    if (fonts) *fonts = fb_n;
    if (open) *open = o;
    if (glyphs) *glyphs = gc_count;
    if (bytes) *bytes = (int)gc_bytes;
    dv_mutex_unlock(&fb_mx);
}
