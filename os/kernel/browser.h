/* browser.h -- the internal interfaces (not a contract): the
 * arena, URLs, HTTP, the HTML tree, CSS, layout and painting.  The engine
 * (url.c http.c html.c css.c layout.c) is portable C that also builds on the
 * host (-DBR_HOST). */
#ifndef BROWSER_H
#define BROWSER_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "image.h"

/* ------------------------------------------------------------------ arena */
struct br_arena;
struct br_arena *br_arena_new(void);
void  br_arena_free(struct br_arena *a);
void *br_alloc(struct br_arena *a, size_t n);              /* zeroed, 8-aligned; 0 on ENOMEM */
char *br_strndup(struct br_arena *a, const char *s, size_t n);
char *br_strdup(struct br_arena *a, const char *s);
size_t br_arena_bytes(struct br_arena *a);

/* growable byte buffer on kmalloc */
struct br_buf { char *p; size_t len, cap; int oom; };
void br_buf_put(struct br_buf *b, const void *d, size_t n);
void br_buf_putc(struct br_buf *b, char c);
void br_buf_puts(struct br_buf *b, const char *s);
void br_buf_free(struct br_buf *b);
char *br_buf_cstr(struct br_buf *b);                       /* NUL-terminates; 0 on OOM */

/* ------------------------------------------------------------------- URLs */
#define BR_URL_MAX 2048
struct br_url {
    char scheme[16];        /* lower case: "http", "https", "file", "about", "data" */
    char host[256];         /* lower case */
    int  port;              /* 0 = default */
    char path[BR_URL_MAX];  /* "/a/b" (always starts with '/' for hierarchical URLs), or the opaque part */
    char query[BR_URL_MAX]; /* without '?', "" = none */
    int  has_query;
    char frag[256];         /* without '#' */
    int  has_frag;
    int  hier;              /* "scheme://" form */
};
int  br_url_parse(const char *s, struct br_url *u);        /* 0 or -EINVAL */
/* resolve ref against base (RFC 3986 5.2) into out (BR_URL_MAX bytes) */
int  br_url_resolve(const char *base, const char *ref, char *out, size_t cap);
int  br_url_format(const struct br_url *u, char *out, size_t cap, int with_frag);
int  br_url_default_port(const char *scheme);
/* percent-decode in place; returns the new length */
size_t br_pct_decode(char *s);
/* the user typed this in the address bar: add http:// or file:// as needed */
void br_url_fixup(const char *typed, char *out, size_t cap);

/* -------------------------------------------------------------- fetching */
struct br_resp {
    int      status;        /* HTTP status, 200 for file:/about: */
    char     reason[64];
    char     url[BR_URL_MAX];   /* final URL after redirects */
    char     ctype[96];     /* "text/html" (lower case, no parameters) */
    char     charset[32];   /* "utf-8", "iso-8859-1" ... or "" */
    char    *headers;       /* raw header block (kmalloc), may be 0 */
    uint8_t *body;          /* kmalloc'd, NUL after the end */
    size_t   len;
    int      redirects;
    uint32_t ms;            /* time to the last byte */
    uint32_t ttfb_ms;
};
#define BR_FETCH_HEAD     0x1
#define BR_FETCH_NOREDIR  0x2
#define BR_FETCH_INSECURE 0x4     /* curl -k */
#define BR_FETCH_RAWBODY  0x8     /* don't undo Content-Encoding */
#define BR_FETCH_SINK     0x10    /* o is a struct br_fetch_sink: the body is streamed */
#define BR_FETCH_RANGE    0x20    /* with SINK: ask from byte s.from on (206 Partial Content) */
#define BR_FETCH_REQ      0x40    /* o->req says the method, the body, headers and the time limit (curl) */
#define BR_MAX_BODY       (16u << 20)
#define BR_TIMEOUT_MS     30000
/* progress: called with bytes so far and the expected total (0 = unknown) */
typedef void (*br_progress_fn)(void *arg, size_t got, size_t total);
/* BR_FETCH_REQ (curl): what the request is besides a GET.  headers: lines "Name: value\r\n"; a name given here takes the
 * place of the fetcher's own header of that name (Host, User-Agent, Accept, Accept-Language, Accept-Encoding, Connection),
 * "Name:" with nothing after it only removes the fetcher's, "Name;" sends it empty.  Authorization and Cookie (auth too) go
 * only to the first address's host: a redirect to another host drops them.  A redirect 303, or 301/302 after a POST, goes on
 * as a GET without the body; 307/308 keep both.  timeout_ms: the whole fetch, redirects included (0: none but each
 * step's own BR_TIMEOUT_MS); trace: the request's and the response's header blocks as they go ('>' and '<'). */
struct br_req {
    const char *method;             /* 0: GET, or HEAD with BR_FETCH_HEAD; "HEAD" reads no body */
    const void *body;               /* sent with Content-Length (0 bytes for a POST or PUT without one) */
    size_t body_len;
    const char *headers;
    const char *auth;               /* "Basic ..." for Authorization, or 0 */
    uint32_t timeout_ms, connect_ms;   /* 0: BR_TIMEOUT_MS for the connection */
    int max_redirs;                 /* 0: 5; -1: none */
    void (*trace)(void *arg, char dir, const char *text, size_t n);
    void *trace_arg;
};
struct br_fetch_opts {
    int flags;
    br_progress_fn progress;
    void *progress_arg;
    size_t max_body;        /* 0 = BR_MAX_BODY */
    const struct br_req *req;       /* read only with BR_FETCH_REQ */
};
/* the body handed to fn as it arrives instead of kept in
 * memory (r->body comes back empty, r->len counts what fn took).  fn returns
 * 0 or -errno, which stops the fetch.  max_body still applies; with
 * Content-Encoding, BR_FETCH_RAWBODY is needed.  Pass &s.o, with
 * BR_FETCH_SINK in s.o.flags. */
typedef int (*br_sink_fn)(void *arg, const void *data, size_t n);
struct br_fetch_sink { struct br_fetch_opts o; br_sink_fn fn; void *arg; uint64_t from; };   /* from: BR_FETCH_RANGE only */
/* GET (or HEAD) a URL of any supported scheme.  0 and *r filled (any HTTP
 * status), or -errno / TLS_E_* with r->reason describing it. */
int  br_fetch(const char *url, const struct br_fetch_opts *o, struct br_resp *r);
void br_resp_free(struct br_resp *r);
const char *br_strerror(int err);
/* text body -> UTF-8 per charset (ISO-8859-1/Windows-1252 converted, UTF-8
 * passed through, unknown: sniffed).  Returns a kmalloc'd NUL-terminated
 * copy; *n its length. */
char *br_to_utf8(const uint8_t *s, size_t len, const char *charset, size_t *n);

/* transport (http.c's OS version uses net.h + tls.h; the host harness
 * plugs in sockets + OpenSSL) */
struct br_conn;
struct br_net_ops {
    int  (*connect)(struct br_conn **c, const char *host, int port, int tls, int verify, uint32_t timeout_ms,
                    char *why, size_t whycap);
    long (*read)(struct br_conn *c, void *buf, size_t n, uint32_t timeout_ms);
    long (*write)(struct br_conn *c, const void *buf, size_t n);
    void (*close)(struct br_conn *c);
};
extern const struct br_net_ops *br_net;

/* --------------------------------------------------------------- the DOM */
enum {
    T_UNKNOWN = 0,
    T_A, T_ABBR, T_ADDRESS, T_AREA, T_ARTICLE, T_ASIDE, T_AUDIO, T_B, T_BASE, T_BIG, T_BLOCKQUOTE, T_BODY,
    T_BR, T_BUTTON, T_CANVAS, T_CAPTION, T_CENTER, T_CITE, T_CODE, T_COL, T_COLGROUP, T_DD, T_DEL,
    T_DETAILS, T_DFN, T_DIALOG, T_DIR, T_DIV, T_DL, T_DT, T_EM, T_EMBED, T_FIELDSET, T_FIGCAPTION,
    T_FIGURE, T_FONT, T_FOOTER, T_FORM, T_FRAME, T_FRAMESET, T_H1, T_H2, T_H3, T_H4, T_H5, T_H6,
    T_HEAD, T_HEADER, T_HR, T_HTML, T_I, T_IFRAME, T_IMG, T_INPUT, T_INS, T_KBD, T_LABEL, T_LEGEND,
    T_LI, T_LINK, T_MAIN, T_MAP, T_MARK, T_MATH, T_MENU, T_META, T_NAV, T_NOBR, T_NOFRAMES, T_NOSCRIPT,
    T_OBJECT, T_OL, T_OPTGROUP, T_OPTION, T_P, T_PARAM, T_PICTURE, T_PLAINTEXT, T_PRE, T_Q, T_S,
    T_SAMP, T_SCRIPT, T_SECTION, T_SELECT, T_SMALL, T_SOURCE, T_SPAN, T_STRIKE, T_STRONG, T_STYLE,
    T_SUB, T_SUMMARY, T_SUP, T_SVG, T_TABLE, T_TBODY, T_TD, T_TEMPLATE, T_TEXTAREA, T_TFOOT, T_TH,
    T_THEAD, T_TIME, T_TITLE, T_TR, T_TRACK, T_TT, T_U, T_UL, T_VAR, T_VIDEO, T_WBR, T_XMP,
    T_COUNT
};

#define BR_ELEM 1
#define BR_TEXT 2

struct br_attr {
    const char *name;               /* lower case */
    const char *value;              /* entity-decoded */
    struct br_attr *next;
};

struct br_style;
struct br_node {
    uint8_t  type;                  /* BR_ELEM / BR_TEXT */
    uint8_t  tag;                   /* T_* (T_UNKNOWN for others) */
    uint16_t depth;
    const char *name;               /* element name, lower case */
    struct br_attr *attrs;
    char    *text;                  /* text nodes: UTF-8 */
    int      len;
    const char *id, *cls;           /* attribute shortcuts */
    struct br_node *parent, *first, *last, *next, *prev;
    struct br_style *style;
    int      index;                 /* among element siblings, from 1 */
};

struct br_sheet;
struct br_doc {
    struct br_arena *arena;
    struct br_node *root, *head, *body;
    char    *title;
    char     url[BR_URL_MAX];       /* the document's URL (base for links) */
    char     base[BR_URL_MAX];      /* <base href> or url */
    struct br_sheet *sheets;        /* author sheets in document order */
    int      nsheets;
    int      nelems;
};
struct br_doc *br_html_parse(const char *utf8, size_t len, const char *url);
void br_doc_free(struct br_doc *d);
const char *br_attr(const struct br_node *n, const char *name);
int  br_tag_id(const char *name, size_t n);
const char *br_tag_name(int tag);
/* the charset a <meta> in the first 1 KB declares, or "" */
void br_html_sniff_charset(const uint8_t *s, size_t len, char *out, size_t cap);

/* ------------------------------------------------------------------- CSS */
enum { D_NONE, D_INLINE, D_BLOCK, D_INLINE_BLOCK, D_LIST_ITEM, D_TABLE, D_TABLE_ROW, D_TABLE_CELL,
       D_TABLE_ROW_GROUP, D_TABLE_CAPTION, D_FLEX, D_TABLE_COLUMN };
enum { WS_NORMAL, WS_PRE, WS_NOWRAP, WS_PRE_WRAP, WS_PRE_LINE };
enum { TA_LEFT, TA_RIGHT, TA_CENTER, TA_JUSTIFY };
enum { FF_SANS, FF_MONO, FF_SERIF };
enum { LS_DISC, LS_CIRCLE, LS_SQUARE, LS_DECIMAL, LS_NONE, LS_LOWER_ALPHA, LS_UPPER_ALPHA, LS_LOWER_ROMAN, LS_UPPER_ROMAN };
enum { FL_NONE, FL_LEFT, FL_RIGHT };
enum { BS_NONE, BS_SOLID, BS_DASHED, BS_DOTTED, BS_DOUBLE, BS_OTHER };
enum { VA_BASELINE, VA_SUB, VA_SUPER, VA_MIDDLE, VA_TOP, VA_BOTTOM };
#define TD_UNDERLINE 1
#define TD_LINE_THROUGH 2
#define TD_OVERLINE 4

#define LU_AUTO 0
#define LU_PX   1
#define LU_PCT  2               /* v is percent * 100 */
struct br_len { int v; uint8_t u; };

struct br_style {
    uint8_t  display, white_space, text_align, family, italic, list_style, deco, flt, clear,
             valign, visibility_hidden, box_border, pos_abs, overflow_hidden, list_inside, collapse, flex_col, masked;
    uint16_t weight;
    int      font_px;           /* font size in px */
    int      line_h;            /* px; 0 = normal */
    int      line_h_num;        /* number * 100 (inherited as a number), 0 = not a number */
    uint32_t color, bg;         /* ARGB; bg alpha 0 = transparent */
    struct br_len margin[4], pad[4];   /* top right bottom left */
    int      bw[4];             /* border widths (0 when style none) */
    uint8_t  bstyle[4];
    uint32_t bcolor[4];
    struct br_len width, min_w, max_w, height, text_indent;
    int      border_spacing;
    const char *before, *after;  /* ::before / ::after string content */
};

struct br_sheet *br_css_parse(struct br_arena *a, const char *css, size_t len, int origin, int viewport_w);
/* run the cascade over the whole document (UA sheet + author sheets +
 * style attributes) for a viewport width */
void br_css_cascade(struct br_doc *d, int viewport_w);
uint32_t br_css_color(const char *s, int *ok);          /* for <font color> / bgcolor */
void br_doc_add_sheet(struct br_doc *d, const char *css, size_t len, int viewport_w);

/* ---------------------------------------------------------------- layout */
#define BR_IT_RECT  1
#define BR_IT_TEXT  2
#define BR_IT_IMAGE 3
#define BR_IT_FRAME 4           /* an outline (image placeholder, form field): 1 px in color */
#define BR_IT_BULLET 5          /* a list bullet; deco = LS_DISC / LS_CIRCLE / LS_SQUARE */
#define BR_IT_BOX   6           /* not painted: a block box, for the --dump tree (text = tag, asc = depth) */

struct br_img {
    char    *url;               /* absolute */
    struct image img;           /* decoded (0 px while loading) */
    struct image scaled;        /* at the displayed size, when it differs */
    int      state;             /* 0 to load, 1 loading, 2 ok, 3 failed */
    int      want_w, want_h;    /* from attributes (0 = none) */
    char    *alt;
    struct br_img *next;
};

struct br_item {
    uint8_t  kind;
    uint8_t  deco;
    int16_t  link;              /* index into links, -1 = none */
    int      x, y, w, h;        /* page coordinates */
    uint32_t color;             /* ARGB */
    const struct font *font;
    int      asc;               /* text: baseline offset in the line box */
    const char *text;
    int      len;
    struct br_img *img;
};

struct br_link {
    const char *href;           /* absolute */
    char     text[64];
    int      x, y, w, h;        /* first fragment, page coordinates */
    int      have_rect;
};

struct br_layout {
    struct br_arena *arena;     /* boxes and items; freed on relayout */
    struct br_item *items;
    int      nitems, cap;
    struct br_link *links;
    int      nlinks, lcap;
    int      width, height;     /* page size */
    uint32_t bg;                /* the canvas background */
    int      oom;
};

struct br_page {                /* a loaded document and what it needs */
    struct br_doc *doc;
    struct br_layout *lay;
    struct br_img *imgs;        /* every image the layouts asked for (kmalloc'd) */
    int      viewport_w, styled_w;
    char     url[BR_URL_MAX];   /* after redirects */
    int      status;            /* HTTP status, or -errno when the load failed */
    char     reason[64];
    int      failed;            /* the error page is showing */
    size_t   bytes;
    uint32_t fetch_ms;
};
struct br_load_cb {
    void (*status)(void *arg, const char *msg);     /* "Connecting", "Laying out" ... */
    br_progress_fn progress;                        /* bytes of the main document */
    void *arg;
};
/* fetch + parse + style sheets + cascade (no layout).  Returns a page (the
 * error page when the load failed), or 0 on ENOMEM. */
struct br_page *br_page_load(const char *url, int viewport_w, const struct br_load_cb *cb);
int  br_page_layout(struct br_page *p, int viewport_w);
int  br_page_load_image(struct br_page *p, struct br_img *im);   /* fetch + decode one (state 0) */
void br_page_free(struct br_page *p);
char *br_error_page(const char *url, const char *reason, size_t *len);
int  br_css_media_ok(const char *media, size_t n, int viewport_w);

struct br_layout *br_layout(struct br_doc *d, struct br_img **imgs, int viewport_w);
void br_layout_free(struct br_layout *l);
/* make each image's scaled copy for the size it is shown at (heavy: in a
 * task or offloaded); paint falls back to nearest-neighbour without it */
void br_layout_scale_images(struct br_layout *l);
/* a text box tree dump for the golden tests */
void br_layout_dump(struct br_doc *d, struct br_layout *l, struct br_buf *out);

/* --------------------------------------------------------------- painting */
struct ui_gc;
/* paint the part of the page under clip (page coordinates) into a gc whose
 * origin is page (0,0) */
void br_paint(struct br_layout *l, struct ui_gc *g, int cx, int cy, int cw, int ch);
int  br_link_at(struct br_layout *l, int x, int y);       /* link index or -1 */

/* fonts for a style (ui.h's ui_font_find) */
const struct font *br_font(const struct br_style *s);

#endif /* BROWSER_H */
