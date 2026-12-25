/* kp_pic.c -- pictures for the model (kp_int.h): the screen, a picture file, and what packs them for the
 * request: a PNG writer (filters and deflate) and base64.
 *
 * The screen is /dev/fb's back buffer: dv-compositor composes every window into it, also the ones a program
 * draws with the display driver, and the driver shows copies of it.  The pointer is not in it. */
#include "kp_int.h"
#include "devshell.h"

/* ------------------------------------------------------------ deflate (one pass, dynamic codes) */
#define WIN   32768
#define SYMS  32768                              /* literals and matches in one block */
struct def {
    struct sb *o;
    uint64_t acc;
    int nb;
    int nsym;
    uint32_t lf[288], df[32];
    uint16_t dist[SYMS], len[SYMS];              /* dist 0: len is a literal */
    int head[32768], prev[WIN];
};
static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t  lext[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t  dext[30]  = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static void bits(struct def *d, uint32_t v, int n)
{
    d->acc |= (uint64_t)v << d->nb;
    d->nb += n;
    if (d->nb < 32) return;
    char b[4];
    put_le32(b, (uint32_t)d->acc);
    sb_put(d->o, b, 4);
    d->acc >>= 32;
    d->nb -= 32;
}

static int slot(const uint16_t *base, int n, int v)
{
    int lo = 0, hi = n - 1;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (base[m] <= v) lo = m; else hi = m - 1; }
    return lo;
}

/* code lengths of at most `max` bits for the frequencies f[n], and the codes, bit-reversed */
static void codes(const uint32_t *f, int n, int max, uint8_t *len, uint16_t *code)
{
    static uint32_t w[576];
    static int up[576], q[288];
    uint8_t used[288];
    uint32_t sh = 0;
    int deep;
    do {
        int nq = 0, nn = n;
        deep = 0;
        for (int i = 0; i < n; i++) {
            len[i] = 0;
            if (!(used[i] = f[i] != 0)) continue;
            w[i] = KMAX(f[i] >> sh, 1u);
            int k = nq++;                                    /* q: by weight, the lightest last */
            while (k > 0 && w[q[k - 1]] < w[i]) { q[k] = q[k - 1]; k--; }
            q[k] = i;
        }
        for (int i = 0; nq < 2 && i < 2; i++) if (!nq || q[0] != i) { w[i] = used[i] = 1; q[nq++] = i; }   /* a code needs two */
        int left = nq;
        while (left > 1) {
            int a = q[--left], b = q[--left], k = left++;
            w[nn] = w[a] + w[b];
            up[a] = up[b] = nn;
            while (k > 0 && w[q[k - 1]] < w[nn]) { q[k] = q[k - 1]; k--; }
            q[k] = nn++;
        }
        for (int i = 0; i < n; i++) {
            int l = 0;
            if (!used[i]) continue;
            for (int k = i; k != nn - 1; k = up[k]) { l++; if (l > 40) break; }
            len[i] = (uint8_t)l;
            if (l > max) deep = 1;
        }
        sh += 2;
    } while (deep);
    uint32_t next = 0;
    for (int l = 1; l <= max; l++) {
        next <<= 1;
        for (int i = 0; i < n; i++) if (len[i] == l) {
            uint32_t r = 0;
            for (int k = 0; k < l; k++) if (next >> k & 1) r |= 1u << (l - 1 - k);
            code[i] = (uint16_t)r;
            next++;
        }
    }
}

static void block(struct def *d, int last)
{
    static uint8_t ll[288], dl[32], cl[19];
    static uint16_t lc[288], dc[32], cc[19];
    static const uint8_t ord[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    uint32_t cf[19];
    uint8_t all[320];
    d->lf[256]++;
    codes(d->lf, 286, 15, ll, lc);
    codes(d->df, 30, 15, dl, dc);
    memcpy(all, ll, 286);
    memcpy(all + 286, dl, 30);
    memset(cf, 0, sizeof cf);
    for (int i = 0; i < 316; i++) cf[all[i]]++;              /* the lengths one by one: runs save a few bytes only */
    codes(cf, 19, 7, cl, cc);
    bits(d, (uint32_t)last | 2 << 1, 3);
    bits(d, 286 - 257, 5);
    bits(d, 30 - 1, 5);
    bits(d, 19 - 4, 4);
    for (int i = 0; i < 19; i++) bits(d, cl[ord[i]], 3);
    for (int i = 0; i < 316; i++) bits(d, cc[all[i]], cl[all[i]]);
    for (int i = 0; i < d->nsym; i++) {
        int l = d->len[i], di = d->dist[i];
        if (!di) { bits(d, lc[l], ll[l]); continue; }
        int s = slot(lbase, 29, l), t = slot(dbase, 30, di);
        bits(d, lc[257 + s], ll[257 + s]);
        bits(d, (uint32_t)(l - lbase[s]), lext[s]);
        bits(d, dc[t], dl[t]);
        bits(d, (uint32_t)(di - dbase[t]), dext[t]);
    }
    bits(d, lc[256], ll[256]);
    d->nsym = 0;
    memset(d->lf, 0, sizeof d->lf);
    memset(d->df, 0, sizeof d->df);
}

static void deflate_zlib(struct sb *o, const uint8_t *p, int n)
{
    struct def *d = kmalloc(sizeof *d);
    if (!d) { o->bad = 1; return; }
    memset(d, 0, sizeof *d);
    d->o = o;
    for (int i = 0; i < 32768; i++) d->head[i] = -1;
    sb_put(o, "\x78\x9C", 2);
    for (int i = 0; i < n; ) {
        int best = 0, bd = 0;
        if (i + 3 <= n) {
            uint32_t h = (uint32_t)(p[i] | p[i + 1] << 8 | p[i + 2] << 16) * 2654435761u >> 17;
            int max = KMIN(n - i, 258);
            for (int k = d->head[h], c = 0; k >= 0 && i - k < WIN && c < 12; k = d->prev[k & (WIN - 1)], c++) {
                if (best && p[k + best] != p[i + best]) continue;
                int l = 0;
                while (l < max && p[k + l] == p[i + l]) l++;
                if (l > best) { best = l; bd = i - k; if (l >= max || l >= 96) break; }
            }
            if (best < 3 || (best == 3 && bd > 4096)) best = 0;
        }
        int adv = best ? best : 1;
        d->dist[d->nsym] = (uint16_t)(best ? bd : 0);
        d->len[d->nsym++] = (uint16_t)(best ? best : p[i]);
        if (best) { d->lf[257 + slot(lbase, 29, best)]++; d->df[slot(dbase, 30, bd)]++; } else d->lf[p[i]]++;
        for (int e = i + adv, step = adv > 32 ? 4 : 1; i < e; i += step) {
            if (i + 3 > n) { i = e; break; }
            uint32_t h = (uint32_t)(p[i] | p[i + 1] << 8 | p[i + 2] << 16) * 2654435761u >> 17;
            d->prev[i & (WIN - 1)] = d->head[h];
            d->head[h] = i;
            if (i + step > e) { i = e; break; }
        }
        if (d->nsym == SYMS) block(d, 0);
    }
    block(d, 1);
    while (d->nb > 0) { char c = (char)d->acc; sb_put(o, &c, 1); d->acc >>= 8; d->nb -= 8; }
    char b[4];
    put_be32(b, adler32_update(1, p, (size_t)n));
    sb_put(o, b, 4);
    kmfree(d);
}

/* ------------------------------------------------------------ PNG and base64 */
static void png_chunk(struct sb *o, const char *type, const char *p, int n)
{
    char b[4];
    put_be32(b, (uint32_t)n);
    sb_put(o, b, 4);
    int at = o->n;
    sb_put(o, type, 4);
    if (n) sb_put(o, p, n);
    if (o->bad) return;
    put_be32(b, crc32_update(0, o->p + at, (size_t)(o->n - at)));
    sb_put(o, b, 4);
}

static int absb(int v) { v &= 255; return v < 128 ? v : 256 - v; }

static void png_write(struct sb *o, const struct image *im)
{
    int rb = im->w * 3, raw_n = im->h * (rb + 1);
    uint8_t *raw = kmalloc((size_t)raw_n), *rows = kmalloc((size_t)rb * 2);
    if (!raw || !rows) { o->bad = 1; kmfree(raw); kmfree(rows); return; }
    memset(rows, 0, (size_t)rb * 2);
    for (int y = 0; y < im->h; y++) {
        uint8_t *cur = rows + (y & 1 ? rb : 0), *pre = rows + (y & 1 ? 0 : rb), *out = raw + y * (rb + 1);
        const uint32_t *s = im->px + (size_t)y * (size_t)im->stride;
        for (int x = 0; x < im->w; x++) {
            uint32_t c = s[x];
            cur[x * 3] = (uint8_t)(c >> 16); cur[x * 3 + 1] = (uint8_t)(c >> 8); cur[x * 3 + 2] = (uint8_t)c;
        }
        uint32_t su[3] = { 0, 0, 0 };                        /* Sub, Up or Paeth: the one with the smallest rest */
        for (int k = 0; k < rb; k++) {
            int a = k >= 3 ? cur[k - 3] : 0, b = pre[k], c = k >= 3 ? pre[k - 3] : 0;
            int pa = b - c, pb = a - c, pc = pa + pb;
            pa = pa < 0 ? -pa : pa; pb = pb < 0 ? -pb : pb; pc = pc < 0 ? -pc : pc;
            su[0] += (uint32_t)absb(cur[k] - a);
            su[1] += (uint32_t)absb(cur[k] - b);
            su[2] += (uint32_t)absb(cur[k] - (pa <= pb && pa <= pc ? a : pb <= pc ? b : c));
        }
        int f = su[1] <= su[0] && su[1] <= su[2] ? 2 : su[0] <= su[2] ? 1 : 4;
        *out++ = (uint8_t)f;
        for (int k = 0; k < rb; k++) {
            int a = k >= 3 ? cur[k - 3] : 0, b = pre[k], c = k >= 3 ? pre[k - 3] : 0, v = a;
            if (f == 2) v = b;
            if (f == 4) {
                int pa = b - c, pb = a - c, pc = pa + pb;
                pa = pa < 0 ? -pa : pa; pb = pb < 0 ? -pb : pb; pc = pc < 0 ? -pc : pc;
                v = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            }
            out[k] = (uint8_t)(cur[k] - v);
        }
    }
    kmfree(rows);
    char h[13];
    put_be32(h, (uint32_t)im->w);
    put_be32(h + 4, (uint32_t)im->h);
    h[8] = 8; h[9] = 2; h[10] = h[11] = h[12] = 0;
    sb_put(o, "\x89PNG\r\n\x1A\n", 8);
    png_chunk(o, "IHDR", h, 13);
    struct sb z = { 0 };
    deflate_zlib(&z, raw, raw_n);
    kmfree(raw);
    if (z.bad) o->bad = 1;
    else png_chunk(o, "IDAT", z.p, z.n);
    sb_free(&z);
    png_chunk(o, "IEND", 0, 0);
}

static void base64(struct sb *o, const uint8_t *p, int n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char b[1024];
    int k = 0;
    for (int i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        b[k++] = t[v >> 18]; b[k++] = t[v >> 12 & 63];
        b[k++] = i + 1 < n ? t[v >> 6 & 63] : '='; b[k++] = i + 2 < n ? t[v & 63] : '=';
        if (k == sizeof b) { sb_put(o, b, k); k = 0; }
    }
    sb_put(o, b, k);
}

/* ------------------------------------------------------------ a picture as an attachment */
/* im is taken over; at most `max` px on its longer side */
static int pic_attach(struct att *a, struct image *im, int max)
{
    int r = 0;
    for (int y = 0; im->has_alpha && y < im->h; y++) {       /* on white, as a page would show it */
        uint32_t *s = im->px + (size_t)y * (size_t)im->stride;
        for (int x = 0; x < im->w; x++) {
            uint32_t c = s[x], al = c >> 24, na = 255 - al, v = 0;
            for (int k = 0; k < 24; k += 8) v |= ((c >> k & 255) * al / 255 + na) << k;
            s[x] = 0xFF000000u | v;
        }
    }
    int big = KMAX(im->w, im->h);
    if (big > max) {
        struct image s;
        memset(&s, 0, sizeof s);
        r = image_scale(im, KMAX((int)((int64_t)im->w * max / big), 1), KMAX((int)((int64_t)im->h * max / big), 1), &s);
        if (!r) { image_free(im); *im = s; }
    }
    struct sb png = { 0 };
    if (!r) png_write(&png, im);
    if (r || png.bad) { sb_free(&png); image_free(im); return -ENOMEM; }
    a->data.n = 0;
    sb_put(&a->data, "data:image/png;base64,", -1);
    base64(&a->data, (uint8_t *)png.p, png.n);
    a->kind = A_PIC;
    ksnprintf(a->about, sizeof a->about, "picture, %d x %d, %d KB", im->w, im->h, (png.n + 1023) / 1024);
    klog(KLOG_INFO, "dv-builder: a picture of %dx%d in %d bytes", im->w, im->h, png.n);
    sb_free(&png);
    image_free(&a->pic);
    a->pic = *im;                                            /* shown in the panel until it is sent */
    memset(im, 0, sizeof *im);
    return a->data.bad ? -ENOMEM : 0;
}

/* a JPEG without what cameras write beside the picture (place, time, names); 0: not worth or not possible */
static int jpeg_plain(struct sb *o, const uint8_t *p, int n)
{
    int i = 2;
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    sb_put(o, (const char *)p, 2);
    while (i + 4 <= n && p[i] == 0xFF) {
        int m = p[i + 1], l = p[i + 2] << 8 | p[i + 3];
        if (m == 0xDA) {                                     /* the picture itself, to its end mark */
            int e = n;
            while (e > i + 2 && !(p[e - 2] == 0xFF && p[e - 1] == 0xD9)) e--;
            if (e <= i + 2) return 0;
            sb_put(o, (const char *)p + i, e - i);
            return !o->bad;
        }
        if (l < 2 || i + 2 + l > n) return 0;
        if (!((m >= 0xE1 && m <= 0xEF && m != 0xEE) || m == 0xFE)) sb_put(o, (const char *)p + i, l + 2);
        i += l + 2;
    }
    return 0;
}

int pic_file(struct att *a, const uint8_t *d, int n)
{
    struct image im;
    int fmt = 0, w = 0, h = 0;
    if (image_probe(d, (size_t)n, &fmt, &w, &h)) return -EINVAL;
    memset(&im, 0, sizeof im);
    int r = image_decode(d, (size_t)n, &im);
    if (r) return r;
    struct sb j = { 0 };
    if (fmt == IMAGE_FMT_JPEG && KMAX(w, h) <= 1600 && n < (3 << 20) && jpeg_plain(&j, d, n)) {
        sb_put(&a->data, "data:image/jpeg;base64,", -1);
        base64(&a->data, (uint8_t *)j.p, j.n);
        ksnprintf(a->about, sizeof a->about, "picture, %d x %d, %d KB", w, h, (j.n + 1023) / 1024);
        a->kind = A_PIC;
        a->pic = im;
        sb_free(&j);
        return a->data.bad ? -ENOMEM : 0;
    }
    sb_free(&j);
    return pic_attach(a, &im, 1600);
}

/* ------------------------------------------------------------ the screen */
static struct image whole;                                   /* the last picture taken, until it is sent */
static struct ui_rect front;                                 /* the front window in it, w 0: none */
static char front_title[64];

/* dv-compositor's answer (dv-builder.c), a moment after the picture; w 0: no window */
void pic_front_is(int x, int y, int w, int h, const char *title)
{
    struct ui_rect r = { x, y, w, h };
    front.w = 0;
    if (r.x < 0) { r.w += r.x; r.x = 0; }
    if (r.y < 0) { r.h += r.y; r.y = 0; }
    r.w = KMIN(r.w, whole.w - r.x);
    r.h = KMIN(r.h, whole.h - r.y);
    if (!whole.px || r.w <= 40 || r.h <= 40) return;
    front = r;
    strlcpy(front_title, title && *title ? title : "no title", sizeof front_title);
}

const char *pic_front(void) { return whole.px && front.w ? front_title : 0; }

/* the picture that was taken, or only its front window, into a */
int pic_use(struct att *a, int only_front)
{
    struct image im;
    struct ui_rect r = { 0, 0, whole.w, whole.h };
    if (!whole.px) return -EINVAL;
    if (only_front && front.w) r = front;
    memset(&im, 0, sizeof im);
    im.w = im.stride = r.w;
    im.h = r.h;
    if (!(im.px = kmalloc((size_t)r.w * (size_t)r.h * 4))) return -ENOMEM;
    for (int y = 0; y < r.h; y++)
        memcpy(im.px + (size_t)y * (size_t)r.w, whole.px + (size_t)(r.y + y) * (size_t)whole.w + r.x, (size_t)r.w * 4);
    int e = pic_attach(a, &im, 1920);
    a->screen = only_front && front.w ? 2 : 1;
    strlcpy(a->name, a->screen == 2 ? "The front window" : "This screen", sizeof a->name);
    return e;
}

int pic_screen(struct att *a)
{
    struct fbio_size s;
    int fd = dv_open("/dev/fb", 0 | DV_O_CLOEXEC, 0), r = 0;
    if (fd < 0) return fd;
    memset(&s, 0, sizeof s);
    r = (int)dv_syscall(16, fd, FBIO_GETSIZE, (long)&s, 0, 0, 0);
    if (r < 0 || s.w <= 0 || s.h <= 0 || s.w > 8192 || s.h > 8192 || s.stride < s.w) { dv_close(fd); return r < 0 ? r : -EINVAL; }
    size_t len = (size_t)s.stride * (size_t)s.h * 4;
    uint32_t *px = dv_mmap(0, len, DV_PROT_READ, DV_MAP_SHARED, fd, 0);
    dv_close(fd);
    if ((long)px < 0 && (long)px > -4096) return (int)(long)px;
    pic_forget();
    whole.px = kmalloc((size_t)s.w * (size_t)s.h * 4);
    if (whole.px) {
        whole.w = whole.stride = s.w;
        whole.h = s.h;
        for (int y = 0; y < s.h; y++) memcpy(whole.px + (size_t)y * (size_t)s.w, px + (size_t)y * (size_t)s.stride, (size_t)s.w * 4);
    } else r = -ENOMEM;
    dv_munmap(px, len);
    if (r) return r;
    return pic_use(a, 0);
}

void pic_forget(void) { image_free(&whole); front.w = 0; }

static int b64v(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 71 : c >= '0' && c <= '9' ? c + 4 : c == '+' ? 62 : c == '/' ? 63 : -1; }
int pic_bytes(const struct att *a, struct sb *o)             /* data:image/png;base64,... back to its bytes, for the pipe */
{
    static const char png[] = "data:image/png;base64,", jpg[] = "data:image/jpeg;base64,";
    const char *p = a->data.p ? a->data.p : "", *e = p + a->data.n;
    int kind = !strncmp(p, png, sizeof png - 1) ? 2 : !strncmp(p, jpg, sizeof jpg - 1) ? 3 : 0;
    char b[768];
    int n = 0, k = 0;
    uint32_t v = 0;
    if (!kind) return 0;
    for (p += kind == 2 ? sizeof png - 1 : sizeof jpg - 1; p < e; p++) {
        int x = b64v((uint8_t)*p);
        if (x < 0) break;                                    /* "=" */
        v = v << 6 | (uint32_t)x;
        if (++k & 3) continue;
        b[n++] = (char)(v >> 16); b[n++] = (char)(v >> 8); b[n++] = (char)v;
        if (n == sizeof b) { sb_put(o, b, n); n = 0; }
    }
    if ((k & 3) == 2) b[n++] = (char)(v >> 4);
    if ((k & 3) == 3) { b[n++] = (char)(v >> 10); b[n++] = (char)(v >> 2); }
    if (n) sb_put(o, b, n);
    return o->bad ? 0 : kind;
}
