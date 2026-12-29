/* addon.c -- the commands whose work is an add-on's: gpuinfo, intelinfo, gfxaccel, sensors, lights, wifi, lsusb,
 * nvmeinfo and lptest.  Their main() is in the add-on and runs in this process while it writes the words to /proc/cmd/NAME
 * (kernel/modcmd.h): it prints to this program's output; what comes back is the exit status. */
#include "sys.h"
#include "ptext.h"

static int addon(int argc, char **argv, const char *pkg)
{
    char path[64], line[1000], *a = 0;
    size_t n = 0;
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(argv[i]);
        if (i >= 16 || n + l + 2 > sizeof line) { p_dprintf(2, "%s: too many words\n", argv[0]); return 2; }
        if (i) line[n++] = MODCMD_SEP;
        memcpy(line + n, argv[i], l);
        n += l;
    }
    line[n] = 0;
    ksnprintf(path, sizeof path, MODCMD_DIR "%s", argv[0]);
    int rc = sys_command(path, line, &a);
    memset(line, 0, sizeof line);
    if (!a) {
        p_dprintf(2, "%s: not here: the add-on that has it is not running (package %s)\n", argv[0], pkg);
        return 127;
    }
    if (rc == -EFAULT) rc = 139;                        /* it crashed and was taken out */
    else if (rc) { cmd_err(argv[0], 0, rc); rc = 1; }
    else rc = (int)kstrtol(a, 0, 10);
    kmfree(a);
    return rc;
}
int gpuinfo_main(int argc, char **argv) { return addon(argc, argv, "mod-amdgpu"); }
int intelinfo_main(int argc, char **argv) { return addon(argc, argv, "mod-intelgfx"); }
int gfxaccel_main(int argc, char **argv) { return addon(argc, argv, "mod-amdgpu, mod-intelgfx or mod-radeonhd"); }
int sensors_main(int argc, char **argv) { return addon(argc, argv, "mod-sensors"); }
int lights_main(int argc, char **argv) { return addon(argc, argv, "mod-sensors"); }
int wifi_main(int argc, char **argv) { return addon(argc, argv, "mod-ath10k"); }
int lsusb_main(int argc, char **argv) { return addon(argc, argv, "mod-usbcore"); }
int nvmeinfo_main(int argc, char **argv) { return addon(argc, argv, "mod-nvme"); }
int lptest_main(int argc, char **argv) { return addon(argc, argv, "mod-selftest"); }
