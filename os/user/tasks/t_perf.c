/* t_perf.c -- the Performance page: a card for each thing the computer has, with its last five minutes, a point a
 * second.  The history begins when the Task Manager opens. */
#include "tasks.h"

#define HIST 300                             /* 5 minutes of 1 s */
enum { H_CPU, H_MEM = H_CPU + 1 + MAXC, H_SWAP, H_RX, H_TX, H_GPU, H_GMEM, H_FPS, H_HEAT, H_FAN, H_FAN2, H_N };
static uint32_t hist[H_N][HIST];
static int nh;                               /* samples; the newest is the last one */
static ui_widget *cv;
static int cw = 600, vis, mx = -1, my = -1;

#define C2 UI_HEX(0xD98A1E)                  /* the second line of a card; told apart from teal by everyone (checked) */
static ui_color c1(void) { return UI_HEX(0x14A3A0); }

void perf_push(void)
{
    if (now->first) return;
    if (nh == HIST) for (int k = 0; k < H_N; k++) memmove(hist[k], hist[k] + 1, sizeof hist[k][0] * (HIST - 1));
    else nh++;
    int i = nh - 1;
    hist[H_CPU][i] = (uint32_t)now->cpu_pm;
    for (int c = 0; c < MAXC; c++) hist[H_CPU + 1 + c][i] = c < now->ncpu ? (uint32_t)now->cpus[c] : 0;
    hist[H_MEM][i] = now->mem_total ? (uint32_t)((now->mem_total - now->mem_free) * 1000 / now->mem_total) : 0;
    hist[H_SWAP][i] = now->swap_total ? (uint32_t)((now->swap_total - now->swap_free) * 1000 / now->swap_total) : 0;
    hist[H_RX][i] = now->rx_bps;
    hist[H_TX][i] = now->tx_bps;
    hist[H_GPU][i] = now->gpu.busy_pm < 0 ? 0 : (uint32_t)now->gpu.busy_pm;
    hist[H_GMEM][i] = now->gpu.mem_total_kb ? (uint32_t)(now->gpu.mem_kb * 1000 / now->gpu.mem_total_kb) : 0;
    hist[H_FPS][i] = now->gpu.fps < 0 ? 0 : (uint32_t)now->gpu.fps;
    hist[H_HEAT][i] = now->temp_mc < 0 ? 0 : (uint32_t)now->temp_mc / 100;        /* 0.1 degrees */
    hist[H_FAN][i] = now->fan_rpm < 0 ? 0 : (uint32_t)now->fan_rpm;
    hist[H_FAN2][i] = now->nfan > 1 ? (uint32_t)now->fan[1].rpm : 0;
    if (vis) ui_canvas_invalidate(cv, 0, 0, -1, -1);
}

enum { U_PM, U_RATE, U_HEAT, U_RPM, U_FPS };
static void fmt(char *b, size_t cap, int unit, uint32_t v)
{
    if (unit == U_PM) fmt_pm(b, cap, (int)v);
    else if (unit == U_RATE) fmt_rate(b, cap, v);
    else if (unit == U_HEAT) ksnprintf(b, cap, "%u \xC2\xB0" "C", (v + 5) / 10);
    else if (unit == U_FPS) ksnprintf(b, cap, "%u a second", v);
    else ksnprintf(b, cap, "%u rpm", v);
}
static uint32_t nice_max(const int *h, int nl, int unit)  /* the scale: 1, 2 or 5 times a power of ten (KB/s for rates) */
{
    uint32_t m = 0;
    for (int l = 0; l < nl; l++) for (int i = 0; i < nh; i++) if (hist[h[l]][i] > m) m = hist[h[l]][i];
    uint64_t s = unit == U_RATE ? 10240 : 10;
    for (int k = 0; s < m; k++) s = k % 3 == 1 ? s * 5 / 2 : s * 2;
    return (uint32_t)KMIN(s, 0xFFFFFFFFull);
}

/* one plot: up to two lines on one scale, 0 at the bottom, now at the right */
static void plot(ui_gc *g, struct ui_rect r, const int *h, int nl, int unit, uint32_t max, const char *const *nm)
{
    ui_color grid = (ui_color_of(UI_C_TEXT) & 0xFFFFFF) | 0x18000000u;
    int W1 = r.w - 1, H1 = r.h - 4, step = HIST - 1, at = -1;
    char b[96];
    ui_fill_round(g, r.x, r.y, r.w, r.h, 4, ui_color_of(UI_C_WINDOW));
    for (int k = 1; k < 4 && r.h > 60; k++) ui_fill(g, r.x, r.y + r.h * k / 4, r.w, 1, grid);
    ui_push(g, r.x, r.y, r.w, r.h);
    for (int l = 0; l < nl; l++) {
        ui_color c = l ? C2 : c1();
        int px = 0, py = 0;
        for (int i = 0; i < nh; i++) {
            uint32_t v = KMIN(hist[h[l]][i], max);
            int x = W1 - (nh - 1 - i) * W1 / step, y = 2 + H1 - (int)((uint64_t)v * (uint64_t)H1 / max);
            if (i) {
                if (!l) for (int q = px; q < x; q++) {
                    int yy = py + (y - py) * (q - px) / (x - px);
                    ui_fill(g, q, yy, 1, r.h - yy, (c & 0xFFFFFF) | 0x30000000u);
                }
                ui_line(g, px, py, x, y, c);
                ui_line(g, px, py + 1, x, y + 1, c);
            }
            px = x; py = y;
        }
    }
    if (nh > 1 && mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h) {
        at = nh - 1 - ((W1 - (mx - r.x)) * step + W1 / 2) / W1;
        if (at < 0) at = -1;
    }
    if (at >= 0) {
        const struct font *sm = ui_font(UI_FONT_SMALL);
        int ago = (nh - 1 - at) * TICK_MS / 1000, x = W1 - (nh - 1 - at) * W1 / step, n = 0;
        char v[40];
        ui_fill(g, x, 0, 1, r.h, ui_color_of(UI_C_TEXT_DIM));
        for (int l = 0; l < nl; l++) {
            fmt(v, sizeof v, unit, hist[h[l]][at]);
            n += ksnprintf(b + n, sizeof b - (size_t)n, "%s%s%s%s", l ? ", " : "", nm ? nm[l] : "", nm ? " " : "", v);
            int y = 2 + H1 - (int)((uint64_t)KMIN(hist[h[l]][at], max) * (uint64_t)H1 / max);
            ui_fill_round(g, x - 4, y - 4, 9, 9, 4, l ? C2 : c1());
        }
        if (r.w > 150) {
            if (ago) ksnprintf(b + n, sizeof b - (size_t)n, ", %d:%02d ago", ago / 60, ago % 60);
            else strlcat(b, ", now", sizeof b);
        }
        int w = ui_text_width(sm, b, -1) + 16, tx = x + 10 + w > r.w ? x - 10 - w : x + 10, th = ui_font_height(sm) + 6;
        if (tx < 0) tx = 0;
        ui_fill_round(g, tx, 4, w, th, 6, ui_color_of(UI_C_RAISED));
        ui_text(g, sm, tx + 8, 7, b, -1, ui_color_of(UI_C_TEXT));
    }
    ui_pop(g);
}

struct card { const char *name; int h[2], nl, unit; uint32_t max; const char *nm[2]; char big[48], sub[128]; };

static void draw_card(ui_gc *g, struct ui_rect r, const struct card *c)
{
    const struct font *f = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD), *head = ui_font(UI_FONT_HEADING), *sm = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char b[48];
    ui_fill_round(g, r.x, r.y, r.w, r.h, 12, ui_color_of(UI_C_SURFACE));
    ui_text(g, bold, r.x + 16, r.y + 12, c->name, -1, text);
    ui_text_box(g, head, (struct ui_rect){ r.x + r.w / 2 - 16, r.y + 8, r.w / 2, 30 }, c->big, text, UI_ALIGN_RIGHT);
    ui_text_box(g, f, (struct ui_rect){ r.x + 16, r.y + 38, r.w - 32, 22 }, c->sub, dim, UI_TEXT_ELLIPSIS);
    uint32_t max = c->max ? c->max : nice_max(c->h, c->nl, c->unit);
    plot(g, (struct ui_rect){ r.x + 16, r.y + 66, r.w - 32, r.h - 94 }, c->h, c->nl, c->unit, max, c->nl > 1 ? c->nm : 0);
    int y = r.y + r.h - 24, x = r.x + 16;
    if (c->nl > 1)
        for (int l = 0; l < c->nl; l++) {
            ui_fill_round(g, x, y + 5, 10, 10, 3, l ? C2 : c1());
            x = ui_text(g, sm, x + 16, y + 1, c->nm[l], -1, dim) + 16;
        }
    else ui_text(g, sm, x, y + 1, "The last 5 minutes", -1, dim);
    fmt(b, sizeof b, c->unit, max);
    char t[64];
    ksnprintf(t, sizeof t, "top line: %s", b);
    ui_text_box(g, sm, (struct ui_rect){ r.x + 16, y + 1, r.w - 32, 20 }, t, dim, UI_ALIGN_RIGHT);
}

static int per_row(void) { return now->ncpu > 8 ? 8 : 4; }
static int cpu_card_h(void) { return 236 + (now->ncpu + per_row() - 1) / per_row() * (now->ncpu > 8 ? 60 : 74); }

/* the disks: no graph (the kernel does not count what goes to a disk); how full each one is */
static int disk_card_h(void) { return 70 + KMAX(now->ndisk, 1) * 46; }
static void draw_disks(ui_gc *g, struct ui_rect r)
{
    const struct font *f = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD), *sm = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char a[32], b[32], t[160];
    ui_fill_round(g, r.x, r.y, r.w, r.h, 12, ui_color_of(UI_C_SURFACE));
    ui_text(g, bold, r.x + 16, r.y + 12, now->ndisk == 1 ? "Disk" : "Disks", -1, text);
    ui_text_box(g, f, (struct ui_rect){ r.x + 16, r.y + 38, r.w - 32, 22 }, "How full each one is", dim, UI_TEXT_ELLIPSIS);
    if (!now->ndisk) ui_text(g, f, r.x + 16, r.y + 70, "DeviOS runs from memory: no disk is in use.", -1, dim);
    for (int i = 0; i < now->ndisk; i++) {
        const struct disk *d = &now->disk[i];
        int y = r.y + 66 + i * 46, bw = r.w - 32;
        fmt_kb(a, sizeof a, d->size_kb);
        ksnprintf(t, sizeof t, "%s, %s%s%s", d->name, a, d->removable ? ", removable" : "", d->readonly ? ", read only" : "");
        ui_text(g, f, r.x + 16, y, t, -1, text);
        if (d->total_kb) {
            fmt_kb(a, sizeof a, d->used_kb);
            fmt_kb(b, sizeof b, d->total_kb);
            ksnprintf(t, sizeof t, "%s of %s used%s%s", a, b, d->mount[0] ? " on " : "", d->mount);
        } else strlcpy(t, "Not in use", sizeof t);
        ui_text_box(g, sm, (struct ui_rect){ r.x + 16, y, bw, 20 }, t, dim, UI_ALIGN_RIGHT);
        ui_fill_round(g, r.x + 16, y + 24, bw, 10, 5, ui_color_of(UI_C_WINDOW));
        int fw = d->total_kb ? (int)((uint64_t)bw * d->used_kb / d->total_kb) : 0;
        if (fw > 0) ui_fill_round(g, r.x + 16, y + 24, KMAX(fw, 10), 10, 5, d->total_kb && d->used_kb * 10 > d->total_kb * 9 ? C2 : c1());
    }
}

static void draw(ui_gc *g, int y0, int y1)
{
    char a[32], b[32];
    int two = cw >= 700, gap = 12, w = two ? (cw - gap) / 2 : cw, y = 0, n = 0;
    ui_fill(g, 0, y0, cw, y1 - y0, ui_color_of(UI_C_WINDOW));

    /* the processors: all together, then each */
    struct card c = { "Processor", { H_CPU, 0 }, 1, U_PM, 1000, { 0, 0 }, "", "" };
    fmt_pm(c.big, sizeof c.big, now->cpu_pm);
    ksnprintf(c.sub, sizeof c.sub, "%d cores, %d processes", now->ncpu, now->n);
    ui_fill_round(g, 0, y, cw, cpu_card_h(), 12, ui_color_of(UI_C_SURFACE));
    draw_card(g, (struct ui_rect){ 0, y, cw, 224 }, &c);
    int pr = per_row(), mh = now->ncpu > 8 ? 30 : 44, mw = (cw - 32 - (pr - 1) * 10) / pr;
    for (int i = 0; i < now->ncpu; i++) {
        int x = 16 + i % pr * (mw + 10), yy = y + 226 + i / pr * (mh + 30), h = H_CPU + 1 + i;
        fmt_pm(b, sizeof b, now->cpus[i]);
        char t[24];
        ksnprintf(t, sizeof t, "Core %d", i + 1);
        ui_text(g, ui_font(UI_FONT_SMALL), x, yy, t, -1, ui_color_of(UI_C_TEXT_DIM));
        ui_text_box(g, ui_font(UI_FONT_SMALL), (struct ui_rect){ x, yy, mw, 18 }, b, ui_color_of(UI_C_TEXT), UI_ALIGN_RIGHT);
        plot(g, (struct ui_rect){ x, yy + 20, mw, mh }, &h, 1, U_PM, 1000, 0);
    }
    y += cpu_card_h() + gap;

    struct card k[8];
    memset(k, 0, sizeof k);
    fmt_kb(a, sizeof a, now->mem_total - now->mem_free);
    fmt_kb(b, sizeof b, now->mem_total);
    k[n] = (struct card){ "Memory", { H_MEM, 0 }, 1, U_PM, 1000, { 0, 0 }, "", "" };
    if (nh) fmt_pm(k[n].big, sizeof k[n].big, (int)hist[H_MEM][nh - 1]);
    ksnprintf(k[n++].sub, sizeof k[0].sub, "%s of %s in use", a, b);
    if (now->swap_total) {
        fmt_kb(a, sizeof a, now->swap_total - now->swap_free);
        fmt_kb(b, sizeof b, now->swap_total);
        k[n] = (struct card){ "Swap", { H_SWAP, 0 }, 1, U_PM, 1000, { 0, 0 }, "", "" };
        if (nh) fmt_pm(k[n].big, sizeof k[n].big, (int)hist[H_SWAP][nh - 1]);
        ksnprintf(k[n++].sub, sizeof k[0].sub, "%s of %s on the disk in use", a, b);
    }
    if (now->nnic) {
        k[n] = (struct card){ "Network", { H_RX, H_TX }, 2, U_RATE, 0, { "received", "sent" }, "", "" };
        fmt_rate(k[n].big, sizeof k[n].big, (uint64_t)now->rx_bps + now->tx_bps);
        size_t l = 0;
        for (int i = 0; i < now->nnic && l + 24 < sizeof k[0].sub; i++)
            l += (size_t)ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "%s%s", i ? ", " : "", now->nic[i].name);
        n++;
    }
    const struct gpu *gp = &now->gpu;
    if (gp->kind != G_NONE) {
        k[n] = (struct card){ "", { H_GPU, H_GMEM }, gp->mem_total_kb ? 2 : 1, U_PM, 1000, { "busy", "memory" }, "", "" };
        k[n].name = gp->name;
        if (gp->kind == G_INTEL) {
            k[n].h[0] = H_FPS; k[n].nl = 1; k[n].unit = U_FPS; k[n].max = 0;
            if (gp->fps >= 0) ksnprintf(k[n].big, sizeof k[n].big, "%d", gp->fps);
            strlcpy(k[n].sub, "Pictures it puts on the screen in a second", sizeof k[0].sub);
        } else {
            if (gp->busy_pm >= 0) fmt_pm(k[n].big, sizeof k[n].big, gp->busy_pm);
            else strlcpy(k[n].big, DASH, sizeof k[n].big);
            size_t l = 0;
            if (gp->mem_total_kb) {
                fmt_kb(a, sizeof a, gp->mem_kb);
                fmt_kb(b, sizeof b, gp->mem_total_kb);
                l += (size_t)ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "%s of %s of its memory in use", a, b);
            }
            if (gp->temp_c >= 0) l += (size_t)ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "%s%d \xC2\xB0" "C", l ? ", " : "", gp->temp_c);
            if (gp->watts >= 0) l += (size_t)ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "%s%d W", l ? ", " : "", gp->watts);
            if (!l) strlcpy(k[n].sub, gp->kind == G_NVIDIA ? "Its driver does not tell yet" : "Not drawn with now", sizeof k[0].sub);
        }
        n++;
    }
    if (now->temp_mc >= 0) {
        k[n] = (struct card){ "Heat", { H_HEAT, 0 }, 1, U_HEAT, 1000, { 0, 0 }, "", "" };
        fmt(k[n].big, sizeof k[n].big, U_HEAT, (uint32_t)now->temp_mc / 100);
        strlcpy(k[n++].sub, "The processor's temperature", sizeof k[0].sub);
    }
    if (now->nfan) {                         /* every fan: "1004 / 808 rpm"; the first two drawn, by their names */
        uint32_t top = 5000;
        for (int i = 0; i < nh; i++) if (hist[H_FAN][i] > top || hist[H_FAN2][i] > top) top = 10000;
        k[n] = (struct card){ now->nfan > 1 ? "Fans" : "Fan", { H_FAN, H_FAN2 }, now->nfan > 1 ? 2 : 1, U_RPM, top,
                              { now->fan[0].name, now->nfan > 1 ? now->fan[1].name : 0 }, "", "" };
        size_t l = 0;
        for (int i = 0; i < now->nfan && l + 12 < sizeof k[0].big; i++)
            l += (size_t)ksnprintf(k[n].big + l, sizeof k[0].big - l, i ? " / %d" : "%d", now->fan[i].rpm);
        strlcat(k[n].big, " rpm", sizeof k[0].big);
        l = 0;
        for (int i = 0; i < now->nfan && l + 8 < sizeof k[0].sub; i++)
            l += (size_t)ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "%s%s", i ? ", " : "", now->fan[i].name);
        if (now->fan_mode[0]) ksnprintf(k[n].sub + l, sizeof k[0].sub - l, "; mode: %s", now->fan_mode);
        n++;
    }
    for (int i = 0; i < n; i++) {
        struct ui_rect r = { two ? i % 2 * (w + gap) : 0, y + (two ? i / 2 : i) * (216 + gap), w, 216 };
        if (r.y < y1 && r.y + r.h > y0) draw_card(g, r, &k[i]);
    }
    y += (two ? (n + 1) / 2 : n) * (216 + gap);
    if (y < y1 && y + disk_card_h() > y0) draw_disks(g, (struct ui_rect){ 0, y, cw, disk_card_h() });
    y += disk_card_h() + gap;
    char miss[160] = "";
    if (!now->swap_total) strlcat(miss, "swap", sizeof miss);
    if (gp->kind == G_NONE) strlcat(miss, miss[0] ? ", a graphics card DeviOS drives" : "a graphics card DeviOS drives", sizeof miss);
    if (now->temp_mc < 0) strlcat(miss, miss[0] ? ", a heat sensor" : "a heat sensor", sizeof miss);
    if (!now->nfan) strlcat(miss, miss[0] ? ", a fan sensor" : "a fan sensor", sizeof miss);
    if (miss[0]) {
        char t[200];
        ksnprintf(t, sizeof t, "Not here now: %s.", miss);
        ui_text_box(g, ui_font(UI_FONT_BODY), (struct ui_rect){ 4, y, cw - 8, 44 }, t, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        y += 48;
    }
    static int ext;
    if (ext != y) { ext = y; ui_canvas_set_extent(cv, 0, y); }
}

static int cv_event(const struct ui_event *ev)
{
    int vw, vh, sx, sy;
    switch (ev->type) {
    case UI_EV_PAINT: draw(ev->paint.gc, ev->paint.y, ev->paint.y + ev->paint.h); return 1;
    case UI_EV_MOUSE_MOVE: mx = ev->mouse.x; my = ev->mouse.y; ui_canvas_invalidate(cv, 0, 0, -1, -1); return 1;
    case UI_EV_MOUSE_LEAVE: mx = my = -1; ui_canvas_invalidate(cv, 0, 0, -1, -1); return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        ui_canvas_size(cv, &vw, &vh);
        ui_canvas_scroll(cv, &sx, &sy);
        if (ev->key.code == KEY_DOWN) ui_canvas_scroll_to(cv, 0, sy + 48);
        else if (ev->key.code == KEY_UP) ui_canvas_scroll_to(cv, 0, sy - 48);
        else if (ev->key.code == KEY_PAGEDOWN) ui_canvas_scroll_to(cv, 0, sy + vh);
        else if (ev->key.code == KEY_PAGEUP) ui_canvas_scroll_to(cv, 0, sy - vh);
        else return 0;
        return 1;
    }
    return 0;
}

void perf_show(int on) { vis = on; ui_widget_show(cv, on); }
void perf_focus(void) { ui_widget_focus(cv); }
void perf_layout(int x, int y, int w, int h) { cw = w - 20; ui_widget_move(cv, x, y, w, h); }
void perf_build(ui_window *w)
{
    cv = ui_canvas(w, 0, 0, 600, 300, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, cv_event, 0);
    ui_canvas_set_extent(cv, 0, 2000);
}
