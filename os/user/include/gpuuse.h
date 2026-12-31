/* gpuuse.h -- gpu-unified: the system's switch for drawing on the graphics card, as programs see it:  The add-ons' side
 * is kernel/gpudri.h; the whole picture docs/gpu-unified.md.
 *
 *   /etc/devios/gl.conf     driver = auto | software | gpu | radeon | nvidia | intel;  software = NAME ...
 *   /proc/gpu/0 .. 7        one per card whose add-on registered (kernel/gpudri.h says the lines); a write of "asked"
 *                           makes it apply gl.conf now
 *   /dev/dri/renderD128..   the render nodes, while a card offers them
 *
 * Header only (static functions), on libdvsys' kernel-API names (vfs_read_all, vfs_write_all, vfs_stat, ksnprintf). */
#ifndef GPUUSE_H
#define GPUUSE_H
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

#define GPU_CONF      "/etc/devios/gl.conf"
#define GPU_PROC      "/proc/gpu/"
#define GPU_MAX       8
/* lib-debian's Mesa (package lib-debian-gpu, docs/gpu-unified.md): without these a glibc program has no driver for any card */
#define GPU_DEB_EGL   "/usr/lib/x86_64-linux-gnu/libEGL_mesa.so.0"
#define GPU_DEB_GBM   "/usr/lib/x86_64-linux-gnu/gbm/dri_gbm.so"
/* its data is in lib-debian's own folder, not where Alpine's Mesa reads (/usr/share/glvnd, /usr/share/vulkan): the starters point at it */
#define GPU_DEB_EGLV  "/usr/lib/dv-debian/glvnd/egl_vendor.d"
#define GPU_DEB_VK    "/usr/lib/dv-debian/vulkan/icd.d"

struct gpu_card {
    int slot;
    char driver[24], word[16], name[64], pci[40], mode[12], nodes[64], cpu[200];
    char say[8][200];                           /* the card's own lines */
    int nsay;
};

/* gl.conf: driver (default "auto") and the software list ("" none).  The old default list counts as none, as everywhere */
static inline void gpu_conf(char *driver, size_t dcap, char *cpu, size_t ccap)
{
    void *d = 0;
    size_t len = 0;
    strlcpy(driver, "auto", dcap);
    if (cpu && ccap) cpu[0] = 0;
    if (vfs_read_all(GPU_CONF, &d, &len, 4096) || !d) return;
    char *p = d, *e = p + len;
    while (p < e) {
        char *l = p;
        while (p < e && *p != '\n') p++;
        if (p < e) *p++ = 0;
        else *e = 0;                                /* (vfs_read_all leaves a NUL behind the data) */
        while (*l == ' ' || *l == '\t') l++;
        char *v = strchr(l, '=');
        if (*l == '#' || !v) continue;
        char *k = v++;
        while (k > l && (k[-1] == ' ' || k[-1] == '\t')) k--;
        *k = 0;
        while (*v == ' ' || *v == '\t') v++;
        size_t n = strlen(v);
        while (n && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r')) v[--n] = 0;
        if (!strcmp(l, "driver")) strlcpy(driver, v, dcap);
        else if (!strcmp(l, "software") && cpu) strlcpy(cpu, strcmp(v, "firefox Telegram telegram") ? v : "", ccap);
    }
    kmfree(d);
}

/* gl.conf written whole: 0 or -errno */
static inline int gpu_conf_write(const char *driver, const char *cpu)
{
    char t[600];
    ksnprintf(t, sizeof t, "# which driver OpenGL and Vulkan programs get, on every card: auto, software, gpu, or a card's word\n"
              "# (radeon, nvidia, intel).  gpu use ... and Settings > Display write this file\n"
              "driver = %s\n# programs that stay on the CPU, by name (none: all may use the card)\nsoftware = %s\n", driver, cpu ? cpu : "");
    return vfs_write_all(GPU_CONF, t, strlen(t));
}

/* the cards that registered: how many (at most max) */
static inline int gpu_cards(struct gpu_card *c, int max)
{
    int n = 0;
    for (int s = 0; s < GPU_MAX && n < max; s++) {
        char path[32];
        void *d = 0;
        size_t len = 0;
        ksnprintf(path, sizeof path, GPU_PROC "%d", s);
        if (vfs_read_all(path, &d, &len, 8192) || !d) continue;
        struct gpu_card *k = &c[n++];
        memset(k, 0, sizeof *k);
        k->slot = s;
        for (char *p = d, *l; *p; ) {
            l = p;
            while (*p && *p != '\n') p++;
            if (*p) *p++ = 0;
            char *v = strchr(l, ' ');
            if (!v) continue;
            *v++ = 0;
            if (!strcmp(l, "driver")) strlcpy(k->driver, v, sizeof k->driver);
            else if (!strcmp(l, "word")) strlcpy(k->word, v, sizeof k->word);
            else if (!strcmp(l, "name")) strlcpy(k->name, v, sizeof k->name);
            else if (!strcmp(l, "pci")) strlcpy(k->pci, v, sizeof k->pci);
            else if (!strcmp(l, "mode")) strlcpy(k->mode, v, sizeof k->mode);
            else if (!strcmp(l, "nodes")) strlcpy(k->nodes, v, sizeof k->nodes);
            else if (!strcmp(l, "cpu")) strlcpy(k->cpu, v, sizeof k->cpu);
            else if (!strcmp(l, "say") && k->nsay < 8) strlcpy(k->say[k->nsay++], v, sizeof k->say[0]);
        }
        kmfree(d);
    }
    return n;
}

/* every card applies gl.conf now; asked: the owner set it, what went wrong before is forgotten.  How many were told */
static inline int gpu_tell(int asked)
{
    int n = 0;
    for (int s = 0; s < GPU_MAX; s++) {
        char path[32];
        ksnprintf(path, sizeof path, GPU_PROC "%d", s);
        int fd = dv_open(path, 1 /* O_WRONLY */, 0);
        if (fd < 0) continue;
        const char *w = asked ? "asked\n" : "apply\n";
        if (dv_write(fd, w, strlen(w)) > 0) n++;
        dv_close(fd);
    }
    return n;
}

/* the first render node that is there, or 0 */
static inline const char *gpu_render_node(char *buf, size_t cap)
{
    struct vfs_stat st;
    for (int m = 128; m < 128 + GPU_MAX; m++) {
        ksnprintf(buf, cap, "/dev/dri/renderD%d", m);
        if (!vfs_stat(buf, &st)) return buf;
    }
    return 0;
}

/* gl.conf keeps a program of that name on the CPU */
static inline int gpu_on_cpu_list(const char *cpu, const char *prog)
{
    for (const char *p = cpu; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        const char *t = p;
        while (*p && *p != ' ' && *p != ',') p++;
        if (p > t && !strncmp(prog, t, (size_t)(p - t))) return 1;
    }
    return 0;
}

/* lib-debian has Mesa: a glibc program finds a driver for the card */
static inline int gpu_debian_mesa(void)
{
    struct vfs_stat st;
    return !vfs_stat(GPU_DEB_EGL, &st) && !vfs_stat(GPU_DEB_GBM, &st) && !vfs_stat(GPU_DEB_EGLV "/50_mesa.json", &st);
}
/* env[ne..]: what Debian's EGL (glvnd) and Vulkan loader need to find lib-debian-gpu's Mesa; 0 behind them.  The new ne */
static inline int gpu_debian_env(char **env, int ne)
{
    env[ne++] = "__EGL_VENDOR_LIBRARY_DIRS=" GPU_DEB_EGLV;
    env[ne++] = "VK_DRIVER_FILES=" GPU_DEB_VK;
    env[ne] = 0;
    return ne;
}

/* may a fenced glibc program called prog (as ps shows it) draw with the card now?  0 = no (then --disable-gpu); why: a short
 * reason for the log */
static inline int gpu_for_debian(const char *prog, const char **why)
{
    char drv[24], cpu[200], node[32];
    const char *w = 0;
    gpu_conf(drv, sizeof drv, cpu, sizeof cpu);
    if (!strcmp(drv, "software")) w = "gl.conf says software";
    else if (gpu_on_cpu_list(cpu, prog)) w = "gl.conf keeps it on the CPU";
    else if (!gpu_render_node(node, sizeof node)) w = "no card offers /dev/dri";
    else if (!gpu_debian_mesa()) w = "lib-debian has no Mesa (package lib-debian-gpu)";
    if (why) *why = w ? w : "the card";
    return !w;
}

/* they walk in with DVFP_GPU and start the program without --disable-gpu.  Else, and with a linux.ko that does not know
 * DVFP_GPU (-EINVAL: it walks in again without), everything stays as before. */
#ifdef DV_FENCE_H
#include "debug.h"
/* before the fence (the log still reaches the system here): 1 = try the card.  prog: its name as ps shows it, who: for the log */
static inline int gpu_wants(const char *prog, const char *who)
{
    const char *why;
    int yes = gpu_for_debian(prog, &why);
    klog(KLOG_INFO, "%s: %s", who, yes ? "draws with the graphics card (render node, DVFP_GPU)" : why);
    return yes;
}
/* ENTER with p, with the card if gpu; av (ac arguments, 0 behind them) loses its "--disable-gpu" when the card is there.  ENTER's answer */
static inline long gpu_enter(struct dvf_policy *p, int gpu, char **av, int *ac)
{
    long e;
    if (gpu) {
        p->flags |= DVFP_GPU;
        if ((e = dv_fence(DVF_ENTER, p)) != -EINVAL) goto in;
        p->flags &= ~(uint32_t)DVFP_GPU;                /* an older linux.ko */
        gpu = 0;
    }
    e = dv_fence(DVF_ENTER, p);
in:
    if (e || !gpu) return e;
    for (int i = 0; i < *ac; i++) {
        if (strcmp(av[i], "--disable-gpu")) continue;
        for (int k = i; k < *ac; k++) av[k] = av[k + 1];
        (*ac)--;
        break;
    }
    return 0;
}
#endif
#endif
