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

#define PACK_ROLES 7

static struct font pack_faces[PACK_ROLES];
static int pack_have[PACK_ROLES];
static int pack_n;                       /* faces loaded, 0 = not (yet) */

int font_pack_load(void)
{
    if (pack_n > 0) return pack_n;
    void *data = 0;
    size_t len = 0;
    int e = vfs_read_all(FONT_PACK_PATH, &data, &len, 4u << 20);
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
            pack_faces[role] = f;
            if (!pack_have[role]) got++;
            pack_have[role] = 1;
        }
    }
    if (!got) {
        kmfree(data);
        return -22;
    }
    if (pack_have[0]) font_body = pack_faces[0];      /* role 0 = BODY (UI_FONT_BODY) */
    pack_n = got;
    return got;
}

const struct font *font_pack_face(int role)
{
    return role >= 0 && role < PACK_ROLES && pack_have[role] ? &pack_faces[role] : 0;
}
