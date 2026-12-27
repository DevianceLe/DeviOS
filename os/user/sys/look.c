/* look.c -- machine-color: `machine-color`, this computer's own colour (kernel/machcolor.h,
 * docs/machine-color.md).  It says the colour; setting it writes /etc/devios/machine-color, which
 * dv-compositor looks at once a second: a desktop whose accent is the computer's changes at once, without a restart. */
#include "sys.h"
#include "debug.h"
#include "machcolor.h"

static const char *from_text(int from)
{
    return from == 1 ? "set in " MC_FILE : from == 2 ? "by the computer's name" : from == 3 ? "picked by the computer's name" : "the default";
}

static int show(int hex_only)
{
    int from = 0;
    uint32_t c = mc_machine(&from);
    const char *n = mc_name(c);
    if (hex_only) p_printf("#%06X\n", (unsigned)c);
    else p_printf("#%06X %s (%s)\n", (unsigned)c, n ? n : "custom", from_text(from));
    return 0;
}

static int list(void)
{
    int from = 0;
    uint32_t c = mc_machine(&from);
    p_printf("The colours (a name or #RRGGBB):\n");
    for (int i = 0; i < MC_NCOLORS; i++) p_printf("  %-8s #%06X%s\n", mc_colors[i].name, (unsigned)mc_colors[i].rgb, mc_colors[i].rgb == c ? "  <- this computer" : "");
    p_printf("Also: ");
    for (int i = 0; i < (int)(sizeof mc_alias / sizeof mc_alias[0]); i++) p_printf("%s%s = %s", i ? ", " : "", mc_alias[i][0], mc_alias[i][1]);
    p_printf("\nBy the computer's name (/etc/hostname): ");
    for (int i = 0; i < (int)(sizeof mc_hosts / sizeof mc_hosts[0]); i++) p_printf("%s%s %s", i ? ", " : "", mc_hosts[i][0], mc_hosts[i][1]);
    p_printf("; any other name picks one of the colours by itself.\n");
    return 0;
}

int machine_color_main(int argc, char **argv)
{
    if (argc < 2) return show(0);
    const char *a = argv[1];
    if (!strcmp(a, "-x") || !strcmp(a, "--hex")) return show(1);
    if (!strcmp(a, "-l") || !strcmp(a, "--list") || !strcmp(a, "list")) return list();
    int e;
    if (!strcmp(a, "auto") || !strcmp(a, "--reset")) {
        e = vfs_unlink(MC_FILE);
        if (e && e != -ENOENT) {
            p_dprintf(2, "machine-color: %s: %s%s\n", MC_FILE, kstrerror(e), e == -EACCES || e == -EPERM ? " (only root can change it)" : "");
            return 1;
        }
        klog(KLOG_INFO, "machine-color: by the computer's name again");
        return show(0);
    }
    uint32_t c;
    if (mc_parse(a, &c)) {
        p_dprintf(2, "machine-color: \"%s\" is not a colour: a name (machine-color --list) or #RRGGBB\n", a);
        return 2;
    }
    char line[32];
    const char *n = mc_name(c);
    if (n) ksnprintf(line, sizeof line, "%s\n", n);
    else ksnprintf(line, sizeof line, "#%06X\n", (unsigned)c);
    vfs_mkdir_p("/etc/devios", 0755);
    e = vfs_write_all(MC_FILE, line, strlen(line));
    if (e) {
        p_dprintf(2, "machine-color: %s: %s%s\n", MC_FILE, kstrerror(e), e == -EACCES || e == -EPERM ? " (only root can change it)" : "");
        return 1;
    }
    klog(KLOG_INFO, "machine-color: set to #%06X", (unsigned)c);
    return show(0);
}
