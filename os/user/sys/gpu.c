/* gpu.c -- gpu-unified: `gpu`, the system's one switch and one status for drawing on the graphics card, every
 * card alike ("get the whole system using the gpu for drawing.  This needs to be a unified thing").
 *
 * Each card's add-on registers /proc/gpu/N (kernel/gpudri.h); the switch is /etc/devios/gl.conf (user/include/gpuuse.h).
 * An amdgpu.ko from before has no /proc/gpu: then its own `gpuinfo gl` is asked, so the command works on both. */
#include "sys.h"
#include "ptext.h"
#include "debug.h"
#include "gpuuse.h"

static const char *const words[] = { "auto", "software", "gpu", "radeon", "nvidia", "intel", 0 };

static int old_gpuinfo(const char *word)
{
    char line[40], *a = 0;
    if (word) ksnprintf(line, sizeof line, "gpuinfo%cgl%c%s", MODCMD_SEP, MODCMD_SEP, word);     /* argv[0] first, as addon.c sends it */
    else ksnprintf(line, sizeof line, "gpuinfo%cgl", MODCMD_SEP);
    int rc = sys_command(MODCMD_DIR "gpuinfo", line, &a);
    if (!a) return -ENOENT;
    kmfree(a);
    return rc;
}

static const char *meaning(const char *drv)
{
    if (!strcmp(drv, "software")) return "every program draws with the CPU (llvmpipe)";
    if (!strcmp(drv, "gpu")) return "programs draw with the card, also after a start of it that went wrong";
    if (!strcmp(drv, "auto")) return "programs draw with the card, unless its last start went wrong";
    return "programs draw with that card, also after a start that went wrong; the others are not used";
}

static int status(void)
{
    static struct gpu_card c[GPU_MAX];
    char drv[24], cpu[200], node[32];
    int n = gpu_cards(c, GPU_MAX);
    gpu_conf(drv, sizeof drv, cpu, sizeof cpu);
    p_printf("The switch (%s): driver = %s: %s.\n", GPU_CONF, drv, meaning(drv));
    p_printf("Programs that stay on the CPU: %s.\n", cpu[0] ? cpu : "none");
    for (int i = 0; i < n; i++) {
        p_printf("\nCard %d: %s (Linux's %s interface for Mesa), PCI %s\n", c[i].slot, c[i].name, c[i].driver, c[i].pci[0] ? c[i].pci : "?");
        if (strcmp(c[i].nodes, "none")) p_printf("  Programs get it: %s (switch for it: %s)\n", c[i].nodes, c[i].mode);
        else p_printf("  Programs do not get it now (switch for it: %s)\n", c[i].mode);
        for (int k = 0; k < c[i].nsay; k++) p_printf("  %s\n", c[i].say[k]);
    }
    if (!n) {
        if (old_gpuinfo(0) >= 0) return 0;                  /* an amdgpu.ko from before gpu-unified printed its own */
        p_printf("\nNo card offers /dev/dri here%s: OpenGL and Vulkan programs draw with the CPU.\n",
                 gpu_render_node(node, sizeof node) ? " through this switch" : "");
    }
    return 0;
}

static int use(const char *w)
{
    char drv[24], cpu[200];
    int ok = 0;
    for (int i = 0; words[i]; i++) ok |= !strcmp(words[i], w);
    if (!ok) { p_dprintf(2, "gpu: use auto, software, gpu, radeon, nvidia or intel\n"); return 2; }
    gpu_conf(drv, sizeof drv, cpu, sizeof cpu);
    int r = gpu_conf_write(w, cpu);
    if (r) { cmd_err("gpu", GPU_CONF, r); return 1; }
    int told = gpu_tell(1);
    if (!told) {                                            /* an amdgpu.ko from before: its own command applies it */
        const char *old = !strcmp(w, "software") || !strcmp(w, "auto") ? w : !strcmp(w, "gpu") || !strcmp(w, "radeon") ? "radeon" : "software";
        if (old_gpuinfo(old) >= 0) { gpu_conf_write(w, cpu); return 0; }    /* (it wrote its own words; ours back) */
    }
    klog(KLOG_INFO, "gpu: driver = %s (gpu use), %d card%s told", w, told, told == 1 ? "" : "s");
    return status();
}

static int cpu_list(int argc, char **argv)
{
    char drv[24], cpu[200], list[200] = "";
    gpu_conf(drv, sizeof drv, cpu, sizeof cpu);
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "none")) { list[0] = 0; continue; }
        if (strchr(argv[i], '=') || strchr(argv[i], '\n')) { p_dprintf(2, "gpu: %s is not a program's name\n", argv[i]); return 2; }
        if (list[0]) strlcat(list, " ", sizeof list);
        strlcat(list, argv[i], sizeof list);
    }
    int r = gpu_conf_write(drv, list);
    if (r) { cmd_err("gpu", GPU_CONF, r); return 1; }
    gpu_tell(0);
    p_printf("Programs that stay on the CPU: %s (from their next start).\n", list[0] ? list : "none");
    return 0;
}

int gpu_main(int argc, char **argv)
{
    if (argc < 2 || !strcmp(argv[1], "status")) return status();
    if (!strcmp(argv[1], "use") && argc == 3) return use(argv[2]);
    if (!strcmp(argv[1], "cpu") && argc >= 3) return cpu_list(argc - 2, argv + 2);
    if (!strcmp(argv[1], "for") && argc == 3) {             /* for scripts: 0 = a program of that name gets the card now */
        char drv[24], cpu[200], node[32];
        gpu_conf(drv, sizeof drv, cpu, sizeof cpu);
        const char *why = !strcmp(drv, "software") ? "draws with the CPU: gl.conf says software" :
                          gpu_on_cpu_list(cpu, argv[2]) ? "draws with the CPU: gl.conf keeps it there" :
                          !gpu_render_node(node, sizeof node) ? "draws with the CPU: no card offers /dev/dri" : 0;
        if (why) { p_printf("%s %s\n", argv[2], why); return 1; }
        p_printf("%s draws with the card (%s)\n", argv[2], node);
        if (!gpu_debian_mesa()) p_printf("  (a Debian program behind the fence still draws with the CPU: lib-debian has no Mesa, package lib-debian-gpu)\n");
        return 0;
    }
    p_dprintf(2, "usage: gpu [status] | gpu use auto|software|gpu|radeon|nvidia|intel | gpu cpu NAME...|none | gpu for PROGRAM\n");
    return 2;
}
