/* ui_palette.h -- appearance: every colour of the theme, made from the accent in one place.
 *
 * The tables hold today's teal look (accent 0x14A3A0).  A role's colour is its table value turned to the
 * accent's hue: the same lightness, the saturation scaled by the accent's (a grey accent gives grey tints).
 * Then text is moved until it reads at UI_PAL_TEXT_MIN against every background it sits on, and the fills
 * that carry text (title bars, the accent) at UI_PAL_FILL_MIN.  The teal accent gives the tables back as
 * they are, apart from those contrast moves (a few light-mode text colours, by a few percent).
 *
 * Plain integer code with no other header:  The caller defines uint32_t and the
 * UI_C_* / UI_T_* numbers (kernel/ui.h). */
#ifndef UI_PALETTE_H
#define UI_PALETTE_H

#define UI_PAL_TEAL      0x14A3A0u
#define UI_PAL_PURPLE    0xA855D9u  /* Purple: the old accent A855D8, one step bluer so that it is not Orchid (A855D8), which
                                     * turns the teal tables; this one takes ui_pal_purple and ui_tint_purple as they are */
#define UI_PAL_TEXT_MIN  450        /* contrast ratio x100: body text (WCAG AA) */
#define UI_PAL_FILL_MIN  300        /* white or dark text on the accent and on the active title bar (bold, WCAG large) */

/* [0] light ("lilac"), [1] dark ("dusk"); ACCENT, ACCENT_TEXT and SELECTION are filled in from the accent */
static const uint32_t ui_pal_base[2][UI_C_COUNT] = {
    { 0xE0F5F4, 0xF0FAF9, 0xFFFFFF, 0xE7F7F6, 0xC4E2E0, 0x0B2221, 0x4F7A77, 0x9CC0BE,
      0, 0xFFFFFF, 0, 0x0F7F7C, 0xD6334F, 0x1E9E6A },
    { 0x0C2624, 0x102726, 0x15302F, 0x1F3F3D, 0x305754, 0xE6FAF9, 0xA9D6D3, 0x5F8E8B,
      0, 0xFFFFFF, 0, 0x88E0DD, 0xFF6B81, 0x4CD9A0 },
};

/* the tints the drawing code used to write out (UI_T_* in kernel/ui.h); [0] light, [1] dark */
static const uint32_t ui_tint_base[2][UI_T_COUNT] = {
    { 0x378D89, 0x14A3A0, 0xDEF2F1, 0xE9F7F6, 0xFFFFFF, 0xE0F5F4, 0xB6E6E3, 0xFFFFFF, 0xFFFFFF, 0xFAF7FF,
      0x193433, 0xF4F0FA, 0x86BCB9, 0xDEF2F1, 0x081A19, 0x193433, 0xE6FAF9, 0x081E1C, 0x0C2624, 0x153937 },
    { 0x084643, 0x14A3A0, 0x142B29, 0x193433, 0xFFFFFF, 0x0C2624, 0x10423F, 0x16312F, 0x193634, 0x102726,
      0x1F3F3D, 0xF4F0FA, 0x48807C, 0x081A19, 0x081A19, 0x193433, 0xE6FAF9, 0x081E1C, 0x0C2624, 0x153937 },
};

/* Purple (UI_PAL_PURPLE): the look before the teal default, its own tables, not turned: the roles as
 * kernel/ui_app.c had them ("dusk" and "lilac") and each tint as the drawing code wrote it then */
static const uint32_t ui_pal_purple[2][UI_C_COUNT] = {
    { 0xE9E0F5, 0xF4F0FA, 0xFFFFFF, 0xEEE7F7, 0xCFC4E2, 0x1A0E2A, 0x5E4F7A, 0xA99CC0,
      0, 0xFFFFFF, 0, 0x7B2FC0, 0xD6334F, 0x1E9E6A },
    { 0x1A0F2E, 0x1E1430, 0x251A3B, 0x33264D, 0x4A3A6A, 0xEDE6FA, 0xB7A9D6, 0x6E5F8E,
      0, 0xFFFFFF, 0, 0xC99BFF, 0xFF6B81, 0x4CD9A0 },
};
static const uint32_t ui_tint_purple[2][UI_T_COUNT] = {
    { 0x6B3FA0, 0xA855D8, 0xE6DEF2, 0xEFE9F7, 0xFFFFFF, 0xE9E0F5, 0xC9B6E6, 0xFFFFFF, 0xFFFFFF, 0xFAF7FF,
      0x2A1F40, 0xF4F0FA, 0x9A86BC, 0xE6DEF2, 0x120A20, 0x2A1F40, 0xEDE6FA, 0x140A24, 0x1A0F2E, 0x2A1A45 },
    { 0x2A0A55, 0xA855D8, 0x221834, 0x2A1F40, 0xFFFFFF, 0x1A0F2E, 0x2A1450, 0x261B3C, 0x2A1E42, 0x1E1430,
      0x33264D, 0xF4F0FA, 0x5A4880, 0x120A20, 0x120A20, 0x2A1F40, 0xEDE6FA, 0x140A24, 0x1A0F2E, 0x2A1A45 },
};

/* sRGB 0..255 -> linear light x10000 */
static const unsigned short ui_pal_lin[256] = {
    0, 3, 6, 9, 12, 15, 18, 21, 24, 27, 30, 33, 37, 40, 44, 48,
    52, 56, 60, 65, 70, 75, 80, 86, 91, 97, 103, 110, 116, 123, 130, 137,
    144, 152, 160, 168, 176, 185, 194, 203, 212, 222, 232, 242, 252, 262, 273, 284,
    296, 307, 319, 331, 343, 356, 369, 382, 395, 409, 423, 437, 452, 467, 482, 497,
    513, 529, 545, 561, 578, 595, 612, 630, 648, 666, 685, 704, 723, 742, 762, 782,
    802, 823, 844, 865, 887, 908, 931, 953, 976, 999, 1022, 1046, 1070, 1095, 1119, 1144,
    1170, 1195, 1221, 1248, 1274, 1301, 1329, 1356, 1384, 1413, 1441, 1470, 1500, 1529, 1559, 1590,
    1620, 1651, 1683, 1714, 1746, 1779, 1812, 1845, 1878, 1912, 1946, 1981, 2016, 2051, 2086, 2122,
    2159, 2195, 2232, 2270, 2307, 2346, 2384, 2423, 2462, 2502, 2542, 2582, 2623, 2664, 2705, 2747,
    2789, 2831, 2874, 2918, 2961, 3005, 3050, 3095, 3140, 3185, 3231, 3278, 3325, 3372, 3419, 3467,
    3515, 3564, 3613, 3663, 3712, 3763, 3813, 3864, 3916, 3968, 4020, 4072, 4125, 4179, 4233, 4287,
    4342, 4397, 4452, 4508, 4564, 4621, 4678, 4735, 4793, 4851, 4910, 4969, 5029, 5089, 5149, 5210,
    5271, 5333, 5395, 5457, 5520, 5583, 5647, 5711, 5776, 5841, 5906, 5972, 6038, 6105, 6172, 6240,
    6308, 6376, 6445, 6514, 6584, 6654, 6724, 6795, 6867, 6939, 7011, 7084, 7157, 7231, 7305, 7379,
    7454, 7529, 7605, 7682, 7758, 7835, 7913, 7991, 8070, 8148, 8228, 8308, 8388, 8469, 8550, 8632,
    8714, 8796, 8879, 8963, 9047, 9131, 9216, 9301, 9387, 9473, 9560, 9647, 9734, 9823, 9911, 10000,
};

static uint32_t ui_pal_rgb(int r, int g, int b)
{
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* hue 0..1535 (256 a sextant), with the largest and smallest channel */
static int ui_pal_hue(uint32_t c, int *hi, int *lo)
{
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int d = mx - mn, h;
    *hi = mx;
    *lo = mn;
    if (!d) return 0;
    if (mx == r) h = (g - b) * 256 / d;
    else if (mx == g) h = 512 + (b - r) * 256 / d;
    else h = 1024 + (r - g) * 256 / d;
    return h < 0 ? h + 1536 : h;
}

/* HSL saturation x4096 */
static int ui_pal_sat(uint32_t c)
{
    int hi, lo;
    ui_pal_hue(c, &hi, &lo);
    int l2 = hi + lo, den = l2 <= 255 ? l2 : 510 - l2;
    return den > 0 ? (hi - lo) * 4096 / den : 0;
}

/* c turned by dh (1536 = a full turn), its saturation times k/256; the same lightness */
static uint32_t ui_pal_turn(uint32_t c, int dh, int k)
{
    c &= 0xFFFFFF;
    if (!dh && k >= 256) return c;
    int hi, lo, h = ui_pal_hue(c, &hi, &lo);
    int d = hi - lo;
    if (!d) return c;
    if (k < 256) {
        int l2 = hi + lo;
        d = d * k / 256;
        hi = (l2 + d + 1) / 2;
        lo = hi - d;
    }
    h = (h + dh) % 1536;
    if (h < 0) h += 1536;
    int f = h % 256, up = lo + d * f / 256, down = hi - d * f / 256;
    switch (h / 256) {
    case 0: return ui_pal_rgb(hi, up, lo);
    case 1: return ui_pal_rgb(down, hi, lo);
    case 2: return ui_pal_rgb(lo, hi, up);
    case 3: return ui_pal_rgb(lo, down, hi);
    case 4: return ui_pal_rgb(up, lo, hi);
    default: return ui_pal_rgb(hi, lo, down);
    }
}

/* relative luminance x10000 */
static int ui_pal_lum(uint32_t c)
{
    return (2126 * ui_pal_lin[c >> 16 & 255] + 7152 * ui_pal_lin[c >> 8 & 255] + 722 * ui_pal_lin[c & 255]) / 10000;
}

/* contrast ratio x100 (100 .. 2100) */
static int ui_pal_contrast(uint32_t a, uint32_t b)
{
    int ya = ui_pal_lum(a & 0xFFFFFF), yb = ui_pal_lum(b & 0xFFFFFF);
    if (ya < yb) { int t = ya; ya = yb; yb = t; }
    return (ya + 500) * 100 / (yb + 500);
}

/* a towards b by t/256 */
static uint32_t ui_pal_mix(uint32_t a, uint32_t b, int t)
{
    int ar = (int)(a >> 16 & 255), ag = (int)(a >> 8 & 255), ab = (int)(a & 255);
    int br = (int)(b >> 16 & 255), bg = (int)(b >> 8 & 255), bb = (int)(b & 255);
    return ui_pal_rgb(ar + (br - ar) * t / 256, ag + (bg - ag) * t / 256, ab + (bb - ab) * t / 256);
}

/* the text colour fg, moved towards white or black until it reads at min against each of bg[0..n) */
static uint32_t ui_pal_readable(uint32_t fg, const uint32_t *bg, int n, int min)
{
    uint32_t to = ui_pal_lum(fg) > ui_pal_lum(bg[0]) ? 0xFFFFFF : 0x000000;
    for (int t = 0; t <= 256; t += 4) {
        uint32_t c = t ? ui_pal_mix(fg, to, t) : fg & 0xFFFFFF;
        int ok = 1;
        for (int i = 0; i < n && ok; i++) if (ui_pal_contrast(c, bg[i]) < min) ok = 0;
        if (ok) return c;
    }
    return to;
}

/* the fill bg, moved away from the text colour fg until fg reads on it at min */
static uint32_t ui_pal_backing(uint32_t bg, uint32_t fg, int min)
{
    uint32_t to = ui_pal_lum(fg) > ui_pal_lum(bg) ? 0x000000 : 0xFFFFFF;
    for (int t = 0; t <= 256; t += 4) {
        uint32_t c = t ? ui_pal_mix(bg, to, t) : bg & 0xFFFFFF;
        if (ui_pal_contrast(c, fg) >= min) return c;
    }
    return to;
}

/* how far the accent is from teal: the hue turn and the saturation scale for ui_pal_turn */
static void ui_pal_shift(uint32_t accent, int *dh, int *k)
{
    int hi, lo, st = ui_pal_sat(UI_PAL_TEAL), sa;
    accent &= 0xFFFFFF;
    *dh = 0;
    *k = 256;
    if (accent == UI_PAL_TEAL) return;
    *dh = ui_pal_hue(accent, &hi, &lo) - ui_pal_hue(UI_PAL_TEAL, &hi, &lo);
    sa = ui_pal_sat(accent);
    *k = sa >= st ? 256 : sa * 256 / st;
}

/* every role (pal[UI_C_COUNT]) and tint (tint[UI_T_COUNT]) for this mode and accent, as 0xRRGGBB
 * (SELECTION with its alpha) */
static void ui_palette_make(int dark, uint32_t accent, uint32_t *pal, uint32_t *tint)
{
    int dh = 0, k = 256, purple = (accent & 0xFFFFFF) == UI_PAL_PURPLE;
    const uint32_t (*pbs)[UI_C_COUNT] = purple ? ui_pal_purple : ui_pal_base;
    const uint32_t *pb = pbs[dark ? 1 : 0], *tb = (purple ? ui_tint_purple : ui_tint_base)[dark ? 1 : 0];
    accent &= 0xFFFFFF;
    if (!purple) ui_pal_shift(accent, &dh, &k);
    for (int i = 0; i < UI_C_COUNT; i++)
        pal[i] = i == UI_C_ERROR || i == UI_C_SUCCESS || i == UI_C_ACCENT_TEXT ? pb[i] : ui_pal_turn(pb[i], dh, k);
    for (int i = 0; i < UI_T_COUNT; i++) tint[i] = ui_pal_turn(tb[i], dh, k);
    pal[UI_C_ACCENT] = accent;
    pal[UI_C_SELECTION] = accent | (dark ? 0x80000000u : 0xE0000000u);

    /* text on the accent: white while it reads, else the light theme's dark text */
    uint32_t dk = ui_pal_turn(pbs[0][UI_C_TEXT], dh, k);
    pal[UI_C_ACCENT_TEXT] = ui_pal_contrast(0xFFFFFF, accent) >= UI_PAL_FILL_MIN ||
                            ui_pal_contrast(0xFFFFFF, accent) >= ui_pal_contrast(dk, accent) ? 0xFFFFFF : dk;

    /* the active title bar: white text on a gradient from TITLE_ACT0 to TITLE_ACT1 (the accent) */
    tint[UI_T_TITLE_ACT1] = ui_pal_backing(accent, tint[UI_T_TITLE_TEXT], UI_PAL_FILL_MIN);
    tint[UI_T_TITLE_ACT0] = ui_pal_backing(tint[UI_T_TITLE_ACT0], tint[UI_T_TITLE_TEXT], UI_PAL_FILL_MIN);

    /* body text against everything it is drawn on */
    const uint32_t bgs[] = { pal[UI_C_WINDOW], pal[UI_C_DESKTOP], pal[UI_C_SURFACE], pal[UI_C_RAISED],
                             tint[UI_T_MENU], tint[UI_T_TOAST], tint[UI_T_PANEL] };
    const int nb = (int)(sizeof bgs / sizeof bgs[0]);
    pal[UI_C_TEXT] = ui_pal_readable(pal[UI_C_TEXT], bgs, nb, UI_PAL_TEXT_MIN);
    pal[UI_C_LINK] = ui_pal_readable(pal[UI_C_LINK], bgs, nb, UI_PAL_TEXT_MIN);
    pal[UI_C_ERROR] = ui_pal_readable(pal[UI_C_ERROR], bgs, nb, UI_PAL_TEXT_MIN);
    pal[UI_C_SUCCESS] = ui_pal_readable(pal[UI_C_SUCCESS], bgs, nb, UI_PAL_TEXT_MIN);
    const uint32_t dbgs[] = { pal[UI_C_WINDOW], pal[UI_C_DESKTOP], pal[UI_C_SURFACE], pal[UI_C_RAISED],
                              tint[UI_T_MENU], tint[UI_T_TOAST], tint[UI_T_PANEL],
                              tint[UI_T_TITLE_IN0], tint[UI_T_TITLE_IN1] };    /* dim: the inactive title too */
    pal[UI_C_TEXT_DIM] = ui_pal_readable(pal[UI_C_TEXT_DIM], dbgs, (int)(sizeof dbgs / sizeof dbgs[0]), UI_PAL_TEXT_MIN);
    tint[UI_T_TIP_TEXT] = ui_pal_readable(tint[UI_T_TIP_TEXT], &tint[UI_T_TIP], 1, UI_PAL_TEXT_MIN);
    const uint32_t bars[] = { tint[UI_T_BAR], tint[UI_T_BAR_TIP], tint[UI_T_SHADE], tint[UI_T_PILL] };
    tint[UI_T_LIGHT] = ui_pal_readable(tint[UI_T_LIGHT], bars, 4, UI_PAL_TEXT_MIN);
}

#endif
