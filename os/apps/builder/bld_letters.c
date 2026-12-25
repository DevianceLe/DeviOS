/* bld_letters.c -- a picture of an app's window as letters, for a model that takes no pictures (builder.h), and what stands where in that
 * window, from the kit's lines. */
#include "builder.h"

static int number(const char **s)                            /* -1: none */
{
    const char *p = *s;
    int v = 0;
    while (*p == ' ' || *p == ',') p++;
    if (!k_isdigit((uint8_t)*p)) return -1;
    for (; k_isdigit((uint8_t)*p); p++) v = KMIN(v * 10 + (*p - '0'), 3600000);
    *s = p;
    return v;
}

#define BIN(c) (int)(((c) >> 21 & 7) << 6 | ((c) >> 13 & 7) << 3 | ((c) >> 5 & 7))      /* one of 512 colours */

/* a drawing for a model that takes no pictures: a letter for each colour, a dot for the background */
static void letters(struct sb *o, const struct image *im, struct ui_rect r)
{
    static uint32_t cnt[512], sum[512][3];
    int cols = KCLAMP(r.w / 6, 10, 60), rows = KCLAMP(cols * r.h / r.w / 2, 4, 36), top[8], nt = 0;
    static uint8_t near[512];
    memset(cnt, 0, sizeof cnt);
    memset(sum, 0, sizeof sum);
    for (int y = r.y; y < r.y + r.h; y++) for (int x = r.x; x < r.x + r.w; x++) {
        uint32_t c = im->px[(size_t)y * (size_t)im->stride + (size_t)x];
        int b = BIN(c);
        cnt[b]++;
        for (int k = 0; k < 3; k++) sum[b][k] += c >> (16 - 8 * k) & 255;
    }
    for (; nt < 8; nt++) {                                   /* the most frequent colours; what is rarer counts as the nearest of them */
        int best = -1;
        for (int b = 0; b < 512; b++) {
            int is = 0;
            for (int k = 0; k < nt; k++) is |= top[k] == b;
            if (!is && cnt[b] && (best < 0 || cnt[b] > cnt[best])) best = b;
        }
        if (best < 0 || (nt && cnt[best] * 400u < (uint32_t)(r.w * r.h))) break;
        top[nt] = best;
    }
    for (int b = 0; b < 512; b++) for (int k = 0, d0 = 1 << 20; k < nt; k++) {
        int dr = (b >> 6) - (top[k] >> 6), dg = (b >> 3 & 7) - (top[k] >> 3 & 7), db = (b & 7) - (top[k] & 7), d = dr * dr + dg * dg + db * db;
        if (d < d0) { d0 = d; near[b] = (uint8_t)k; }
    }
    sb_fmt(o, "The drawing in letters, each stands for %dx%d pixels:", r.w / cols, r.h / rows);
    for (int k = 0; k < nt; k++) sb_fmt(o, "%s %c is #%02x%02x%02x", k ? "," : "", k ? 'a' + k - 1 : '.', sum[top[k]][0] / cnt[top[k]], sum[top[k]][1] / cnt[top[k]], sum[top[k]][2] / cnt[top[k]]);
    sb_put(o, "\n", 1);
    for (int j = 0; j < rows; j++) {
        char l[64];
        int e = 1;
        for (int i = 0; i < cols; i++) {
            int c[8] = { 0 }, best = 0, y0 = r.y + j * r.h / rows, y1 = r.y + (j + 1) * r.h / rows, x0 = r.x + i * r.w / cols, x1 = r.x + (i + 1) * r.w / cols;
            for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) c[near[BIN(im->px[(size_t)y * (size_t)im->stride + (size_t)x])]]++;
            for (int k = 1; k < nt; k++) if (c[k] * 4 > (y1 - y0) * (x1 - x0) && c[k] > (best ? c[best] : 0)) best = k;
            l[i] = best ? (char)('a' + best - 1) : '.';
            if (best) e = i + 1;
        }
        l[e] = '\n';
        sb_put(o, l, e + 1);
    }
}

/* ------------------------------------------------------------ what stands in the window */
static int place(const char *l, struct ui_rect *r)           /* KIND "LABEL" X Y W H ...: the four numbers; a label may have quotes in it */
{
    const char *end = strchr(l, '\n');
    for (const char *z = strchr(l, '"'); z && (!end || z < end); z = strchr(z + 1, '"')) {
        const char *p = z + 1;
        int v[4], i = 0;
        for (; i < 4 && *p == ' '; i++) {
            int neg = p[1] == '-';
            const char *t = p + 1 + neg;
            if (!k_isdigit((uint8_t)*t) || (v[i] = KMIN(number(&t), 20000)) < 0) break;
            if (neg) v[i] = -v[i];
            p = t;
        }
        if (i == 4) { *r = (struct ui_rect){ v[0], v[1], v[2], v[3] }; return 1; }
    }
    return 0;
}

/* The lines behind a picture, up to the next step: the first window, the largest drawing in it, how many windows, how many other
 * things, and where the menu bar begins (above 0: the picture shows it, the window's own numbers begin below it). */
void seen_scan(const char *p, struct seen *s)
{
    struct ui_rect r;
    memset(s, 0, sizeof *s);
    for (; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (!strncmp(p, "shot ", 5) || !strncmp(p, "step ", 5) || !strncmp(p, "result ", 7)) break;
        int win = !strncmp(p, "window ", 7), menu = !strncmp(p, "menu ", 5), can = !strncmp(p, "widget canvas ", 14);
        if (!win && !menu && strncmp(p, "widget ", 7)) continue;
        if (!place(p, &r)) continue;
        if (win) { if (!s->nwin++) s->win = r; }
        else if (s->nwin > 1) continue;
        else if (menu) s->top = KMIN(s->top, r.y);
        else if (!can) s->other++;
        else if (r.w * r.h > s->can.w * s->can.h) s->can = r;
    }
}

/* the largest drawing in it, or the whole window when nothing else stands there */
void letters_add(struct sb *o, const struct image *im, const struct seen *s)
{
    int pw = im->w, ph = im->h, ww = s->win.w ? s->win.w : pw, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!im->px || s->nwin > 1) return;
    if (s->can.w > 0) { x0 = s->can.x; y0 = s->can.y - s->top; x1 = x0 + s->can.w; y1 = y0 + s->can.h; }
    else if (!s->other) { x1 = ww; y1 = 20000; }
    x0 = KCLAMP(x0 * pw / ww, 0, pw); x1 = KCLAMP(x1 * pw / ww, 0, pw);
    y0 = KCLAMP(y0 * pw / ww, 0, ph); y1 = KCLAMP(y1 * pw / ww, 0, ph);
    struct ui_rect r = { x0, y0, x1 - x0, y1 - y0 };
    if (r.w > 80 && r.h > 60) letters(o, im, r);
}
