/* gpu_fake.c -- gpu.fakedrm=1 (QEMU, modules.load=amdgpu): /dev/dri without a Radeon.
 *
 * Mesa's own radeonsi, libdrm_amdgpu and EGL then go through every call they make on the test laptop.  The
 * "VRAM" is 64 MiB of RAM, the registers are a zeroed array, the chip's answers are the test laptop's.  A job's
 * command buffers are walked through the program's GPU page tables: an address that is not mapped is
 * reported, memory writes (WRITE_DATA, DMA_DATA, COPY_DATA, RELEASE_MEM) are carried out, shaders are not.
 * A draw into a buffer that was handed out as a dma-buf paints a moving test pattern there with the size
 * and address the program put in the colour buffer registers, so what the compositor shows proves the
 * hand-over (size, stride, orientation, order), not any rendering.
 * gpu.fake_paint=N paints only the first N frames (the painting is slow at 1080p and would hide what the
 * compositor can do).  gpuinfo fakehang N: the next job hangs; step N of gpu_hang.c's recovery is the first that works. */
#define FAKE_VRAM   (64u << 20)
static struct pci_dev fake_pd;
static uint64_t fake_due[GPU_NRINGS][256];      /* when each job is done (clock_us) */
static volatile uint64_t *fake_uf[GPU_NRINGS][256];     /* each job's user fence: written when it is done */
static uint64_t fake_last[GPU_NRINGS];          /* the last fence passed */
/* fake_us (gpu.c): a job's length */
static int fake_max;                            /* gpu.fake_paint=: 0 every frame */
/* fake_hang (gpu.c): the recovery step that works, 0: no hang asked for */
static uint64_t fake_stuck[GPU_NRINGS];         /* the job that hangs */
static uint32_t fake_jobs, fake_bad, fake_draws, fake_paints, fake_ops[256], fake_nibs;
static uint32_t fake_cb[4];                     /* CB_COLOR0: base, base ext, attrib2 */

static uint64_t fake_done(int ring)
{
    uint64_t now = clock_us();
    while (fake_last[ring] < gfx_r[ring].seq) {
        uint64_t n = fake_last[ring] + 1;
        if (n == fake_stuck[ring] || fake_due[ring][n & 255] > now) break;
        fake_last[ring] = n;
        if (fake_uf[ring][n & 255]) *fake_uf[ring][n & 255] = n;
    }
    return fake_last[ring];
}

static int fake_times(uint64_t seq, uint64_t *from, uint64_t *to)
{
    if (gfx_r[0].seq - seq >= 200) return 0;
    *to = fake_due[0][seq & 255];
    *from = *to - fake_us;
    return 1;
}

static int fake_recover(int step)
{
    if (step < fake_hang) return -1;
    fake_hang = 0;
    for (int i = 0; i < GPU_NRINGS; i++) {
        if (step == 2) fake_last[i] = gfx_r[i].seq;
        fake_stuck[i] = 0;
    }
    return 0;
}

static struct vm_map *fake_map(struct vm_space *vs, uint64_t va)
{
    for (struct vm_map *m = vs->maps; m; m = m->next) if (va >= m->va && va < m->va + m->size) return m;
    return 0;
}

/* the CPU's pointer to a GPU address: through the page tables as the hardware would (0: not mapped) */
static volatile uint32_t *fake_ptr(struct vm_space *vs, uint64_t va)
{
    va &= VM_GPU_MASK;
    if (!vs) return 0;
    volatile uint64_t *p = vm_pte(vs, va, 0);
    if (!p || !(*p & PTE_V)) return 0;
    return (volatile uint32_t *)(uintptr_t)((*p & PTE_ADDR_MASK) + (va & 0xFFF));
}

static void fake_fault(const char *what, uint64_t va)
{
    if (fake_bad++ < 20) gi("fake: %s at %llx: not mapped", what, (unsigned long long)va);
}

static void fake_store(struct vm_space *vs, const char *what, uint64_t va, uint32_t v)
{
    volatile uint32_t *p = fake_ptr(vs, va & ~3ull);
    if (p) *p = v; else fake_fault(what, va);
}

static void fake_paint(struct vm_space *vs)
{
    uint64_t va = (((uint64_t)(fake_cb[1] & 0xFF) << 32) | fake_cb[0]) << 8;
    struct vm_map *m = va ? fake_map(vs, va & VM_GPU_MASK) : 0;
    if (!m || !m->bo || !m->bo->exported) return;
    uint32_t h = (fake_cb[2] & 0x3FFF) + 1, w = ((fake_cb[2] >> 14) & 0x3FFF) + 1, pitch = (w + 63) & ~63u;
    if ((uint64_t)pitch * h * 4 > m->bo->size) return;
    if (!fake_paints++) gi("fake: painting shared buffers: %ux%u, %u bytes a row", w, h, pitch * 4);
    if (fake_max && fake_paints > (uint32_t)fake_max) return;
    uint32_t t = fake_paints * 4;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *p = 0;
        for (uint32_t x = 0; x < w; x++) {
            uint64_t o = ((uint64_t)y * pitch + x) * 4;
            if (!p || !(o & 0xFFF)) p = (uint32_t *)(uintptr_t)gpu_bo_phys(m->bo, o);
            uint32_t c = ((x + t) / 32 + y / 32) & 1 ? 0xFF7040C0u : 0xFFC0A0F0u;
            if (x < 8 || y < 8 || x >= w - 8 || y >= h - 8) c = 0xFFFFFFFFu;     /* a white frame: the edges are where they belong */
            if (x < 64 && y < 64) c = 0xFFFF4040u;                              /* red: the top left in memory */
            if (x >= w - 64 && y >= h - 64) c = 0xFF40FF40u;                    /* green: the bottom right */
            p[(o & 0xFFF) / 4] = c;
        }
    }
}

static void fake_ib(struct vm_space *vs, uint64_t va, uint32_t dw, int depth)
{
    uint64_t end = va + (uint64_t)dw * 4;
    uint32_t b[16];
    fake_nibs++;
    while (va < end) {
        volatile uint32_t *p = fake_ptr(vs, va);
        if (!p) { fake_fault("command buffer", va); return; }
        uint32_t h = *p, op = (h >> 8) & 0xFF, n = ((h >> 16) & 0x3FFF) + 1;
        if (h >> 30 == 2) { va += 4; continue; }
        if (h >> 30 != 3) { if (fake_bad++ < 20) gi("fake: bad packet %08x at %llx", h, (unsigned long long)va); return; }
        if (op == OP_PM4_NOP && n == 0x4000) { va += 4; continue; }              /* the one-dword NOP */
        uint64_t body = va + 4;
        for (uint32_t i = 0; i < n && i < 16; i++) {
            volatile uint32_t *q = fake_ptr(vs, body + i * 4);
            b[i] = q ? *q : 0;
        }
        fake_ops[op]++;
        va = body + (uint64_t)n * 4;
        switch (op) {
        case OP_INDIRECT_BUFFER: {
            uint64_t to = b[0] | ((uint64_t)(b[1] & 0xFFFF) << 32);
            uint32_t len = b[2] & 0xFFFFF;
            if (b[2] & (1u << 20)) { va = to; end = to + (uint64_t)len * 4; }    /* CHAIN: goes on there */
            else if (depth < 3) fake_ib(vs, to, len, depth + 1);
            break; }
        case OP_WRITE_DATA: {
            uint32_t dst = (b[0] >> 8) & 0xF;
            uint64_t to = b[1] | ((uint64_t)b[2] << 32);
            if (dst != 1 && dst != 2 && dst != 5) break;
            for (uint32_t i = 3; i < n; i++) {
                volatile uint32_t *q = fake_ptr(vs, body + i * 4);
                fake_store(vs, "WRITE_DATA", to + (uint64_t)(i - 3) * 4, q ? *q : 0);
            }
            break; }
        case OP_DMA_DATA: {
            uint32_t src = (b[0] >> 29) & 3, dst = (b[0] >> 20) & 3, bytes = b[5] & 0x3FFFFFF;
            uint64_t from = b[1] | ((uint64_t)b[2] << 32), to = b[3] | ((uint64_t)b[4] << 32);
            if (dst != 0 && dst != 3) break;                                    /* a prefetch */
            for (uint32_t i = 0; i < bytes; i += 4) {
                uint32_t v = b[1];
                if (src != 2) { volatile uint32_t *q = fake_ptr(vs, from + i); if (!q) { fake_fault("DMA_DATA source", from + i); break; } v = *q; }
                volatile uint32_t *q = fake_ptr(vs, to + i);
                if (!q) { fake_fault("DMA_DATA target", to + i); break; }
                *q = v;
            }
            break; }
        case 0x40: {                                                            /* COPY_DATA */
            uint32_t dst = (b[0] >> 8) & 0xF, src = b[0] & 0xF;
            uint64_t from = b[1] | ((uint64_t)b[2] << 32), to = b[3] | ((uint64_t)b[4] << 32);
            if (dst != 1 && dst != 2 && dst != 5) break;
            uint32_t v[2] = { b[1], b[2] };
            if (src == 1 || src == 2) for (int i = 0; i < 2; i++) { volatile uint32_t *q = fake_ptr(vs, from + (unsigned)i * 4); v[i] = q ? *q : 0; }
            else if (src == 9) { uint64_t t = clock_us() * 25; v[0] = (uint32_t)t; v[1] = (uint32_t)(t >> 32); }
            else if (src != 5) v[0] = v[1] = 0;
            fake_store(vs, "COPY_DATA", to, v[0]);
            if (b[0] & (1u << 16)) fake_store(vs, "COPY_DATA", to + 4, v[1]);
            break; }
        case OP_RELEASE_MEM: {
            uint32_t sel = b[1] >> 29;
            uint64_t to = b[2] | ((uint64_t)b[3] << 32), v = b[4] | ((uint64_t)b[5] << 32);
            if (sel == 3) v = clock_us() * 25;
            if (sel) fake_store(vs, "RELEASE_MEM", to, (uint32_t)v);
            if (sel >= 2) fake_store(vs, "RELEASE_MEM", to + 4, (uint32_t)(v >> 32));
            break; }
        case OP_SET_CONTEXT_REG:
            for (uint32_t i = 1; i < n && i < 16; i++) {
                uint32_t r = (b[0] & 0xFFFF) + i - 1;
                if (r >= 0x318 && r <= 0x31A) fake_cb[r - 0x318] = b[i];
            }
            break;
        case 0x27: case 0x2D: case 0x35:                                        /* DRAW_INDEX_2, _AUTO, _OFFSET_2 */
            fake_draws++;
            fake_paint(vs);
            break;
        default: break;
        }
    }
}

static int fake_submit(int ring, int vmid, const struct gpu_ib *ib, int nib, uint64_t uf, uint64_t *seq)
{
    struct gfx_ring *r = &gfx_r[ring];
    struct vm_space *vs = vmid > 0 && vmid < 16 ? vm_owner[vmid] : 0;
    if (r->seq - fake_done(ring) >= 200) return -EBUSY;
    for (int i = 0; i < nib; i++) fake_ib(vs, ib[i].va, ib[i].dw, 0);
    uint64_t s = ++r->seq, now = clock_us(), prev = fake_due[ring][(s - 1) & 255];
    fake_due[ring][s & 255] = (prev > now ? prev : now) + fake_us;
    fake_uf[ring][s & 255] = uf ? (volatile uint64_t *)(uintptr_t)(uf >= g.fb_mc ? uf - g.fb_mc + g.fb_phys : uf) : 0;
    if (fake_hang && !fake_stuck[ring] && vmid) { fake_stuck[ring] = s; gi("fake: job %llu of VMID %d hangs", (unsigned long long)s, vmid); }
    gfx_note(ring, s, vmid);
    if (seq) *seq = s;
    fake_jobs++;
    return 0;
}

static void fake_report(void (*out)(const char *))
{
    char l[200];
    ksnprintf(l, sizeof l, "gpu.fakedrm=1: a pretend Radeon: %u jobs, %u command buffers, %u draws, %u frames painted, %u bad addresses or packets",
              fake_jobs, fake_nibs, fake_draws, fake_paints, fake_bad);
    out(l);
    int n = ksnprintf(l, sizeof l, "packets:");
    for (int i = 0; i < 256; i++)
        if (fake_ops[i] && n < 180) n += ksnprintf(l + n, sizeof l - (size_t)n, " %02x:%u", i, fake_ops[i]);
    out(l);
}

static int fake_start(void)
{
    uint64_t base = pm_alloc_contig(FAKE_VRAM >> 12);
    volatile uint32_t *regs = kzalloc(0x80000);
    if (!base || !regs) { gi("fake: no memory"); return -1; }
    fake_pd.bus = 3; fake_pd.vendor = 0x1002; fake_pd.device = 0x15DD; fake_pd.class_code = 3; fake_pd.subclass = 0x80;
    fake_pd.revision = 0xC4; fake_pd.subsys_vendor = 0x1028; fake_pd.subsys_id = 0x0812;
    memset(&g, 0, sizeof g);
    g.pd = &fake_pd;
    g.mmio = regs;
    g.mmio_size = 0x80000;
    g.chip = "raven";
    g.vram_mb = (uint32_t)((VM_HEAP_START + FAKE_VRAM) >> 20);
    g.fb_phys = base - VM_HEAP_START;           /* only the heap's part exists */
    g.fb_mc = 0xF400000000ull;
    gpu_gi.me_ver = gpu_gi.pfp_ver = gpu_gi.ce_ver = 162; gpu_gi.mec_ver = 431; gpu_gi.rlc_ver = 530;
    gpu_gi.me_feat = gpu_gi.pfp_feat = gpu_gi.ce_feat = gpu_gi.mec_feat = 47; gpu_gi.rlc_feat = 1;
    gpu_gi.gb_addr_config = 0x24000011; gpu_gi.rb_mask = 3; gpu_gi.cu_mask = 0xFF; gpu_gi.cu_count = 8;
    gpu_gi.se = gpu_gi.sh_per_se = 1; gpu_gi.cu_per_sh = 11;
    int us = gpu_flag("fake_us", 3000);
    fake_us = us < 0 ? 0 : (uint32_t)us;
    fake_max = gpu_flag("fake_paint", 0);
    gfx_fake = 1;
    gi("fake: a pretend Radeon in RAM (gpu.fakedrm=1): 64 MiB of VRAM, jobs of %u us", fake_us);
    return 0;
}
