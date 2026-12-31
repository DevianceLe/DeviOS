/* comp_out.c -- multimon: the output layout and its geometry (comp_out.h, docs/multi-monitor.md).
 * Plain C, no system calls and no library. */
#include "comp_out.h"

struct comp_out comp_outs[COMP_OUT_MAX];
int comp_nout;
int comp_canvas_w, comp_canvas_h;
int comp_out_devs;

static void zero(void *p, unsigned n) { unsigned char *b = p; while (n--) *b++ = 0; }

void comp_out_single(int fb_w, int fb_h)
{
    zero(comp_outs, sizeof comp_outs);
    comp_nout = 1;
    struct comp_out *o = &comp_outs[0];
    o->name[0] = 'D'; o->name[1] = 'V'; o->name[2] = '-'; o->name[3] = '1';
    o->w = fb_w; o->h = fb_h;
    o->mhz = 60000;
    o->primary = 1;
    o->kind = OUT_FB;
    comp_canvas_w = fb_w;
    comp_canvas_h = fb_h;
}

int comp_out_multi(void)
{
    return comp_nout > 1 || comp_outs[0].kind == OUT_DEV || comp_outs[0].x || comp_outs[0].y || comp_outs[0].w != comp_canvas_w || comp_outs[0].h != comp_canvas_h;
}

/* ------------------------------------------------------------------ parsing */
static int is_sp(char c) { return c == ' ' || c == '\t' || c == '\r' || c == ':'; }   /* ':' for the command line */
static int is_end(char c) { return c == 0 || c == '\n' || c == ','; }

static const char *num(const char *s, int *v, int sign_ok)
{
    int neg = 0, n = 0, any = 0;
    if (sign_ok && (*s == '-' || *s == '+')) { neg = *s == '-'; s++; }
    while (*s >= '0' && *s <= '9') { if (n < 100000) n = n * 10 + (*s - '0'); s++; any = 1; }
    if (!any) return 0;
    *v = neg ? -n : n;
    return s;
}

static int word_is(const char *s, int n, const char *w)
{
    int i = 0;
    for (; i < n && w[i]; i++) if (s[i] != w[i]) return 0;
    return i == n && !w[i];
}

static int word_pre(const char *s, int n, const char *w)   /* s starts with w (w shorter than n) */
{
    int i = 0;
    for (; w[i]; i++) if (i >= n || s[i] != w[i]) return 0;
    return 1;
}

/* WxH+X+Y (X, Y may be negative: +-100) */
static int geom(const char *s, int n, struct comp_out *o)
{
    const char *e = s + n, *p = num(s, &o->w, 0);
    if (!p || p >= e || *p != 'x') return -1;
    p = num(p + 1, &o->h, 0);
    if (!p || p >= e || *p != '+') return -1;
    p = num(p + 1, &o->x, 1);
    if (!p || p >= e || *p != '+') return -1;
    p = num(p + 1, &o->y, 1);
    return p == e ? 0 : -1;
}

static int one_line(const char *s, int n, struct comp_out *o, const char **why)
{
    int i = 0, field = 0, kind = -1;
    zero(o, sizeof *o);
    o->mhz = 60000;
    while (i < n) {
        while (i < n && is_sp(s[i])) i++;
        int b = i;
        while (i < n && !is_sp(s[i])) i++;
        int len = i - b;
        if (!len) break;
        const char *w = s + b;
        if (field == 0) {
            if (len >= (int)sizeof o->name) { *why = "a name longer than 15 letters"; return -1; }
            for (int k = 0; k < len; k++) o->name[k] = w[k];
        } else if (field == 1) {
            if (geom(w, len, o) || o->w < 320 || o->h < 200 || o->w > 8192 || o->h > 8192) { *why = "a size or place that is not WxH+X+Y"; return -1; }
        } else if (word_is(w, len, "primary")) o->primary = 1;
        else if (word_is(w, len, "fb")) kind = OUT_FB;
        else if (word_is(w, len, "fake")) kind = OUT_FAKE;
        else if (word_is(w, len, "dev")) kind = OUT_DEV;
        else if (word_pre(w, len, "hz=")) {
            int hz;
            if (!num(w + 3, &hz, 0) || hz < 20 || hz > 500) { *why = "hz= outside 20..500"; return -1; }
            o->mhz = hz * 1000;
        } else if (word_pre(w, len, "mm=")) {
            const char *p = num(w + 3, &o->mm_w, 0);
            if (!p || *p != 'x' || !num(p + 1, &o->mm_h, 0)) { *why = "mm= that is not WxH"; return -1; }
        } else { *why = "a word it does not know"; return -1; }
        field++;
    }
    if (field == 0) return 1;                     /* an empty line */
    if (field < 2) { *why = "a line without WxH+X+Y"; return -1; }
    o->kind = kind < 0 ? OUT_FAKE : kind;
    o->dev = -1;
    return 0;
}

static int overlap(const struct comp_out *a, const struct comp_out *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

int comp_out_parse(const char *text, int fb_w, int fb_h, const char **why)
{
    static const char *none = "";
    struct comp_out tmp[COMP_OUT_MAX];
    int n = 0;
    *why = none;
    comp_out_single(fb_w, fb_h);
    if (!text) return 1;
    const char *s = text;
    while (*s) {
        if (*s == '#') { while (*s && *s != '\n') s++; }
        const char *b = s;
        while (!is_end(*s) && *s != '#') s++;
        int len = (int)(s - b);
        if (*s == '#') while (*s && *s != '\n') s++;
        if (*s) s++;
        if (n == COMP_OUT_MAX) { *why = "more than 8 outputs"; return -1; }
        int r = one_line(b, len, &tmp[n], why);
        if (r < 0) return -1;
        if (r == 0) n++;
    }
    if (n == 0) return 1;
    int nfb = 0, nprim = 0, fb = -1;
    for (int i = 0; i < n; i++) {
        if (tmp[i].kind == OUT_FB) { nfb++; fb = i; }
        nprim += tmp[i].primary;
        for (int j = 0; j < i; j++) {
            if (overlap(&tmp[i], &tmp[j])) { *why = "two outputs overlap"; return -1; }
            const char *a = tmp[i].name, *c = tmp[j].name;
            int k = 0;
            while (a[k] && a[k] == c[k]) k++;
            if (a[k] == c[k]) { *why = "two outputs with one name"; return -1; }
        }
    }
    int ndev = 0;
    for (int i = 0; i < n; i++) ndev += tmp[i].kind == OUT_DEV;
    if (ndev && !comp_out_devs) { *why = "dev outputs without a display add-on's heads"; return -1; }
    if (nfb > 1 || (nfb == 0 && !ndev)) { *why = "not exactly one fb output"; return -1; }
    if (nfb && (tmp[fb].w != fb_w || tmp[fb].h != fb_h)) { *why = "the fb output's size is not the screen's"; return -1; }
    if (nprim > 1) { *why = "more than one primary"; return -1; }
    if (nfb && !ndev && nprim == 1 && !tmp[fb].primary) { *why = "the primary must be the fb output (the shell is there)"; return -1; }
    if (!nprim) {                                  /* the fb output, else the first dev output */
        int p = nfb ? fb : 0;
        if (!nfb) for (int i = n - 1; i >= 0; i--) if (tmp[i].kind == OUT_DEV) p = i;
        tmp[p].primary = 1;
    }
    /* the canvas starts at 0,0: everything moves by the smallest x and y */
    int x0 = tmp[0].x, y0 = tmp[0].y, x1 = 0, y1 = 0;
    for (int i = 0; i < n; i++) {
        if (tmp[i].x < x0) x0 = tmp[i].x;
        if (tmp[i].y < y0) y0 = tmp[i].y;
    }
    for (int i = 0; i < n; i++) {
        tmp[i].x -= x0; tmp[i].y -= y0;
        if (tmp[i].x + tmp[i].w > x1) x1 = tmp[i].x + tmp[i].w;
        if (tmp[i].y + tmp[i].h > y1) y1 = tmp[i].y + tmp[i].h;
    }
    if (x1 > 16384 || y1 > 16384 || (int64_t)x1 * y1 > 64ll * 1024 * 1024) { *why = "a canvas larger than 64 Mpixels"; return -1; }
    for (int i = 0; i < n; i++) comp_outs[i] = tmp[i];
    comp_nout = n;
    comp_canvas_w = x1;
    comp_canvas_h = y1;
    return n == 1 && !comp_out_multi() ? 1 : 0;
}

int comp_out_auto(const struct comp_out_head *hd, int n, const char **why)
{
    static const char *none = "";
    *why = none;
    if (n < 1 || n > COMP_OUT_MAX) { *why = "no heads"; return -1; }
    int x = 0, h = 0;
    for (int i = 0; i < n; i++) {
        if (hd[i].w < 320 || hd[i].h < 200 || hd[i].w > 8192 || hd[i].h > 8192) { *why = "a head of a size it cannot use"; return -1; }
        if (hd[i].h > h) h = hd[i].h;
    }
    zero(comp_outs, sizeof comp_outs);
    for (int i = 0; i < n; i++) {
        struct comp_out *o = &comp_outs[i];
        const char *nm = hd[i].name ? hd[i].name : "";
        for (int k = 0; k < (int)sizeof o->name - 1 && nm[k]; k++) o->name[k] = nm[k];
        o->x = x; o->y = 0; o->w = hd[i].w; o->h = hd[i].h;
        o->mhz = hd[i].mhz ? hd[i].mhz : 60000;
        o->mm_w = hd[i].mm_w; o->mm_h = hd[i].mm_h;
        o->kind = OUT_DEV;
        o->dev = i;
        o->primary = i == 0;
        x += hd[i].w;
    }
    comp_nout = n;
    comp_canvas_w = x;
    comp_canvas_h = h;
    return 0;
}

/* ------------------------------------------------------------------ geometry */
int comp_out_at(int x, int y)
{
    for (int i = 0; i < comp_nout; i++) {
        const struct comp_out *o = &comp_outs[i];
        if (x >= o->x && x < o->x + o->w && y >= o->y && y < o->y + o->h) return i;
    }
    return -1;
}

int comp_out_primary(void)
{
    for (int i = 0; i < comp_nout; i++) if (comp_outs[i].primary) return i;
    return 0;
}

int comp_out_fb(void)
{
    for (int i = 0; i < comp_nout; i++) if (comp_outs[i].kind == OUT_FB) return i;
    return 0;
}

static int64_t dist2(const struct comp_out *o, int x, int y)    /* from a point to the rectangle */
{
    int dx = x < o->x ? o->x - x : x >= o->x + o->w ? x - (o->x + o->w - 1) : 0;
    int dy = y < o->y ? o->y - y : y >= o->y + o->h ? y - (o->y + o->h - 1) : 0;
    return (int64_t)dx * dx + (int64_t)dy * dy;
}

int comp_out_of_rect(int x, int y, int w, int h)
{
    int best = -1;
    int64_t area = 0;
    for (int i = 0; i < comp_nout; i++) {
        int cx = x, cy = y, cw = w, ch = h;
        if (!comp_out_clip(i, &cx, &cy, &cw, &ch)) continue;
        int64_t a = (int64_t)cw * ch;
        if (a > area) { area = a; best = i; }
    }
    if (best >= 0) return best;
    if (w <= 0 || h <= 0) return comp_out_primary();
    int64_t d = -1;
    for (int i = 0; i < comp_nout; i++) {
        int64_t e = dist2(&comp_outs[i], x + w / 2, y + h / 2);
        if (d < 0 || e < d) { d = e; best = i; }
    }
    return best >= 0 ? best : comp_out_primary();
}

void comp_out_clamp(int *x, int *y)
{
    if (comp_out_at(*x, *y) >= 0) return;
    int best = comp_out_primary();
    int64_t d = -1;
    for (int i = 0; i < comp_nout; i++) {
        int64_t e = dist2(&comp_outs[i], *x, *y);
        if (d < 0 || e < d) { d = e; best = i; }
    }
    const struct comp_out *o = &comp_outs[best];
    if (*x < o->x) *x = o->x;
    if (*x >= o->x + o->w) *x = o->x + o->w - 1;
    if (*y < o->y) *y = o->y;
    if (*y >= o->y + o->h) *y = o->y + o->h - 1;
}

void comp_out_rect(int i, int work, int tb_h, int *x, int *y, int *w, int *h)
{
    if (i < 0 || i >= comp_nout) i = comp_out_primary();
    const struct comp_out *o = &comp_outs[i];
    *x = o->x; *y = o->y; *w = o->w; *h = o->h;
    if (work && (o->primary || o->tb)) *h -= tb_h;
}

int comp_out_clip(int i, int *x, int *y, int *w, int *h)
{
    const struct comp_out *o = &comp_outs[i];
    int x0 = *x > o->x ? *x : o->x, y0 = *y > o->y ? *y : o->y;
    int x1 = *x + *w < o->x + o->w ? *x + *w : o->x + o->w;
    int y1 = *y + *h < o->y + o->h ? *y + *h : o->y + o->h;
    if (x1 <= x0 || y1 <= y0) return 0;
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
    return 1;
}
