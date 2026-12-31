// SPDX-License-Identifier: MIT
/* nvgxa_sim.c -- the stand-in for the host and the copy engine (see nvgxa_sim.h). */
#include "nvgxa_sim.h"
#include "nvgxa_ce.h"

static void err(struct gxs *s, const char *a, uint32_t v)
{
    if (!s->errors++) {
        char *p = s->first_error, *e = s->first_error + sizeof s->first_error - 1;
        while (*a && p < e) *p++ = *a++;
        const char *h = " (0x";
        while (*h && p < e) *p++ = *h++;
        for (int i = 28; i >= 0 && p < e; i -= 4) *p++ = "0123456789abcdef"[(v >> i) & 15u];
        if (p < e) *p++ = ')';
        *p = 0;
    }
}

int gxs_ok_add(struct gxs *s, uint64_t a, uint64_t bytes)
{
    if (s->nok >= (int)(sizeof s->ok / sizeof s->ok[0])) return -1;
    s->ok[s->nok].a = a;
    s->ok[s->nok].b = a + bytes;
    s->nok++;
    return 0;
}

static volatile uint32_t *va_cpu(struct gxs *s, uint64_t va, uint32_t bytes)
{
    for (int i = 0; i < s->nva; i++)
        if (va >= s->va[i].va && va + bytes <= s->va[i].va + s->va[i].bytes && !(va & 3))
            return s->va[i].cpu + (va - s->va[i].va) / 4u;
    return 0;
}

static int phys_ok(struct gxs *s, const struct gxn_span *x)
{
    for (int i = 0; i < s->nok; i++) if (x->a >= s->ok[i].a && x->b <= s->ok[i].b && x->a < x->b) return 1;
    return 0;
}

static int ovl(const struct gxn_span *x, const struct gxn_span *y) { return x->a < y->b && y->a < x->b; }

/* the order: a PIPELINED op may not touch what the ops since the last NON_PIPELINED one write, nor write what they read */
static void order(struct gxs *s, uint32_t type, const struct gxn_span *r, const struct gxn_span *w)
{
    if (type == GXN_L_NON_PIPELINED) s->npr = s->npw = 0;
    else {
        for (int i = 0; i < s->npw; i++)
            if ((r && ovl(r, &s->pw[i])) || ovl(w, &s->pw[i])) { err(s, "a PIPELINED op depends on an earlier op of the batch", (uint32_t)w->a); break; }
        for (int i = 0; i < s->npr; i++)
            if (ovl(w, &s->pr[i])) { err(s, "a PIPELINED op writes what an earlier op reads", (uint32_t)w->a); break; }
    }
    if (r && s->npr < (int)(sizeof s->pr / sizeof s->pr[0])) s->pr[s->npr++] = *r;
    if (s->npw < (int)(sizeof s->pw / sizeof s->pw[0])) s->pw[s->npw++] = *w;
}

#define R(m) s->reg[(m) / 4u]

static void launch(struct gxs *s, uint32_t v)
{
    uint32_t type = v & GXN_L_TYPE_MASK;
    s->launches++;
    if (v & GXN_L_INTR_MASK) err(s, "LAUNCH_DMA with an interrupt", v);
    if (type == GXN_L_NONE) {
        if ((v & GXN_L_SEM_MASK) != GXN_L_SEM_RELEASE) { err(s, "a LAUNCH_DMA that moves nothing and releases nothing", v); return; }
        if (!(v & GXN_L_FLUSH)) err(s, "a semaphore release without a flush", v);
        uint64_t a = ((uint64_t)(R(GXN_SET_SEMAPHORE_A) & 0x1ffffffu) << 32) | R(GXN_SET_SEMAPHORE_B);
        volatile uint32_t *p = va_cpu(s, a, 4);
        if (!p) { err(s, "the semaphore is at no address of the channel", (uint32_t)a); return; }
        *p = R(GXN_SET_SEMAPHORE_PAYLOAD);
        s->releases++;
        return;
    }
    if (type == 3) { err(s, "LAUNCH_DMA of an unknown transfer type", v); return; }
    if (v & GXN_L_SEM_MASK) err(s, "a semaphore with a transfer (the engine releases it on its own)", v);
    if (!(v & GXN_L_SRC_PITCH) || !(v & GXN_L_DST_PITCH)) { err(s, "a block-linear layout", v); return; }
    if (!(v & GXN_L_DST_PHYS) || R(GXN_SET_DST_PHYS_MODE) != GXN_PHYS_COHERENT_SYSMEM) { err(s, "a target that is not physical, coherent memory", v); return; }
    uint64_t dst = ((uint64_t)R(GXN_OFFSET_OUT_UPPER) << 32) | R(GXN_OFFSET_OUT_LOWER);
    uint32_t dp = R(GXN_PITCH_OUT), len = R(GXN_LINE_LENGTH_IN), h = (v & GXN_L_MULTI_LINE) ? R(GXN_LINE_COUNT) : 1u;
    if (!len || !h) { err(s, "an empty transfer", v); return; }
    if (v & GXN_L_REMAP) {
        if (R(GXN_SET_REMAP_COMPONENTS) != GXN_REMAP_FILL32) { err(s, "remap set for anything but a fill of dwords", R(GXN_SET_REMAP_COMPONENTS)); return; }
        if ((dst & 3) || (h > 1 && dp < len * 4u)) { err(s, "a fill with a bad address or pitch", (uint32_t)dst); return; }
        if (h > 1 && R(GXN_PITCH_IN) < len * 4u) { err(s, "a multi-line fill whose PITCH_IN is shorter than its line (Xid 71 on a GB206)", R(GXN_PITCH_IN)); return; }
        struct gxn_span w = { dst, dst + (uint64_t)(h - 1) * dp + (uint64_t)len * 4u };
        if (!phys_ok(s, &w)) { err(s, "a fill outside the memory it was given", (uint32_t)dst); return; }
        order(s, type, 0, &w);
        if (s->fill_multiline_broken) h = 1;
        uint32_t c = R(GXN_SET_REMAP_CONST_B);
        for (uint32_t y = 0; y < h; y++) {
            volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)(dst + (uint64_t)y * dp);
            for (uint32_t x = 0; x < len; x++) d[x] = c;
        }
        s->fills++;
        s->pixels += (uint64_t)len * h;
        return;
    }
    if (!(v & GXN_L_SRC_PHYS) || R(GXN_SET_SRC_PHYS_MODE) != GXN_PHYS_COHERENT_SYSMEM) { err(s, "a source that is not physical, coherent memory", v); return; }
    if (!(v & GXN_L_MULTI_LINE)) err(s, "a copy of one line (the engine always sends rectangles)", v);
    uint64_t src = ((uint64_t)R(GXN_OFFSET_IN_UPPER) << 32) | R(GXN_OFFSET_IN_LOWER);
    uint32_t sp = R(GXN_PITCH_IN);
    if (h > 1 && (sp < len || dp < len)) { err(s, "a copy whose pitch is less than its line", sp); return; }
    struct gxn_span r = { src, src + (uint64_t)(h - 1) * sp + len }, w = { dst, dst + (uint64_t)(h - 1) * dp + len };
    if (!phys_ok(s, &r) || !phys_ok(s, &w)) { err(s, "a copy outside the memory it was given", (uint32_t)dst); return; }
    if (ovl(&r, &w)) { err(s, "a copy onto itself", (uint32_t)dst); return; }
    order(s, type, &r, &w);
    if (s->copy_ignores_pitch) sp = dp = len;
    for (uint32_t y = 0; y < h; y++) {
        const volatile uint8_t *a = (const volatile uint8_t *)(uintptr_t)(src + (uint64_t)y * sp);
        volatile uint8_t *b = (volatile uint8_t *)(uintptr_t)(dst + (uint64_t)y * dp);
        for (uint32_t x = 0; x < len; x++) b[x] = a[x];
    }
    s->copies++;
    s->pixels += (uint64_t)(len / 4u) * h;
}

static int known(uint32_t m)
{
    switch (m) {
    case GXN_SET_SEMAPHORE_A: case GXN_SET_SEMAPHORE_B: case GXN_SET_SEMAPHORE_PAYLOAD:
    case GXN_SET_SRC_PHYS_MODE: case GXN_SET_DST_PHYS_MODE: case GXN_LAUNCH_DMA:
    case GXN_OFFSET_IN_UPPER: case GXN_OFFSET_IN_LOWER: case GXN_OFFSET_OUT_UPPER: case GXN_OFFSET_OUT_LOWER:
    case GXN_PITCH_IN: case GXN_PITCH_OUT: case GXN_LINE_LENGTH_IN: case GXN_LINE_COUNT:
    case GXN_SET_REMAP_CONST_B: case GXN_SET_REMAP_COMPONENTS:
        return 1;
    }
    return 0;
}

static void entry(struct gxs *s, uint32_t e0, uint32_t e1)
{
    s->entries++;
    uint32_t n = GXN_GP1_LENGTH(e1);
    if (!n) {                           /* a control entry */
        if ((e1 & 0xffu) == GXN_GP1_OP_EXT_BASE) s->ext = (e0 >> 8) & 0x1ffffu;
        else if ((e1 & 0xffu) != 0) err(s, "a GPFIFO control entry of an unknown kind", e1);
        return;
    }
    uint64_t va = (s->ext << 40) | ((uint64_t)(e1 & 0xffu) << 32) | (e0 & ~3u);
    volatile uint32_t *p = va_cpu(s, va, n * 4u);
    if (!p) { err(s, "a GPFIFO entry points outside the push buffer", (uint32_t)va); return; }
    s->npr = s->npw = 0;
    for (uint32_t i = 0; i < n; ) {
        uint32_t h = p[i++];
        if (GXN_HDR_OP(h) != 1) { err(s, "a push buffer word that is no INC_METHOD header", h); return; }
        uint32_t c = GXN_HDR_COUNT(h), sub = GXN_HDR_SUB(h), m = GXN_HDR_MTH(h);
        if (!c || i + c > n) { err(s, "a method header with a bad count", h); return; }
        if (sub != GXN_SUBCH) { err(s, "a method on a subchannel other than the copy engine's", h); return; }
        for (uint32_t k = 0; k < c; k++, m += 4) {
            uint32_t v = p[i++];
            if (m == GXN_SET_OBJECT) {
                if (v != s->set_obj) err(s, "SET_OBJECT with another object", v);
                s->obj = v;
                continue;
            }
            if (!s->obj) { err(s, "a method before SET_OBJECT", m); return; }
            if (!known(m)) { err(s, "a method the engine is not meant to send", m); return; }
            s->reg[m / 4u] = v;
            if (m == GXN_LAUNCH_DMA) launch(s, v);
        }
    }
}

void gxs_tick(struct gxs *s)
{
    if (!s->doorbell || *s->doorbell != s->token) return;     /* not rung */
    if (s->hang_after && s->kicks + 1 >= s->hang_after) return;
    *s->doorbell = 0;
    s->kicks++;
    uint32_t put = s->userd[GXN_USERD_GPPUT];
    if (put >= s->gp_entries) { err(s, "GP_PUT past the GPFIFO", put); return; }
    while (s->get != put) {
        entry(s, s->gpfifo[2u * s->get], s->gpfifo[2u * s->get + 1u]);
        s->get = (s->get + 1u) % s->gp_entries;
    }
    s->userd[GXN_USERD_GPGET] = s->get;
}
