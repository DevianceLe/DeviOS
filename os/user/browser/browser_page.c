/* browser_page.c -- loading a page: fetch, pick what to show for the
 * content type, decode the charset, parse, gather style sheets (<style>,
 * <link rel=stylesheet>), run the cascade, lay out, then fetch and decode
 * the images.  Shared by the Browser app (in its task) and the host
 * renderer. */
#include "browser.h"
#include "task.h"
#include "clock.h"
#ifndef BR_HOST
#include "ui.h"
#endif

#define SHEET_MAX   (2u << 20)
#define MAX_SHEETS  16
#define IMG_MAX     (8u << 20)

static void say(const struct br_load_cb *cb, const char *msg)
{
    if (cb && cb->status) cb->status(cb->arg, msg);
}

static int stopped(void)
{
#ifndef BR_HOST
    return task_stop_requested();
#else
    return 0;
#endif
}

static void esc(struct br_buf *b, const char *s, size_t n)
{
    for (size_t i = 0; i < n && s[i]; i++) {
        char c = s[i];
        if (c == '<') br_buf_puts(b, "&lt;");
        else if (c == '>') br_buf_puts(b, "&gt;");
        else if (c == '&') br_buf_puts(b, "&amp;");
        else if (c == '"') br_buf_puts(b, "&quot;");
        else br_buf_putc(b, c);
    }
}

static const char page_css[] =
    "body{background:#101f1f;color:#e3f5f4;font-family:sans-serif;margin:0}"
    ".box{max-width:560px;margin:72px auto 0;padding:20px 30px 24px;background:#18302f;"
    "border:1px solid #429b97;border-top:4px solid #61cac9}"
    "h1{color:#b0fffd;font-size:22px;margin:4px 0 12px}p{line-height:1.45}.dim{color:#98bbba}";

/* the page shown when a load failed */
char *br_error_page(const char *url, const char *reason, size_t *len)
{
    struct br_buf b = { 0 };
    struct br_url *u = kmalloc(sizeof *u);
    const char *what = url;
    if (u && br_url_parse(url, u) == 0) what = u->host[0] ? u->host : u->path;
    br_buf_puts(&b, "<!DOCTYPE html><html><head><meta charset=utf-8><title>Problem loading page</title><style>");
    br_buf_puts(&b, page_css);
    br_buf_puts(&b, "</style></head><body><div class=box><h1>This page didn't load</h1><p>Couldn't reach ");
    esc(&b, what, strlen(what));
    br_buf_puts(&b, ": ");
    esc(&b, reason, strlen(reason));
    br_buf_puts(&b, "</p><p class=dim>Check the address, then press Reload to try again.</p><p class=dim>");
    esc(&b, url, strlen(url));
    br_buf_puts(&b, "</p></div></body></html>");
    kmfree(u);
    *len = b.len;
    return br_buf_cstr(&b);
}

/* what to parse for a response of this type */
static char *wrap(const struct br_resp *r, const char *url, size_t *len)
{
    const char *t = r->ctype;
    int html = !strcmp(t, "text/html") || !strcmp(t, "application/xhtml+xml") || !*t;
    if (!*t && r->len) {
        /* no type: sniff */
        size_t i = 0;
        while (i < r->len && k_isspace(r->body[i])) i++;
        html = i < r->len && r->body[i] == '<';
    }
    if (html) {
        char cs[32];
        const char *charset = r->charset;
        if (!*charset) {
            br_html_sniff_charset(r->body, r->len, cs, sizeof cs);
            charset = cs;
        }
        return br_to_utf8(r->body, r->len, charset, len);
    }
    struct br_buf b = { 0 };
    if (!strncmp(t, "image/", 6)) {
        br_buf_puts(&b, "<!DOCTYPE html><html><head><meta charset=utf-8><title>");
        const char *sl = strrchr(url, '/');
        esc(&b, sl ? sl + 1 : url, BR_URL_MAX);
        br_buf_puts(&b, "</title></head><body style=\"margin:0;background:#2a2a2a;text-align:center\"><img src=\"");
        esc(&b, url, BR_URL_MAX);
        br_buf_puts(&b, "\"></body></html>");
    } else if (!strncmp(t, "text/", 5) || strstr(t, "json") || strstr(t, "javascript") || strstr(t, "xml")) {
        size_t n;
        char *u8 = br_to_utf8(r->body, r->len, r->charset, &n);
        if (!u8) return 0;
        br_buf_puts(&b, "<!DOCTYPE html><html><head><meta charset=utf-8></head><body style=\"margin:8px\"><pre style=\"white-space:pre-wrap\">");
        esc(&b, u8, n);
        br_buf_puts(&b, "</pre></body></html>");
        kmfree(u8);
    } else {
        br_buf_puts(&b, "<!DOCTYPE html><html><head><meta charset=utf-8><title>Can't show this file</title><style>");
        br_buf_puts(&b, page_css);
        br_buf_puts(&b, "</style></head><body><div class=box><h1>Can't show this file</h1><p>It is ");
        esc(&b, t, sizeof r->ctype);
        char n[48];
        ksnprintf(n, sizeof n, " (%lu bytes).", (unsigned long)r->len);
        br_buf_puts(&b, n);
        br_buf_puts(&b, "</p><p class=dim>Save it with <b>wget</b> in a Terminal.</p></div></body></html>");
    }
    *len = b.len;
    return br_buf_cstr(&b);
}

static int rel_has(const char *rel, const char *word)
{
    if (!rel) return 0;
    size_t n = strlen(word);
    const char *p = rel;
    while (*p) {
        while (*p == ' ') p++;
        const char *s = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - s) == n && !strncasecmp(s, word, n)) return 1;
    }
    return 0;
}

struct sheet_walk { struct br_page *p; const struct br_load_cb *cb; int fetched; };

static void sheets(struct sheet_walk *w, struct br_node *e, int depth)
{
    struct br_doc *d = w->p->doc;
    for (struct br_node *n = e->first; n && !stopped(); n = n->next) {
        if (n->type != BR_ELEM) continue;
        const char *media = br_attr(n, "media");
        if (n->tag == T_STYLE) {
            if (media && !br_css_media_ok(media, strlen(media), w->p->viewport_w)) continue;
            if (n->first && n->first->type == BR_TEXT)
                br_doc_add_sheet(d, n->first->text, (size_t)n->first->len, w->p->viewport_w);
            continue;
        }
        if (n->tag == T_LINK) {
            const char *rel = br_attr(n, "rel"), *href = br_attr(n, "href");
            if (!href || !rel_has(rel, "stylesheet") || rel_has(rel, "alternate")) continue;
            if (media && !br_css_media_ok(media, strlen(media), w->p->viewport_w)) continue;
            if (w->fetched >= MAX_SHEETS) continue;
            char *abs = kmalloc(BR_URL_MAX);
            if (!abs) continue;
            if (br_url_resolve(d->base, href, abs, BR_URL_MAX) == 0) {
                struct br_resp r;
                struct br_fetch_opts o = { 0, 0, 0, SHEET_MAX };
                say(w->cb, "Loading style sheets");
                w->fetched++;
                if (br_fetch(abs, &o, &r) == 0 && r.status < 400) {
                    size_t n8;
                    char *u8 = br_to_utf8(r.body, r.len, r.charset[0] ? r.charset : "utf-8", &n8);
                    if (u8) { br_doc_add_sheet(d, u8, n8, w->p->viewport_w); kmfree(u8); }
                }
                br_resp_free(&r);
            }
            kmfree(abs);
            continue;
        }
        if (depth < 64 && n->first) sheets(w, n, depth + 1);
    }
}

struct br_page *br_page_load(const char *url, int viewport_w, const struct br_load_cb *cb)
{
    struct br_page *p = kzalloc(sizeof *p);
    if (!p) return 0;
    p->viewport_w = viewport_w;
    strlcpy(p->url, url, sizeof p->url);
    struct br_resp r;
    struct br_fetch_opts o = { 0, cb ? cb->progress : 0, cb ? cb->arg : 0, 0 };
    say(cb, "Connecting");
    uint32_t t0 = clock_ms();
    int e = br_fetch(url, &o, &r);
    char *html = 0;
    size_t len = 0;
    if (e) {
        p->status = e;
        strlcpy(p->reason, r.reason, sizeof p->reason);
        html = br_error_page(url, r.reason[0] ? r.reason : br_strerror(e), &len);
        p->failed = 1;
    } else {
        p->status = r.status;
        strlcpy(p->reason, r.reason, sizeof p->reason);
        if (strcmp(r.url, url)) strlcpy(p->url, r.url, sizeof p->url);
        p->bytes = r.len;
        html = wrap(&r, p->url, &len);
    }
    p->fetch_ms = clock_ms() - t0;
    br_resp_free(&r);
    if (!html) { kmfree(p); return 0; }
    say(cb, "Reading the page");
    p->doc = br_html_parse(html, len, p->url);
    kmfree(html);
    if (!p->doc) { kmfree(p); return 0; }
    if (!strcmp(p->url, "about:home")) strlcpy(p->doc->base, "file:///usr/share/www/index.html", sizeof p->doc->base);
    struct sheet_walk w = { p, cb, 0 };
    sheets(&w, p->doc->root, 0);
    say(cb, "Laying out");
    br_css_cascade(p->doc, viewport_w);
    p->styled_w = viewport_w;
    return p;
}

int br_page_layout(struct br_page *p, int viewport_w)
{
    if (!p || !p->doc) return -EINVAL;
    if (viewport_w < 100) viewport_w = 100;
    if (viewport_w != p->styled_w) {
        br_css_cascade(p->doc, viewport_w);
        p->styled_w = viewport_w;
    }
    struct br_layout *l = br_layout(p->doc, &p->imgs, viewport_w);
    if (!l) return -ENOMEM;
    br_layout_free(p->lay);
    p->lay = l;
    p->viewport_w = viewport_w;
    return 0;
}

struct dec { const void *data; size_t len; struct image img; int err; };

static void decode_fn(void *arg)
{
    struct dec *d = arg;
    d->err = image_decode(d->data, d->len, &d->img);
}

int br_page_load_image(struct br_page *p, struct br_img *im)
{
    (void)p;
    if (im->state != 0) return 0;
    im->state = 1;
    struct br_resp r;
    struct br_fetch_opts o = { 0, 0, 0, IMG_MAX };
    int e = br_fetch(im->url, &o, &r);
    if (e || r.status >= 400 || !r.len) { br_resp_free(&r); im->state = 3; return e ? e : -ENOENT; }
    int fmt, w, h;
    if (image_probe(r.body, r.len, &fmt, &w, &h) || (long)w * h > 4096L * 4096L) {
        br_resp_free(&r);
        im->state = 3;
        return -EOPNOTSUPP;
    }
    struct dec d = { r.body, r.len, { 0, 0, 0, 0, 0 }, 0 };
#ifndef BR_HOST
    task_offload(decode_fn, &d);
#else
    decode_fn(&d);
#endif
    br_resp_free(&r);
    if (d.err) { im->state = 3; return d.err; }
#ifndef BR_HOST
    ui_lock();          /* dv-browser paints on its UI thread while this one loads */
#endif
    im->img = d.img;
    im->state = 2;
#ifndef BR_HOST
    ui_unlock();
#endif
    return 0;
}

void br_page_free(struct br_page *p)
{
    if (!p) return;
    br_layout_free(p->lay);
    br_doc_free(p->doc);
    struct br_img *im = p->imgs;
    while (im) {
        struct br_img *n = im->next;
        image_free(&im->img);
        image_free(&im->scaled);
        kmfree(im->url);
        kmfree(im->alt);
        kmfree(im);
        im = n;
    }
    kmfree(p);
}

/* ------------------------------------------------------------ charsets
 * (from http.c; only the engine decodes text) */
extern const uint16_t br_cp1252[32];

static int valid_utf8(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) { i++; continue; }
        int k = c >= 0xF0 && c < 0xF5 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : -1;
        if (k < 0 || c >= 0xF5) return 0;
        if (i + (size_t)k >= n) return 1;          /* cut at the end: fine */
        for (int j = 1; j <= k; j++) if ((s[i + j] & 0xC0) != 0x80) return 0;
        i += (size_t)k + 1;
    }
    return 1;
}

char *br_to_utf8(const uint8_t *s, size_t len, const char *charset, size_t *n)
{
    int latin = 0;
    if (charset && *charset) {
        latin = !strcmp(charset, "iso-8859-1") || !strcmp(charset, "latin1") || !strcmp(charset, "windows-1252") ||
                !strcmp(charset, "us-ascii") || !strcmp(charset, "iso-8859-15") || !strcmp(charset, "cp1252") ||
                !strcmp(charset, "ascii");
        if (!latin && strcmp(charset, "utf-8") && strcmp(charset, "utf8")) latin = !valid_utf8(s, len);
    } else latin = !valid_utf8(s, len);
    if (len >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) latin = 0;
    if (!latin) {
        char *o = kmalloc(len + 1);
        if (!o) return 0;
        memcpy(o, s, len);
        o[len] = 0;
        *n = len;
        return o;
    }
    size_t extra = 0;
    for (size_t i = 0; i < len; i++) if (s[i] >= 0x80) extra += 2;
    char *o = kmalloc(len + extra + 1);
    if (!o) return 0;
    size_t k = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = s[i];
        if (c < 0x80) { o[k++] = (char)c; continue; }
        uint32_t cp = c < 0xA0 ? br_cp1252[c - 0x80] : c;
        k += (size_t)utf8_encode(cp, o + k);
    }
    o[k] = 0;
    *n = k;
    return o;
}
