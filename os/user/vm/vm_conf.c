/* vm_conf.c -- Virtual Machines: a machine's file, and QEMU's command line made from it.
 *
 * A machine is NAME.conf in "Virtual Machines" in the owner's folder: KEY=VALUE lines, (DISK, DISK_BUS, DISK_MODEL, DISK_SERIAL,
 * FIRMWARE, EFI_VARS, MACHINE, MAC, FWD, SCREEN, NIC, VGA, GPU, RAM_MB, CPUS, OS, GUEST, CDROM, SEED, IPV6).  And:
 *   FORMAT   what the image is: qcow2 raw vmdk vdi vpc vhdx (found out once, when the machine is made)
 *   CHANGES  the file beside NAME.conf that takes what the machine writes; the image behind it is only read.  Without it QEMU writes into the image
 *   STAMP    the image's size and time when CHANGES was made: an image that somebody changed since does not fit CHANGES any more
 *   SOUND    no: without a sound card      RNG  yes: a source of random numbers (virtio-rng)      DISCARD  no: the guest cannot give room back
 *   NET      lan: an address of its own on the owner's network; else it is behind this computer      WINDOW  no: it runs without a window
 *   VNC      its screen on 127.0.0.1 at that port, 5900 and up, when NAME.vncpass (the password, at most 8 characters) lies beside its file
 * Everything that goes into QEMU's command line is checked here: a file from another system is not trusted. */
#include "vm.h"

static int is_word(const char *s, const char *more)
{
    if (!*s) return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || strchr(more, *s))) return 0;
    return 1;
}
int name_ok(const char *s) { return strlen(s) <= 32 && is_word(s, ".-_") && *s != '.' && *s != '-' && *s != '_'; }

/* ------------------------------------------------------------ KEY=VALUE lines */
static const char *kv_find(const char *t, const char *key, size_t *len)
{
    size_t k = strlen(key);
    while (*t) {
        const char *e = strchr(t, '\n');
        size_t n = e ? (size_t)(e - t) : strlen(t);
        if (n > k && !strncmp(t, key, k) && t[k] == '=') { *len = n; return t; }
        t += n + (e != 0);
    }
    return 0;
}
int kv_get(const char *t, const char *key, char *out, size_t cap)
{
    size_t n = 0, k = strlen(key) + 1;
    const char *l = kv_find(t, key, &n);
    out[0] = 0;
    if (!l) return 0;
    while (n > k && (l[n - 1] == ' ' || l[n - 1] == '\r')) n--;
    n -= k;
    if (n >= cap) return 0;                                      /* a value that long is none of ours */
    memcpy(out, l + k, n);
    out[n] = 0;
    return n > 0;
}
int kv_set(char *t, size_t cap, const char *key, const char *val)
{
    size_t n = 0;
    char *l = (char *)kv_find(t, key, &n);
    if (l) { char *e = l + n + (l[n] == '\n'); memmove(l, e, strlen(e) + 1); }
    n = strlen(t);
    if (!val || !*val) return 0;
    if (strchr(val, '\n') || n + strlen(key) + strlen(val) + 4 > cap) return -EINVAL;
    ksnprintf(t + n, cap - n, "%s%s=%s\n", n && t[n - 1] != '\n' ? "\n" : "", key, val);
    return 0;
}
int kv_num(const char *t, const char *key, int lo, int hi, int dflt)
{
    char b[24];
    long v = 0;
    if (!kv_get(t, key, b, sizeof b) || strlen(b) > 9) return dflt;
    for (char *p = b; *p; p++) { if (*p < '0' || *p > '9') return dflt; v = v * 10 + (*p - '0'); }
    return v < lo || v > hi ? dflt : (int)v;
}

/* ------------------------------------------------------------ images */
/* what kind of image a file is, by its first bytes; "raw" when it is none of the others, 0 when it cannot be read */
const char *image_format(const char *path)
{
    uint8_t b[72];
    int fd = dv_open(path, 0, 0);
    if (fd < 0) return 0;
    memset(b, 0, sizeof b);
    long n = dv_read(fd, b, sizeof b);
    dv_close(fd);
    if (n < 0) return 0;
    if (!memcmp(b, "QFI\xfb", 4)) return b[7] >= 2 ? "qcow2" : 0;
    if (!memcmp(b, "KDMV", 4) || !memcmp(b, "# Disk Descriptor", 17)) return "vmdk";
    if (b[0x40] == 0x7f && b[0x41] == 0x10 && b[0x42] == 0xda && b[0x43] == 0xbe) return "vdi";
    if (!memcmp(b, "conectix", 8)) return "vpc";
    if (!memcmp(b, "vhdxfile", 8)) return "vhdx";
    return "raw";
}
int image_stamp(const char *path, char *out, size_t cap)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) < 0) return -ENOENT;
    ksnprintf(out, cap, "%llu:%lld", (unsigned long long)st.size, (long long)st.mtime);
    return 0;
}
int image_writable(const char *path)
{
    int fd = dv_open(path, 2, 0);                                 /* O_RDWR: nothing is written */
    if (fd < 0) return 0;
    dv_close(fd);
    return 1;
}

/* ------------------------------------------------------------ the command line */
struct args { char *v[100]; char buf[12000]; size_t used; int n, bad; };
static void add(struct args *a, const char *fmt, ...)
{
    __builtin_va_list ap;
    size_t room = sizeof a->buf - a->used;
    if (a->n >= 98 || room < 2) { a->bad = 1; return; }
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(a->buf + a->used, room, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || (size_t)n >= room) { a->bad = 1; return; }
    a->v[a->n++] = a->buf + a->used;
    a->v[a->n] = 0;
    a->used += (size_t)n + 1;
}
/* a path as a value in one of QEMU's option lists: a comma is written twice */
static const char *opt(const char *s, char *out, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 3 < cap; s++) { if (*s == ',') out[n++] = ','; out[n++] = *s; }
    out[n] = 0;
    return out;
}
#define BAD(key) do { ksnprintf(why, wcap, "Its file has a value for %s that cannot be used.", key); return 0; } while (0)
static int fwd_add(const char *t, char *net, size_t cap)
{
    char f[256];
    if (!kv_get(t, "FWD", f, sizeof f)) return 1;
    for (char *p = f; *p;) {
        char *e = strchr(p, ' ');
        if (e) *e = 0;
        int host = 0, guest = 0;
        const char *q = p + 4;
        if (strncmp(p, "tcp:", 4) && strncmp(p, "udp:", 4)) return 0;
        while (*q >= '0' && *q <= '9' && host < 100000) host = host * 10 + (*q++ - '0');
        if (*q++ != ':') return 0;
        while (*q >= '0' && *q <= '9' && guest < 100000) guest = guest * 10 + (*q++ - '0');
        if (*q || host < 1 || host > 65535 || guest < 1 || guest > 65535) return 0;
        size_t n = strlen(net);
        ksnprintf(net + n, cap - n, ",hostfwd=%.3s::%d-:%d", p, host, guest);
        if (!e) break;
        for (p = e + 1; *p == ' '; p++) { }
    }
    return 1;
}
static int screen_ok(const char *s, int *w, int *h)
{
    int v[2] = { 0, 0 }, i = 0;
    for (; *s; s++) {
        if (*s == 'x' && !i) { i = 1; continue; }
        if (*s < '0' || *s > '9' || v[i] > 9999) return 0;
        v[i] = v[i] * 10 + (*s - '0');
    }
    *w = v[0]; *h = v[1];
    return v[0] >= 320 && v[1] >= 200 && v[0] <= 8192 && v[1] <= 8192;
}
static int mac_ok(const char *s)
{
    for (int i = 0; i < 17; i++) {
        char c = s[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return !s[17];
}
/* The arguments for machine m (0-ended), or 0 with why. */
char **vm_argv(const struct vm *m, const struct vm_opts *o, char *why, size_t wcap)
{
    static struct args a;
    const char *t = m->conf;
    char v[512], w[512], p[1100], fmt[12], net[400];
    int sw = 0, sh = 0, win;
    memset(&a, 0, sizeof a);
    if (!kv_get(t, "MACHINE", v, sizeof v)) strlcpy(v, "pc", sizeof v);
    if (!is_word(v, ".-_") || strlen(v) > 40 || !(v[0] == 'p' && v[1] == 'c') && strcmp(v, "q35")) BAD("MACHINE");
    int q35 = !strcmp(v, "q35") || !strncmp(v, "pc-q35", 6);
    win = kv_get(t, "GUEST", w, sizeof w) && !strcmp(w, "windows");
    int cpus = kv_num(t, "CPUS", 1, 255, 2), have = smp_cpus();
    if (cpus > have) cpus = have;
    add(&a, QEMU);
    add(&a, "-name"); add(&a, "%s", m->name);
    add(&a, "-nodefaults"); add(&a, "-no-user-config");
    add(&a, "-machine"); add(&a, "%s", v);
    if (o->kvm) {
        add(&a, "-accel"); add(&a, "kvm,kernel-irqchip=split");
        add(&a, "-cpu"); add(&a, win ? "host,hv_relaxed,hv_spinlocks=0x1fff,hv_time" : "host");
    } else {
        add(&a, "-accel"); add(&a, "tcg,thread=multi,tb-size=512");
        add(&a, "-cpu"); add(&a, "max");
    }
    add(&a, "-smp"); add(&a, win ? "%d,sockets=1,cores=%d,threads=1" : "%d", cpus, cpus);
    add(&a, "-m"); add(&a, "%d", kv_num(t, "RAM_MB", 128, 1 << 20, 2048));
    add(&a, "-rtc"); add(&a, win ? "base=localtime" : "base=utc");
    add(&a, "-qmp"); add(&a, "unix:%s/vm-%s.qmp,server=on,wait=off", vm_rt, m->name);
    add(&a, "-qmp"); add(&a, "unix:%s/vm-%s.ctl,server=on,wait=off", vm_rt, m->name);
    add(&a, "-pidfile"); add(&a, "%s/vm-%s.pid", vm_rt, m->name);
    if (!q35) { add(&a, "-global"); add(&a, "PIIX4_PM.acpi-root-pci-hotplug=off"); }        /* a guest that names its network card by its place finds it there */
    add(&a, "-display"); add(&a, o->window ? "gtk,zoom-to-fit=on,window-close=off,show-menubar=off,show-tabs=off" : "none");
    if (o->vncpw) {
        int port = kv_num(t, "VNC", 5900, 65535, 0);
        if (!port) BAD("VNC");
        add(&a, "-object"); add(&a, "secret,id=vncpw,format=raw,file=%s", opt(o->vncpw, p, sizeof p));
        add(&a, "-vnc"); add(&a, "127.0.0.1:%d,password-secret=vncpw", port - 5900);
    }
    /* how it starts */
    if (kv_get(t, "FIRMWARE", v, sizeof v) && !strcmp(v, "efi")) {
        if (!kv_get(t, "EFI_VARS", v, sizeof v) || v[0] != '/') BAD("EFI_VARS");
        add(&a, "-drive"); add(&a, "if=pflash,format=raw,unit=0,readonly=on,file=" EFI_CODE);
        add(&a, "-drive"); add(&a, "if=pflash,format=raw,unit=1,file=%s", opt(v, p, sizeof p));
    } else if (v[0] && strcmp(v, "bios")) BAD("FIRMWARE");
    /* its screen: a 3D card is the same card without 3D here */
    int virtio = kv_get(t, "GPU", v, sizeof v) || (kv_get(t, "VGA", v, sizeof v) && !strcmp(v, "virtio"));
    if (kv_get(t, "SCREEN", v, sizeof v) && !screen_ok(v, &sw, &sh)) BAD("SCREEN");
    ksnprintf(net, sizeof net, sw ? ",xres=%d,yres=%d" : "", sw, sh);
    add(&a, "-device"); add(&a, "%s,addr=0x2%s", virtio ? "virtio-vga" : "VGA", net);
    add(&a, "-device"); add(&a, "qemu-xhci,id=xhci,addr=0x6");
    add(&a, "-device"); add(&a, "usb-tablet,bus=xhci.0");
    /* the disk */
    const char *trim = kv_get(t, "DISCARD", v, sizeof v) && !strcmp(v, "no") ? "ignore" : "unmap";
    if (!kv_get(t, "DISK", v, sizeof v) || v[0] != '/') BAD("DISK");
    if (!kv_get(t, "FORMAT", fmt, sizeof fmt) || (strcmp(fmt, "qcow2") && strcmp(fmt, "raw") && strcmp(fmt, "vmdk") && strcmp(fmt, "vdi") && strcmp(fmt, "vpc") && strcmp(fmt, "vhdx"))) BAD("FORMAT");
    if (kv_get(t, "CHANGES", w, sizeof w)) {
        if (!is_word(w, ".-_") || w[0] == '.') BAD("CHANGES");
        add(&a, "-blockdev"); add(&a, "driver=file,filename=%s,node-name=image-file,read-only=on", opt(v, p, sizeof p));
        add(&a, "-blockdev"); add(&a, "driver=%s,file=image-file,node-name=image,read-only=on", fmt);
        ksnprintf(v, sizeof v, "%s/%s", vm_dir, w);
        add(&a, "-blockdev"); add(&a, "driver=file,filename=%s,node-name=disk0-file,discard=%s", opt(v, p, sizeof p), trim);
        add(&a, "-blockdev"); add(&a, "driver=qcow2,file=disk0-file,node-name=disk0,backing=image,discard=%s", trim);
    } else {
        add(&a, "-blockdev"); add(&a, "driver=file,filename=%s,node-name=disk0-file,discard=%s", opt(v, p, sizeof p), trim);
        add(&a, "-blockdev"); add(&a, "driver=%s,file=disk0-file,node-name=disk0,discard=%s", fmt, trim);
    }
    char serial[40], bus[12], model[44];
    if (!kv_get(t, "DISK_SERIAL", serial, sizeof serial)) {
        ksnprintf(serial, sizeof serial, "%.20s", m->name);
        for (char *c = serial; *c; c++) if (*c == '.' || *c == '_') *c = '-';
    }
    if (!is_word(serial, "-_") || strlen(serial) > 36) BAD("DISK_SERIAL");
    if (!kv_get(t, "DISK_BUS", bus, sizeof bus)) strlcpy(bus, "sata", sizeof bus);
    int sata = !strcmp(bus, "sata"), cd = 0;
    if (!kv_get(t, "DISK_MODEL", model, sizeof model)) strlcpy(model, "QEMU HARDDISK", sizeof model);
    if (!is_word(model, " .-_") || strlen(model) > 40) BAD("DISK_MODEL");
    int cdrom = kv_get(t, "CDROM", v, sizeof v) && v[0] == '/', seed = kv_get(t, "SEED", w, sizeof w) && w[0] == '/';
    if (sata || cdrom || seed) { add(&a, "-device"); add(&a, "ahci,id=sata,addr=0xd"); }
    if (sata) { add(&a, "-device"); add(&a, "ide-hd,bus=sata.0,drive=disk0,model=%s,serial=%s,bootindex=1", model, serial); }
    else if (!strcmp(bus, "nvme")) { add(&a, "-device"); add(&a, "nvme,drive=disk0,serial=%s,addr=0xe,bootindex=1", serial); }
    else if (!strcmp(bus, "virtio")) { add(&a, "-device"); add(&a, "virtio-blk-pci,drive=disk0,serial=%s,addr=0xc,bootindex=1", serial); }
    else BAD("DISK_BUS");
    for (int i = 0; i < 2; i++) {                                 /* a disc that is gone is left out */
        struct vfs_stat st;
        const char *f = i ? w : v;
        if (!(i ? seed : cdrom) || vfs_stat(f, &st) < 0) continue;
        cd++;
        add(&a, "-blockdev"); add(&a, "driver=file,filename=%s,node-name=cd%d-file,read-only=on", opt(f, p, sizeof p), cd);
        add(&a, "-blockdev"); add(&a, "driver=raw,file=cd%d-file,node-name=cd%d,read-only=on", cd, cd);
        add(&a, "-device"); add(&a, "ide-cd,bus=sata.%d,drive=cd%d%s", cd, cd, i ? "" : ",bootindex=2");
    }
    /* the network: this computer's, through QEMU's own small router */
    if (kv_get(t, "MAC", w, sizeof w) && !mac_ok(w)) BAD("MAC");
    if (kv_get(t, "NET", v, sizeof v) && !strcmp(v, "lan")) {     /* or a cable of its own: the bridge (addons/net/net_bridge.c) */
        if (!w[0]) BAD("MAC");
        ksnprintf(net, sizeof net, "tap,id=n0,ifname=vm%c%c%c%c%c%c,script=no,downscript=no", w[9], w[10], w[12], w[13], w[15], w[16]);
    } else {
        ksnprintf(net, sizeof net, "user,id=n0%s", kv_get(t, "IPV6", v, sizeof v) && !strcmp(v, "no") ? ",ipv6=off" : "");
        if (!fwd_add(t, net, sizeof net)) BAD("FWD");
    }
    add(&a, "-netdev"); add(&a, "%s", net);
    if (!kv_get(t, "NIC", v, sizeof v) || !strcmp(v, "virtio")) strlcpy(v, "virtio-net-pci", sizeof v);
    else if (strcmp(v, "e1000") && strcmp(v, "e1000e")) BAD("NIC");
    add(&a, "-device"); add(&a, "%s,netdev=n0,addr=0x3%s%s", v, w[0] ? ",mac=" : "", w);
    if (kv_get(t, "RNG", v, sizeof v) && !strcmp(v, "yes")) { add(&a, "-device"); add(&a, "virtio-rng-pci,addr=0x9"); }
    if (o->sound && !(kv_get(t, "SOUND", v, sizeof v) && !strcmp(v, "no"))) {
        add(&a, "-audiodev"); add(&a, "alsa,id=snd0");
        add(&a, "-device"); add(&a, "ich9-intel-hda,addr=0x1b");
        add(&a, "-device"); add(&a, "hda-output,audiodev=snd0");
    }
    if (a.bad) { ksnprintf(why, wcap, "Its file is too long."); return 0; }
    return a.v;
}
