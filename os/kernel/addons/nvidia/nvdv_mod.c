// SPDX-License-Identifier: MIT
/* nvdv_mod.c -- the add-on nvidia.ko (nvdv.h): its settings, its numbered steps and /proc/driver/nvidia/devios.
 *
 * THE STEPS.  Each says in the log what it found, "[N name] ...", so the last number tells where a start ended.  By
 * itself the add-on does 1 to 4 and changes nothing in the computer.  More only when somebody asks for it:
 *     nvidia.steps=N         on the kernel's command line, or a line "steps N" in /etc/devios/nvidia.conf
 *     echo "steps N"         into /proc/driver/nvidia/devios, while it is loaded; reading that file tells where it is
 * also "fw FOLDER" (nvidia.fw=: gsp_ga10x.bin and ucodes_ga10x.bin of the same version) and "limit SECONDS" for a step.
 *
 * NO SECOND TRY.  From the first step that touches the card, /tmp/nvidia.stopped says so; it goes when the driver is
 * shut down in order.  While it is there nothing starts the card again, also not module.c after a crash: a card whose
 * firmware failed at the start may need a restart of the computer.
 *
 * THE CARDS.  Any NVIDIA display function is looked at (steps 1 to 4); only one in nvdv_cards.c goes on to step 5 (the GB206
 * desktop and laptop cards, the AD107), and only with no IOMMU left on by the firmware (look_may_start).
 *
 * It names no PCI ids to the loader: a computer never loads it by itself. */
#include "nvdv.h"
#include "ptext.h"
#include "vfs.h"
#ifndef NVDV_LOOK
#include "nvdv_core.h"
#endif

struct nx nx = { .steps = ST_LOOK, .limit_s = 90, .bar_regs = -1, .bar_fb = -1, .bar_imem = -1,
                 .fw = "/lib/firmware/nvidia/620.85.02" };
#define MARK "/tmp/nvidia.stopped"

static const char *const step_name[] = { "nothing", "found", "BARs", "types", "chip", "firmware", "layer", "core", "card", "irq", "start", "ready" };

int nx_step_fail(int step, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(nx.why, sizeof nx.why, fmt, ap);
    va_end(ap);
    nx.failed = step;
    NVLOG(step == ST_FOUND ? KLOG_NOTICE : KLOG_ERR, "[%d %s] stops here: %s", step, step_name[step], nx.why);
    return -ENODEV;
}

/* ------------------------------------------------------------ settings */
static void set_word(const char *k, const char *v)
{
    if (!strcmp(k, "steps")) nx.steps = (int)kstrtoul(v, 0, 0);
    else if (!strcmp(k, "limit")) nx.limit_s = (uint32_t)kstrtoul(v, 0, 0);
    else if (!strcmp(k, "fw") && *v == '/') strlcpy(nx.fw, v, sizeof nx.fw);
#ifndef NVDV_LOOK
    else if (!strcmp(k, "msg")) strlcpy(nv_msg, strcmp(v, "off") ? v : "", sizeof nv_msg);
    else if (!strcmp(k, "acpi")) nv_acpi_on = kstrtoul(v, 0, 0) != 0;
    else if (!strcmp(k, "dnotify")) nv_dnotify_on = kstrtoul(v, 0, 0) != 0;
    else if (!strcmp(k, "ctgp")) nv_ctgp_on = kstrtoul(v, 0, 0) != 0;
#endif
    if (nx.steps < 1) nx.steps = 1;
    if (nx.steps > ST_READY) nx.steps = ST_READY;
    if (nx.limit_s < 5) nx.limit_s = 5;
    if (nx.limit_s > 600) nx.limit_s = 600;
    size_t n = strlen(nx.fw);
    while (n > 1 && nx.fw[n - 1] == '/') nx.fw[--n] = 0;
}

static void settings(void)
{
    char *d = 0;
    size_t n = 0;
    if (!vfs_read_all("/etc/devios/nvidia.conf", (void **)&d, &n, 4096) && d) {
        for (char *l = d, *e; l && *l; l = e) {
            char *w[2];
            if ((e = strchr(l, '\n'))) *e++ = 0;
            if (*l != '#' && ptext_words(l, w, 2) == 2) set_word(w[0], w[1]);
        }
    }
    if (d) kmfree(d);
    static const char *const k[] = { "steps", "limit", "fw", "msg", "acpi", "dnotify", "ctgp" };
    char key[24];
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        ksnprintf(key, sizeof key, "nvidia.%s", k[i]);
        const char *v = kcmdline_get(key);
        if (v && *v) set_word(k[i], v);
    }
    const char *v = kcmdline_get("nvidia.id");                  /* guests: "1234:11e8", QEMU's edu */
    if (v && *v) {
        char *e = 0;
        nx.id_vendor = (uint16_t)kstrtoul(v, &e, 16);
        nx.id_device = e && *e == ':' ? (uint16_t)kstrtoul(e + 1, 0, 16) : 0;
    }
}

/* ------------------------------------------------------------ the steps */
static int do_step(int s)
{
    switch (s) {
    case ST_FOUND: return look_found();
    case ST_BARS:  return look_bars();
    case ST_TYPES: return look_types();
    case ST_CHIP:  return look_chip();
    }
#ifndef NVDV_LOOK
    return core_step(s);
#else
    return nx_step_fail(s, "this build only looks");
#endif
}

/* up to nx.steps; the look runs where it is called, the rest in a task of its own (steps_task) */
static int steps_run(int to)
{
    int r = 0;
    while (nx.at < to && !nx.failed) {
        int s = nx.at + 1;
        if (s == ST_CARD) {
            struct vfs_stat st;
            if (!vfs_stat(MARK, &st)) return nx_step_fail(s, "an earlier start did not end in order: restart the computer first (%s)", MARK);
            if (vfs_write_all(MARK, "the card was started\n", 21)) return nx_step_fail(s, "%s cannot be written", MARK);
            nx.touched = 1;
        }
        if (s == ST_FIRMWARE && (r = look_may_start())) break;    /* the first step beyond the look: only a card we know */
        uint64_t t = clock_us();
        r = do_step(s);
        if (r) break;
        t = clock_us() - t;
        if (s > ST_LOOK) NVLOG(KLOG_INFO, "[%d %s] done in %llu us", s, step_name[s], (unsigned long long)t);
        nx.at = s;
    }
    if (!nx.failed) NVLOG(KLOG_INFO, "stopped after step %d (%s), as asked%s", nx.at, step_name[nx.at],
                          nx.at == ST_LOOK ? ": nothing was changed" : "");
    return r;
}

static void steps_task(void *arg)
{
    (void)arg;
    steps_run(nx.steps);
    nx.running = 0;
}

static int steps_go(void)
{
    if (nx.running) return -EBUSY;
    if (nx.at < ST_LOOK && !nx.failed) steps_run(nx.steps < ST_LOOK ? nx.steps : ST_LOOK);
    if (nx.failed || nx.at >= nx.steps) return 0;
    nx.running = 1;
    int t = mod_task_spawn(nx.self, "nv-start", steps_task, 0, 256 * 1024);
    if (t < 0) nx.running = 0;
    return t < 0 ? t : 0;
}

#ifndef NVDV_LOOK
/* the driver shut down in order: the card may be started again */
static int stop_all(void)
{
    int r = core_stop();
    if (!r && nx.touched && !nx.spoiled) { vfs_unlink(MARK); nx.touched = 0; }
    return r;
}
#endif

/* ------------------------------------------------------------ /proc/driver/nvidia/devios */
static void dv_text(struct ptext *t)
{
    ptext_printf(t, "card %s\n", nx.d ? "found" : "none");
    ptext_printf(t, "step %d %s%s\n", nx.at, step_name[nx.at], nx.running ? ", going on" : "");
    if (nx.failed) ptext_printf(t, "failed %d %s: %s\n", nx.failed, step_name[nx.failed], nx.why);
    ptext_printf(t, "steps %d\nfw %s\nlimit %u\ndown %d\nspoiled %d\n", nx.steps, nx.fw, nx.limit_s, nx.down, nx.spoiled);
#ifndef NVDV_LOOK
    if (nvdv_ready()) nv_heat_text(t);
    core_text(t);
#endif
}

static int dv_cmd(struct ptext *t, char *line)
{
    char *w[2];
    int n = ptext_words(line, w, 2);
    if (n < 1) return -EINVAL;
#ifndef NVDV_LOOK
    if (!strcmp(w[0], "test")) return core_test(t, n > 1 ? w[1] : "");
    if (!strcmp(w[0], "stop")) return stop_all();
    if (!strcmp(w[0], "power")) return nv_power(n > 1 ? w[1] : "");
    if (!strcmp(w[0], "dnotify")) return nv_dnotify(n > 1 ? w[1] : "");
    if (!strcmp(w[0], "fail")) { nv_fail_set(n > 1 ? (long)kstrtoul(w[1], 0, 0) : 0, n > 1 && strchr(w[1], '+') != 0); return 0; }    /* fail N: the N-th allocation; N+: it and all after it */
#endif
    if (n < 2 || (strcmp(w[0], "steps") && strcmp(w[0], "fw") && strcmp(w[0], "limit") && strcmp(w[0], "msg"))) {
        ptext_printf(t, "steps N, fw FOLDER, limit SECONDS, msg RULE (before step 7), power WATTS or max (at step 11), dnotify 1-5 (a notebook, at step 11), stop, test [NAME]\n");
        return -EINVAL;
    }
    set_word(w[0], w[1]);
    if (!strcmp(w[0], "fw") && nx.failed == ST_FIRMWARE) nx.failed = 0;         /* another folder: that step again */
    return strcmp(w[0], "steps") ? 0 : steps_go();
}
static struct ptext_file dv_file = { "/proc/driver/nvidia/devios", dv_text, dv_cmd, 0, 0 };

/* ------------------------------------------------------------ the add-on */
static int nv_init(struct module *self)
{
    nx.self = self;
    settings();
#ifdef NVDV_LOOK
    static const char what[] = ", the look only";     /* not inside the macro's arguments: DeviOS's own cc takes no directive there */
#else
    static const char what[] = "";
#endif
    NVLOG(KLOG_INFO, "NVIDIA 620.85.02 for DeviOS%s, up to step %d (%s)", what, nx.steps, step_name[nx.steps]);
    ptext_add(&dv_file, self);
    steps_go();
    return 0;                               /* without a card too: it says so and can go again */
}

static void nv_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
#ifndef NVDV_LOOK
    stop_all();
    nv_acpi_end();
    nv_pages_end();
#endif
    NVLOG(KLOG_INFO, "unloaded");
}

MOD_INFO_BEGIN("nvidia", "620.85.02", "NVIDIA graphics cards (GB20x, AD10x), for computing")
    .init = nv_init, .exit = nv_exit,
MOD_INFO_END
