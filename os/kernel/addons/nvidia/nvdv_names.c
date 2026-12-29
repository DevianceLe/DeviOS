// SPDX-License-Identifier: MIT
/* nvdv_names.c -- files in /proc and /sys that NVIDIA's libraries (libcuda, NVML) read under Linux before they use the card,
 * and that DeviOS does not have by itself.  Which ones: a recording of one start under Linux, against the list of what was
 * missing here (docs/nvidia.md).  Only true values; they go with the add-on.  A program behind the fence sees none of them:
 * the fence (ux_fence.c) lets through what its own lists name, and these are in none. */
#include "nvdv_core.h"
#include "vfs.h"
#include "smp.h"

/* Linux's list of device numbers: only nodes that are there now, with the number that they really have */
static void devices(struct ptext *t)
{
    static const struct { const char *node, *name; } d[] = {
        { "/dev/null", "mem" }, { "/dev/tty", "/dev/tty" }, { "/dev/dri/card0", "drm" },
        { "/dev/nvidiactl", "nvidia" }, { "/dev/nvidiactl", "nvidiactl" }, { "/dev/nvidia-uvm", "nvidia-uvm" } };
    struct vfs_stat st;
    ptext_printf(t, "Character devices:\n");
    for (unsigned i = 0; i < sizeof d / sizeof *d; i++)
        if (!vfs_stat(d[i].node, &st) && (st.mode & S_IFMT) == S_IFCHR) ptext_printf(t, "%3u %s\n", st.rdev >> 8, d[i].name);
    ptext_printf(t, "\nBlock devices:\n");
}
static void live(struct ptext *t) { ptext_printf(t, "live\n"); }
static void version(struct ptext *t) { ptext_printf(t, "620.85.02\n"); }
/* memory comes and goes in such pieces under Linux (hexadecimal; 128 MiB up to 64 GiB, then 2 GiB).  Here it never does */
static void block(struct ptext *t) { ptext_printf(t, "%llx\n", mem_top() >= 64ull << 30 ? 0x80000000ull : 0x8000000ull); }
static void zero(struct ptext *t) { ptext_printf(t, "0\n"); }           /* one memory node, number 0 */
static void lowest(struct ptext *t) { ptext_printf(t, "%u\n", 65536u); }        /* uproc.h: USER_MIN */
static void cpumap(struct ptext *t)
{
    int n = smp_cpus();
    for (int w = (n - 1) / 32; w >= 0; w--) {
        uint32_t m = n - w * 32 >= 32 ? ~0u : (1u << (n - w * 32)) - 1;
        ptext_printf(t, w == (n - 1) / 32 ? "%x" : ",%08x", m);
    }
    ptext_printf(t, "\n");
}
static void cpulist(struct ptext *t) { int n = smp_cpus(); ptext_printf(t, n > 1 ? "0-%d\n" : "0\n", n - 1); }

static char numa[64];
#define N(p, f) { p, f, 0, 0, 0 }
static struct ptext_file files[] = {
    N("/proc/devices", devices), N("/proc/sys/vm/mmap_min_addr", lowest),
    N("/sys/module/nvidia/initstate", live), N("/sys/module/nvidia/version", version),
    N("/sys/devices/system/memory/block_size_bytes", block),
    N("/sys/devices/system/node/online", zero), N("/sys/devices/system/node/possible", zero),
    N("/sys/devices/system/node/node0/cpumap", cpumap), N("/sys/devices/system/node/node0/cpulist", cpulist),
    N(numa, zero),
};
static uint8_t added[sizeof files / sizeof *files];     /* somebody else may have the name: then that one stays */
void nv_names(int on)
{
    if (nx.d) ksnprintf(numa, sizeof numa, "/sys/bus/pci/devices/0000:%02x:%02x.%u/numa_node", nx.d->bus, nx.d->dev, nx.d->fn);
    for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
        if (on && !added[i] && files[i].path[0]) {
            int r = ptext_add(&files[i], nx.self);
            added[i] = !r;
            if (r && r != -EEXIST) NVLOG(KLOG_WARN, "%s: not made (%d)", files[i].path, r);
        } else if (!on && added[i]) {
            vfs_synth_remove(files[i].path);
            added[i] = 0;
        }
    }
}
