/* gpu_gl.c -- which driver OpenGL and Vulkan programs get, the Radeon or the CPU (llvmpipe).
 *
 * /etc/devios/gl.conf (gpuinfo gl software|auto|radeon writes it and applies it at once):
 *     driver = software          no /dev/dri: every program draws with the CPU
 *     driver = auto              the Radeon; software after a start of its engine that did not end well.  Also what
 *                                no file means (until then it was software)
 *     driver = radeon            the Radeon, whatever happened before
 *     software = NAME ...        programs that stay on the CPU (names as ps shows them, or their beginning); none by
 *                                default.  gpuinfo used to write "firefox Telegram telegram" here by itself: that
 *                                exact line is nobody's choice and counts as none
 * One program: LIBGL_ALWAYS_SOFTWARE=1.  The compositor offers linux-dmabuf only while /dev/dri is there.
 * gpu-unified: gl.conf is the system's switch for every card (kernel/gpudri.h); gpudri.c reads it, "gpu" also
 * forces the Radeon, another card's word (nvidia, intel) means software here.  `gpu use ...` and Settings reach gl_apply.
 *
 * The GFX engine is not started at boot: the first program that opens /dev/dri starts it, so a boot never
 * depends on it.  /etc/devios/gl.state says "starting" while the machine may be about to die of the engine: from
 * before its start until it has run for GL_IDLE_MS or every program has closed it, without a job (Firefox's
 * probe draws nothing), and again from before the first job until that is done.  Found so at the next boot, the
 * machine did not survive it, and auto means software until "gpuinfo gl auto" is run again.
 * After a start that ended well the next ones skip the pauses that let the log reach the PC (6.5 s of them). */
#define GL_CONF     "/etc/devios/gl.conf"
#define GL_STATE    "/etc/devios/gl.state"
enum { GL_SOFTWARE, GL_AUTO, GL_RADEON };
static const char *const gl_names[3] = { "software", "auto", "radeon" };
static int gl_mode = GL_AUTO, gl_read, gl_marked;   /* gl_marked: gl.state says "starting" now */
static char gl_deny[200], gl_last[120];                 /* gl_last: gl.state as found */
static volatile int gl_starting;                        /* the engine's start: 1 under way */
static int gl_failed;                                   /* it did not start (this module instance) */
static int drm_on;                                      /* gpu_drm.c: /dev/dri is there */
#define GL_IDLE_MS  5000
static uint64_t gl_first, gl_up;                        /* the first program's job; since when the engine is up (clock_ms) */
static int gl_first_ring;
static int gl_proven, gl_want, gl_writing;              /* a job was done; one is on its way to the ring; gl.state is being written */
static int drm_files, gl_closed;                        /* open DRM files; the last one was closed */
/* gpu-unified: the Radeon as one card of the system's (kernel/gpudri.h); gpu_drm.c fills in its DRM file */
static char radeon_name[48];
static struct dri_card radeon_card = { .driver = "amdgpu", .word = "radeon", .name = radeon_name, .minor = -1, .slot = -1 };
static void gl_status(void (*out)(const char *));
static int gl_apply(int asked);

static void gl_line(const char *file, char *out, size_t cap)
{
    void *d = 0;
    size_t len = 0;
    out[0] = 0;
    if (vfs_read_all(file, &d, &len, 4096) || !d) return;
    size_t n = 0;
    while (n < len && n + 1 < cap && ((char *)d)[n] != '\n') { out[n] = ((char *)d)[n]; n++; }
    out[n] = 0;
    kmfree(d);
}

/* gpu-unified: gl.conf is the system's switch now (kernel/gpudri.h, gpudri.c reads it); here what it means for the Radeon */
static void gl_conf(void)
{
    static const int of[3] = { GL_SOFTWARE, GL_AUTO, GL_RADEON };       /* DRI_SOFTWARE, DRI_AUTO, DRI_FORCE */
    gl_read = 1;
    gl_line(GL_STATE, gl_last, sizeof gl_last);
    gl_mode = of[dri_mode(&radeon_card)];
    strlcpy(gl_deny, dri_cpu_list(), sizeof gl_deny);
}

static void gl_state(const char *s)
{
    int r = vfs_write_all(GL_STATE, s, strlen(s));
    if (!r) r = vfs_sync();                     /* it has to be on the disk before the engine is touched */
    if (r) gi("gl: %s could not be written (%d)", GL_STATE, r);
}

/* gpu.c's stages at boot: gl.state "ok" means the whole driver ran well here, so they skip the pauses for the log.
 * It says "slow" meanwhile: a start that dies there has the pauses back the next time (and still the Radeon). */
int gpu_gl_fast(void)
{
    if (!gl_read) gl_conf();
    if (strncmp(gl_last, "ok", 2)) return 0;
    gl_state("slow\n");
    gfx_fast = 1;
    return 1;
}
void gpu_gl_fast_done(void) { gl_state("ok\n"); }

/* gpu_hang.c: this boot goes on with the CPU; the next one tries the Radeon again */
static void gl_note(const char *what) { gi("gl: %s", what); gl_marked = 0; gl_failed = 1; gl_state("ok\n"); }

int gpu_gl_offer(void)
{
    if (radeon_card.slot < 0 && g.pd) {                 /* gpu-unified: /proc/gpu/N, for `gpu` and Settings */
        ksnprintf(radeon_name, sizeof radeon_name, "AMD Radeon Vega (%s)", g.chip ? g.chip : "Raven");
        radeon_card.pd = g.pd;
        radeon_card.status = gl_status;
        radeon_card.apply = gl_apply;
        dri_register(&radeon_card, gpu_self);
    }
    if (!gl_read) gl_conf();
    if (gl_failed || hang_dead || gl_mode == GL_SOFTWARE) return 0;
    return gl_mode == GL_RADEON || strncmp(gl_last, "starting", 8) != 0;
}

static void gl_start_task(void *arg)
{
    (void)arg;
    uint64_t t0 = clock_ms();
    int ok = gfx_fake;
    gl_state("starting\n");
    gl_marked = 1;
    gl_first = 0;
    gl_proven = gl_want = gl_closed = 0;
    if (gfx_fake) gfx_r[0].on = gfx_r[1].on = 1;
    else {
        gfx_fast = !strncmp(gl_last, "ok", 2);
        ok = gpu_gfx_start() == 0;
        if (!ok && gfx_fast) {
            gi("gl: the engine did not start without the pauses; once more with them");
            gfx_fast = 0;
            ok = gpu_gfx_start() == 0;
        }
        if (ok && !gfx_r[GPU_RING_GFX].on) { gfx_halt(); ok = 0; }      /* the compute queue alone draws nothing */
        if (ok) gfx_fast = 1;
        else { gl_state("ok\n"); gl_marked = 0; }                       /* it failed, but the machine lives */
    }
    if (ok && gpu_vm_init()) ok = 0;
    if (!ok) { gl_failed = 1; drm_nodes_off(); }
    gl_up = clock_ms();
    gi("gl: the graphics engine %s (%llu ms)", ok ? "is up for the first program" : "did not start; OpenGL programs draw with the CPU",
       (unsigned long long)(clock_ms() - t0));
    gl_starting = 0;
}

static int gl_started(void *arg) { (void)arg; return !gl_starting; }

/* a program opens /dev/dri: the engine runs, or -errno */
static int gpu_gl_open(void)
{
    if (gpu_gfx_on()) return gpu_vm_init() ? -ENODEV : 0;
    if (gl_failed || hang_dead) return -ENODEV;
    if (!gl_starting) {
        gl_starting = 1;
        if (mod_task_spawn(gpu_self, "gpu-gl", gl_start_task, 0, 65536) < 0) { gl_starting = 0; return -ENOMEM; }
    }
    task_wait_until(gl_started, 0, 30000);
    return gpu_gfx_on() && !gl_starting ? 0 : -ENODEV;
}

/* before a program's job goes to the ring: the first one must find "starting" on the disk */
static void gl_arm(void)
{
    while (gl_writing) task_sleep_ms(1);
    if (gl_proven) return;
    gl_want++;                                  /* (gl_check leaves the mark alone) */
    if (gl_marked) return;
    gl_marked = gl_writing = 1;
    gl_state("starting\n");
    gl_writing = 0;
}

/* it went (seq), or did not (0) */
static void gl_job(int ring, uint64_t seq)
{
    if (gl_want) { gl_want--; gl_up = clock_ms(); }
    if (seq && gl_marked && !gl_first) { gl_first = seq; gl_first_ring = ring; }
}

static void gl_check(void)
{
    if (!gl_marked || gl_starting || gl_writing || hang_busy) return;
    if (gl_first) {
        if (gpu_gfx_done(gl_first_ring) < gl_first) return;
        gl_proven = 1;
    } else if (gl_want || !gl_up || (!gl_closed && clock_ms() - gl_up < GL_IDLE_MS)) return;
    gl_marked = 0;
    gl_writing = 1;
    gl_state("ok\n");
    gl_writing = 0;
    gi(gl_proven ? "gl: a program's first job on the Radeon is done" : "gl: the engine runs, no job yet: this start counts as survived");
}

static void gl_status(void (*out)(const char *))
{
    char l[260];
    if (!gl_read) gl_conf();
    ksnprintf(l, sizeof l, "OpenGL: driver = %s%s; %s; hangs recovered: %u by ending the job, %u by a reset%s", gl_names[gl_mode],
              gl_mode == GL_AUTO && !strncmp(gl_last, "starting", 8) ? " (the machine did not survive the last start: software)" : "",
              drm_on ? gpu_gfx_on() ? "/dev/dri is there, the engine runs" : "/dev/dri is there, the engine starts with the first program"
                     : "no /dev/dri: programs draw with the CPU", hang_soft, hang_hard, hang_dead ? "; the engine is given up" : "");
    out(l);
    ksnprintf(l, sizeof l, "programs that stay on the CPU: %s", gl_deny[0] ? gl_deny : "none");
    out(l);
    if (gfx_fake) fake_report(out);
}

static void st_line(void (*out)(const char *), const char *what, struct gl_stat *s)
{
    char l[160];
    ksnprintf(l, sizeof l, "%s: %llu, %llu us on average, %llu us at most", what, (unsigned long long)s->n,
              (unsigned long long)(s->n ? s->us / s->n : 0), (unsigned long long)s->max);
    out(l);
    memset(s, 0, sizeof *s);
}

/* gpuinfo gl stats [on|off]: where the time went since the last call; on: the ring notes when each job starts and ends */
static int gl_stats(const char *w, void (*out)(const char *))
{
    static uint64_t since;
    char l[200];
    uint64_t now = clock_us();
    gfx_ts_tally();
    if (w && (!strcmp(w, "on") || !strcmp(w, "off"))) {
        gfx_ts_from = gfx_r[0].seq + 1;
        gfx_ts_seen = gfx_r[0].seq;
        gfx_ts_on = w[1] == 'n';
    }
    ksnprintf(l, sizeof l, "in %llu ms: %llu waits found their job done, %llu within %u us; hot %u us; job times %s", (unsigned long long)((now - since) / 1000),
              (unsigned long long)st_ready, (unsigned long long)st_spun, SPIN_US, hot_us, gfx_ts_on || gfx_fake ? "on" : "off (gpuinfo gl stats on)");
    out(l);
    st_line(out, "waits that slept", &st_wait);
    st_line(out, "  went on after the job's end by", &st_late);
    st_line(out, "  CPU 0's main loop looked at them every", &st_pass);
    st_line(out, "waits for a submission or for room", &st_sub);
    st_line(out, "jobs, from submission to their start", &st_queue);
    st_line(out, "jobs, from start to end", &st_run);
    st_ready = st_spun = 0;
    since = now;
    return 0;
}

/* gpuinfo gl [software|auto|radeon|stats [on|off]|hot N] */
static int gl_command(int argc, char **argv, void (*out)(const char *))
{
    int want = -1;
    if (argc < 1) { gl_status(out); return 0; }
    if (!strcmp(argv[0], "stats") && (gpu_ok || gfx_fake)) return gl_stats(argc > 1 ? argv[1] : 0, out);
    if (!strcmp(argv[0], "hot") && argc > 1) { long v = kstrtol(argv[1], 0, 10); hot_us = v < 0 ? 0 : v > 5000 ? 5000 : (uint32_t)v; return 0; }
    for (int i = 0; i < 3; i++) if (!strcmp(argv[0], gl_names[i])) want = i;
    if (want < 0) { out("usage: gpuinfo gl [software|auto|radeon]"); return 1; }
    if (!gpu_ok && !gfx_fake) { out("there is no Radeon here: programs draw with the CPU"); return 1; }
    if (!gl_read) gl_conf();
    char t[400];
    ksnprintf(t, sizeof t, "# which driver OpenGL programs get: software, auto or radeon (gpuinfo gl ...)\n"
              "driver = %s\n# programs that stay on the CPU, by name (none: all may use the Radeon)\nsoftware = %s\n", gl_names[want], gl_deny);
    int r = vfs_write_all(GL_CONF, t, strlen(t));
    if (r) { ksnprintf(t, sizeof t, "%s could not be written (%d)", GL_CONF, r); out(t); return 1; }
    if (want != GL_SOFTWARE && !hang_dead) {                    /* asked for again: what happened before is forgotten */
        gl_failed = 0;
        if (!gl_marked) { gl_state("ok\n"); }
    }
    gl_conf();
    gi("gl: driver = %s (gpuinfo gl)", gl_names[want]);
    if (gpu_gl_offer()) gpu_drm_start(); else drm_nodes_off();
    gl_status(out);
    return 0;
}

/* gpu-unified: gl.conf was changed by `gpu use ...` or Settings (/proc/gpu/N); asked: the owner set it now, so a start
 * that went wrong before is forgotten, as gpuinfo gl always did */
static int gl_apply(int asked)
{
    if (!gpu_ok && !gfx_fake) return -ENODEV;
    gl_conf();
    if (asked && gl_mode != GL_SOFTWARE && !hang_dead) {
        gl_failed = 0;
        if (!gl_marked) gl_state("ok\n");
    }
    gl_conf();
    gi("gl: driver = %s (%s)", gl_names[gl_mode], asked ? "gpu use" : "gl.conf");
    if (gpu_gl_offer()) return gpu_drm_start() ? -EIO : 0;
    drm_nodes_off();
    return 0;
}
