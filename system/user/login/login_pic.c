/* login_pic.c -- the account's round picture (login_pic.h).  Every built-in one is drawn here, from
 * numbers: DeviOS's own artwork. */
#include "login_pic.h"
#include "klib.h"
#include "ui_priv.h"

const char *const login_pic_ids[] = { "horizon", "peaks", "waves", "orbit", "leaf", "letter", 0 };
const char *const login_pic_names[] = { "Horizon", "Peaks", "Waves", "Orbit", "Leaf", "First letter", 0 };

static int isq(int64_t v)
{
    int64_t r = 0, b = (int64_t)1 << 40;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return (int)r;
}
/* how much of a pixel is inside a disc: d2 the squared distance in 1/16 px, r in 1/16 px -> 0..256 */
static int disc(int64_t dx, int64_t dy, int r)
{
    int c = (r - isq(dx * dx + dy * dy)) * 16 + 128;
    return c < 0 ? 0 : c > 256 ? 256 : c;
}
static uint32_t mix(uint32_t a, uint32_t b, int t) { return gfx_lerp(a, b, t < 0 ? 0 : t > 256 ? 256 : t); }
/* a smooth wave, -256..256, one period in 1024 */
static int wave(int t)
{
    t &= 1023;
    int h = t & 511, v = h * (512 - h) / 256;
    return t < 512 ? v : -v;
}

void login_pic_render(uint32_t *px, int s, const char *picture, const char *name)
{
    const uint32_t deep = 0xFF062022u, sea = 0xFF0E5557u, teal = 0xFF1E8F88u, mint = 0xFF7FEBD8u, sand = 0xFFF2D9A6u,
                   coral = 0xFFEF8E6Cu;
    int k = 0;
    struct image im, sc;
    memset(&im, 0, sizeof im);
    memset(&sc, 0, sizeof sc);
    if (picture && picture[0] == '/') {
        k = -1;
        if (image_load(picture, &im) || im.w < 1 || im.h < 1) k = 5;           /* not readable: the letter */
        else {
            int m = im.w < im.h ? im.w : im.h;                                 /* the middle square */
            struct image q = im;
            q.px = im.px + (size_t)((im.h - m) / 2) * (size_t)im.stride + (im.w - m) / 2;
            q.w = q.h = m;
            if (image_scale(&q, s, s, &sc)) k = 5;
        }
    } else while (k < 5 && picture && strcmp(login_pic_ids[k], picture)) k++;
    for (int y = 0; y < s; y++)
        for (int x = 0; x < s; x++) {
            int u = x * 1024 / s, v = y * 1024 / s;                            /* the picture in 1024ths */
            int64_t fx = (int64_t)x * 16 + 8, fy = (int64_t)y * 16 + 8, c0 = (int64_t)s * 8;
            uint32_t c = deep;
#define DISC(cu, cv, cr) disc(fx - (int64_t)(cu) * s / 64, fy - (int64_t)(cv) * s / 64, (cr) * s / 64)
            switch (k) {
            case 0:                                                            /* a sun on the grid's horizon */
                c = mix(deep, teal, v * 256 / 640);
                c = mix(c, sand, DISC(512, 560, 250));
                if (v > 380 && v < 620 && (v / 34) % 2) c = mix(c, teal, DISC(512, 560, 250) * (v - 380) / 400);
                if (v >= 620) {
                    int dv = v - 610, w = (u - 512) * 180 / dv;
                    c = mix(0xFF0A3236u, deep, dv * 256 / 414);
                    if ((w & 127) < 10 + 600 / dv || (24000 / dv & 63) < 7) c = mix(c, mint, 150);
                }
                break;
            case 1: {                                                          /* two peaks under a moon */
                int a = 330 + KABS(u - 340) * 9 / 8, b = 440 + KABS(u - 700) * 7 / 8;
                c = mix(0xFF0A3236u, teal, v * 256 / 900);
                c = mix(c, sand, DISC(730, 260, 95));
                if (v > a) c = v < a + 90 + wave(u * 5) / 10 ? 0xFFE6FFFBu : sea;
                if (v > b) c = v < b + 70 + wave(u * 6 + 300) / 12 ? mint : 0xFF0A3A3Cu;
                if (v > 860) c = deep;
                break;
            }
            case 2:                                                            /* waves */
                c = mix(sand, coral, v * 256 / 700);
                for (int i = 0; i < 4; i++) {
                    static const uint32_t w[4] = { 0xFF7FEBD8u, 0xFF2FA59Du, 0xFF15696Au, 0xFF062F32u };
                    int t = 400 + i * 140 + wave(u * (3 + (i & 1)) / 2 + i * 370) * 46 / 256;
                    if (v > t) c = w[i];
                }
                break;
            case 3: {                                                          /* a planet with its ring and a moon */
                int a = (u - 512) + (v - 512) / 3, b = (v - 512) * 3 - (u - 512), ring = isq((int64_t)a * a + (int64_t)b * b);
                c = mix(deep, sea, v * 200 / 1024);
                if ((u * 7919 + v / 24 * 104729) % 977 < 4 && (v / 8) % 5 == 0) c = mint;
                int p = DISC(512, 512, 230), r = ring > 400 && ring < 470;
                if (r && b < 0) c = sand;
                c = mix(c, mix(mint, teal, (u + v - 600) * 256 / 800), p);
                if (r && b >= 0) c = sand;
                c = mix(c, coral, DISC(800, 250, 56));
                break;
            }
            case 4: {                                                          /* a leaf: where two discs meet */
                int in = disc(fx - (int64_t)300 * s / 64, fy - (int64_t)300 * s / 64, 520 * s / 64) *
                         disc(fx - (int64_t)724 * s / 64, fy - (int64_t)724 * s / 64, 520 * s / 64) / 256;
                int e = KABS(u + v - 1024), rib = KABS(((u - v) & 127) - 64 + (e >> 2));
                c = mix(sand, 0xFFE9C58Au, v / 4);
                c = mix(c, u + v < 1024 ? teal : 0xFF15696Au, in);
                if (in > 200 && (e < 14 || rib < 6)) c = mix(c, mint, 170);
                break;
            }
            case 5: c = mix(0xFF2FA59Du, 0xFF0B4A4Cu, v / 4); break;
            default: c = sc.px[(size_t)y * (size_t)sc.stride + (size_t)x] | (sc.has_alpha ? 0 : 0xFF000000u);
                if (sc.has_alpha) c = mix(deep, c | 0xFF000000u, (int)(c >> 24) + 1);
            }
            int m = disc(fx - c0, fy - c0, (int)c0 - 8);
            px[y * s + x] = (c & 0xFFFFFFu) | (uint32_t)(m > 255 ? 255 : m) << 24;
        }
    if (k == 5) {
        const struct font *f = ui_font(UI_FONT_TITLE);
        uint32_t cp = 'U', *lt = kmalloc(64 * 64 * 4);
        if (name && *name) utf8_decode(name, strlen(name), &cp);
        if (cp >= 'a' && cp <= 'z') cp -= 32;
        if (lt) {                                                              /* the letter, grown to the picture's size */
            ui_gc g;
            char b[8];
            memset(lt, 0, 64 * 64 * 4);
            gfx_gc_init(&g, lt, 64, 64, 64, 1);
            int n = 0;
            if (cp < 0x80) b[n++] = (char)cp;
            else if (cp < 0x800) { b[n++] = (char)(0xC0 | cp >> 6); b[n++] = (char)(0x80 | (cp & 63)); }
            else b[n++] = '?';
            ui_text(&g, f, (64 - ui_text_width(f, b, n)) / 2, (64 - f->line_h) / 2, b, n, 0xFFFFFFFFu);
            for (int y = 0; y < s; y++)
                for (int x = 0; x < s; x++) {
                    int gx = (x * 2 - s) * 80 * 128 / s / 2 + 64 * 64, gy = (y * 2 - s) * 80 * 128 / s / 2 + 64 * 64;   /* 1/128 */
                    int ix = gx >> 7, iy = gy >> 7, ax = gx & 127, ay = gy & 127;
                    if (ix < 0 || iy < 0 || ix > 62 || iy > 62) continue;
                    int a = (int)(lt[iy * 64 + ix] >> 24) * (128 - ax) + (int)(lt[iy * 64 + ix + 1] >> 24) * ax;
                    int b2 = (int)(lt[iy * 64 + 64 + ix] >> 24) * (128 - ax) + (int)(lt[iy * 64 + 65 + ix] >> 24) * ax;
                    int t = (a * (128 - ay) + b2 * ay) >> 14;
                    uint32_t *d = &px[y * s + x];
                    if (t > 0) *d = (*d & 0xFF000000u) | (mix(*d | 0xFF000000u, 0xFFE6FFFBu, t + 1) & 0xFFFFFFu);
                }
            kmfree(lt);
        }
    }
    image_free(&im);
    image_free(&sc);
}
