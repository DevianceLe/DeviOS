/* sensors_gpu.c -- part of the module "sensors" (included by sensors.c): the graphics chips' temperatures and fans, as their own
 * drivers know them (kernel/gpuheat.h; docs/fans.md, "The graphics cards").  Nothing here touches a card: each driver exports a
 * function that copies figures it already has (nvidia.ko: nv_heat, NVIDIA's page of figures; amdgpu.ko: amdgpu_heat, the Raven's
 * THM register), looked up with mod_symbol at each reading, so this module neither needs nor loads them.
 *
 * What it adds:
 *   - lines in /proc/sensors and `sensors`: "GPU NVIDIA GeForce RTX 5060 Ti  45°C, memory 52°C", "GPU fan 1  1350 rpm" (or
 *     "GPU fans  stopped (0 rpm ...)"), and who runs them in the Fans: part;
 *   - for programs: "@gpu SRC TEMP MEM RPM[/RPM...] WHO" ("-" for what is not known; WHO: own = the card's own curve, ec = the
 *     test laptop's embedded controller, die = an APU's one sensor) and "@gpuname NAME";
 *   - the observed fan curve: every 2 s (the poller) the temperature and each fan's rpm go into one bin per degree; `sensors gpu`
 *     shows the readings and the bins, `sensors gpu curve` prints the fans' part of fancurves.json (the contract's format,
 *     "firmware_curve_source": "observed", pairs [degrees C, rpm]: NVIDIA's open driver describes neither the card's own curve nor
 *     a way to set its fans).
 * No control: the card's own curve stays in charge (see docs/fans.md for why). */

#include "gpuheat.h"

#define GC_LO 20                         /* the bins: whole degrees GC_LO .. GC_HI */
#define GC_HI 105
struct gc_bin { uint32_t n, sum, lo, hi; };
static struct gc_bin gc_bin[GPU_HEAT_FANS][GC_HI - GC_LO + 1];
static char gc_name[48], gc_src[12];
static int gc_nfan, gc_max_rpm[GPU_HEAT_FANS], gc_tmin = 1000, gc_tmax = -1000;
static uint64_t gc_samples, gc_since_ms;

static int gpu_get(struct gpu_heat *h, int max, int ask)
{
    static const char *const sym[] = GPU_HEAT_SYMS;
    int n = 0;
    for (unsigned i = 0; i < sizeof sym / sizeof sym[0] && n < max; i++) {
        gpu_heat_fn f = (gpu_heat_fn)(uintptr_t)mod_symbol(sym[i]);
        int k = f ? f(h + n, max - n, ask) : 0;
        if (k > 0) n += k < max - n ? k : max - n;
    }
    return n;
}

static int gpu_t(char *b, size_t cap, int n, int mc)   /* "45°C" */
{
    return cat(b, cap, n, "%d" DEG "C", (mc + (mc < 0 ? -500 : 500)) / 1000);
}

/* the lines a person reads, after the CPU's and the board's */
static int gpu_lines(char *b, size_t cap, int n, const struct gpu_heat *h, int ng)
{
    for (int g = 0; g < ng; g++, h++) {
        n = cat(b, cap, n, "GPU %s  ", h->name);
        n = gpu_t(b, cap, n, h->temp_mc);
        if (h->mem_mc != GPU_HEAT_NONE) { n = cat(b, cap, n, ", memory "); n = gpu_t(b, cap, n, h->mem_mc); }
        n = cat(b, cap, n, "%s%s\n", h->note[0] ? "; " : "", h->note);
        if (h->nfan && h->fans_stopped) n = cat(b, cap, n, "GPU fans  stopped (0 rpm: the card stops them while it is cool)\n");
        else for (int i = 0; i < h->nfan && i < GPU_HEAT_FANS; i++) {
            n = cat(b, cap, n, "GPU fan %d  ", i + 1);
            n = h->fan_rpm[i] >= 0 ? cat(b, cap, n, "%d rpm", h->fan_rpm[i]) : cat(b, cap, n, "no reading");
            n = h->fan_pct[i] >= 0 ? cat(b, cap, n, " (%d%%)\n", h->fan_pct[i]) : cat(b, cap, n, "\n");
        }
    }
    return n;
}

/* who runs the cards' fans: after the board's Fans: line */
static int gpu_fans_line(char *b, size_t cap, int n, const struct gpu_heat *h, int ng)
{
    for (int g = 0; g < ng; g++, h++)
        if (h->nfan) n = cat(b, cap, n, "GPU fans: %s; DeviOS only reads them\n", h->ctl[0] ? h->ctl : "the card's own");
        else if (h->ctl[0]) n = cat(b, cap, n, "GPU fans: none of its own (%s)\n", h->ctl);
    return n;
}

/* the lines for programs */
static int gpu_at_lines(char *b, size_t cap, int n, const struct gpu_heat *h, int ng)
{
    for (int g = 0; g < ng; g++, h++) {
        n = cat(b, cap, n, "@gpu %s %d.%d ", h->src, h->temp_mc / 1000, (h->temp_mc < 0 ? -h->temp_mc : h->temp_mc) % 1000 / 100);
        if (h->mem_mc != GPU_HEAT_NONE) n = cat(b, cap, n, "%d.%d ", h->mem_mc / 1000, (h->mem_mc < 0 ? -h->mem_mc : h->mem_mc) % 1000 / 100);
        else n = cat(b, cap, n, "- ");
        for (int i = 0; i < h->nfan && i < GPU_HEAT_FANS; i++) n = cat(b, cap, n, i ? "/%d" : "%d", h->fan_rpm[i]);
        n = cat(b, cap, n, "%s %s\n", h->nfan ? "" : "-", !strcmp(h->src, "amdgpu") ? "die" : h->nfan ? "own" : "ec");
        n = cat(b, cap, n, "@gpuname %s\n", h->name);
    }
    return n;
}

/* the poller: one sample into the bins (the first card that has fans) */
static void gpu_sample(void)
{
    struct gpu_heat h[2];
    int ng = gpu_get(h, 2, 0);
    for (int g = 0; g < ng; g++) {
        if (!h[g].nfan) continue;
        int t = (h[g].temp_mc + 500) / 1000;
        if (t < GC_LO || t > GC_HI) return;
        if (!gc_samples) { strlcpy(gc_name, h[g].name, sizeof gc_name); strlcpy(gc_src, h[g].src, sizeof gc_src); gc_since_ms = clock_ms(); }
        gc_samples++;
        if (t < gc_tmin) gc_tmin = t;
        if (t > gc_tmax) gc_tmax = t;
        if (h[g].nfan > gc_nfan) gc_nfan = h[g].nfan < GPU_HEAT_FANS ? h[g].nfan : GPU_HEAT_FANS;
        for (int i = 0; i < gc_nfan; i++) {
            int r = h[g].fan_rpm[i];
            if (r < 0) continue;
            struct gc_bin *c = &gc_bin[i][t - GC_LO];
            if (!c->n || (uint32_t)r < c->lo) c->lo = (uint32_t)r;
            if ((uint32_t)r > c->hi) c->hi = (uint32_t)r;
            c->n++;
            c->sum += (uint32_t)r;
            if (r > gc_max_rpm[i]) gc_max_rpm[i] = r;
        }
        return;
    }
}

/* the observed curve of fan i as [degrees, rpm] pairs: the first and last bins, both sides of a stop or a start, and wherever
 * the speed moved by 1/step of itself (at least 60 rpm) since the pair before; into b (0: only counted).  The pairs */
static int gpu_curve_walk(char *b, size_t cap, int *n, int i, int step)
{
    int k = 0, last = -1, pt = -1, pavg = -1, pout = 0, tlast = -1;
    for (int t = 0; t <= GC_HI - GC_LO; t++) if (gc_bin[i][t].n) tlast = t;
    for (int t = 0; t <= tlast; t++) {
        if (!gc_bin[i][t].n) continue;
        int avg = (int)((gc_bin[i][t].sum + gc_bin[i][t].n / 2) / gc_bin[i][t].n), d = avg > last ? avg - last : last - avg;
        int edge = pavg >= 0 && (avg == 0) != (pavg == 0);
        if (edge && !pout) { if (b) *n = cat(b, cap, *n, "%s[%d, %d]", k ? ", " : "", pt + GC_LO, pavg); k++; last = pavg; }
        pout = last < 0 || t == tlast || edge || (d >= 60 && d * step >= last);
        if (pout) { if (b) *n = cat(b, cap, *n, "%s[%d, %d]", k ? ", " : "", t + GC_LO, avg); k++; last = avg; }
        pt = t;
        pavg = avg;
    }
    return k;
}
#define GC_PTS 24                        /* at most this many pairs a fan in the file (the families' buffers are 4-6 KiB) */
static int gpu_curve_pts(char *b, size_t cap, int n, int i)
{
    int step = 20;                       /* 5%, else coarser until it fits */
    while (step > 2 && gpu_curve_walk(0, 0, 0, i, step) > GC_PTS) step /= 2;
    gpu_curve_walk(b, cap, &n, i, step);
    return n;
}

/* the GPU's fans as entries of fancurves.json's "fans" (the contract's format; the family's writer calls it after its own
 * fans, with c = the entries before): the card's own curve as observed, [degrees C, rpm].  "index" 101, 102 ...: never one of
 * a board chip's inputs, which the families read back from the file by index.  The new count in *c */
static int gpu_json_fans(char *b, size_t cap, int n, int *c)
{
    for (int i = 0; i < gc_nfan; i++) {
        int min_on = -1;
        for (int t = 0; t <= GC_HI - GC_LO && min_on < 0; t++) if (gc_bin[i][t].n && gc_bin[i][t].lo > 0) min_on = t + GC_LO;
        n = cat(b, cap, n, "%s\n    { \"name\": \"GPU Fan %d\", \"index\": %d, \"chip\": \"%s\", \"gpu\": \"%s\",\n      \"firmware_curve\": [",
                (*c)++ ? "," : "", i + 1, 101 + i, gc_src, gc_name);
        n = gpu_curve_pts(b, cap, n, i);
        n = cat(b, cap, n, "], \"firmware_curve_source\": \"observed\", \"firmware_curve_unit\": \"rpm\", \"samples\": %llu,\n      "
                "\"duty_rpm\": null, \"min_duty_spinning\": null, \"spins_from_c\": ", (unsigned long long)gc_samples);
        n = min_on >= 0 ? cat(b, cap, n, "%d", min_on) : cat(b, cap, n, "null");
        n = gc_max_rpm[i] > 0 ? cat(b, cap, n, ", \"max_rpm\": %d }", gc_max_rpm[i]) : cat(b, cap, n, ", \"max_rpm\": null }");
    }
    return n;
}

/* the graphics chips as entries of fancurves.json's "temps" */
static int gpu_json_temps(char *b, size_t cap, int n, int *c)
{
    struct gpu_heat h[2];
    int ng = gpu_get(h, 2, 1);
    for (int g = 0; g < ng; g++) {
        n = cat(b, cap, n, "%s{ \"name\": \"GPU\", \"source\": \"%s\", \"chip_name\": \"%s\" }", (*c)++ ? ", " : "", h[g].src, h[g].name);
        if (h[g].mem_mc != GPU_HEAT_NONE) n = cat(b, cap, n, ", { \"name\": \"GPU memory\", \"source\": \"%s\" }", h[g].src);
    }
    return n;
}

static int gpu_cmd(int argc, char **argv)
{
    char b[640];
    struct gpu_heat h[2];
    int ng = gpu_get(h, 2, 1), n = 0;
    if (argc == 3 && !strcmp(argv[2], "curve")) {                 /* the GPU's part of fancurves.json, as `sensors curve learn` writes it */
        static char j[2048];
        int c = 0, k = cat(j, sizeof j, 0, "{ \"fans\": [");
        k = gpu_json_fans(j, sizeof j, k, &c);
        k = cat(j, sizeof j, k, " ],\n  \"temps\": [");
        c = 0;
        k = gpu_json_temps(j, sizeof j, k, &c);
        cat(j, sizeof j, k, " ] }\n");
        p_printf("%s", j);
        return gc_samples ? 0 : 1;
    }
    if (argc != 2) { p_printf("usage: sensors gpu [curve]\n"); return 2; }
    if (!ng) { p_printf("sensors: no graphics chip reports its temperature here (no driver that does, or it is still starting)\n"); return 1; }
    n = gpu_lines(b, sizeof b, n, h, ng);
    n = gpu_fans_line(b, sizeof b, n, h, ng);
    p_printf("%s", b);
    if (!gc_samples) return 0;
    p_printf("seen since the card was ready (%llu samples, %d to %d" DEG "C):\n", (unsigned long long)gc_samples, gc_tmin, gc_tmax);
    for (int t = 0; t <= GC_HI - GC_LO; t++) {
        int any = 0;
        for (int i = 0; i < gc_nfan; i++) any |= gc_bin[i][t].n != 0;
        if (!any) continue;
        p_printf("  %3d" DEG "C ", t + GC_LO);
        for (int i = 0; i < gc_nfan; i++)
            if (gc_bin[i][t].n) p_printf(" fan %d %u rpm (%u-%u, %u samples)", i + 1, (gc_bin[i][t].sum + gc_bin[i][t].n / 2) / gc_bin[i][t].n,
                                         gc_bin[i][t].lo, gc_bin[i][t].hi, gc_bin[i][t].n);
        p_printf("\n");
    }
    return 0;
}
