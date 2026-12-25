/* html.c -- the HTML tokenizer and tree builder.  Tolerates real-world
 * markup the way browsers mostly do: implied <html>/<head>/<body>, implied
 * end tags (p, li, dt/dd, option, table cells and rows, headings), stray end
 * tags ignored, misnested inline tags closed, void elements, raw text for
 * script/style/textarea/title, comments, doctypes, CDATA, and entities
 * (named, decimal, hex, with the Windows-1252 fix-ups for 128-159).  The
 * tree lives in one arena.  Portable. */
#include "browser.h"

/* --------------------------------------------------------------- tag table */
/* tag names, packed, and where each starts */
static const char tagstr[] =
    "\0" "a\0" "abbr\0" "address\0" "area\0" "article\0" "aside\0" "audio\0" "b\0" "base\0" "big\0"
    "blockquote\0" "body\0" "br\0" "button\0" "canvas\0" "caption\0" "center\0" "cite\0" "code\0" "col\0"
    "colgroup\0" "dd\0" "del\0" "details\0" "dfn\0" "dialog\0" "dir\0" "div\0" "dl\0" "dt\0" "em\0" "embed\0"
    "fieldset\0" "figcaption\0" "figure\0" "font\0" "footer\0" "form\0" "frame\0" "frameset\0" "h1\0" "h2\0"
    "h3\0" "h4\0" "h5\0" "h6\0" "head\0" "header\0" "hr\0" "html\0" "i\0" "iframe\0" "img\0" "input\0" "ins\0"
    "kbd\0" "label\0" "legend\0" "li\0" "link\0" "main\0" "map\0" "mark\0" "math\0" "menu\0" "meta\0" "nav\0"
    "nobr\0" "noframes\0" "noscript\0" "object\0" "ol\0" "optgroup\0" "option\0" "p\0" "param\0" "picture\0"
    "plaintext\0" "pre\0" "q\0" "s\0" "samp\0" "script\0" "section\0" "select\0" "small\0" "source\0" "span\0"
    "strike\0" "strong\0" "style\0" "sub\0" "summary\0" "sup\0" "svg\0" "table\0" "tbody\0" "td\0"
    "template\0" "textarea\0" "tfoot\0" "th\0" "thead\0" "time\0" "title\0" "tr\0" "track\0" "tt\0" "u\0"
    "ul\0" "var\0" "video\0" "wbr\0" "xmp\0";
static const uint16_t tagoff[T_COUNT] = {
    0, 1, 3, 8, 16, 21, 29, 35, 41, 43, 48, 52, 63, 68, 71, 78, 85, 93, 100, 105, 110, 114, 123, 126, 130,
    138, 142, 149, 153, 157, 160, 163, 166, 172, 181, 192, 199, 204, 211, 216, 222, 231, 234, 237, 240, 243,
    246, 249, 254, 261, 264, 269, 271, 278, 282, 288, 292, 296, 302, 309, 312, 317, 322, 326, 331, 336, 341,
    346, 350, 355, 364, 373, 380, 383, 392, 399, 401, 407, 415, 425, 429, 431, 433, 438, 445, 453, 460, 466,
    473, 478, 485, 492, 498, 502, 510, 514, 518, 524, 530, 533, 542, 551, 557, 560, 566, 571, 577, 580, 586,
    589, 591, 594, 598, 604, 608,
};
#define tagname(t) (tagstr + tagoff[t])

int br_tag_id(const char *name, size_t n)
{
    int lo = 1, hi = T_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const char *t = tagname(mid);
        size_t i = 0;
        int c = 0;
        for (; i < n && t[i]; i++) {
            int a = k_tolower((unsigned char)name[i]);
            if (a != t[i]) { c = a - t[i]; break; }
        }
        if (!c) c = i < n ? 1 : (t[i] ? -1 : 0);
        if (!c) return mid;
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return T_UNKNOWN;
}

const char *br_tag_name(int tag) { return tag > 0 && tag < T_COUNT ? tagname(tag) : ""; }

static int is_void(int t)
{
    switch (t) {
    case T_AREA: case T_BASE: case T_BR: case T_COL: case T_EMBED: case T_HR: case T_IMG: case T_INPUT:
    case T_LINK: case T_META: case T_PARAM: case T_SOURCE: case T_TRACK: case T_WBR: case T_FRAME:
        return 1;
    }
    return 0;
}

/* start tags that close an open <p> */
static int closes_p(int t)
{
    switch (t) {
    case T_ADDRESS: case T_ARTICLE: case T_ASIDE: case T_BLOCKQUOTE: case T_CENTER: case T_DETAILS:
    case T_DIALOG: case T_DIR: case T_DIV: case T_DL: case T_FIELDSET: case T_FIGCAPTION: case T_FIGURE:
    case T_FOOTER: case T_FORM: case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6:
    case T_HEADER: case T_HR: case T_MAIN: case T_MENU: case T_NAV: case T_OL: case T_P: case T_PRE:
    case T_SECTION: case T_SUMMARY: case T_TABLE: case T_UL: case T_LI: case T_DD: case T_DT:
    case T_PLAINTEXT: case T_XMP:
        return 1;
    }
    return 0;
}

static int is_heading(int t) { return t >= T_H1 && t <= T_H6; }

static int scope_stop(int t)
{
    return t == T_HTML || t == T_TABLE || t == T_TD || t == T_TH || t == T_CAPTION || t == T_OBJECT ||
           t == T_TEMPLATE || t == T_BUTTON;
}

static int in_head_ok(int t)
{
    return t == T_TITLE || t == T_META || t == T_LINK || t == T_STYLE || t == T_SCRIPT || t == T_BASE ||
           t == T_NOSCRIPT || t == T_TEMPLATE;
}

/* ---------------------------------------------------------------- entities */
static const char latin1[] =
    "nbsp iexcl cent pound curren yen brvbar sect uml copy ordf laquo not shy reg macr deg plusmn sup2 "
    "sup3 acute micro para middot cedil sup1 ordm raquo frac14 frac12 frac34 iquest Agrave Aacute Acirc "
    "Atilde Auml Aring AElig Ccedil Egrave Eacute Ecirc Euml Igrave Iacute Icirc Iuml ETH Ntilde Ograve "
    "Oacute Ocirc Otilde Ouml times Oslash Ugrave Uacute Ucirc Uuml Yacute THORN szlig agrave aacute "
    "acirc atilde auml aring aelig ccedil egrave eacute ecirc euml igrave iacute icirc iuml eth ntilde "
    "ograve oacute ocirc otilde ouml divide oslash ugrave uacute ucirc uuml yacute thorn yuml ";

static const char entnames[] =
    "amp\0" "lt\0" "gt\0" "quot\0" "apos\0" "OElig\0" "oelig\0" "Scaron\0" "scaron\0" "Yuml\0" "fnof\0"
    "circ\0" "tilde\0" "ensp\0" "emsp\0" "thinsp\0" "zwnj\0" "zwj\0" "lrm\0" "rlm\0" "ndash\0" "mdash\0"
    "lsquo\0" "rsquo\0" "sbquo\0" "ldquo\0" "rdquo\0" "bdquo\0" "dagger\0" "Dagger\0" "bull\0" "hellip\0"
    "permil\0" "prime\0" "Prime\0" "lsaquo\0" "rsaquo\0" "oline\0" "frasl\0" "euro\0" "trade\0" "larr\0"
    "uarr\0" "rarr\0" "darr\0" "harr\0" "lArr\0" "rArr\0" "hArr\0" "minus\0" "infin\0" "ne\0" "le\0" "ge\0"
    "asymp\0" "sum\0" "prod\0" "radic\0" "part\0" "isin\0" "alpha\0" "beta\0" "gamma\0" "delta\0" "epsilon\0"
    "theta\0" "lambda\0" "mu\0" "pi\0" "sigma\0" "tau\0" "phi\0" "omega\0" "Delta\0" "Sigma\0" "Omega\0"
    "Pi\0" "spades\0" "clubs\0" "hearts\0" "diams\0" "loz\0" "nbsp\0" "NewLine\0" "Tab\0" "colon\0" "comma\0"
    "period\0" "excl\0" "quest\0" "num\0" "dollar\0" "percnt\0" "lpar\0" "rpar\0" "ast\0" "plus\0" "sol\0"
    "semi\0" "equals\0" "lsqb\0" "rsqb\0" "lowbar\0" "verbar\0" "lcub\0" "rcub\0" "grave\0" "check\0"
    "cross\0" "star\0" "starf\0" "middot\0" "times\0" "copy\0" "reg\0";
static const uint16_t entcp[] = {
    '&', '<', '>', '"', '\'', 0x152, 0x153, 0x160, 0x161, 0x178, 0x192, 0x2C6, 0x2DC, 0x2002, 0x2003, 0x2009,
    0x200C, 0x200D, 0x200E, 0x200F, 0x2013, 0x2014, 0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E, 0x2020,
    0x2021, 0x2022, 0x2026, 0x2030, 0x2032, 0x2033, 0x2039, 0x203A, 0x203E, 0x2044, 0x20AC, 0x2122, 0x2190,
    0x2191, 0x2192, 0x2193, 0x2194, 0x21D0, 0x21D2, 0x21D4, 0x2212, 0x221E, 0x2260, 0x2264, 0x2265, 0x2248,
    0x2211, 0x220F, 0x221A, 0x2202, 0x2208, 0x3B1, 0x3B2, 0x3B3, 0x3B4, 0x3B5, 0x3B8, 0x3BB, 0x3BC, 0x3C0,
    0x3C3, 0x3C4, 0x3C6, 0x3C9, 0x394, 0x3A3, 0x3A9, 0x3A0, 0x2660, 0x2663, 0x2665, 0x2666, 0x25CA, 0xA0, 10,
    9, ':', ',', '.', '!', '?', '#', '$', '%', '(', ')', '*', '+', '/', ';', '=', '[', ']', '_', '|', '{',
    '}', '`', 0x2713, 0x2717, 0x2606, 0x2605, 0xB7, 0xD7, 0xA9, 0xAE,
};

const uint16_t br_cp1252[32] = {
    0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x8D,
    0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161,
    0x203A, 0x153, 0x9D, 0x17E, 0x178
};

/* name of n bytes -> code point, or 0 */
static uint32_t named(const char *s, size_t n)
{
    const char *q = entnames;
    for (size_t i = 0; *q; i++) {
        size_t l = strlen(q);
        if (l == n && !memcmp(q, s, n)) return entcp[i];
        q += l + 1;
    }
    const char *p = latin1;
    for (int k = 0; *p; k++) {
        const char *e = p;
        while (*e != ' ') e++;
        if ((size_t)(e - p) == n && !memcmp(p, s, n)) return 0xA0 + (uint32_t)k;
        p = e + 1;
    }
    return 0;
}

/* decode one entity at s[0] == '&'; *used gets the bytes consumed (0 if
 * none), out the UTF-8 */
static int entity(const char *s, size_t n, size_t *used, char out[4])
{
    *used = 0;
    if (n < 2) return 0;
    uint32_t cp = 0;
    size_t i = 1;
    if (s[1] == '#') {
        int hex = n > 2 && (s[2] == 'x' || s[2] == 'X');
        i = hex ? 3 : 2;
        size_t st = i;
        uint32_t v = 0;
        while (i < n && (hex ? k_isxdigit(s[i]) : k_isdigit(s[i]))) {
            int d = k_isdigit(s[i]) ? s[i] - '0' : k_tolower(s[i]) - 'a' + 10;
            if (v < 0x110000) v = v * (hex ? 16 : 10) + (uint32_t)d;
            i++;
        }
        if (i == st) return 0;
        if (i < n && s[i] == ';') i++;
        cp = v;
        if (cp >= 0x80 && cp < 0xA0) cp = br_cp1252[cp - 0x80];
        if (!cp || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
    } else {
        while (i < n && i < 33 && k_isalnum(s[i])) i++;
        size_t nl = i - 1;
        if (!nl) return 0;
        cp = named(s + 1, nl);
        /* legacy entities without ';' (&amp &lt &nbsp ...): try shorter prefixes */
        while (!cp && nl > 1) {
            nl--;
            static const char *const legacy[] = { "amp", "lt", "gt", "quot", "nbsp", "copy", "reg" };
            for (size_t k = 0; k < KARRAY_SIZE(legacy); k++)
                if (strlen(legacy[k]) == nl && !memcmp(legacy[k], s + 1, nl)) cp = named(s + 1, nl);
            if (cp) { i = nl + 1; break; }
        }
        if (!cp) return 0;
        if (i < n && s[i] == ';') i++;
    }
    *used = i;
    return utf8_encode(cp, out);
}

/* entity-decode s[0..n) into the arena */
static char *decode(struct br_arena *a, const char *s, size_t n, int *outlen)
{
    char *o = br_alloc(a, n + 1);
    if (!o) return 0;
    size_t k = 0;
    for (size_t i = 0; i < n; ) {
        if (s[i] == '&') {
            char u[4];
            size_t used;
            int m = entity(s + i, n - i, &used, u);
            if (used && (size_t)m <= used) {         /* never longer than the source */
                memcpy(o + k, u, (size_t)m);
                k += (size_t)m;
                i += used;
                continue;
            }
        }
        if (s[i] == 0) { i++; continue; }
        o[k++] = s[i++];
    }
    o[k] = 0;
    if (outlen) *outlen = (int)k;
    return o;
}

/* ------------------------------------------------------------ tree builder */
#define MAX_DEPTH 200
#define MAX_NODES 400000

struct builder {
    struct br_doc *d;
    struct br_node *stack[MAX_DEPTH];
    int top;                       /* stack[top - 1] is the current node */
    int in_body;
    int nodes;
    int nofill;                    /* nested deeper than MAX_DEPTH: elements not pushed */
};

static struct br_node *cur(struct builder *b) { return b->stack[b->top - 1]; }

static struct br_node *new_node(struct builder *b, int type)
{
    if (b->nodes >= MAX_NODES) return 0;
    struct br_node *n = br_alloc(b->d->arena, sizeof *n);
    if (n) { n->type = (uint8_t)type; b->nodes++; }
    return n;
}

static void append(struct br_node *parent, struct br_node *n)
{
    n->parent = parent;
    n->prev = parent->last;
    if (parent->last) parent->last->next = n;
    else parent->first = n;
    parent->last = n;
    n->depth = (uint16_t)(parent->depth + 1);
    if (n->type == BR_ELEM) {
        int idx = 1;
        for (struct br_node *p = n->prev; p; p = p->prev)
            if (p->type == BR_ELEM) { idx = p->index + 1; break; }
        n->index = idx;
    }
}

static void pop_to(struct builder *b, int k)       /* leave stack[0..k) */
{
    if (k < 1) k = 1;
    if (k < b->top) b->top = k;
}

/* index of the topmost element with tag t, stopping at scope boundaries; -1 */
static int find_in_scope(struct builder *b, int t, int stop_table)
{
    for (int k = b->top - 1; k >= 1; k--) {
        int tg = b->stack[k]->tag;
        if (tg == t) return k;
        if (stop_table && scope_stop(tg)) return -1;
    }
    return -1;
}

static void ensure_body(struct builder *b)
{
    struct br_doc *d = b->d;
    if (b->in_body) return;
    if (!d->body) {
        struct br_node *n = new_node(b, BR_ELEM);
        if (!n) return;
        n->tag = T_BODY;
        n->name = "body";
        append(d->root, n);
        d->body = n;
    }
    b->top = 1;
    b->stack[b->top++] = d->body;
    b->in_body = 1;
}

static void text(struct builder *b, const char *s, size_t n, int raw)
{
    if (!n) return;
    int blank = 1;
    for (size_t i = 0; i < n; i++) if (!k_isspace((unsigned char)s[i])) { blank = 0; break; }
    if (!b->in_body) {
        if (blank) return;
        ensure_body(b);
    }
    struct br_node *c = cur(b);
    if (blank && (c->tag == T_TABLE || c->tag == T_TBODY || c->tag == T_THEAD || c->tag == T_TFOOT ||
                  c->tag == T_TR || c->tag == T_HTML || c->tag == T_HEAD || c->tag == T_SELECT ||
                  c->tag == T_UL || c->tag == T_OL || c->tag == T_DL || c->tag == T_COLGROUP))
        return;
    int len;
    char *t = raw ? br_strndup(b->d->arena, s, n) : decode(b->d->arena, s, n, &len);
    if (!t) return;
    if (raw) len = (int)n;
    struct br_node *last = c->last;
    if (last && last->type == BR_TEXT) {             /* merge with the previous text */
        char *m = br_alloc(b->d->arena, (size_t)last->len + (size_t)len + 1);
        if (!m) return;
        memcpy(m, last->text, (size_t)last->len);
        memcpy(m + last->len, t, (size_t)len);
        m[last->len + len] = 0;
        last->text = m;
        last->len += len;
        return;
    }
    struct br_node *tn = new_node(b, BR_TEXT);
    if (!tn) return;
    tn->text = t;
    tn->len = len;
    append(c, tn);
}

static void end_tag(struct builder *b, int t, const char *name);

static struct br_node *start_tag(struct builder *b, int t, const char *name, struct br_attr *attrs, int selfclose)
{
    struct br_doc *d = b->d;
    if (t == T_HTML) return 0;
    if (t == T_HEAD) return 0;
    if (t == T_BODY) {
        ensure_body(b);
        if (!d->body->attrs) d->body->attrs = attrs;
        return 0;
    }
    if (!b->in_body && !in_head_ok(t)) ensure_body(b);
    struct br_node *parent;
    if (!b->in_body) parent = d->head;
    else {
        if (closes_p(t)) {
            int k = find_in_scope(b, T_P, 1);
            if (k >= 0) pop_to(b, k);
        }
        if (t == T_LI) {
            for (int k = b->top - 1; k >= 1; k--) {
                int tg = b->stack[k]->tag;
                if (tg == T_LI) { pop_to(b, k); break; }
                if (tg == T_UL || tg == T_OL || tg == T_MENU || tg == T_DIR || scope_stop(tg)) break;
            }
        } else if (t == T_DD || t == T_DT) {
            for (int k = b->top - 1; k >= 1; k--) {
                int tg = b->stack[k]->tag;
                if (tg == T_DD || tg == T_DT) { pop_to(b, k); break; }
                if (tg == T_DL || scope_stop(tg)) break;
            }
        } else if (is_heading(t)) {
            if (is_heading(cur(b)->tag)) pop_to(b, b->top - 1);
        } else if (t == T_A || t == T_NOBR) {
            int k = find_in_scope(b, t, 1);
            if (k >= 0) pop_to(b, k);
        } else if (t == T_OPTION) {
            if (cur(b)->tag == T_OPTION) pop_to(b, b->top - 1);
        } else if (t == T_OPTGROUP) {
            if (cur(b)->tag == T_OPTION) pop_to(b, b->top - 1);
            if (cur(b)->tag == T_OPTGROUP) pop_to(b, b->top - 1);
        } else if (t == T_TD || t == T_TH || t == T_TR || t == T_TBODY || t == T_THEAD || t == T_TFOOT ||
                   t == T_CAPTION || t == T_COLGROUP) {
            /* close cells / rows / sections of the current table */
            for (int k = b->top - 1; k >= 1; k--) {
                int tg = b->stack[k]->tag;
                if (tg == T_TABLE) break;
                int hit = 0;
                if (t == T_TD || t == T_TH) hit = tg == T_TD || tg == T_TH;
                else if (t == T_TR) hit = tg == T_TR || tg == T_TD || tg == T_TH;
                else hit = tg == T_TR || tg == T_TD || tg == T_TH || tg == T_TBODY || tg == T_THEAD ||
                           tg == T_TFOOT || tg == T_CAPTION || tg == T_COLGROUP;
                if (hit) { pop_to(b, k); }
                if (tg == T_TR && (t == T_TD || t == T_TH)) break;
            }
        } else if (t == T_SELECT) {
            int k = find_in_scope(b, T_SELECT, 1);
            if (k >= 0) pop_to(b, k);
        } else if (t == T_FORM) {
            if (find_in_scope(b, T_FORM, 0) >= 0) return 0;     /* no nested forms */
        }
        parent = cur(b);
    }
    struct br_node *n = new_node(b, BR_ELEM);
    if (!n) return 0;
    n->tag = (uint8_t)t;
    n->name = name;
    n->attrs = attrs;
    for (struct br_attr *a = attrs; a; a = a->next) {
        if (!strcmp(a->name, "id")) n->id = a->value;
        else if (!strcmp(a->name, "class")) n->cls = a->value;
    }
    append(parent, n);
    if (is_void(t) || selfclose) {
        if (selfclose && !is_void(t) && t != T_UNKNOWN && t != T_SVG && t != T_MATH) {
            /* "<div/>" is a start tag in HTML: keep it open */
        } else return n;
    }
    if (b->in_body || parent != d->head) {
        if (b->top < MAX_DEPTH) b->stack[b->top++] = n;
        else b->nofill++;
    }
    return n;
}

static void end_tag(struct builder *b, int t, const char *name)
{
    if (t == T_BODY || t == T_HTML || t == T_HEAD) return;
    if (!b->in_body) return;
    if (t == T_BR) { start_tag(b, T_BR, "br", 0, 0); return; }
    if (t == T_P) {
        int k = find_in_scope(b, T_P, 1);
        if (k >= 0) pop_to(b, k);
        return;
    }
    if (is_heading(t)) {
        for (int k = b->top - 1; k >= 1; k--) {
            int tg = b->stack[k]->tag;
            if (is_heading(tg)) { pop_to(b, k); return; }
            if (scope_stop(tg)) return;
        }
        return;
    }
    int table_part = t == T_TABLE || t == T_TR || t == T_TD || t == T_TH || t == T_TBODY ||
                     t == T_THEAD || t == T_TFOOT || t == T_CAPTION;
    for (int k = b->top - 1; k >= 1; k--) {
        struct br_node *n = b->stack[k];
        if (n->tag == t && (t != T_UNKNOWN || !strcmp(n->name, name))) { pop_to(b, k); return; }
        if (!table_part && (n->tag == T_TABLE || n->tag == T_TD || n->tag == T_TH || n->tag == T_CAPTION))
            return;
        if (table_part && n->tag == T_TABLE && t != T_TABLE) return;
    }
}

/* ---------------------------------------------------------------- tokenizer */
static int name_char(int c) { return k_isalnum(c) || c == '-' || c == ':' || c == '_' || c == '.'; }

static char *lower_dup(struct br_arena *a, const char *s, size_t n)
{
    char *p = br_strndup(a, s, n);
    if (p) for (size_t i = 0; i < n; i++) p[i] = (char)k_tolower((unsigned char)p[i]);
    return p;
}

static int ieq_prefix(const char *s, size_t n, const char *lit)
{
    size_t m = strlen(lit);
    if (n < m) return 0;
    for (size_t i = 0; i < m; i++) if (k_tolower((unsigned char)s[i]) != lit[i]) return 0;
    return 1;
}

struct br_doc *br_html_parse(const char *s, size_t len, const char *url)
{
    struct br_doc *d = kzalloc(sizeof *d);
    struct builder *b = kzalloc(sizeof *b);
    if (!d || !b) { kmfree(d); kmfree(b); return 0; }
    d->arena = br_arena_new();
    if (!d->arena) { kmfree(d); kmfree(b); return 0; }
    strlcpy(d->url, url ? url : "about:blank", sizeof d->url);
    strlcpy(d->base, d->url, sizeof d->base);
    b->d = d;
    d->root = new_node(b, BR_ELEM);
    d->head = new_node(b, BR_ELEM);
    if (!d->root || !d->head) { br_doc_free(d); kmfree(b); return 0; }
    d->root->tag = T_HTML;
    d->root->name = "html";
    d->head->tag = T_HEAD;
    d->head->name = "head";
    append(d->root, d->head);
    b->stack[0] = d->root;
    b->top = 1;

    size_t i = 0;
    if (len >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) i = 3;
    while (i < len) {
        if (s[i] != '<') {
            size_t j = i;
            while (j < len && s[j] != '<') j++;
            text(b, s + i, j - i, 0);
            i = j;
            continue;
        }
        /* comment */
        if (i + 3 < len && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
            size_t j = i + 4;
            if (j < len && s[j] == '>') { i = j + 1; continue; }
            while (j + 2 < len && !(s[j] == '-' && s[j + 1] == '-' && s[j + 2] == '>')) j++;
            i = j + 2 < len ? j + 3 : len;
            continue;
        }
        if (i + 1 < len && (s[i + 1] == '!' || s[i + 1] == '?')) {      /* doctype, CDATA, PI */
            size_t j = i + 2;
            if (ieq_prefix(s + i + 2, len - i - 2, "[cdata[")) {
                size_t st = i + 9;
                j = st;
                while (j + 2 < len && !(s[j] == ']' && s[j + 1] == ']' && s[j + 2] == '>')) j++;
                text(b, s + st, (j < len ? j : len) - st, 1);
                i = j + 2 < len ? j + 3 : len;
                continue;
            }
            while (j < len && s[j] != '>') j++;
            i = j + 1;
            continue;
        }
        int endt = i + 1 < len && s[i + 1] == '/';
        size_t ns = i + 1 + (size_t)endt;
        if (ns >= len || !k_isalpha((unsigned char)s[ns])) {
            if (endt && ns < len && s[ns] == '>') { i = ns + 1; continue; }   /* "</>" */
            text(b, "<", 1, 1);
            i++;
            continue;
        }
        size_t ne = ns;
        while (ne < len && name_char((unsigned char)s[ne])) ne++;
        int t = br_tag_id(s + ns, ne - ns);
        char *name = t ? (char *)tagname(t) : lower_dup(d->arena, s + ns, ne - ns);
        size_t j = ne;
        if (endt) {
            while (j < len && s[j] != '>') j++;
            end_tag(b, t, name ? name : "");
            i = j + 1;
            continue;
        }
        /* attributes */
        struct br_attr *attrs = 0, **tail = &attrs;
        int selfclose = 0;
        for (;;) {
            while (j < len && (k_isspace((unsigned char)s[j]) || (s[j] == '/' && j + 1 < len && s[j + 1] != '>'))) j++;
            if (j >= len) break;
            if (s[j] == '>') { j++; break; }
            if (s[j] == '/' && j + 1 < len && s[j + 1] == '>') { selfclose = 1; j += 2; break; }
            size_t an = j;
            j++;
            while (j < len && !k_isspace((unsigned char)s[j]) && s[j] != '=' && s[j] != '>' &&
                   !(s[j] == '/' && j + 1 < len && s[j + 1] == '>'))
                j++;
            size_t ae = j;
            while (j < len && k_isspace((unsigned char)s[j])) j++;
            const char *val = "";
            if (j < len && s[j] == '=') {
                j++;
                while (j < len && k_isspace((unsigned char)s[j])) j++;
                size_t vs, ve;
                if (j < len && (s[j] == '"' || s[j] == '\'')) {
                    char q = s[j++];
                    vs = j;
                    while (j < len && s[j] != q) j++;
                    ve = j;
                    if (j < len) j++;
                } else {
                    vs = j;
                    while (j < len && !k_isspace((unsigned char)s[j]) && s[j] != '>') j++;
                    ve = j;
                }
                val = decode(d->arena, s + vs, ve - vs, 0);
                if (!val) val = "";
            }
            struct br_attr *a = br_alloc(d->arena, sizeof *a);
            if (!a) break;
            a->name = lower_dup(d->arena, s + an, ae - an);
            a->value = val;
            if (!a->name) break;
            int dup = 0;
            for (struct br_attr *x = attrs; x; x = x->next) if (!strcmp(x->name, a->name)) dup = 1;
            if (!dup) { *tail = a; tail = &a->next; }
        }
        i = j;
        if (!name) continue;
        struct br_node *n = start_tag(b, t, name, attrs, selfclose);
        /* raw text elements */
        if (t == T_SCRIPT || t == T_STYLE || t == T_TEXTAREA || t == T_TITLE || t == T_XMP ||
            t == T_IFRAME || t == T_NOFRAMES || t == T_PLAINTEXT || t == T_TEMPLATE) {
            if (selfclose && t != T_TEXTAREA && t != T_TITLE) { if (n && b->top > 1 && cur(b) == n) pop_to(b, b->top - 1); continue; }
            size_t k = i, end = len;
            const char *tn = tagname(t);
            size_t tl = strlen(tn);
            if (t != T_PLAINTEXT)
                for (; k + 2 + tl < len; k++)
                    if (s[k] == '<' && s[k + 1] == '/' && ieq_prefix(s + k + 2, len - k - 2, tn) &&
                        !name_char((unsigned char)s[k + 2 + tl])) { end = k; break; }
            if (n && (t == T_STYLE || t == T_TEXTAREA || t == T_TITLE || t == T_XMP)) {
                struct br_node *tx = new_node(b, BR_TEXT);
                if (tx) {
                    if (t == T_STYLE || t == T_XMP) { tx->text = br_strndup(d->arena, s + i, end - i); tx->len = (int)(end - i); }
                    else tx->text = decode(d->arena, s + i, end - i, &tx->len);
                    if (tx->text) append(n, tx);
                }
            }
            if (n && t == T_TITLE && !d->title && n->first) d->title = n->first->text;
            /* pop the element */
            if (n) {
                for (int q = b->top - 1; q >= 1; q--) if (b->stack[q] == n) { pop_to(b, q); break; }
            }
            i = end;
            if (end < len) {
                size_t q = end;
                while (q < len && s[q] != '>') q++;
                i = q + 1;
            }
        }
    }
    if (!d->body) ensure_body(b);
    d->nelems = b->nodes;
    /* <base href> */
    for (struct br_node *n = d->head->first; n; n = n->next)
        if (n->tag == T_BASE) {
            const char *h = br_attr(n, "href");
            if (h && *h) {
                char *tmp = kmalloc(BR_URL_MAX);
                if (tmp && !br_url_resolve(d->url, h, tmp, BR_URL_MAX)) strlcpy(d->base, tmp, sizeof d->base);
                kmfree(tmp);
            }
            break;
        }
    kmfree(b);
    return d;
}

void br_doc_free(struct br_doc *d)
{
    if (!d) return;
    br_arena_free(d->arena);
    kmfree(d);
}

const char *br_attr(const struct br_node *n, const char *name)
{
    if (!n || n->type != BR_ELEM) return 0;
    for (const struct br_attr *a = n->attrs; a; a = a->next)
        if (!strcmp(a->name, name)) return a->value;
    return 0;
}

void br_html_sniff_charset(const uint8_t *s, size_t len, char *out, size_t cap)
{
    out[0] = 0;
    if (len > 2048) len = 2048;
    for (size_t i = 0; i + 8 < len; i++) {
        if (s[i] != '<' || !ieq_prefix((const char *)s + i + 1, len - i - 1, "meta")) continue;
        size_t e = i;
        while (e < len && s[e] != '>') e++;
        for (size_t k = i; k + 8 < e; k++) {
            if (!ieq_prefix((const char *)s + k, e - k, "charset")) continue;
            k += 7;
            while (k < e && (s[k] == ' ' || s[k] == '=')) k++;
            if (k < e && (s[k] == '"' || s[k] == '\'')) k++;
            size_t n = 0;
            while (k < e && n + 1 < cap && (k_isalnum(s[k]) || s[k] == '-' || s[k] == '_'))
                out[n++] = (char)k_tolower(s[k++]);
            out[n] = 0;
            if (n) return;
        }
    }
}
