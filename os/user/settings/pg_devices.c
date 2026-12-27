/* pg_devices.c -- Devices: what is in the computer (/sys/bus/pci) and which add-on drives it (/proc/modules).
 * Shown only: an add-on that is switched off here would be back after a restart (the core reads modules.deny= from the
 * start line, before the drive is there), and a switch that does not last is none. */
#include "set.h"
enum { ID_DEV = 1, ID_ADDON };
static const struct { const char *mod, *what; } know[] = {
    { "e1000", "Network card" }, { "rtl81xx", "Network card" }, { "r8152", "USB network adapter" }, { "cdc-ncm", "USB network adapter" }, { "ath10k", "Wi-Fi card" }, { "amdgpu", "Radeon graphics" },
    { "snd-hda", "Sound" }, { "sensors", "Temperatures, fans and the keyboard's light" }, { "powerplan", "Power plans" }, { "usbcore", "USB" },
    { "usb-hid", "USB keyboards, mice and touchscreens" }, { "usb-storage", "USB sticks" }, { "uvcvideo", "Camera" }, { "vfat", "Files on sticks (FAT)" },
    { "xfs", "Files on the drive (XFS)" }, { "ext4", "Files on the drive (ext4)" }, { "net", "Networking" }, { "linux", "Linux programs" } };

static const char *class_name(int c, int s, int pif)
{
    switch (c) {
    case 1: return s == 1 ? "Drive controller (IDE)" : s == 6 ? "Drive controller (SATA)" : s == 8 ? "NVMe drive" : "Drive controller";
    case 2: return s == 0 ? "Network card" : "Wi-Fi card";
    case 3: return "Graphics";
    case 4: return s == 3 || s == 1 ? "Sound" : "Sound or video device";
    case 8: return s == 5 ? "Card reader" : 0;
    case 0x0C: return s == 3 ? (pif == 0x30 ? "USB 3 controller" : "USB controller") : 0;
    case 0x0D: return s == 0x11 ? "Bluetooth" : "Radio";
    }
    return 0;                                                    /* bridges and the like: of no interest here */
}
static void build(void)
{
    char *mods = rd("/proc/modules", 8192), p[300], b[120], a[64];
    int e = 0, k = 0;
    f_head("In this computer");
    vfs_file *d = vfs_open("/sys/bus/pci/devices", O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) > 0) {
        uint8_t c[16];
        if (strlen(de.name) != 12) continue;
        ksnprintf(p, sizeof p, "/sys/bus/pci/devices/%s/config", de.name);
        vfs_file *f = vfs_open(p, O_RDONLY, 0, &e);
        if (!f) continue;
        ssize_t n = vfs_pread(f, c, 16, 0);
        vfs_close(f);
        const char *nm = n == 16 ? class_name(c[11], c[10], c[9]) : 0;
        if (!nm) continue;
        a[0] = 0;
        for (const char *l = mods; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
            const char *en = strchr(l, '\n'), *at = strstr(l, de.name + 5);
            if (!at || (en && at > en)) continue;
            size_t i = 0;
            while (l[i] && l[i] != ' ' && i < sizeof a - 1) { a[i] = l[i]; i++; }
            a[i] = 0;
        }
        int core = c[11] == 1;                                   /* the drive controllers are in the core */
        ksnprintf(b, sizeof b, "%02x%02x:%02x%02x at %s", c[1], c[0], c[3], c[2], de.name + 5);
        f_item(ID_DEV, k++, 0, nm, b, a[0] ? a : core ? "the core" : c[11] == 3 ? "shown as the computer started it" : "no add-on drives it", 0, 0, 0);
    }
    if (d) vfs_close(d);
    if (!k) f_state(ID_DEV, "Devices", "The list is not available");
    f_note("At the right: the add-on that drives the device. USB devices are driven by the add-ons below.");
    f_head("Add-ons in use");
    k = 0;
    for (const char *l = mods; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        size_t i = 0;
        char size[24];
        while (l[i] && l[i] != ' ' && i < sizeof a - 1) { a[i] = l[i]; i++; }
        a[i] = 0;
        size_text((uint64_t)kstrtoll(l + i, 0, 10), size, sizeof size);
        const char *w = 0;
        for (size_t j = 0; j < KARRAY_SIZE(know); j++) if (!strcmp(know[j].mod, a)) w = know[j].what;
        const char *en = strchr(l, '\n'), *dead = strstr(l, " Dead ");
        f_item(ID_ADDON, k++, 0, w ? w : a, w ? a : 0, dead && (!en || dead < en) ? "Stopped after an error" : size, 0, 0, 0);
    }
    kmfree(mods);
}
const struct page pg_devices = { "devices", "Devices", G_CHIP, "devices hardware driver drivers add-on addon module modules pci usb camera", build, 0, 0 };
