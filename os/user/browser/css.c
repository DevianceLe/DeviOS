/* css.c -- style sheets for the browser: a forgiving CSS parser (rules,
 * @media with screen/width queries, @layer; other at-rules skipped),
 * selectors (type, universal, class, id, attribute presence and the usual
 * operators, descendant/child/sibling combinators, grouping, :link,
 * :first-child, :last-child, :nth-child, :root, :empty, :not), specificity,
 * the cascade (UA sheet, HTML presentational hints, <style>, <link>,
 * style="", !important) and computed values with inheritance.  Lengths in
 * px, em, rem, %, pt, ex, ch, vw/vh; colours by name, #hex, rgb(a), hsl(a).
 * Unsupported properties and values are ignored.  Portable. */
#include "browser.h"
#include "ui.h"

/* ------------------------------------------------------------ properties */
enum {
    P_NONE, P_DISPLAY, P_COLOR, P_BG, P_MT, P_MR, P_MB, P_ML, P_PT, P_PR, P_PB, P_PL,
    P_BTW, P_BRW, P_BBW, P_BLW, P_BTS, P_BRS, P_BBS, P_BLS, P_BTC, P_BRC, P_BBC, P_BLC,
    P_FONT_SIZE, P_FONT_WEIGHT, P_FONT_STYLE, P_FONT_FAMILY, P_TEXT_ALIGN, P_TEXT_DECO, P_LINE_HEIGHT,
    P_WIDTH, P_MAX_W, P_MIN_W, P_HEIGHT, P_LIST_TYPE, P_LIST_POS, P_WHITE_SPACE, P_VALIGN, P_FLOAT,
    P_CLEAR, P_VISIBILITY, P_TEXT_INDENT, P_BOX_SIZING, P_POSITION, P_OVERFLOW, P_BORDER_SPACING,
    P_BORDER_COLLAPSE, P_CONTENT, P_FLEX_DIRECTION, P_MASK, P_COUNT,
    /* shorthands (expanded at parse time) */
    P_MARGIN, P_PADDING, P_BORDER, P_BORDER_T, P_BORDER_R, P_BORDER_B, P_BORDER_L, P_BORDER_W,
    P_BORDER_S, P_BORDER_C, P_FONT, P_LIST_STYLE, P_BACKGROUND, P_TEXT_DECO_LINE
};

/* property names, packed (sorted), and their ids */
static const char propnames[] =
    "-webkit-mask\0" "-webkit-mask-image\0" "background\0" "background-color\0" "border\0" "border-bottom\0"
    "border-bottom-color\0" "border-bottom-style\0" "border-bottom-width\0" "border-collapse\0"
    "border-color\0" "border-left\0" "border-left-color\0" "border-left-style\0" "border-left-width\0"
    "border-right\0" "border-right-color\0" "border-right-style\0" "border-right-width\0" "border-spacing\0"
    "border-style\0" "border-top\0" "border-top-color\0" "border-top-style\0" "border-top-width\0"
    "border-width\0" "box-sizing\0" "clear\0" "color\0" "content\0" "display\0" "flex-direction\0" "float\0"
    "font\0" "font-family\0" "font-size\0" "font-style\0" "font-weight\0" "height\0" "line-height\0"
    "list-style\0" "list-style-position\0" "list-style-type\0" "margin\0" "margin-bottom\0" "margin-left\0"
    "margin-right\0" "margin-top\0" "mask\0" "mask-image\0" "max-width\0" "min-width\0" "overflow\0"
    "padding\0" "padding-bottom\0" "padding-left\0" "padding-right\0" "padding-top\0" "position\0"
    "text-align\0" "text-decoration\0" "text-decoration-line\0" "text-indent\0" "vertical-align\0"
    "visibility\0" "white-space\0" "width\0";
static const uint8_t propids[] = {
    P_MASK, P_MASK, P_BACKGROUND, P_BG, P_BORDER, P_BORDER_B, P_BBC, P_BBS, P_BBW, P_BORDER_COLLAPSE,
    P_BORDER_C, P_BORDER_L, P_BLC, P_BLS, P_BLW, P_BORDER_R, P_BRC, P_BRS, P_BRW, P_BORDER_SPACING,
    P_BORDER_S, P_BORDER_T, P_BTC, P_BTS, P_BTW, P_BORDER_W, P_BOX_SIZING, P_CLEAR, P_COLOR, P_CONTENT,
    P_DISPLAY, P_FLEX_DIRECTION, P_FLOAT, P_FONT, P_FONT_FAMILY, P_FONT_SIZE, P_FONT_STYLE, P_FONT_WEIGHT,
    P_HEIGHT, P_LINE_HEIGHT, P_LIST_STYLE, P_LIST_POS, P_LIST_TYPE, P_MARGIN, P_MB, P_ML, P_MR, P_MT, P_MASK,
    P_MASK, P_MAX_W, P_MIN_W, P_OVERFLOW, P_PADDING, P_PB, P_PL, P_PR, P_PT, P_POSITION, P_TEXT_ALIGN,
    P_TEXT_DECO, P_TEXT_DECO_LINE, P_TEXT_INDENT, P_VALIGN, P_VISIBILITY, P_WHITE_SPACE, P_WIDTH,
};

/* ---------------------------------------------------------------- values */
enum { U_NONE, U_PX, U_EM, U_REM, U_PCT, U_EX, U_CH, U_PT, U_VW, U_VH, U_NUM, U_AUTO };
enum { V_LEN = 1, V_COLOR, V_KW, V_INHERIT, V_INITIAL };

struct val {
    uint8_t type, unit;
    int32_t v;              /* lengths and numbers: value * 100; colour: ARGB; keyword id */
};

struct decl {
    uint8_t prop, important;
    struct val v;
    const char *str;          /* content: the string */
};

/* keywords */
enum {
    K_NONE = 1, K_INLINE, K_BLOCK, K_INLINE_BLOCK, K_LIST_ITEM, K_TABLE, K_TABLE_ROW, K_TABLE_CELL,
    K_TABLE_ROW_GROUP, K_TABLE_HEADER_GROUP, K_TABLE_FOOTER_GROUP, K_TABLE_CAPTION, K_FLEX, K_GRID,
    K_INLINE_FLEX, K_CONTENTS, K_TABLE_COLUMN, K_TABLE_COLUMN_GROUP, K_INLINE_TABLE, K_FLOW_ROOT,
    K_NORMAL, K_BOLD, K_BOLDER, K_LIGHTER, K_ITALIC, K_OBLIQUE, K_LEFT, K_RIGHT, K_CENTER, K_JUSTIFY,
    K_START, K_END, K_UNDERLINE, K_LINE_THROUGH, K_OVERLINE, K_DISC, K_CIRCLE, K_SQUARE, K_DECIMAL,
    K_LOWER_ALPHA, K_UPPER_ALPHA, K_LOWER_ROMAN, K_UPPER_ROMAN, K_LOWER_LATIN, K_UPPER_LATIN,
    K_INSIDE, K_OUTSIDE, K_PRE, K_NOWRAP, K_PRE_WRAP, K_PRE_LINE, K_BREAK_SPACES, K_BASELINE, K_SUB,
    K_SUPER, K_MIDDLE, K_TOP, K_BOTTOM, K_TEXT_TOP, K_TEXT_BOTTOM, K_BOTH, K_HIDDEN, K_VISIBLE,
    K_COLLAPSE, K_SOLID, K_DASHED, K_DOTTED, K_DOUBLE, K_GROOVE, K_RIDGE, K_INSET, K_OUTSET,
    K_THIN, K_MEDIUM, K_THICK, K_BORDER_BOX, K_CONTENT_BOX, K_ABSOLUTE, K_FIXED, K_RELATIVE, K_STATIC,
    K_STICKY, K_XX_SMALL, K_X_SMALL, K_SMALL, K_LARGE, K_X_LARGE, K_XX_LARGE, K_XXX_LARGE, K_SMALLER,
    K_LARGER, K_SERIF, K_SANS_SERIF, K_MONOSPACE, K_CURSIVE, K_FANTASY, K_SYSTEM_UI, K_TRANSPARENT,
    K_CURRENTCOLOR, K_SCROLL, K_CLIP, K_SMALL_CAPS, K_RUBY, K_TABLE_CELL2, K_COUNT
};
/* keyword names from K_NONE on, packed */
static const char kwnames[] =
    "none\0" "inline\0" "block\0" "inline-block\0" "list-item\0" "table\0" "table-row\0" "table-cell\0"
    "table-row-group\0" "table-header-group\0" "table-footer-group\0" "table-caption\0" "flex\0" "grid\0"
    "inline-flex\0" "contents\0" "table-column\0" "table-column-group\0" "inline-table\0" "flow-root\0"
    "normal\0" "bold\0" "bolder\0" "lighter\0" "italic\0" "oblique\0" "left\0" "right\0" "center\0"
    "justify\0" "start\0" "end\0" "underline\0" "line-through\0" "overline\0" "disc\0" "circle\0" "square\0"
    "decimal\0" "lower-alpha\0" "upper-alpha\0" "lower-roman\0" "upper-roman\0" "lower-latin\0"
    "upper-latin\0" "inside\0" "outside\0" "pre\0" "nowrap\0" "pre-wrap\0" "pre-line\0" "break-spaces\0"
    "baseline\0" "sub\0" "super\0" "middle\0" "top\0" "bottom\0" "text-top\0" "text-bottom\0" "both\0"
    "hidden\0" "visible\0" "collapse\0" "solid\0" "dashed\0" "dotted\0" "double\0" "groove\0" "ridge\0"
    "inset\0" "outset\0" "thin\0" "medium\0" "thick\0" "border-box\0" "content-box\0" "absolute\0" "fixed\0"
    "relative\0" "static\0" "sticky\0" "xx-small\0" "x-small\0" "small\0" "large\0" "x-large\0" "xx-large\0"
    "xxx-large\0" "smaller\0" "larger\0" "serif\0" "sans-serif\0" "monospace\0" "cursive\0" "fantasy\0"
    "system-ui\0" "transparent\0" "currentcolor\0" "scroll\0" "clip\0" "small-caps\0" "ruby\0" "-\0";

static int ieq(const char *a, size_t n, const char *b)
{
    size_t i = 0;
    for (; i < n && b[i]; i++) if (k_tolower((unsigned char)a[i]) != b[i]) return 0;
    return i == n && !b[i];
}

/* index (from first) of s in a packed "a\0b\0" list, or -1 */
static int packed_find(const char *list, const char *s, size_t n)
{
    for (int i = 0; *list; i++, list += strlen(list) + 1) if (ieq(s, n, list)) return i;
    return -1;
}

static int kw_lookup(const char *s, size_t n)
{
    return packed_find(kwnames, s, n) + 1;
}

/* ---------------------------------------------------------------- colours */
static const char colornames[] =
    "aliceblue\0" "antiquewhite\0" "aqua\0" "aquamarine\0" "azure\0" "beige\0" "bisque\0" "black\0"
    "blanchedalmond\0" "blue\0" "blueviolet\0" "brown\0" "burlywood\0" "cadetblue\0" "chartreuse\0"
    "chocolate\0" "coral\0" "cornflowerblue\0" "cornsilk\0" "crimson\0" "cyan\0" "darkblue\0" "darkcyan\0"
    "darkgoldenrod\0" "darkgray\0" "darkgreen\0" "darkgrey\0" "darkkhaki\0" "darkmagenta\0" "darkolivegreen\0"
    "darkorange\0" "darkorchid\0" "darkred\0" "darksalmon\0" "darkseagreen\0" "darkslateblue\0"
    "darkslategray\0" "darkslategrey\0" "darkturquoise\0" "darkviolet\0" "deeppink\0" "deepskyblue\0"
    "dimgray\0" "dimgrey\0" "dodgerblue\0" "firebrick\0" "floralwhite\0" "forestgreen\0" "fuchsia\0"
    "gainsboro\0" "ghostwhite\0" "gold\0" "goldenrod\0" "gray\0" "green\0" "greenyellow\0" "grey\0"
    "honeydew\0" "hotpink\0" "indianred\0" "indigo\0" "ivory\0" "khaki\0" "lavender\0" "lavenderblush\0"
    "lawngreen\0" "lemonchiffon\0" "lightblue\0" "lightcoral\0" "lightcyan\0" "lightgoldenrodyellow\0"
    "lightgray\0" "lightgreen\0" "lightgrey\0" "lightpink\0" "lightsalmon\0" "lightseagreen\0"
    "lightskyblue\0" "lightslategray\0" "lightslategrey\0" "lightsteelblue\0" "lightyellow\0" "lime\0"
    "limegreen\0" "linen\0" "magenta\0" "maroon\0" "mediumaquamarine\0" "mediumblue\0" "mediumorchid\0"
    "mediumpurple\0" "mediumseagreen\0" "mediumslateblue\0" "mediumspringgreen\0" "mediumturquoise\0"
    "mediumvioletred\0" "midnightblue\0" "mintcream\0" "mistyrose\0" "moccasin\0" "navajowhite\0" "navy\0"
    "oldlace\0" "olive\0" "olivedrab\0" "orange\0" "orangered\0" "orchid\0" "palegoldenrod\0" "palegreen\0"
    "paleturquoise\0" "palevioletred\0" "papayawhip\0" "peachpuff\0" "peru\0" "pink\0" "plum\0" "powderblue\0"
    "purple\0" "rebeccapurple\0" "red\0" "rosybrown\0" "royalblue\0" "saddlebrown\0" "salmon\0" "sandybrown\0"
    "seagreen\0" "seashell\0" "sienna\0" "silver\0" "skyblue\0" "slateblue\0" "slategray\0" "slategrey\0"
    "snow\0" "springgreen\0" "steelblue\0" "tan\0" "teal\0" "thistle\0" "tomato\0" "turquoise\0" "violet\0"
    "wheat\0" "white\0" "whitesmoke\0" "yellow\0" "yellowgreen\0";
static const uint8_t colorrgb[][3] = {
    { 0xF0, 0xF8, 0xFF }, { 0xFA, 0xEB, 0xD7 }, { 0x00, 0xFF, 0xFF }, { 0x7F, 0xFF, 0xD4 },
    { 0xF0, 0xFF, 0xFF }, { 0xF5, 0xF5, 0xDC }, { 0xFF, 0xE4, 0xC4 }, { 0x00, 0x00, 0x00 },
    { 0xFF, 0xEB, 0xCD }, { 0x00, 0x00, 0xFF }, { 0x8A, 0x2B, 0xE2 }, { 0xA5, 0x2A, 0x2A },
    { 0xDE, 0xB8, 0x87 }, { 0x5F, 0x9E, 0xA0 }, { 0x7F, 0xFF, 0x00 }, { 0xD2, 0x69, 0x1E },
    { 0xFF, 0x7F, 0x50 }, { 0x64, 0x95, 0xED }, { 0xFF, 0xF8, 0xDC }, { 0xDC, 0x14, 0x3C },
    { 0x00, 0xFF, 0xFF }, { 0x00, 0x00, 0x8B }, { 0x00, 0x8B, 0x8B }, { 0xB8, 0x86, 0x0B },
    { 0xA9, 0xA9, 0xA9 }, { 0x00, 0x64, 0x00 }, { 0xA9, 0xA9, 0xA9 }, { 0xBD, 0xB7, 0x6B },
    { 0x8B, 0x00, 0x8B }, { 0x55, 0x6B, 0x2F }, { 0xFF, 0x8C, 0x00 }, { 0x99, 0x32, 0xCC },
    { 0x8B, 0x00, 0x00 }, { 0xE9, 0x96, 0x7A }, { 0x8F, 0xBC, 0x8F }, { 0x48, 0x3D, 0x8B },
    { 0x2F, 0x4F, 0x4F }, { 0x2F, 0x4F, 0x4F }, { 0x00, 0xCE, 0xD1 }, { 0x94, 0x00, 0xD3 },
    { 0xFF, 0x14, 0x93 }, { 0x00, 0xBF, 0xFF }, { 0x69, 0x69, 0x69 }, { 0x69, 0x69, 0x69 },
    { 0x1E, 0x90, 0xFF }, { 0xB2, 0x22, 0x22 }, { 0xFF, 0xFA, 0xF0 }, { 0x22, 0x8B, 0x22 },
    { 0xFF, 0x00, 0xFF }, { 0xDC, 0xDC, 0xDC }, { 0xF8, 0xF8, 0xFF }, { 0xFF, 0xD7, 0x00 },
    { 0xDA, 0xA5, 0x20 }, { 0x80, 0x80, 0x80 }, { 0x00, 0x80, 0x00 }, { 0xAD, 0xFF, 0x2F },
    { 0x80, 0x80, 0x80 }, { 0xF0, 0xFF, 0xF0 }, { 0xFF, 0x69, 0xB4 }, { 0xCD, 0x5C, 0x5C },
    { 0x4B, 0x00, 0x82 }, { 0xFF, 0xFF, 0xF0 }, { 0xF0, 0xE6, 0x8C }, { 0xE6, 0xE6, 0xFA },
    { 0xFF, 0xF0, 0xF5 }, { 0x7C, 0xFC, 0x00 }, { 0xFF, 0xFA, 0xCD }, { 0xAD, 0xD8, 0xE6 },
    { 0xF0, 0x80, 0x80 }, { 0xE0, 0xFF, 0xFF }, { 0xFA, 0xFA, 0xD2 }, { 0xD3, 0xD3, 0xD3 },
    { 0x90, 0xEE, 0x90 }, { 0xD3, 0xD3, 0xD3 }, { 0xFF, 0xB6, 0xC1 }, { 0xFF, 0xA0, 0x7A },
    { 0x20, 0xB2, 0xAA }, { 0x87, 0xCE, 0xFA }, { 0x77, 0x88, 0x99 }, { 0x77, 0x88, 0x99 },
    { 0xB0, 0xC4, 0xDE }, { 0xFF, 0xFF, 0xE0 }, { 0x00, 0xFF, 0x00 }, { 0x32, 0xCD, 0x32 },
    { 0xFA, 0xF0, 0xE6 }, { 0xFF, 0x00, 0xFF }, { 0x80, 0x00, 0x00 }, { 0x66, 0xCD, 0xAA },
    { 0x00, 0x00, 0xCD }, { 0xBA, 0x55, 0xD3 }, { 0x93, 0x70, 0xDB }, { 0x3C, 0xB3, 0x71 },
    { 0x7B, 0x68, 0xEE }, { 0x00, 0xFA, 0x9A }, { 0x48, 0xD1, 0xCC }, { 0xC7, 0x15, 0x85 },
    { 0x19, 0x19, 0x70 }, { 0xF5, 0xFF, 0xFA }, { 0xFF, 0xE4, 0xE1 }, { 0xFF, 0xE4, 0xB5 },
    { 0xFF, 0xDE, 0xAD }, { 0x00, 0x00, 0x80 }, { 0xFD, 0xF5, 0xE6 }, { 0x80, 0x80, 0x00 },
    { 0x6B, 0x8E, 0x23 }, { 0xFF, 0xA5, 0x00 }, { 0xFF, 0x45, 0x00 }, { 0xDA, 0x70, 0xD6 },
    { 0xEE, 0xE8, 0xAA }, { 0x98, 0xFB, 0x98 }, { 0xAF, 0xEE, 0xEE }, { 0xDB, 0x70, 0x93 },
    { 0xFF, 0xEF, 0xD5 }, { 0xFF, 0xDA, 0xB9 }, { 0xCD, 0x85, 0x3F }, { 0xFF, 0xC0, 0xCB },
    { 0xDD, 0xA0, 0xDD }, { 0xB0, 0xE0, 0xE6 }, { 0x80, 0x00, 0x80 }, { 0x66, 0x33, 0x99 },
    { 0xFF, 0x00, 0x00 }, { 0xBC, 0x8F, 0x8F }, { 0x41, 0x69, 0xE1 }, { 0x8B, 0x45, 0x13 },
    { 0xFA, 0x80, 0x72 }, { 0xF4, 0xA4, 0x60 }, { 0x2E, 0x8B, 0x57 }, { 0xFF, 0xF5, 0xEE },
    { 0xA0, 0x52, 0x2D }, { 0xC0, 0xC0, 0xC0 }, { 0x87, 0xCE, 0xEB }, { 0x6A, 0x5A, 0xCD },
    { 0x70, 0x80, 0x90 }, { 0x70, 0x80, 0x90 }, { 0xFF, 0xFA, 0xFA }, { 0x00, 0xFF, 0x7F },
    { 0x46, 0x82, 0xB4 }, { 0xD2, 0xB4, 0x8C }, { 0x00, 0x80, 0x80 }, { 0xD8, 0xBF, 0xD8 },
    { 0xFF, 0x63, 0x47 }, { 0x40, 0xE0, 0xD0 }, { 0xEE, 0x82, 0xEE }, { 0xF5, 0xDE, 0xB3 },
    { 0xFF, 0xFF, 0xFF }, { 0xF5, 0xF5, 0xF5 }, { 0xFF, 0xFF, 0x00 }, { 0x9A, 0xCD, 0x32 },
};

static int hexd(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = k_tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* a number with optional fraction, *100; returns chars used (0 = none) */
static int num100(const char *s, size_t n, long *out)
{
    size_t i = 0;
    int neg = 0;
    long v = 0, f = 0, fd = 0;
    if (i < n && (s[i] == '-' || s[i] == '+')) { neg = s[i] == '-'; i++; }
    size_t st = i;
    while (i < n && k_isdigit((unsigned char)s[i])) { if (v < 100000000) v = v * 10 + (s[i] - '0'); i++; }
    if (i < n && s[i] == '.') {
        i++;
        while (i < n && k_isdigit((unsigned char)s[i])) { if (fd < 2) { f = f * 10 + (s[i] - '0'); fd++; } i++; }
    }
    if (i == st || (i == st + 1 && s[st] == '.')) return 0;
    while (fd < 2) { f *= 10; fd++; }
    /* exponent (1e3) is rare in CSS: skip */
    *out = (neg ? -1 : 1) * (v * 100 + f);
    return (int)i;
}

static int clamp255(long v) { return v < 0 ? 0 : v > 255 ? 255 : (int)v; }

static uint32_t hsl_rgb(long h, long s, long l)     /* h degrees, s/l 0..1000 */
{
    h %= 360;
    if (h < 0) h += 360;
    long c = (1000 - (2 * l - 1000 < 0 ? 1000 - 2 * l : 2 * l - 1000)) * s / 1000;   /* chroma * 1000 */
    long hp = h * 1000 / 60, x = c * (1000 - ((hp % 2000) - 1000 < 0 ? 1000 - hp % 2000 : hp % 2000 - 1000)) / 1000;
    long r = 0, g = 0, b = 0;
    switch (h / 60) {
    case 0: r = c; g = x; break;
    case 1: r = x; g = c; break;
    case 2: g = c; b = x; break;
    case 3: g = x; b = c; break;
    case 4: r = x; b = c; break;
    default: r = c; b = x; break;
    }
    long m = l - c / 2;
    return (uint32_t)clamp255((r + m) * 255 / 1000) << 16 | (uint32_t)clamp255((g + m) * 255 / 1000) << 8 |
           (uint32_t)clamp255((b + m) * 255 / 1000);
}

/* parse a colour in s[0..n); 1 and *c (ARGB) or 0 */
static int parse_color(const char *s, size_t n, uint32_t *c)
{
    if (!n) return 0;
    if (s[0] == '#') {
        int d[8], k = 0;
        for (size_t i = 1; i < n; i++) {
            int v = hexd((unsigned char)s[i]);
            if (v < 0 || k >= 8) return 0;
            d[k++] = v;
        }
        if (k == 3 || k == 4) {
            uint32_t a = k == 4 ? (uint32_t)(d[3] * 17) : 255;
            *c = a << 24 | (uint32_t)(d[0] * 17) << 16 | (uint32_t)(d[1] * 17) << 8 | (uint32_t)(d[2] * 17);
            return 1;
        }
        if (k == 6 || k == 8) {
            uint32_t a = k == 8 ? (uint32_t)(d[6] * 16 + d[7]) : 255;
            *c = a << 24 | (uint32_t)(d[0] * 16 + d[1]) << 16 | (uint32_t)(d[2] * 16 + d[3]) << 8 | (uint32_t)(d[4] * 16 + d[5]);
            return 1;
        }
        return 0;
    }
    size_t fn = 0;
    while (fn < n && s[fn] != '(') fn++;
    if (fn < n && ieq(s, fn, "light-dark")) {
        /* the light scheme's colour: the first argument */
        size_t a0 = fn + 1, e = a0;
        int depth = 0;
        while (e < n && (depth || s[e] != ',')) { if (s[e] == '(') depth++; else if (s[e] == ')') { if (!depth) break; depth--; } e++; }
        while (a0 < e && s[a0] == ' ') a0++;
        while (e > a0 && s[e - 1] == ' ') e--;
        return e > a0 && parse_color(s + a0, e - a0, c);
    }
    if (fn < n) {
        int rgb = ieq(s, fn, "rgb") || ieq(s, fn, "rgba"), hsl = ieq(s, fn, "hsl") || ieq(s, fn, "hsla");
        if (!rgb && !hsl) return 0;
        long v[4] = { 0, 0, 0, 100 };
        int pct[4] = { 0 }, k = 0;
        size_t i = fn + 1;
        while (i < n && k < 4) {
            while (i < n && (s[i] == ' ' || s[i] == ',' || s[i] == '/')) i++;
            if (i >= n || s[i] == ')') break;
            long x;
            int u = num100(s + i, n - i, &x);
            if (!u) return 0;
            i += (size_t)u;
            if (i < n && s[i] == '%') { pct[k] = 1; i++; }
            else while (i < n && k_isalpha((unsigned char)s[i])) i++;   /* deg */
            v[k++] = x;
        }
        if (k < 3) return 0;
        long a = k == 4 ? (pct[3] ? v[3] * 255 / 10000 : v[3] * 255 / 100) : 255;
        if (rgb) {
            long r[3];
            for (int j = 0; j < 3; j++) r[j] = pct[j] ? v[j] * 255 / 10000 : v[j] / 100;
            *c = (uint32_t)clamp255(a) << 24 | (uint32_t)clamp255(r[0]) << 16 | (uint32_t)clamp255(r[1]) << 8 |
                 (uint32_t)clamp255(r[2]);
        } else {
            *c = (uint32_t)clamp255(a) << 24 | hsl_rgb(v[0] / 100, v[1] / 10, v[2] / 10);
        }
        return 1;
    }
    if (ieq(s, n, "transparent")) { *c = 0; return 1; }
    int i = packed_find(colornames, s, n);
    if (i < 0) return 0;
    *c = 0xFF000000u | (uint32_t)colorrgb[i][0] << 16 | (uint32_t)colorrgb[i][1] << 8 | colorrgb[i][2];
    return 1;
}

uint32_t br_css_color(const char *s, int *ok)
{
    uint32_t c = 0;
    size_t n = strlen(s);
    while (n && k_isspace((unsigned char)s[n - 1])) n--;
    while (n && k_isspace((unsigned char)*s)) { s++; n--; }
    int r = parse_color(s, n, &c);
    if (!r && n >= 3 && n <= 8 && s[0] != '#') {       /* <font color=ff0000> */
        char t[10];
        t[0] = '#';
        memcpy(t + 1, s, n);
        r = parse_color(t, n + 1, &c);
    }
    if (ok) *ok = r;
    return c;
}

/* ---------------------------------------------------------------- tokens */
/* split a value into components: whitespace separates, () and quotes group,
 * commas become their own component */
#define MAXC 16
struct comp { const char *s; int n; };
static int split(const char *s, size_t n, struct comp *c)
{
    int k = 0;
    size_t i = 0;
    while (i < n && k < MAXC) {
        while (i < n && k_isspace((unsigned char)s[i])) i++;
        if (i >= n) break;
        size_t st = i;
        if (s[i] == ',' || s[i] == '/') { i++; }
        else if (s[i] == '"' || s[i] == '\'') {
            char q = s[i++];
            while (i < n && s[i] != q) i++;
            if (i < n) i++;
        } else {
            int depth = 0;
            while (i < n && (depth || (!k_isspace((unsigned char)s[i]) && s[i] != ',' && !(s[i] == '/' && i > st)))) {
                if (s[i] == '(') depth++;
                else if (s[i] == ')' && depth) depth--;
                i++;
            }
        }
        c[k].s = s + st;
        c[k].n = (int)(i - st);
        k++;
    }
    return k;
}

static int parse_len(const char *s, size_t n, struct val *v)
{
    long x;
    int u = num100(s, n, &x);
    if (!u) {
        int kw = kw_lookup(s, n);
        if (kw == 0 && ieq(s, n, "auto")) { v->type = V_LEN; v->unit = U_AUTO; v->v = 0; return 1; }
        return 0;
    }
    const char *r = s + u;
    size_t rn = n - (size_t)u;
    v->type = V_LEN;
    v->v = (int32_t)x;
    if (!rn) v->unit = x == 0 ? U_PX : U_NUM;
    else if (ieq(r, rn, "px")) v->unit = U_PX;
    else if (ieq(r, rn, "em")) v->unit = U_EM;
    else if (ieq(r, rn, "rem")) v->unit = U_REM;
    else if (ieq(r, rn, "%")) v->unit = U_PCT;
    else if (ieq(r, rn, "ex")) v->unit = U_EX;
    else if (ieq(r, rn, "ch")) v->unit = U_CH;
    else if (ieq(r, rn, "pt")) v->unit = U_PT;
    else if (ieq(r, rn, "pc")) { v->unit = U_PT; v->v *= 12; }
    else if (ieq(r, rn, "in")) { v->unit = U_PX; v->v *= 96; }
    else if (ieq(r, rn, "cm")) { v->unit = U_PX; v->v = v->v * 378 / 10; }
    else if (ieq(r, rn, "mm")) { v->unit = U_PX; v->v = v->v * 378 / 100; }
    else if (ieq(r, rn, "vw")) v->unit = U_VW;
    else if (ieq(r, rn, "vh")) v->unit = U_VH;
    else return 0;
    return 1;
}

/* ---------------------------------------------------------------- selectors */
#define PS_LINK        0x01
#define PS_FIRST_CHILD 0x02
#define PS_LAST_CHILD  0x04
#define PS_NEVER       0x08
#define PS_ROOT        0x10
#define PS_EMPTY       0x20
#define PS_NTH         0x40
#define PS_NOT         0x80
#define PS_BEFORE      0x100
#define PS_AFTER       0x200

struct sattr { const char *name; const char *val; char op; };
struct sel {
    const char *tag;            /* 0 = any */
    uint8_t tagid;
    const char *id;
    const char *cls[8];
    uint8_t ncls, nattr, comb;  /* comb joins this compound to prev */
    uint16_t ps;
    int nth_a, nth_b;
    struct sattr attr[4];
    struct sel *nots;           /* :not(compound) */
    struct sel *prev;
};

struct rule {
    struct sel *sel;            /* rightmost compound */
    uint32_t spec, order;
    struct decl *d;
    int nd;
    uint8_t origin;
};

struct br_sheet {
    struct rule *rules;
    int n, cap;
    struct br_sheet *next;
};

struct parser {
    struct br_arena *a;
    struct br_sheet *sh;
    const char *s;
    size_t n, i;
    int origin, vw;
    uint32_t *order;
};

static uint32_t g_order;      /* rule order across sheets (reset per cascade source build) */

static void skip_ws(struct parser *p)
{
    for (;;) {
        while (p->i < p->n && k_isspace((unsigned char)p->s[p->i])) p->i++;
        if (p->i + 1 < p->n && p->s[p->i] == '/' && p->s[p->i + 1] == '*') {
            p->i += 2;
            while (p->i + 1 < p->n && !(p->s[p->i] == '*' && p->s[p->i + 1] == '/')) p->i++;
            p->i = p->i + 2 <= p->n ? p->i + 2 : p->n;
            continue;
        }
        if (p->i + 3 < p->n && !strncmp(p->s + p->i, "<!--", 4)) { p->i += 4; continue; }
        if (p->i + 2 < p->n && !strncmp(p->s + p->i, "-->", 3)) { p->i += 3; continue; }
        break;
    }
}

/* skip a {...} block (p->i at '{'), honouring nesting and strings */
static void skip_block(struct parser *p)
{
    int depth = 0;
    while (p->i < p->n) {
        char c = p->s[p->i++];
        if (c == '{') depth++;
        else if (c == '}') { if (--depth <= 0) return; }
        else if (c == '"' || c == '\'') { while (p->i < p->n && p->s[p->i] != c) { if (p->s[p->i] == '\\') p->i++; p->i++; } p->i++; }
        else if (c == '/' && p->i < p->n && p->s[p->i] == '*') {
            p->i++;
            while (p->i + 1 < p->n && !(p->s[p->i] == '*' && p->s[p->i + 1] == '/')) p->i++;
            p->i += 2;
        }
    }
}

static int ident_char(int c) { return k_isalnum(c) || c == '-' || c == '_' || c >= 0x80 || c == '\\'; }

static char *ident(struct parser *p, const char *s, size_t n, size_t *i, int lower)
{
    size_t st = *i;
    while (*i < n && ident_char((unsigned char)s[*i])) { if (s[*i] == '\\' && *i + 1 < n) (*i)++; (*i)++; }
    char *r = br_strndup(p->a, s + st, *i - st);
    if (r) {
        /* drop backslash escapes ("\:" in Tailwind-style names) */
        char *o = r;
        for (char *q = r; *q; q++) { if (*q == '\\' && q[1]) q++; *o++ = lower ? (char)k_tolower((unsigned char)*q) : *q; }
        *o = 0;
    }
    return r;
}

static uint32_t spec_of(const struct sel *s)
{
    uint32_t a = 0, b = 0, c = 0;
    for (; s; s = s->prev) {
        if (s->id) a++;
        b += s->ncls + s->nattr;
        if (s->ps & (PS_LINK | PS_FIRST_CHILD | PS_LAST_CHILD | PS_ROOT | PS_EMPTY | PS_NTH | PS_NEVER)) b++;
        if (s->nots) { if (s->nots->id) a++; b += s->nots->ncls + s->nots->nattr; if (s->nots->tag) c++; }
        if (s->tag) c++;
    }
    if (a > 255) a = 255;
    if (b > 255) b = 255;
    if (c > 255) c = 255;
    return a << 16 | b << 8 | c;
}

/* parse an+b ("odd", "even", "3", "2n+1", "-n+3") */
static void parse_nth(const char *s, size_t n, int *a, int *b)
{
    while (n && k_isspace((unsigned char)*s)) { s++; n--; }
    while (n && k_isspace((unsigned char)s[n - 1])) n--;
    *a = 0; *b = 0;
    if (ieq(s, n, "odd")) { *a = 2; *b = 1; return; }
    if (ieq(s, n, "even")) { *a = 2; *b = 0; return; }
    size_t i = 0;
    int sign = 1, v = 0, have = 0;
    if (i < n && (s[i] == '-' || s[i] == '+')) { sign = s[i] == '-' ? -1 : 1; i++; }
    while (i < n && k_isdigit((unsigned char)s[i])) { v = v * 10 + s[i] - '0'; have = 1; i++; if (v > 100000) break; }
    if (i < n && (s[i] == 'n' || s[i] == 'N')) {
        *a = sign * (have ? v : 1);
        i++;
        while (i < n && s[i] == ' ') i++;
        sign = 1;
        if (i < n && (s[i] == '-' || s[i] == '+')) { sign = s[i] == '-' ? -1 : 1; i++; }
        while (i < n && s[i] == ' ') i++;
        v = 0;
        while (i < n && k_isdigit((unsigned char)s[i])) { v = v * 10 + s[i] - '0'; i++; if (v > 100000) break; }
        *b = sign * v;
    } else *b = sign * v;
}

/* one compound selector at s[*i]; 0 when it is unusable */
static struct sel *compound(struct parser *p, const char *s, size_t n, size_t *i)
{
    struct sel *c = br_alloc(p->a, sizeof *c);
    if (!c) return 0;
    int any = 0;
    if (*i < n && s[*i] == '*') { (*i)++; any = 1; }
    else if (*i < n && ident_char((unsigned char)s[*i]) && s[*i] != '-' ) {
        c->tag = ident(p, s, n, i, 1);
        c->tagid = (uint8_t)br_tag_id(c->tag, strlen(c->tag));
        any = 1;
    } else if (*i < n && s[*i] == '-' && *i + 1 < n && ident_char((unsigned char)s[*i + 1])) {
        c->tag = ident(p, s, n, i, 1);          /* custom element names */
        any = 1;
    }
    while (*i < n) {
        char ch = s[*i];
        if (ch == '#') {
            (*i)++;
            c->id = ident(p, s, n, i, 0);
        } else if (ch == '.') {
            (*i)++;
            char *cl = ident(p, s, n, i, 0);
            if (c->ncls < 8) c->cls[c->ncls++] = cl;
            else c->ps |= PS_NEVER;
        } else if (ch == '[') {
            (*i)++;
            while (*i < n && s[*i] == ' ') (*i)++;
            struct sattr at = { 0, 0, 0 };
            at.name = ident(p, s, n, i, 1);
            while (*i < n && s[*i] == ' ') (*i)++;
            if (*i < n && s[*i] != ']') {
                char op = s[*i];
                if (op == '=') { at.op = '='; (*i)++; }
                else if (*i + 1 < n && s[*i + 1] == '=' && (op == '~' || op == '|' || op == '^' || op == '$' || op == '*')) {
                    at.op = op;
                    *i += 2;
                } else at.op = '?';
                while (*i < n && s[*i] == ' ') (*i)++;
                if (*i < n && (s[*i] == '"' || s[*i] == '\'')) {
                    char q = s[(*i)++];
                    size_t st = *i;
                    while (*i < n && s[*i] != q) (*i)++;
                    at.val = br_strndup(p->a, s + st, *i - st);
                    if (*i < n) (*i)++;
                } else at.val = ident(p, s, n, i, 0);
                while (*i < n && s[*i] != ']') {
                    if (s[*i] == 'i' || s[*i] == 's' || s[*i] == ' ') (*i)++;   /* [a=b i] */
                    else { at.op = '?'; (*i)++; }
                }
            }
            if (*i < n && s[*i] == ']') (*i)++;
            if (at.op == '?' || c->nattr >= 4) c->ps |= PS_NEVER;
            else c->attr[c->nattr++] = at;
        } else if (ch == ':') {
            (*i)++;
            int elem = 0;
            if (*i < n && s[*i] == ':') { (*i)++; elem = 1; }
            size_t st = *i;
            while (*i < n && ident_char((unsigned char)s[*i])) (*i)++;
            const char *nm = s + st;
            size_t nl = *i - st;
            const char *arg = 0;
            size_t al = 0;
            if (*i < n && s[*i] == '(') {
                int depth = 1;
                size_t as = ++(*i);
                while (*i < n && depth) { if (s[*i] == '(') depth++; else if (s[*i] == ')') depth--; (*i)++; }
                arg = s + as;
                al = *i - as - (depth ? 0 : 1);
            }
            if (ieq(nm, nl, "before")) c->ps |= PS_BEFORE;
            else if (ieq(nm, nl, "after")) c->ps |= PS_AFTER;
            else if (elem) c->ps |= PS_NEVER;                     /* ::marker, ::placeholder ... */
            else if (ieq(nm, nl, "link") || ieq(nm, nl, "any-link")) c->ps |= PS_LINK;
            else if (ieq(nm, nl, "first-child")) c->ps |= PS_FIRST_CHILD;
            else if (ieq(nm, nl, "last-child")) c->ps |= PS_LAST_CHILD;
            else if (ieq(nm, nl, "only-child")) c->ps |= PS_FIRST_CHILD | PS_LAST_CHILD;
            else if (ieq(nm, nl, "root")) c->ps |= PS_ROOT;
            else if (ieq(nm, nl, "empty")) c->ps |= PS_EMPTY;
            else if (ieq(nm, nl, "nth-child") && arg) { c->ps |= PS_NTH; parse_nth(arg, al, &c->nth_a, &c->nth_b); }
            else if (ieq(nm, nl, "not") && arg && !c->nots) {
                size_t k = 0;
                struct sel *ns = compound(p, arg, al, &k);
                while (k < al && arg[k] == ' ') k++;
                if (!ns || k < al) c->ps |= PS_NEVER;   /* lists / complex :not unsupported */
                else c->nots = ns;
            } else if (ieq(nm, nl, "first-line") || ieq(nm, nl, "first-letter")) c->ps |= PS_NEVER;
            else if (ieq(nm, nl, "lang") || ieq(nm, nl, "dir")) { /* assume it matches */ }
            else c->ps |= PS_NEVER;                     /* :hover, :visited, :focus ... */
        } else break;
        any = 1;
    }
    return any ? c : 0;
}

/* a selector list up to '{'; returns rules appended (shares decls later) */
static int selectors(struct parser *p, const char *s, size_t n, struct sel **out, int max)
{
    int k = 0;
    size_t i = 0;
    while (i < n && k < max) {
        struct sel *last = 0;
        int bad = 0;
        char comb = 0;
        for (;;) {
            while (i < n && k_isspace((unsigned char)s[i])) { i++; if (last && !comb) comb = ' '; }
            if (i >= n || s[i] == ',') break;
            if (s[i] == '>' || s[i] == '+' || s[i] == '~') {
                comb = s[i++];
                continue;
            }
            struct sel *c = compound(p, s, n, &i);
            if (!c) { bad = 1; break; }
            if (last) { c->prev = last; c->comb = (uint8_t)(comb ? comb : ' '); }
            else if (comb) { bad = 1; break; }
            last = c;
            comb = 0;
        }
        if (bad) {
            /* skip to the next comma */
            while (i < n && s[i] != ',') i++;
        } else if (last) out[k++] = last;
        if (i < n && s[i] == ',') i++;
    }
    return k;
}

/* ------------------------------------------------------------ declarations */
static int prop_lookup(const char *s, size_t n)
{
    int i = packed_find(propnames, s, n);
    return i < 0 ? 0 : propids[i];
}

struct dlist { struct decl d[96]; int n; struct br_arena *a; };

static void add(struct dlist *l, int prop, const struct val *v, int imp)
{
    if (l->n >= (int)KARRAY_SIZE(l->d)) return;
    l->d[l->n].prop = (uint8_t)prop;
    l->d[l->n].important = (uint8_t)imp;
    l->d[l->n].v = *v;
    l->d[l->n].str = 0;
    l->n++;
}

static int border_style_kw(int kw) { return kw == K_NONE || kw == K_HIDDEN || (kw >= K_SOLID && kw <= K_OUTSET); }

static int one_value(int prop, const char *s, size_t n, struct val *v)
{
    memset(v, 0, sizeof *v);
    if (ieq(s, n, "inherit")) { v->type = V_INHERIT; return 1; }
    if (ieq(s, n, "initial") || ieq(s, n, "unset") || ieq(s, n, "revert")) { v->type = V_INITIAL; return 1; }
    switch (prop) {
    case P_COLOR: case P_BG: case P_BTC: case P_BRC: case P_BBC: case P_BLC: {
        uint32_t c;
        if (ieq(s, n, "currentcolor")) { v->type = V_KW; v->v = K_CURRENTCOLOR; return 1; }
        if (!parse_color(s, n, &c)) return 0;
        v->type = V_COLOR;
        v->v = (int32_t)c;
        return 1;
    }
    case P_FONT_FAMILY: case P_DISPLAY: case P_FONT_STYLE: case P_TEXT_ALIGN: case P_TEXT_DECO:
    case P_LIST_TYPE: case P_LIST_POS: case P_WHITE_SPACE: case P_FLOAT: case P_CLEAR: case P_VISIBILITY:
    case P_BOX_SIZING: case P_POSITION: case P_OVERFLOW: case P_BTS: case P_BRS: case P_BBS: case P_BLS:
    case P_BORDER_COLLAPSE: {
        int kw = kw_lookup(s, n);
        if (!kw) return 0;
        v->type = V_KW;
        v->v = kw;
        return 1;
    }
    case P_FONT_WEIGHT: {
        int kw = kw_lookup(s, n);
        if (kw == K_NORMAL || kw == K_BOLD || kw == K_BOLDER || kw == K_LIGHTER) { v->type = V_KW; v->v = kw; return 1; }
        long x;
        if (num100(s, n, &x) == (int)n) { v->type = V_LEN; v->unit = U_NUM; v->v = (int32_t)x; return 1; }
        return 0;
    }
    case P_FONT_SIZE: {
        int kw = kw_lookup(s, n);
        if (kw >= K_XX_SMALL && kw <= K_LARGER) { v->type = V_KW; v->v = kw; return 1; }
        if (kw == K_MEDIUM) { v->type = V_KW; v->v = K_MEDIUM; return 1; }
        return parse_len(s, n, v) && v->unit != U_NUM && v->unit != U_AUTO;
    }
    case P_LINE_HEIGHT: {
        if (ieq(s, n, "normal")) { v->type = V_KW; v->v = K_NORMAL; return 1; }
        return parse_len(s, n, v) && v->unit != U_AUTO;
    }
    case P_VALIGN: {
        int kw = kw_lookup(s, n);
        if (kw) { v->type = V_KW; v->v = kw; return 1; }
        return parse_len(s, n, v);
    }
    case P_BTW: case P_BRW: case P_BBW: case P_BLW: {
        int kw = kw_lookup(s, n);
        if (kw == K_THIN) { v->type = V_LEN; v->unit = U_PX; v->v = 100; return 1; }
        if (kw == K_MEDIUM) { v->type = V_LEN; v->unit = U_PX; v->v = 300; return 1; }
        if (kw == K_THICK) { v->type = V_LEN; v->unit = U_PX; v->v = 500; return 1; }
        return parse_len(s, n, v) && v->unit != U_PCT && v->unit != U_AUTO && v->unit != U_NUM;
    }
    case P_WIDTH: case P_HEIGHT: case P_MIN_W: case P_MAX_W: case P_MT: case P_MR: case P_MB: case P_ML: {
        if (ieq(s, n, "none") && prop == P_MAX_W) { v->type = V_LEN; v->unit = U_AUTO; return 1; }
        if (ieq(s, n, "fit-content") || ieq(s, n, "max-content") || ieq(s, n, "min-content")) {
            v->type = V_LEN; v->unit = U_AUTO; return 1;
        }
        if (!parse_len(s, n, v)) {
            /* calc(100% - 2em) and friends: keep the first term */
            if (n > 5 && ieq(s, 5, "calc(")) {
                size_t k = 5;
                while (k < n && s[k] == ' ') k++;
                size_t e = k;
                while (e < n && s[e] != ' ' && s[e] != ')') e++;
                return parse_len(s + k, e - k, v) && v->unit != U_NUM;
            }
            return 0;
        }
        return v->unit != U_NUM || v->v == 0;
    }
    case P_PT: case P_PR: case P_PB: case P_PL: case P_TEXT_INDENT: case P_BORDER_SPACING:
        return parse_len(s, n, v) && v->unit != U_AUTO && (v->unit != U_NUM || v->v == 0);
    }
    return 0;
}

static void four(struct dlist *l, int p0, struct comp *c, int k, int imp)
{
    struct val v[4];
    int m = 0;
    for (int i = 0; i < k && m < 4; i++) {
        if (c[i].n == 1 && (c[i].s[0] == ',' || c[i].s[0] == '/')) return;
        if (!one_value(p0, c[i].s, (size_t)c[i].n, &v[m])) return;
        m++;
    }
    if (!m) return;
    struct val t = v[0], r = m > 1 ? v[1] : t, b = m > 2 ? v[2] : t, lf = m > 3 ? v[3] : r;
    /* p0..p0+3 are top right bottom left for margin/padding/border-*-x */
    int step = (p0 >= P_BTW && p0 <= P_BLC) ? 1 : 1;
    add(l, p0, &t, imp);
    add(l, p0 + step, &r, imp);
    add(l, p0 + 2 * step, &b, imp);
    add(l, p0 + 3 * step, &lf, imp);
}

static void border_side(struct dlist *l, int wprop, int sprop, int cprop, struct comp *c, int k, int imp)
{
    struct val w = { V_LEN, U_PX, 300 }, st = { V_KW, 0, K_NONE }, col = { V_KW, 0, K_CURRENTCOLOR };
    for (int i = 0; i < k; i++) {
        struct val v;
        int kw = kw_lookup(c[i].s, (size_t)c[i].n);
        if (border_style_kw(kw)) { st.type = V_KW; st.v = kw; }
        else if (one_value(P_BTW, c[i].s, (size_t)c[i].n, &v)) w = v;
        else if (one_value(P_BTC, c[i].s, (size_t)c[i].n, &v)) col = v;
        else if (ieq(c[i].s, (size_t)c[i].n, "inherit")) return;
    }
    add(l, wprop, &w, imp);
    add(l, sprop, &st, imp);
    add(l, cprop, &col, imp);
}

/* var(--x, fallback) -> fallback (custom properties are not tracked); -1 when
 * a var() has no fallback */
static int subst_var(const char *v, size_t n, char *out, size_t cap, int depth)
{
    size_t k = 0, i = 0;
    while (i < n) {
        if (i + 4 <= n && !memcmp(v + i, "var(", 4) && depth < 4) {
            size_t j = i + 4, comma = 0;
            int d = 0;
            while (j < n && (d || v[j] != ')')) {
                if (v[j] == '(') d++;
                else if (v[j] == ')') d--;
                else if (v[j] == ',' && !d && !comma) comma = j;
                j++;
            }
            if (!comma) return -1;
            int r = subst_var(v + comma + 1, j - comma - 1, out + k, cap - k, depth + 1);
            if (r < 0) return -1;
            k += (size_t)r;
            i = j + 1;
            continue;
        }
        if (k + 1 >= cap) return -1;
        out[k++] = v[i++];
    }
    out[k] = 0;
    return (int)k;
}

static int hexd(int c);

/* content: "a" "b" -> the concatenated string; none/normal -> ""; else 0 */
static char *content_str(struct br_arena *a, const char *v, size_t n)
{
    if (!a) return 0;
    if (ieq(v, n, "none") || ieq(v, n, "normal")) return br_strdup(a, "");
    char *o = br_alloc(a, n * 2 + 1);
    if (!o) return 0;
    size_t k = 0, i = 0;
    while (i < n) {
        while (i < n && k_isspace((unsigned char)v[i])) i++;
        if (i >= n) break;
        if (v[i] != '"' && v[i] != '\'') return 0;      /* counter(), attr(), url() ... */
        char q = v[i++];
        while (i < n && v[i] != q) {
            if (v[i] == '\\' && i + 1 < n) {
                i++;
                if (hexd((unsigned char)v[i]) >= 0) {
                    uint32_t cp = 0;
                    int d = 0;
                    while (i < n && d < 6 && hexd((unsigned char)v[i]) >= 0) { cp = cp * 16 + (uint32_t)hexd((unsigned char)v[i]); i++; d++; }
                    if (i < n && v[i] == ' ') i++;
                    if (!cp || cp > 0x10FFFF) cp = 0xFFFD;
                    if (k + 4 < n * 2) k += (size_t)utf8_encode(cp, o + k);
                    continue;
                }
            }
            if (k + 1 < n * 2) o[k++] = v[i];
            i++;
        }
        i++;
    }
    o[k] = 0;
    return o;
}

static void declaration(struct dlist *l, const char *name, size_t nn, const char *val, size_t vn)
{
    int prop = prop_lookup(name, nn);
    if (!prop) return;
    char vbuf[512];
    for (size_t i = 0; i + 4 <= vn; i++)
        if (!memcmp(val + i, "var(", 4)) {
            int r = subst_var(val, vn, vbuf, sizeof vbuf, 0);
            if (r < 0) return;
            val = vbuf;
            vn = (size_t)r;
            break;
        }
    int imp = 0;
    /* !important */
    for (size_t k = vn; k > 0; k--) {
        if (val[k - 1] == '!') {
            size_t e = k;
            while (e < vn && k_isspace((unsigned char)val[e])) e++;
            if (vn - e >= 9 && ieq(val + e, 9, "important")) { imp = 1; vn = k - 1; }
            break;
        }
    }
    while (vn && k_isspace((unsigned char)val[vn - 1])) vn--;
    while (vn && k_isspace((unsigned char)*val)) { val++; vn--; }
    if (!vn) return;
    struct comp c[MAXC];
    int k = split(val, vn, c);
    struct val v;
    memset(&v, 0, sizeof v);
    switch (prop) {
    case P_CONTENT: {
        char *str = content_str(l->a, val, vn);
        if (!str) return;
        v.type = V_KW;
        add(l, P_CONTENT, &v, imp);
        l->d[l->n - 1].str = str;
        return;
    }
    case P_MASK:
        v.type = V_KW;
        v.v = !ieq(val, vn, "none");
        add(l, P_MASK, &v, imp);
        return;
    case P_FLEX_DIRECTION:
        v.type = V_KW;
        v.v = vn >= 6 && ieq(val, 6, "column");
        add(l, P_FLEX_DIRECTION, &v, imp);
        return;
    case P_MARGIN: four(l, P_MT, c, k, imp); return;
    case P_PADDING: four(l, P_PT, c, k, imp); return;
    case P_BORDER_W: four(l, P_BTW, c, k, imp); return;
    case P_BORDER_S: four(l, P_BTS, c, k, imp); return;
    case P_BORDER_C: four(l, P_BTC, c, k, imp); return;
    case P_BORDER:
        border_side(l, P_BTW, P_BTS, P_BTC, c, k, imp);
        border_side(l, P_BRW, P_BRS, P_BRC, c, k, imp);
        border_side(l, P_BBW, P_BBS, P_BBC, c, k, imp);
        border_side(l, P_BLW, P_BLS, P_BLC, c, k, imp);
        return;
    case P_BORDER_T: border_side(l, P_BTW, P_BTS, P_BTC, c, k, imp); return;
    case P_BORDER_R: border_side(l, P_BRW, P_BRS, P_BRC, c, k, imp); return;
    case P_BORDER_B: border_side(l, P_BBW, P_BBS, P_BBC, c, k, imp); return;
    case P_BORDER_L: border_side(l, P_BLW, P_BLS, P_BLC, c, k, imp); return;
    case P_BACKGROUND: {
        struct val col = { V_COLOR, 0, 0 };
        for (int i = 0; i < k; i++)
            if (one_value(P_BG, c[i].s, (size_t)c[i].n, &v) && v.type != V_INITIAL) col = v;
        add(l, P_BG, &col, imp);
        return;
    }
    case P_LIST_STYLE:
        for (int i = 0; i < k; i++) {
            if (one_value(P_LIST_TYPE, c[i].s, (size_t)c[i].n, &v)) {
                if (v.type == V_KW && (v.v == K_INSIDE || v.v == K_OUTSIDE)) add(l, P_LIST_POS, &v, imp);
                else add(l, P_LIST_TYPE, &v, imp);
            }
        }
        return;
    case P_TEXT_DECO: case P_TEXT_DECO_LINE: {
        int got = 0, line = 0;
        for (int i = 0; i < k; i++) {
            int kw = kw_lookup(c[i].s, (size_t)c[i].n);
            if (kw == K_UNDERLINE) line |= TD_UNDERLINE;
            else if (kw == K_LINE_THROUGH) line |= TD_LINE_THROUGH;
            else if (kw == K_OVERLINE) line |= TD_OVERLINE;
            else if (kw == K_NONE) { got = 1; }
            else if (ieq(c[i].s, (size_t)c[i].n, "inherit")) { v.type = V_INHERIT; add(l, P_TEXT_DECO, &v, imp); return; }
            else continue;
            got = 1;
        }
        if (!got) return;
        v.type = V_LEN; v.unit = U_NUM; v.v = line;          /* the line bits */
        add(l, P_TEXT_DECO, &v, imp);
        return;
    }
    case P_FONT_FAMILY: {
        int fam = -1;
        for (int i = 0; i < k && fam < 0; i++) {
            const char *f = c[i].s;
            size_t fn = (size_t)c[i].n;
            if (fn && (f[0] == '"' || f[0] == '\'')) { f++; fn = fn >= 2 ? fn - 2 : 0; }
            if (ieq(f, fn, "monospace") || ieq(f, fn, "courier") || ieq(f, fn, "courier new") ||
                ieq(f, fn, "consolas") || ieq(f, fn, "menlo") || ieq(f, fn, "monaco") ||
                ieq(f, fn, "dejavu sans mono") || ieq(f, fn, "liberation mono") || ieq(f, fn, "lucida console") ||
                ieq(f, fn, "ui-monospace") || ieq(f, fn, "sfmono-regular") || ieq(f, fn, "source code pro"))
                fam = K_MONOSPACE;
            else if (ieq(f, fn, "serif") || ieq(f, fn, "times") || ieq(f, fn, "times new roman") ||
                     ieq(f, fn, "georgia") || ieq(f, fn, "linux libertine") || ieq(f, fn, "palatino") ||
                     ieq(f, fn, "book antiqua") || ieq(f, fn, "cambria") || ieq(f, fn, "garamond"))
                fam = K_SERIF;
            else if (ieq(f, fn, "sans-serif") || ieq(f, fn, "arial") || ieq(f, fn, "helvetica") ||
                     ieq(f, fn, "verdana") || ieq(f, fn, "system-ui") || ieq(f, fn, "-apple-system") ||
                     ieq(f, fn, "segoe ui") || ieq(f, fn, "roboto") || ieq(f, fn, "tahoma") ||
                     ieq(f, fn, "ui-sans-serif") || ieq(f, fn, "lato") || ieq(f, fn, "open sans"))
                fam = K_SANS_SERIF;
            else if (ieq(f, fn, "inherit")) { v.type = V_INHERIT; add(l, P_FONT_FAMILY, &v, imp); return; }
        }
        if (fam < 0) {
            /* names we do not know: a generic family at the end decides, else sans */
            fam = K_SANS_SERIF;
        }
        v.type = V_KW; v.v = fam;
        add(l, P_FONT_FAMILY, &v, imp);
        return;
    }
    case P_FONT: {
        /* [style] [variant] [weight] size[/line-height] family */
        int i = 0;
        struct val style = { V_KW, 0, K_NORMAL }, weight = { V_KW, 0, K_NORMAL }, size, lh = { V_KW, 0, K_NORMAL };
        if (k == 1 && kw_lookup(c[0].s, (size_t)c[0].n) == 0 && !ieq(c[0].s, (size_t)c[0].n, "inherit")) return;  /* caption, menu ... */
        for (; i < k; i++) {
            int kw = kw_lookup(c[i].s, (size_t)c[i].n);
            if (kw == K_ITALIC || kw == K_OBLIQUE) { style.v = kw; continue; }
            if (kw == K_NORMAL || kw == K_SMALL_CAPS) continue;
            if (kw == K_BOLD || kw == K_BOLDER || kw == K_LIGHTER) { weight.v = kw; continue; }
            long x;
            if (num100(c[i].s, (size_t)c[i].n, &x) == c[i].n && (x % 10000 == 0) && x >= 10000) {
                weight.type = V_LEN; weight.unit = U_NUM; weight.v = (int32_t)x; continue;
            }
            break;
        }
        if (i >= k || !one_value(P_FONT_SIZE, c[i].s, (size_t)c[i].n, &size)) return;
        i++;
        if (i + 1 < k && c[i].n == 1 && c[i].s[0] == '/') {
            one_value(P_LINE_HEIGHT, c[i + 1].s, (size_t)c[i + 1].n, &lh);
            i += 2;
        }
        add(l, P_FONT_STYLE, &style, imp);
        add(l, P_FONT_WEIGHT, &weight, imp);
        add(l, P_FONT_SIZE, &size, imp);
        add(l, P_LINE_HEIGHT, &lh, imp);
        if (i < k) declaration(l, "font-family", 11, c[i].s, (size_t)(val + vn - c[i].s));
        return;
    }
    case P_BORDER_SPACING:
        if (k >= 1 && one_value(prop, c[0].s, (size_t)c[0].n, &v)) add(l, prop, &v, imp);
        return;
    case P_OVERFLOW: case P_TEXT_ALIGN: case P_WHITE_SPACE:
        if (k >= 1 && one_value(prop, c[0].s, (size_t)c[0].n, &v)) add(l, prop, &v, imp);
        return;
    }
    if (k != 1) {
        /* multi-word values we can still use: "display: block flow" */
        if (prop == P_DISPLAY && k >= 1 && one_value(prop, c[0].s, (size_t)c[0].n, &v)) add(l, prop, &v, imp);
        if ((prop == P_WIDTH || prop == P_MAX_W || prop == P_MIN_W || prop == P_HEIGHT) && one_value(prop, val, vn, &v))
            add(l, prop, &v, imp);
        return;
    }
    if (one_value(prop, c[0].s, (size_t)c[0].n, &v)) add(l, prop, &v, imp);
}

/* parse "a: b; c: d" into an arena array */
static struct decl *decl_block(struct br_arena *a, const char *s, size_t n, int *nd)
{
    struct dlist *l = kmalloc(sizeof *l);
    *nd = 0;
    if (!l) return 0;
    l->n = 0;
    l->a = a;
    size_t i = 0;
    while (i < n) {
        while (i < n && (k_isspace((unsigned char)s[i]) || s[i] == ';')) i++;
        size_t ns = i;
        while (i < n && s[i] != ':' && s[i] != ';') i++;
        if (i >= n || s[i] != ':') { while (i < n && s[i] != ';') i++; continue; }
        size_t ne = i;
        while (ne > ns && k_isspace((unsigned char)s[ne - 1])) ne--;
        i++;
        size_t vs = i;
        int depth = 0;
        while (i < n && (depth || s[i] != ';')) {
            if (s[i] == '(') depth++;
            else if (s[i] == ')' && depth) depth--;
            else if (s[i] == '"' || s[i] == '\'') { char q = s[i++]; while (i < n && s[i] != q) i++; }
            i++;
        }
        if (i > n) i = n;
        if (ne > ns && (s[ns] != '-' || s[ns + 1] != '-')) declaration(l, s + ns, ne - ns, s + vs, i - vs);
    }
    struct decl *d = 0;
    if (l->n) {
        d = br_alloc(a, sizeof(struct decl) * (size_t)l->n);
        if (d) { memcpy(d, l->d, sizeof(struct decl) * (size_t)l->n); *nd = l->n; }
    }
    kmfree(l);
    return d;
}

/* ------------------------------------------------------------- @media */
static int media_ok(const char *s, size_t n, int vw)
{
    /* comma-separated list: any true -> true */
    size_t i = 0;
    while (i < n) {
        size_t e = i;
        int depth = 0;
        while (e < n && (depth || s[e] != ',')) { if (s[e] == '(') depth++; else if (s[e] == ')') depth--; e++; }
        int ok = 1, neg = 0;
        size_t k = i;
        while (k < e) {
            while (k < e && k_isspace((unsigned char)s[k])) k++;
            if (k >= e) break;
            if (s[k] == '(') {
                size_t st = ++k;
                while (k < e && s[k] != ')') k++;
                const char *f = s + st;
                size_t fl = k - st;
                k++;
                size_t colon = 0;
                while (colon < fl && f[colon] != ':') colon++;
                size_t nl = colon;
                while (nl && k_isspace((unsigned char)f[nl - 1])) nl--;
                const char *v = f + colon + 1;
                size_t vl = colon < fl ? fl - colon - 1 : 0;
                while (vl && k_isspace((unsigned char)*v)) { v++; vl--; }
                while (vl && k_isspace((unsigned char)v[vl - 1])) vl--;
                struct val len;
                int px = -1;
                if (vl && parse_len(v, vl, &len)) {
                    if (len.unit == U_PX) px = len.v / 100;
                    else if (len.unit == U_EM || len.unit == U_REM) px = len.v * 16 / 100;
                }
                if (ieq(f, nl, "max-width") && px >= 0) ok &= vw <= px;
                else if (ieq(f, nl, "min-width") && px >= 0) ok &= vw >= px;
                else if (ieq(f, nl, "orientation")) ok &= ieq(v, vl, "landscape");
                else if (ieq(f, nl, "prefers-color-scheme")) ok &= ieq(v, vl, "light");
                else if (ieq(f, nl, "hover") || ieq(f, nl, "pointer")) ok &= !ieq(v, vl, "none");
                else if (ieq(f, nl, "color")) { }
                else ok = 0;
                continue;
            }
            size_t ws = k;
            while (k < e && !k_isspace((unsigned char)s[k]) && s[k] != '(') k++;
            const char *w = s + ws;
            size_t wl = k - ws;
            if (ieq(w, wl, "not")) neg = 1;
            else if (ieq(w, wl, "only") || ieq(w, wl, "and")) { }
            else if (ieq(w, wl, "all") || ieq(w, wl, "screen")) { }
            else ok = 0;
        }
        if (neg) ok = !ok;
        if (ok) return 1;
        i = e + 1;
    }
    return n == 0;
}

int br_css_media_ok(const char *media, size_t n, int viewport_w) { return media_ok(media, n, viewport_w); }

/* ---------------------------------------------------------------- sheets */
static void add_rule(struct parser *p, struct sel *s, struct decl *d, int nd)
{
    struct br_sheet *sh = p->sh;
    if (sh->n >= sh->cap) {
        int nc = sh->cap ? sh->cap * 2 : 64;
        struct rule *r = br_alloc(p->a, sizeof(struct rule) * (size_t)nc);
        if (!r) return;
        if (sh->n) memcpy(r, sh->rules, sizeof(struct rule) * (size_t)sh->n);
        sh->rules = r;
        sh->cap = nc;
    }
    struct rule *r = &sh->rules[sh->n++];
    r->sel = s;
    r->spec = spec_of(s);
    r->order = (*p->order)++;
    r->d = d;
    r->nd = nd;
    r->origin = (uint8_t)p->origin;
}

static void rules(struct parser *p, int depth)
{
    while (p->i < p->n) {
        skip_ws(p);
        if (p->i >= p->n) return;
        char c = p->s[p->i];
        if (c == '}') { p->i++; if (depth) return; continue; }
        if (c == '@') {
            size_t st = ++p->i;
            while (p->i < p->n && ident_char((unsigned char)p->s[p->i])) p->i++;
            const char *nm = p->s + st;
            size_t nl = p->i - st;
            size_t ps = p->i;
            while (p->i < p->n && p->s[p->i] != '{' && p->s[p->i] != ';') p->i++;
            if (p->i >= p->n) return;
            if (p->s[p->i] == ';') { p->i++; continue; }        /* @import, @charset ... */
            if ((ieq(nm, nl, "media") && media_ok(p->s + ps, p->i - ps, p->vw)) || ieq(nm, nl, "layer")) {
                p->i++;
                if (depth < 8) rules(p, depth + 1);
                else { p->i--; skip_block(p); }
            } else skip_block(p);
            continue;
        }
        /* selectors up to '{' */
        size_t ss = p->i;
        while (p->i < p->n && p->s[p->i] != '{' && p->s[p->i] != '}') {
            if (p->s[p->i] == '"' || p->s[p->i] == '\'') {
                char q = p->s[p->i++];
                while (p->i < p->n && p->s[p->i] != q) p->i++;
            }
            p->i++;
        }
        if (p->i >= p->n) return;
        if (p->s[p->i] == '}') { p->i++; continue; }
        size_t se = p->i;
        size_t bs = ++p->i;
        int d2 = 0;
        while (p->i < p->n && (d2 || p->s[p->i] != '}')) {
            char ch = p->s[p->i];
            if (ch == '{') d2++;
            else if (ch == '}') d2--;
            else if (ch == '"' || ch == '\'') { p->i++; while (p->i < p->n && p->s[p->i] != ch) p->i++; }
            p->i++;
        }
        size_t be = p->i < p->n ? p->i : p->n;
        if (p->i < p->n) p->i++;
        struct sel *sels[32];
        int ns = selectors(p, p->s + ss, se - ss, sels, 32);
        if (!ns) continue;
        int nd;
        struct decl *d = decl_block(p->a, p->s + bs, be - bs, &nd);
        if (!nd) continue;
        for (int k = 0; k < ns; k++) add_rule(p, sels[k], d, nd);
    }
}

struct br_sheet *br_css_parse(struct br_arena *a, const char *css, size_t len, int origin, int vw)
{
    struct br_sheet *sh = br_alloc(a, sizeof *sh);
    if (!sh) return 0;
    struct parser p = { a, sh, css, len, 0, origin, vw, &g_order };
    rules(&p, 0);
    return sh;
}

/* ------------------------------------------------------------- matching */
static int has_class(const char *list, const char *c)
{
    if (!list) return 0;
    size_t n = strlen(c);
    const char *p = list;
    while (*p) {
        while (*p && k_isspace((unsigned char)*p)) p++;
        const char *s = p;
        while (*p && !k_isspace((unsigned char)*p)) p++;
        if ((size_t)(p - s) == n && !memcmp(s, c, n)) return 1;
    }
    return 0;
}

static int attr_match(const struct br_node *e, const struct sattr *a)
{
    const char *v = br_attr(e, a->name);
    if (!v) return 0;
    if (!a->op) return 1;
    const char *w = a->val ? a->val : "";
    size_t vl = strlen(v), wl = strlen(w);
    switch (a->op) {
    case '=': return !strcmp(v, w);
    case '~': return has_class(v, w);
    case '|': return !strcmp(v, w) || (vl > wl && !strncmp(v, w, wl) && v[wl] == '-');
    case '^': return wl && !strncmp(v, w, wl);
    case '$': return wl && vl >= wl && !strcmp(v + vl - wl, w);
    case '*': return wl && strstr(v, w) != 0;
    }
    return 0;
}

static const struct br_node *prev_elem(const struct br_node *n)
{
    for (n = n->prev; n; n = n->prev) if (n->type == BR_ELEM) return n;
    return 0;
}

static int compound_match(const struct sel *s, const struct br_node *e, const struct br_doc *d)
{
    if (s->ps & PS_NEVER) return 0;
    if (s->tag) {
        if (s->tagid) { if (e->tag != s->tagid) return 0; }
        else if (!e->name || strcmp(e->name, s->tag)) return 0;
    }
    if (s->id && (!e->id || strcmp(e->id, s->id))) return 0;
    for (int i = 0; i < s->ncls; i++) if (!has_class(e->cls, s->cls[i])) return 0;
    for (int i = 0; i < s->nattr; i++) if (!attr_match(e, &s->attr[i])) return 0;
    if (s->ps) {
        if ((s->ps & PS_LINK) && !(e->tag == T_A && br_attr(e, "href"))) return 0;
        if ((s->ps & PS_FIRST_CHILD) && e->index != 1) return 0;
        if (s->ps & PS_LAST_CHILD) {
            for (const struct br_node *n = e->next; n; n = n->next) if (n->type == BR_ELEM) return 0;
        }
        if ((s->ps & PS_ROOT) && e != d->root) return 0;
        if (s->ps & PS_EMPTY) {
            for (const struct br_node *n = e->first; n; n = n->next)
                if (n->type == BR_ELEM || n->len) return 0;
        }
        if (s->ps & PS_NTH) {
            int i = e->index, a = s->nth_a, b = s->nth_b;
            if (!a) { if (i != b) return 0; }
            else if ((i - b) / a < 0 || (i - b) % a) return 0;
        }
    }
    if (s->nots && compound_match(s->nots, e, d)) return 0;
    return 1;
}

static int complex_match(const struct sel *s, const struct br_node *e, const struct br_doc *d, int *budget)
{
    if (--*budget < 0) return 0;
    if (!compound_match(s, e, d)) return 0;
    if (!s->prev) return 1;
    switch (s->comb) {
    case '>':
        return e->parent && e->parent->type == BR_ELEM && complex_match(s->prev, e->parent, d, budget);
    case '+': {
        const struct br_node *p = prev_elem(e);
        return p && complex_match(s->prev, p, d, budget);
    }
    case '~':
        for (const struct br_node *p = prev_elem(e); p; p = prev_elem(p))
            if (complex_match(s->prev, p, d, budget)) return 1;
        return 0;
    default:
        for (const struct br_node *p = e->parent; p && p->type == BR_ELEM; p = p->parent)
            if (complex_match(s->prev, p, d, budget)) return 1;
        return 0;
    }
}

/* -------------------------------------------------------- the rule index */
#define HBITS 10
struct hent { const char *key; int tag; struct rule **r; int n, cap; struct hent *next; };
struct index {
    struct hent *ids[1 << HBITS], *cls[1 << HBITS];
    struct hent tags[T_COUNT];
    struct hent univ;
    struct br_arena *a;
};

static uint32_t hstr(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h & ((1 << HBITS) - 1);
}

static void hpush(struct index *ix, struct hent *h, struct rule *r)
{
    if (h->n >= h->cap) {
        int nc = h->cap ? h->cap * 2 : 8;
        struct rule **nr = br_alloc(ix->a, sizeof(struct rule *) * (size_t)nc);
        if (!nr) return;
        if (h->n) memcpy(nr, h->r, sizeof(struct rule *) * (size_t)h->n);
        h->r = nr;
        h->cap = nc;
    }
    h->r[h->n++] = r;
}

static struct hent *hget(struct index *ix, struct hent **tab, const char *key, int create)
{
    uint32_t k = hstr(key);
    for (struct hent *h = tab[k]; h; h = h->next) if (!strcmp(h->key, key)) return h;
    if (!create) return 0;
    struct hent *h = br_alloc(ix->a, sizeof *h);
    if (!h) return 0;
    h->key = key;
    h->next = tab[k];
    tab[k] = h;
    return h;
}

static void index_rule(struct index *ix, struct rule *r)
{
    const struct sel *s = r->sel;
    struct hent *h;
    if (s->ps & PS_NEVER) return;
    if (s->id) { if ((h = hget(ix, ix->ids, s->id, 1))) hpush(ix, h, r); }
    else if (s->ncls) { if ((h = hget(ix, ix->cls, s->cls[0], 1))) hpush(ix, h, r); }
    else if (s->tagid) hpush(ix, &ix->tags[s->tagid], r);
    else hpush(ix, &ix->univ, r);
}

/* ----------------------------------------------------- computed values */
static const char ua_css[] =
    "html,address,blockquote,body,center,dd,details,dialog,dir,div,dl,dt,fieldset,figcaption,figure,"
    "footer,form,h1,h2,h3,h4,h5,h6,header,hr,legend,main,menu,nav,ol,p,pre,section,summary,ul,article,"
    "aside,xmp,plaintext,hgroup{display:block}"
    "head,script,style,title,meta,link,base,template,noframes,param,area,map,iframe,svg,math,canvas,"
    "video,audio,object,embed,source,track,datalist,option,optgroup,frame,frameset,[hidden],"
    "input[type=hidden],dialog,noembed,col,colgroup,picture>source{display:none}"
    "li{display:list-item}"
    "table{display:table;border-spacing:2px}tr{display:table-row}"
    "thead,tbody,tfoot{display:table-row-group}td,th{display:table-cell;padding:1px}"
    "caption{display:table-caption;text-align:center}th{font-weight:bold;text-align:center}"
    "body{margin:8px}"
    "p,dl,ul,ol,menu,dir,pre,xmp,plaintext{margin:1em 0}blockquote,figure{margin:1em 40px}dd{margin-left:40px}"
    "ul,ol,menu,dir{padding-left:40px}ol{list-style-type:decimal}"
    "ul ul,ol ul,menu ul{list-style-type:circle}ul ul ul,ol ul ul,ul ol ul{list-style-type:square}"
    "ul ul,ul ol,ol ul,ol ol{margin-top:0;margin-bottom:0}"
    "h1{font-size:2em;margin:.67em 0}h2{font-size:1.5em;margin:.83em 0}h3{font-size:1.17em;margin:1em 0}"
    "h4{margin:1.33em 0}h5{font-size:.83em;margin:1.67em 0}h6{font-size:.67em;margin:2.33em 0}"
    "h1,h2,h3,h4,h5,h6,b,strong,th,dt{font-weight:bold}"
    "i,em,cite,var,dfn,address{font-style:italic}"
    "pre,code,kbd,samp,tt,xmp,plaintext,listing{font-family:monospace}pre,xmp,plaintext,listing{white-space:pre}"
    "textarea{white-space:pre-wrap}"
    "small{font-size:smaller}big{font-size:larger}sub{vertical-align:sub;font-size:smaller}"
    "sup{vertical-align:super;font-size:smaller}"
    "u,ins{text-decoration:underline}s,strike,del{text-decoration:line-through}"
    "a:link{text-decoration:underline}"
    "hr{border:1px solid #9a9a9a;margin:.5em 0;height:0}"
    "center{text-align:center}mark{background-color:yellow;color:black}nobr{white-space:nowrap}"
    "fieldset{margin:0 2px;padding:.35em .75em .625em;border:2px solid #c0c0c0}legend{padding:0 2px}"
    "input,button,textarea,select{display:inline-block;border:1px solid #767676;padding:1px 4px;font-size:13px}"
    "input{width:150px}textarea{width:300px;height:3em;font-family:monospace}button{background-color:#efefef}"
    "img{display:inline}q{font-style:italic}abbr{text-decoration:none}"
    "details>*{display:none}details>summary{display:block}details[open]>*{display:block}";

static int kw_display(int kw)
{
    switch (kw) {
    case K_NONE: return D_NONE;
    case K_INLINE: case K_CONTENTS: case K_RUBY: return D_INLINE;
    case K_BLOCK: case K_FLOW_ROOT: case K_GRID: return D_BLOCK;
    case K_FLEX: return D_FLEX;
    case K_INLINE_BLOCK: case K_INLINE_FLEX: case K_INLINE_TABLE: return D_INLINE_BLOCK;
    case K_LIST_ITEM: return D_LIST_ITEM;
    case K_TABLE: return D_TABLE;
    case K_TABLE_ROW: return D_TABLE_ROW;
    case K_TABLE_CELL: return D_TABLE_CELL;
    case K_TABLE_ROW_GROUP: case K_TABLE_HEADER_GROUP: case K_TABLE_FOOTER_GROUP: return D_TABLE_ROW_GROUP;
    case K_TABLE_CAPTION: return D_TABLE_CAPTION;
    case K_TABLE_COLUMN: case K_TABLE_COLUMN_GROUP: return D_NONE;
    }
    return -1;
}

static int font_kw_px(int kw, int parent)
{
    switch (kw) {
    case K_XX_SMALL: return 9;
    case K_X_SMALL: return 10;
    case K_SMALL: return 13;
    case K_MEDIUM: return 16;
    case K_LARGE: return 18;
    case K_X_LARGE: return 24;
    case K_XX_LARGE: return 32;
    case K_XXX_LARGE: return 48;
    case K_SMALLER: return parent * 5 / 6;
    case K_LARGER: return parent * 6 / 5;
    }
    return parent;
}

struct ctx { int vw, vh, root_px; };

/* a length to px (pct stays pct for widths) */
static struct br_len to_len(const struct val *v, int font_px, const struct ctx *c, int pct_ok)
{
    struct br_len l = { 0, LU_PX };
    long x = v->v;
    switch (v->unit) {
    case U_AUTO: l.u = LU_AUTO; return l;
    case U_PX: case U_NUM: l.v = (int)(x / 100); break;
    case U_EM: l.v = (int)(x * font_px / 100); break;
    case U_REM: l.v = (int)(x * c->root_px / 100); break;
    case U_EX: l.v = (int)(x * font_px / 200); break;
    case U_CH: l.v = (int)(x * font_px * 6 / 1000); break;
    case U_PT: l.v = (int)(x * 4 / 300); break;
    case U_VW: l.v = (int)(x * c->vw / 10000); break;
    case U_VH: l.v = (int)(x * c->vh / 10000); break;
    case U_PCT:
        if (pct_ok) { l.v = (int)x; l.u = LU_PCT; }
        else l.v = 0;
        break;
    }
    return l;
}

static void init_style(struct br_style *s)
{
    memset(s, 0, sizeof *s);
    s->display = D_INLINE;
    s->weight = 400;
    s->font_px = 16;
    s->color = 0xFF000000u;
    s->width.u = s->min_w.u = s->height.u = LU_AUTO;
    s->max_w.u = LU_AUTO;
    for (int i = 0; i < 4; i++) { s->bstyle[i] = BS_NONE; s->bcolor[i] = 0; s->margin[i].u = LU_PX; s->pad[i].u = LU_PX; }
    s->list_style = LS_DISC;
}

static void inherit(struct br_style *s, const struct br_style *p)
{
    s->color = p->color;
    s->font_px = p->font_px;
    s->family = p->family;
    s->italic = p->italic;
    s->weight = p->weight;
    s->line_h = p->line_h;
    s->line_h_num = p->line_h_num;
    if (p->line_h_num) s->line_h = 0;
    s->text_align = p->text_align;
    s->white_space = p->white_space;
    s->list_style = p->list_style;
    s->list_inside = p->list_inside;
    s->visibility_hidden = p->visibility_hidden;
    s->border_spacing = p->border_spacing;
    s->collapse = p->collapse;
    s->text_indent = p->text_indent;
    s->deco = p->deco;            /* decorations reach descendants' text */
}

static int bstyle_of(int kw)
{
    switch (kw) {
    case K_SOLID: return BS_SOLID;
    case K_DASHED: return BS_DASHED;
    case K_DOTTED: return BS_DOTTED;
    case K_DOUBLE: return BS_DOUBLE;
    case K_NONE: case K_HIDDEN: return BS_NONE;
    }
    return BS_OTHER;
}

/* apply one declaration (font-size already applied) */
static void apply(struct br_style *s, const struct br_style *par, const struct decl *d, const struct ctx *c,
                  int *border_cur)
{
    const struct val *v = &d->v;
    struct br_style ini;
    if (v->type == V_INITIAL || v->type == V_INHERIT) {
        init_style(&ini);
        const struct br_style *src = v->type == V_INHERIT ? par : &ini;
        switch (d->prop) {
        case P_COLOR: s->color = src->color; break;
        case P_BG: s->bg = v->type == V_INHERIT ? par->bg : 0; break;
        case P_FONT_WEIGHT: s->weight = src->weight; break;
        case P_FONT_STYLE: s->italic = src->italic; break;
        case P_FONT_FAMILY: s->family = src->family; break;
        case P_TEXT_ALIGN: s->text_align = src->text_align; break;
        case P_WHITE_SPACE: s->white_space = src->white_space; break;
        case P_TEXT_DECO: s->deco = v->type == V_INHERIT ? par->deco : 0; break;
        case P_DISPLAY: if (v->type == V_INITIAL) s->display = D_INLINE; break;
        case P_LINE_HEIGHT: s->line_h = src->line_h; s->line_h_num = src->line_h_num; break;
        case P_WIDTH: s->width = src->width; break;
        case P_MAX_W: s->max_w = src->max_w; break;
        case P_MIN_W: s->min_w = src->min_w; break;
        case P_HEIGHT: s->height = src->height; break;
        default:
            if (d->prop >= P_MT && d->prop <= P_ML) s->margin[d->prop - P_MT] = src->margin[d->prop - P_MT];
            else if (d->prop >= P_PT && d->prop <= P_PL) s->pad[d->prop - P_PT] = src->pad[d->prop - P_PT];
        }
        return;
    }
    int fp = s->font_px;
    switch (d->prop) {
    case P_DISPLAY: { int dd = kw_display(v->v); if (dd >= 0) s->display = (uint8_t)dd; break; }
    case P_COLOR:
        if (v->type == V_COLOR) s->color = (uint32_t)v->v;
        else if (v->v == K_CURRENTCOLOR) s->color = par->color;
        break;
    case P_BG:
        if (v->type == V_COLOR) s->bg = (uint32_t)v->v;
        else if (v->v == K_CURRENTCOLOR) s->bg = s->color;
        break;
    case P_MT: case P_MR: case P_MB: case P_ML: s->margin[d->prop - P_MT] = to_len(v, fp, c, 1); break;
    case P_PT: case P_PR: case P_PB: case P_PL: {
        struct br_len l = to_len(v, fp, c, 1);
        if (l.v < 0) l.v = 0;
        s->pad[d->prop - P_PT] = l;
        break;
    }
    case P_BTW: case P_BRW: case P_BBW: case P_BLW: {
        struct br_len l = to_len(v, fp, c, 0);
        if (l.v < 0) l.v = 0;
        if (l.v == 0 && v->v > 0) l.v = 1;      /* 0.5px hairlines */
        s->bw[d->prop - P_BTW] = l.v;
        break;
    }
    case P_BTS: case P_BRS: case P_BBS: case P_BLS: s->bstyle[d->prop - P_BTS] = (uint8_t)bstyle_of(v->v); break;
    case P_BTC: case P_BRC: case P_BBC: case P_BLC:
        if (v->type == V_COLOR) { s->bcolor[d->prop - P_BTC] = (uint32_t)v->v; border_cur[d->prop - P_BTC] = 0; }
        else border_cur[d->prop - P_BTC] = 1;
        break;
    case P_FONT_WEIGHT:
        if (v->type == V_KW) {
            if (v->v == K_BOLD) s->weight = 700;
            else if (v->v == K_NORMAL) s->weight = 400;
            else if (v->v == K_BOLDER) s->weight = par->weight >= 600 ? 900 : 700;
            else s->weight = par->weight >= 600 ? 400 : 100;
        } else s->weight = (uint16_t)KCLAMP(v->v / 100, 1, 1000);
        break;
    case P_FONT_STYLE: s->italic = v->v == K_ITALIC || v->v == K_OBLIQUE; break;
    case P_FONT_FAMILY: s->family = v->v == K_MONOSPACE ? FF_MONO : v->v == K_SERIF ? FF_SERIF : FF_SANS; break;
    case P_TEXT_ALIGN:
        s->text_align = v->v == K_RIGHT || v->v == K_END ? TA_RIGHT : v->v == K_CENTER ? TA_CENTER :
                        v->v == K_JUSTIFY ? TA_JUSTIFY : TA_LEFT;
        break;
    case P_TEXT_DECO: s->deco = (uint8_t)(par->deco | v->v); if (!v->v) s->deco = 0; break;
    case P_LINE_HEIGHT:
        if (v->type == V_KW) { s->line_h = 0; s->line_h_num = 0; }
        else if (v->unit == U_NUM) { s->line_h_num = v->v; s->line_h = 0; }
        else if (v->unit == U_PCT) { s->line_h = (int)((long)v->v * fp / 10000); s->line_h_num = 0; }
        else { s->line_h = to_len(v, fp, c, 0).v; s->line_h_num = 0; }
        break;
    case P_WIDTH: s->width = to_len(v, fp, c, 1); break;
    case P_MAX_W: s->max_w = to_len(v, fp, c, 1); break;
    case P_MIN_W: s->min_w = to_len(v, fp, c, 1); break;
    case P_HEIGHT: s->height = to_len(v, fp, c, 0); if (v->unit == U_PCT) s->height.u = LU_AUTO; break;
    case P_LIST_TYPE:
        switch (v->v) {
        case K_DISC: s->list_style = LS_DISC; break;
        case K_CIRCLE: s->list_style = LS_CIRCLE; break;
        case K_SQUARE: s->list_style = LS_SQUARE; break;
        case K_DECIMAL: s->list_style = LS_DECIMAL; break;
        case K_LOWER_ALPHA: case K_LOWER_LATIN: s->list_style = LS_LOWER_ALPHA; break;
        case K_UPPER_ALPHA: case K_UPPER_LATIN: s->list_style = LS_UPPER_ALPHA; break;
        case K_LOWER_ROMAN: s->list_style = LS_LOWER_ROMAN; break;
        case K_UPPER_ROMAN: s->list_style = LS_UPPER_ROMAN; break;
        case K_NONE: s->list_style = LS_NONE; break;
        }
        break;
    case P_LIST_POS: s->list_inside = v->v == K_INSIDE; break;
    case P_WHITE_SPACE:
        s->white_space = v->v == K_PRE ? WS_PRE : v->v == K_NOWRAP ? WS_NOWRAP :
                         (v->v == K_PRE_WRAP || v->v == K_BREAK_SPACES) ? WS_PRE_WRAP :
                         v->v == K_PRE_LINE ? WS_PRE_LINE : WS_NORMAL;
        break;
    case P_VALIGN:
        if (v->type == V_KW)
            s->valign = v->v == K_SUB ? VA_SUB : v->v == K_SUPER ? VA_SUPER : v->v == K_MIDDLE ? VA_MIDDLE :
                        (v->v == K_TOP || v->v == K_TEXT_TOP) ? VA_TOP :
                        (v->v == K_BOTTOM || v->v == K_TEXT_BOTTOM) ? VA_BOTTOM : VA_BASELINE;
        break;
    case P_FLOAT: s->flt = v->v == K_LEFT ? FL_LEFT : v->v == K_RIGHT ? FL_RIGHT : FL_NONE; break;
    case P_CLEAR: s->clear = v->v == K_LEFT ? 1 : v->v == K_RIGHT ? 2 : v->v == K_BOTH ? 3 : 0; break;
    case P_VISIBILITY: s->visibility_hidden = v->v == K_HIDDEN || v->v == K_COLLAPSE; break;
    case P_TEXT_INDENT: s->text_indent = to_len(v, fp, c, 1); break;
    case P_BOX_SIZING: s->box_border = v->v == K_BORDER_BOX; break;
    case P_POSITION: s->pos_abs = v->v == K_ABSOLUTE || v->v == K_FIXED; break;
    case P_OVERFLOW: s->overflow_hidden = v->v == K_HIDDEN || v->v == K_CLIP; break;
    case P_BORDER_SPACING: s->border_spacing = to_len(v, fp, c, 0).v; break;
    case P_BORDER_COLLAPSE: s->collapse = v->v == K_COLLAPSE; break;
    case P_FLEX_DIRECTION: s->flex_col = v->v != 0; break;
    case P_MASK: s->masked = v->v != 0; break;
    }
}

/* matched declarations, gathered per element */
struct mdecl { const struct decl *d; uint32_t key_hi, key_lo; };
#define MAXM 512

static void sort_m(struct mdecl *m, int n)
{
    for (int i = 1; i < n; i++) {             /* insertion sort, stable */
        struct mdecl t = m[i];
        int j = i - 1;
        while (j >= 0 && (m[j].key_hi > t.key_hi || (m[j].key_hi == t.key_hi && m[j].key_lo > t.key_lo))) {
            m[j + 1] = m[j];
            j--;
        }
        m[j + 1] = t;
    }
}

struct cascade {
    const struct decl *gen[2];        /* winning content: for ::before, ::after */
    uint32_t gen_hi[2], gen_lo[2];
    struct br_doc *d;
    struct index *ix;
    struct ctx c;
    struct mdecl *m;
    int nm;
    struct rule **cand;
    struct br_arena *a;
    struct br_sheet *hints;   /* scratch for presentational hints */
};

static void push_rule(struct cascade *cs, const struct rule *r)
{
    if (r->sel->ps & (PS_BEFORE | PS_AFTER)) {
        int w = (r->sel->ps & PS_AFTER) ? 1 : 0;
        for (int i = 0; i < r->nd; i++) {
            if (r->d[i].prop != P_CONTENT) continue;
            uint32_t hi = (uint32_t)(r->d[i].important ? 4 : 0) + r->origin;
            hi = hi << 24 | r->spec;
            if (!cs->gen[w] || hi > cs->gen_hi[w] || (hi == cs->gen_hi[w] && r->order >= cs->gen_lo[w])) {
                cs->gen[w] = &r->d[i];
                cs->gen_hi[w] = hi;
                cs->gen_lo[w] = r->order;
            }
        }
        return;
    }
    for (int i = 0; i < r->nd && cs->nm < MAXM; i++) {
        struct mdecl *m = &cs->m[cs->nm++];
        m->d = &r->d[i];
        /* order: importance, origin, specificity, source order */
        m->key_hi = (uint32_t)(r->d[i].important ? 4 : 0) + r->origin;
        if (r->d[i].important && r->origin == 0) m->key_hi = 0;     /* UA !important: rare, keep low */
        m->key_lo = 0;
        m->key_hi = m->key_hi << 24 | r->spec;
        m->key_lo = r->order;
    }
}

static int px_attr(const char *v, int *pct)
{
    if (!v) return -1;
    while (*v == ' ') v++;
    if (!k_isdigit((unsigned char)*v)) return -1;
    long x = 0;
    while (k_isdigit((unsigned char)*v)) { x = x * 10 + (*v - '0'); v++; if (x > 100000) break; }
    *pct = *v == '%';
    return (int)x;
}

/* HTML presentational attributes, as author rules of specificity 0 */
static void hints(struct cascade *cs, struct br_node *e, struct dlist *l)
{
    const char *v;
    struct val x;
    int pct;
    l->n = 0;
    if ((v = br_attr(e, "align"))) {
        int kw = kw_lookup(v, strlen(v));
        if (e->tag == T_IMG || e->tag == T_TABLE) {
            if (kw == K_LEFT || kw == K_RIGHT) { x.type = V_KW; x.v = kw; add(l, P_FLOAT, &x, 0); }
            else if (kw == K_CENTER && e->tag == T_TABLE) {
                x.type = V_LEN; x.unit = U_AUTO; x.v = 0;
                add(l, P_ML, &x, 0); add(l, P_MR, &x, 0);
            }
        } else if (kw == K_LEFT || kw == K_RIGHT || kw == K_CENTER || kw == K_JUSTIFY) {
            x.type = V_KW; x.v = kw; add(l, P_TEXT_ALIGN, &x, 0);
        } else if (ieq(v, strlen(v), "middle")) { x.type = V_KW; x.v = K_CENTER; add(l, P_TEXT_ALIGN, &x, 0); }
    }
    if ((v = br_attr(e, "bgcolor"))) { int ok; uint32_t c = br_css_color(v, &ok); if (ok) { x.type = V_COLOR; x.v = (int32_t)c; add(l, P_BG, &x, 0); } }
    if (e->tag == T_FONT) {
        if ((v = br_attr(e, "color"))) { int ok; uint32_t c = br_css_color(v, &ok); if (ok) { x.type = V_COLOR; x.v = (int32_t)c; add(l, P_COLOR, &x, 0); } }
        if ((v = br_attr(e, "size"))) {
            static const int sz[8] = { 0, 10, 13, 16, 18, 24, 32, 48 };
            int n = 0, rel = 0;
            const char *p = v;
            while (*p == ' ') p++;
            if (*p == '+' || *p == '-') rel = *p++ == '+' ? 1 : -1;
            while (k_isdigit((unsigned char)*p)) n = n * 10 + *p++ - '0';
            if (rel) n = 3 + rel * n;
            n = KCLAMP(n, 1, 7);
            x.type = V_LEN; x.unit = U_PX; x.v = sz[n] * 100;
            add(l, P_FONT_SIZE, &x, 0);
        }
        if ((v = br_attr(e, "face"))) declaration(l, "font-family", 11, v, strlen(v));
    }
    if (e->tag == T_BODY) {
        if ((v = br_attr(e, "text"))) { int ok; uint32_t c = br_css_color(v, &ok); if (ok) { x.type = V_COLOR; x.v = (int32_t)c; add(l, P_COLOR, &x, 0); } }
    }
    if (e->tag == T_IMG || e->tag == T_TABLE || e->tag == T_TD || e->tag == T_TH || e->tag == T_HR ||
        e->tag == T_COL || e->tag == T_IFRAME || e->tag == T_INPUT) {
        int w = px_attr(br_attr(e, "width"), &pct);
        if (w >= 0) { x.type = V_LEN; x.unit = pct ? U_PCT : U_PX; x.v = w * 100; add(l, P_WIDTH, &x, 0); }
        int h = px_attr(br_attr(e, "height"), &pct);
        if (h >= 0 && !pct && e->tag != T_TD && e->tag != T_TH) { x.type = V_LEN; x.unit = U_PX; x.v = h * 100; add(l, P_HEIGHT, &x, 0); }
    }
    if (e->tag == T_INPUT && (v = br_attr(e, "size"))) {
        int n = px_attr(v, &pct);
        if (n > 0) { x.type = V_LEN; x.unit = U_PX; x.v = KMIN(n, 200) * 8 * 100; add(l, P_WIDTH, &x, 0); }
    }
    if ((e->tag == T_TABLE || e->tag == T_IMG) && (v = br_attr(e, "border"))) {
        int b = px_attr(v, &pct);
        if (b < 0 && !*v) b = 1;
        if (b > 0) {
            struct val w = { V_LEN, U_PX, (int32_t)(b * 100) }, st = { V_KW, 0, K_SOLID }, col = { V_COLOR, 0, (int32_t)0xFF808080u };
            for (int i = 0; i < 4; i++) { add(l, P_BTW + i, &w, 0); add(l, P_BTS + i, &st, 0); add(l, P_BTC + i, &col, 0); }
        }
    }
    if ((e->tag == T_TD || e->tag == T_TH)) {
        struct br_node *t = e->parent;
        while (t && t->tag != T_TABLE) t = t->parent;
        if (t) {
            if ((v = br_attr(t, "cellpadding"))) {
                int p = px_attr(v, &pct);
                if (p >= 0) { x.type = V_LEN; x.unit = U_PX; x.v = p * 100; for (int i = 0; i < 4; i++) add(l, P_PT + i, &x, 0); }
            }
            if ((v = br_attr(t, "border")) && px_attr(v, &pct) > 0) {
                struct val w = { V_LEN, U_PX, 100 }, st = { V_KW, 0, K_SOLID }, col = { V_COLOR, 0, (int32_t)0xFFA0A0A0u };
                for (int i = 0; i < 4; i++) { add(l, P_BTW + i, &w, 0); add(l, P_BTS + i, &st, 0); add(l, P_BTC + i, &col, 0); }
            }
        }
        if (br_attr(e, "nowrap")) { x.type = V_KW; x.v = K_NOWRAP; add(l, P_WHITE_SPACE, &x, 0); }
        if ((v = br_attr(e, "valign"))) {
            int kw = kw_lookup(v, strlen(v));
            if (kw == K_MIDDLE || kw == K_TOP || kw == K_BOTTOM) { x.type = V_KW; x.v = kw; add(l, P_VALIGN, &x, 0); }
        }
    }
    if (e->tag == T_TABLE && (v = br_attr(e, "cellspacing"))) {
        int sp = px_attr(v, &pct);
        if (sp >= 0) { x.type = V_LEN; x.unit = U_PX; x.v = sp * 100; add(l, P_BORDER_SPACING, &x, 0); }
    }
    if ((e->tag == T_UL || e->tag == T_OL || e->tag == T_LI) && (v = br_attr(e, "type"))) {
        int ls = !strcmp(v, "1") ? K_DECIMAL : !strcmp(v, "a") ? K_LOWER_ALPHA : !strcmp(v, "A") ? K_UPPER_ALPHA :
                 !strcmp(v, "i") ? K_LOWER_ROMAN : !strcmp(v, "I") ? K_UPPER_ROMAN : kw_lookup(v, strlen(v));
        if (ls) { x.type = V_KW; x.v = ls; add(l, P_LIST_TYPE, &x, 0); }
    }
    if (e->tag == T_HR && br_attr(e, "noshade")) { /* already solid */ }
}

static void style_elem(struct cascade *cs, struct br_node *e, const struct br_style *par, struct dlist *hl)
{
    struct br_style *s = br_alloc(cs->a, sizeof *s);
    if (!s) { e->style = (struct br_style *)par; return; }
    init_style(s);
    inherit(s, par);
    e->style = s;
    cs->nm = 0;
    cs->gen[0] = cs->gen[1] = 0;

    /* candidates */
    int budget = 20000;
    struct hent *h;
#define TRY(list, cnt) for (int _i = 0; _i < (cnt); _i++) { const struct rule *r = (list)[_i]; \
        if (complex_match(r->sel, e, cs->d, &budget)) push_rule(cs, r); }
    if (e->id && (h = hget(cs->ix, cs->ix->ids, e->id, 0))) TRY(h->r, h->n);
    if (e->cls) {
        const char *p = e->cls;
        char word[128];
        while (*p) {
            while (*p && k_isspace((unsigned char)*p)) p++;
            const char *st = p;
            while (*p && !k_isspace((unsigned char)*p)) p++;
            size_t n = (size_t)(p - st);
            if (!n || n >= sizeof word) continue;
            /* a class listed twice must not match twice */
            int dup = 0;
            for (const char *q = e->cls; q < st; ) {
                while (q < st && k_isspace((unsigned char)*q)) q++;
                const char *qs = q;
                while (q < st && !k_isspace((unsigned char)*q)) q++;
                if ((size_t)(q - qs) == n && !memcmp(qs, st, n)) dup = 1;
            }
            if (dup) continue;
            memcpy(word, st, n);
            word[n] = 0;
            if ((h = hget(cs->ix, cs->ix->cls, word, 0))) TRY(h->r, h->n);
        }
    }
    if (e->tag) TRY(cs->ix->tags[e->tag].r, cs->ix->tags[e->tag].n);
    TRY(cs->ix->univ.r, cs->ix->univ.n);
#undef TRY
    /* presentational hints: author origin, specificity 0, before every rule */
    hints(cs, e, hl);
    for (int i = 0; i < hl->n && cs->nm < MAXM; i++) {
        struct mdecl *m = &cs->m[cs->nm++];
        m->d = &hl->d[i];
        m->key_hi = 1u << 24;
        m->key_lo = 0;
    }
    /* style="" */
    const char *sa = br_attr(e, "style");
    int nsd = 0;
    struct decl *sd = sa ? decl_block(cs->a, sa, strlen(sa), &nsd) : 0;
    for (int i = 0; i < nsd && cs->nm < MAXM; i++) {
        struct mdecl *m = &cs->m[cs->nm++];
        m->d = &sd[i];
        m->key_hi = (uint32_t)(sd[i].important ? 6 : 3) << 24;
        m->key_lo = 0;
    }
    sort_m(cs->m, cs->nm);

    /* font-size first (other ems depend on it) */
    for (int i = 0; i < cs->nm; i++) {
        const struct decl *d = cs->m[i].d;
        if (d->prop != P_FONT_SIZE) continue;
        const struct val *v = &d->v;
        if (v->type == V_INHERIT) s->font_px = par->font_px;
        else if (v->type == V_INITIAL) s->font_px = 16;
        else if (v->type == V_KW) s->font_px = font_kw_px(v->v, par->font_px);
        else if (v->unit == U_PCT) s->font_px = (int)((long)v->v * par->font_px / 10000);
        else if (v->unit == U_EM) s->font_px = (int)((long)v->v * par->font_px / 100);
        else s->font_px = to_len(v, par->font_px, &cs->c, 0).v;
    }
    s->font_px = KCLAMP(s->font_px, 1, 400);
    if (e == cs->d->root) cs->c.root_px = s->font_px;
    int border_cur[4] = { 1, 1, 1, 1 };
    for (int i = 0; i < cs->nm; i++) {
        const struct decl *d = cs->m[i].d;
        if (d->prop != P_FONT_SIZE) apply(s, par, d, &cs->c, border_cur);
    }
    for (int i = 0; i < 4; i++) {
        if (border_cur[i]) s->bcolor[i] = s->color;
        if (s->bstyle[i] == BS_NONE) s->bw[i] = 0;
    }
    if (s->line_h_num) s->line_h = (int)((long)s->line_h_num * s->font_px / 100);
    if (s->masked) s->bg = 0;           /* a mask-shaped icon: we cannot cut the shape out */
    /* floats and absolute boxes are block-level */
    if (s->flt || s->pos_abs) {
        if (s->display == D_INLINE || s->display == D_INLINE_BLOCK || s->display == D_TABLE_CELL ||
            s->display == D_TABLE_ROW)
            s->display = D_BLOCK;
    }
    if (e->tag == T_IMG && s->display != D_NONE && s->display != D_BLOCK && !s->flt) s->display = D_INLINE_BLOCK;
    for (int w = 0; w < 2; w++)
        if (cs->gen[w] && cs->gen[w]->str && cs->gen[w]->str[0]) {
            if (w) s->after = cs->gen[w]->str; else s->before = cs->gen[w]->str;
        }
}

#define GEN_TAG 0xFF          /* text nodes made for ::before / ::after */

static void gen_node(struct cascade *cs, struct br_node *e, const char *text, int at_end)
{
    struct br_node *t = br_alloc(cs->d->arena, sizeof *t);
    if (!t) return;
    t->type = BR_TEXT;
    t->tag = GEN_TAG;
    t->text = (char *)text;
    t->len = (int)strlen(text);
    t->parent = e;
    t->depth = (uint16_t)(e->depth + 1);
    if (at_end) {
        t->prev = e->last;
        if (e->last) e->last->next = t; else e->first = t;
        e->last = t;
    } else {
        t->next = e->first;
        if (e->first) e->first->prev = t; else e->last = t;
        e->first = t;
    }
}

static void drop_gen(struct br_node *e, int depth)
{
    for (struct br_node *n = e->first, *nx; n; n = nx) {
        nx = n->next;
        if (n->type == BR_TEXT && n->tag == GEN_TAG) {
            if (n->prev) n->prev->next = n->next; else e->first = n->next;
            if (n->next) n->next->prev = n->prev; else e->last = n->prev;
        } else if (n->type == BR_ELEM && depth < 400) drop_gen(n, depth + 1);
    }
}

static void walk(struct cascade *cs, struct br_node *e, const struct br_style *par, struct dlist *hl, int depth)
{
    for (struct br_node *n = e->first; n; n = n->next) {
        if (n->type != BR_ELEM) { n->style = (struct br_style *)par; continue; }
        style_elem(cs, n, par, hl);
        if (n->style->display != D_NONE && n->tag != T_IMG && n->tag != T_INPUT) {
            if (n->style->before) gen_node(cs, n, n->style->before, 0);
            if (n->style->after) gen_node(cs, n, n->style->after, 1);
        }
        if (depth < 400) walk(cs, n, n->style, hl, depth + 1);
    }
}

void br_doc_add_sheet(struct br_doc *d, const char *css, size_t len, int viewport_w)
{
    struct br_sheet *sh = br_css_parse(d->arena, css, len, 1, viewport_w);
    if (!sh) return;
    struct br_sheet **t = &d->sheets;
    while (*t) t = &(*t)->next;
    *t = sh;
    d->nsheets++;
}

void br_css_cascade(struct br_doc *d, int viewport_w)
{
    struct cascade *cs = kzalloc(sizeof *cs);
    struct index *ix = kzalloc(sizeof *ix);
    struct dlist *hl = kmalloc(sizeof *hl);
    struct mdecl *m = kmalloc(sizeof(struct mdecl) * MAXM);
    if (!cs || !ix || !hl || !m) { kmfree(cs); kmfree(ix); kmfree(hl); kmfree(m); return; }
    struct br_arena *tmp = br_arena_new();
    if (d->root) drop_gen(d->root, 0);
    hl->a = d->arena;
    cs->d = d;
    cs->ix = ix;
    cs->m = m;
    cs->a = d->arena;
    cs->c.vw = viewport_w;
    cs->c.vh = viewport_w * 3 / 4;
    cs->c.root_px = 16;
    ix->a = tmp;
    /* the UA sheet, with the theme's link colour */
    char ua_link[64];
    ksnprintf(ua_link, sizeof ua_link, "a:link{color:#%06x}", (unsigned)(ui_color_of(UI_C_LINK) & 0xFFFFFF));
    struct br_sheet *ua = br_css_parse(tmp, ua_css, sizeof ua_css - 1, 0, viewport_w);
    struct br_sheet *ual = br_css_parse(tmp, ua_link, strlen(ua_link), 0, viewport_w);
    if (ua) for (int i = 0; i < ua->n; i++) index_rule(ix, &ua->rules[i]);
    if (ual) for (int i = 0; i < ual->n; i++) index_rule(ix, &ual->rules[i]);
    for (struct br_sheet *sh = d->sheets; sh; sh = sh->next)
        for (int i = 0; i < sh->n; i++) index_rule(ix, &sh->rules[i]);
    static const struct br_style root_par = { .font_px = 16, .weight = 400, .color = 0xFF000000u };
    struct br_style rp = root_par;
    style_elem(cs, d->root, &rp, hl);
    walk(cs, d->root, d->root->style, hl, 0);
    br_arena_free(tmp);
    kmfree(cs);
    kmfree(ix);
    kmfree(hl);
    kmfree(m);
}
