/* gpu_hang.c -- a job that hangs a ring must not take the desktop down.
 *
 * The desktop does not use these rings (its frames go through SDMA and the display engine), so a stuck
 * ring stops only the programs that wait for it.  A poller looks at each ring four times a second; one
 * with jobs and no progress for gpu.hang_ms (5000) is worked on by a task of its own, in Linux's order:
 *   1. the waves of the job's VMID are killed (SQ_CMD: gfx_v9_0_ring_soft_recovery): the job ends early,
 *      the ring goes on, and only that program's context is lost;
 *   2. the CP and the GFX block are reset (GRBM_SOFT_RESET: gfx_v9_0_soft_reset) and gpu_gfx_start
 *      brings both rings up again; every job that was on them is lost;
 *   3. the rings stay off: /dev/dri goes, waits end, and new programs draw with the CPU.
 * What Mesa sees: CTX QUERY_STATE(2) reports the reset and the context's next CS fails with -ECANCELED, on
 * which Mesa prints a line and ends a program that did not ask for robustness.  (Linux says -ENODATA after 1;
 * Mesa 26.3 then goes on with a context whose jobs we would refuse.)
 * The register values are the ones Linux's own amdgpu.ko writes (read from its machine code). */
static uint32_t hang_soft, hang_hard;           /* recoveries so far */
static int hang_dead;                           /* 3 happened: no GL on this GPU until the module starts afresh */
static int hang_busy, hang_soon, hang_polling;
static uint64_t hang_seen[GPU_NRINGS], hang_since[GPU_NRINGS];
static int hang_ring;

static void drm_lost(int ring, uint64_t from, uint64_t guilty, int how);    /* gpu_drm.c */
static void drm_nodes_off(void);
static int  fake_recover(int step);
static void gl_note(const char *what);                                      /* gpu_gl.c */
static void gl_check(void);
static int gl_hot(void);                                                    /* gpu_drm.c: a program waits for a job */

#define GC0_BASE        0x2000u                 /* the GC block's first register segment */
#define REG_SQ_CMD      (GC0_BASE + 0x37Bu)
#define SQ_KILL_VMID    0x93u                   /* CMD kill, MODE broadcast, CHECK_VMID; the VMID in bits 28-31 */

static void hang_kick(void) { hang_soon = 1; }

static void hang_safe_mode(int on)
{
    wr(RLC_SAFE_MODE, on ? 3u : 1u);            /* CMD, and MESSAGE 1 (enter) or 0 (exit) */
    uint64_t t0 = clock_us();
    while (on && (rr(RLC_SAFE_MODE) & 1u) && clock_us() - t0 < 100000) { }
}

/* 1: 0 when the ring went on */
static int hang_kill_waves(int ring, uint64_t seq)
{
    int vmid = gfx_jobs[ring][seq & 255].seq == seq ? gfx_jobs[ring][seq & 255].vmid : 0;
    if (!vmid) return -1;                       /* the kernel's own job: no waves of a program */
    if (gfx_fake) return fake_recover(1);
    gi("hang: killing the shaders of VMID %d", vmid);
    uint64_t t0 = clock_us();
    while (gfx_done_r(&gfx_r[ring]) < seq && clock_us() - t0 < 500000) {
        hang_safe_mode(1);
        wr(REG_SQ_CMD, ((uint32_t)vmid << 28) | SQ_KILL_VMID);
        hang_safe_mode(0);
        task_sleep_ms(1);
    }
    return gfx_done_r(&gfx_r[ring]) >= seq ? 0 : -1;
}

/* 2: 0 when a ring that was on is on again */
static int hang_reset(void)
{
    if (gfx_fake) return fake_recover(2);
    int gfx_was = gfx_r[GPU_RING_GFX].on;
    uint32_t bits = 0x10001u;                   /* SOFT_RESET_CP, SOFT_RESET_GFX */
    if (rr(GRBM_STATUS2) & (1u << 24)) bits |= GRBM_SOFT_RESET__SOFT_RESET_RLC_MASK;
    gi("hang: resetting the CP and the GFX block (GRBM_SOFT_RESET %08x; grbm %08x %08x)", bits, rr(GRBM_STATUS), rr(GRBM_STATUS2));
    wr(RLC_CNTL, REG_SET(rr(RLC_CNTL), RLC_CNTL, RLC_ENABLE_F32, 0));
    gfx_halt();                                 /* both rings off: every fence counts as done from here on */
    wr(GRBM_SOFT_RESET, rr(GRBM_SOFT_RESET) | bits);
    (void)rr(GRBM_SOFT_RESET);
    gfx_udelay(50);
    wr(GRBM_SOFT_RESET, rr(GRBM_SOFT_RESET) & ~bits);
    (void)rr(GRBM_SOFT_RESET);
    gfx_udelay(50);
    gfx_fast = 1;
    if (gpu_gfx_start()) return -1;
    return gfx_was && !gfx_r[GPU_RING_GFX].on ? -1 : 0;
}

static void hang_task(void *arg)
{
    (void)arg;
    int ring = hang_ring;
    struct gfx_ring *r = &gfx_r[ring];
    uint64_t done = gpu_gfx_done(ring), bad = done + 1, t0 = clock_ms();
    gfx_resetting = task_self() + 1;            /* new jobs wait (gpu_gfx_submit_uf: -EBUSY) */
    gi("hang: the %s ring stands at fence %llu of %llu for %llu ms (VMID %d)", r->name, (unsigned long long)done,
       (unsigned long long)r->seq, (unsigned long long)(clock_ms() - hang_since[ring]), gfx_jobs[ring][bad & 255].vmid);
    if (!gfx_fake) gfx_dump(r->name);
    if (hang_kill_waves(ring, bad) == 0) {
        hang_soft++;
        drm_lost(ring, bad, bad, 1);
        gi("hang: recovered in %llu ms: that program's job was ended, nothing else was lost", (unsigned long long)(clock_ms() - t0));
    } else {
        for (int k = 0; k < GPU_NRINGS; k++)    /* the other ring's jobs go too */
            if (gfx_r[k].on) drm_lost(k, gpu_gfx_done(k) + 1, k == ring ? bad : 0, 2);
        if (hang_reset() == 0) {
            hang_hard++;
            gi("hang: recovered in %llu ms: the GFX block was reset, the jobs on it were lost", (unsigned long long)(clock_ms() - t0));
        } else {
            hang_dead = 1;
            vm_leak = 1;
            if (gfx_fake) gfx_r[0].on = gfx_r[1].on = 0;
            else gfx_halt();
            drm_nodes_off();
            gl_note("the graphics engine hung and did not come back");
            gi("hang: the GFX block did not come back: rings off, /dev/dri gone; OpenGL programs draw with the CPU from now on "
               "(the desktop does not use these rings)");
        }
    }
    gfx_resetting = 0;
    hang_since[0] = hang_since[1] = clock_ms();
    hang_busy = 0;
}

static int hang_poll(void *arg)
{
    (void)arg;
    static uint64_t next;
    uint64_t now = clock_ms();
    gl_check();
    if (gfx_fake) fake_done(GPU_RING_GFX);      /* the pretend jobs' user fences */
    int hot = gl_hot();
    if (hang_busy || hang_dead || now < next) return hot;
    next = now + 250;
    static uint32_t limit;
    if (!limit) { int v = gpu_flag("hang_ms", 5000); limit = v < 500 ? 500 : (uint32_t)v; }
    for (int i = 0; i < GPU_NRINGS; i++) {
        uint64_t d = gfx_r[i].on ? gpu_gfx_done(i) : 0;
        if (!gfx_r[i].on || d >= gfx_r[i].seq || d != hang_seen[i]) { hang_seen[i] = d; hang_since[i] = now; continue; }
        if (now - hang_since[i] < limit && !(hang_soon && now - hang_since[i] >= 2000)) continue;
        hang_busy = 1;
        hang_ring = i;
        if (mod_task_spawn(gpu_self, "gpu-hang", hang_task, 0, 32768) < 0) hang_busy = 0;
        break;
    }
    hang_soon = 0;
    return hot;
}

void gpu_hang_start(void)
{
    if (hang_polling) return;
    hang_polling = 1;
    mod_poller_add(gpu_self, hang_poll, 0);
}
