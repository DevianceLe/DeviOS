/* font_pack.c -- the interface's faces from the file
 * /usr/share/fonts/devios-ui.dvf (package data-fonts; tools/mkfont.py writes
 * it and documents the format), for the kernel's toolkit and every ring-3
 * program that draws text (libdvui, dv-shell, dv-chat: the same source).
 *
 * The kernel used to carry BODY and MONO compiled in (60 KB); now it keeps
 * only the rescue face (font_data.c: MONO's ASCII), which also stands in for
 * BODY (font_body) until the file loads.  font_pack_load() reads the file
 * once, keeps its bytes (the faces point into them) and copies its BODY face
 * into font_body, so code that draws with &font_body needs no change. */
#include "font.h"
#include "klib.h"
#include "vfs.h"
#ifndef UI_KCORE
#include "ui_priv.h"
#endif

#define PACK_ROLES 7

static struct font pack_faces[PACK_ROLES];
static int pack_have[PACK_ROLES];
static int pack_n;                       /* faces loaded, 0 = not (yet) */

/* one .dvf file's faces into faces[] (have[] marks the roles found): the count, or -errno; *keep gets the bytes */
static int pack_read(const char *path, struct font *faces, int *have, void **keep)
{
    void *data = 0;
    size_t len = 0;
    int e = vfs_read_all(path, &data, &len, 4u << 20);
    if (e) return e < 0 ? e : -e;
    const uint8_t *p = (const uint8_t *)data, *end = p + len;
    if (len < 12 || memcmp(p, "DVFN", 4) || get_le32(p + 4) != 1) {
        kmfree(data);
        return -22;                      /* EINVAL */
    }
    uint32_t n = get_le32(p + 8);
    p += 12;
    int got = 0;
    for (uint32_t i = 0; i < n && p + 16 <= end; i++) {
        uint32_t role = get_le32(p);
        struct font f;
        f.px = get_le16(p + 4);
        f.line_h = p[6];
        f.ascent = p[7];
        f.flags = p[8];
        f.nranges = p[9];
        f.nglyphs = get_le16(p + 10);
        uint32_t ab = get_le32(p + 12);
        p += 16;
        size_t need = (size_t)f.nranges * 8 + (size_t)f.nglyphs * 12 + ab;
        if ((size_t)(end - p) < need) break;
        f.r = (const struct font_range *)p;
        f.g = (const struct font_glyph *)(p + f.nranges * 8);
        f.a = p + f.nranges * 8 + f.nglyphs * 12;
        p += (need + 3) & ~(size_t)3;
        if (role < PACK_ROLES && f.nglyphs) {
            faces[role] = f;
            if (!have[role]) got++;
            have[role] = 1;
        }
    }
    if (!got) {
        kmfree(data);
        return -22;
    }
    *keep = data;
    return got;
}

int font_pack_load(void)
{
    if (pack_n > 0) return pack_n;
    void *data = 0;
    int got = pack_read(FONT_PACK_PATH, pack_faces, pack_have, &data);
    if (got <= 0) return got;
    if (pack_have[0]) font_body = pack_faces[0];      /* role 0 = BODY (UI_FONT_BODY) */
    pack_n = got;
    return got;
}

#ifndef UI_KCORE
/* Display scaling: the same faces rendered at the session's scale, from
 * /usr/share/fonts/devios-ui-<pct>.dvf (tools/mkfont.py --scales).  Layout keeps the 100 % faces (logical
 * pixels); ui_gfx.c draws each glyph from the larger face.  Loaded on first use for ui_scale(), again when
 * the scale changes; without the file text is drawn from the 100 % face, enlarged. */
static struct font hi_faces[PACK_ROLES];
static int hi_have[PACK_ROLES];
static int hi_pct = 100;
static void *hi_data;

static int hi_load(int pct)
{
    if (pct == hi_pct) return 0;
    for (int r = 0; r < PACK_ROLES; r++) hi_have[r] = 0;
    if (hi_data) { kmfree(hi_data); hi_data = 0; }
    hi_pct = pct;
    if (pct == 100) return 0;
    char path[64];
    ksnprintf(path, sizeof path, "/usr/share/fonts/devios-ui-%d.dvf", pct);
    int n = pack_read(path, hi_faces, hi_have, &hi_data);
    if (n <= 0) ui_mk("ui: fonts: no %s (%d): text is enlarged", path, n);
    return n;
}

static int role_of(const struct font *f)
{
    if (!f) return -1;
    if (f == &font_body || f == &font_mono) return f == &font_body ? 0 : 3;
    for (int r = 0; r < PACK_ROLES; r++)
        if (pack_have[r] && (f == &pack_faces[r] || f->g == pack_faces[r].g)) return r;
    if (f->g == font_body.g) return 0;
    if (f->g == font_mono.g) return 3;
    return -1;
}

const struct font *ui_font_hi(const struct font *f)
{
    if (gfx_draw_pct == 100) return f;
    hi_load(ui_scale());
    int r = role_of(f);
    return r >= 0 && hi_have[r] && hi_pct == gfx_draw_pct ? &hi_faces[r] : 0;
}

const struct font *ui_font_px(int role)
{
    const struct font *lo = ui_font(role);
    if (ui_scale() == 100) return lo;
    hi_load(ui_scale());
    int r = role_of(lo);
    return r >= 0 && hi_have[r] ? &hi_faces[r] : lo;
}
#endif

const struct font *font_pack_face(int role)
{
    return role >= 0 && role < PACK_ROLES && pack_have[role] ? &pack_faces[role] : 0;
}
