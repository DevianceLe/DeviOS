/* gpudri.c -- gpu-unified: what every card's /dev/dri has alike (the interface: kernel/gpudri.h; the
 * whole picture: docs/gpu-unified.md).
 *
 * One copy goes into each graphics add-on's unit (amdgpu.c today; the NVIDIA and Intel halves next), as gfxaccel.c
 * does: #include "gpudri.c", a struct dri_card, dri_register() once the card works, dri_nodes_on() when the switch
 * allows.  Everything here is the add-on's own (its nodes, its /proc/gpu/N); cards in different add-ons meet only in
 * the file system: the first free minor and the first free /proc/gpu/N are found by trying (-EEXIST: taken).
 *
 * What it does for every card alike: gl.conf (the system's switch, read at each use), the software list, the device
 * nodes with the minor numbers and the /sys files that libdrm's drmGetDevices2 and Mesa's loader read, and the
 * status file that `gpu` and Settings read and write.  Log lines start with "dri: ". */
#include "gpudri.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "pci.h"
#include "uproc.h"

static const char *const dri_words[] = { "radeon", "nvidia", "intel", 0 };     /* the cards' own words in gl.conf */
static const char dri_old_cpu[] = "firefox Telegram telegram";                  /* what gpuinfo gl once wrote by itself: nobody's choice */
static char dri_cpu[200], dri_driver[24];
static uint64_t dri_conf_at;

/* gl.conf: driver = WORD, software = NAME ... (gpu_gl.c's gl_conf reads it the same way) */
static void dri_conf(void)
{
    void *d = 0;
    size_t len = 0;
    dri_cpu[0] = 0;
    strlcpy(dri_driver, "auto", sizeof dri_driver);
    dri_conf_at++;
    if (vfs_read_all(DRI_CONF, &d, &len, 4096) || !d) return;
    const char *p = d, *e = p + len;
    while (p < e) {
        char l[200];
        size_t n = 0;
        while (p < e && *p != '\n') { if (n + 1 < sizeof l) l[n++] = *p; p++; }
        p++;
        l[n] = 0;
        char *k = l, *v;
        while (*k == ' ' || *k == '\t') k++;
        if (*k == '#' || !(v = strchr(k, '='))) continue;
        char *ke = v++;
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        while (*v == ' ' || *v == '\t') v++;
        n = strlen(v);
        while (n && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r')) v[--n] = 0;
        if (!strcmp(k, "driver")) strlcpy(dri_driver, v, sizeof dri_driver);
        else if (!strcmp(k, "software")) strlcpy(dri_cpu, strcmp(v, dri_old_cpu) ? v : "", sizeof dri_cpu);
    }
    kmfree(d);
}

int dri_mode(const struct dri_card *c)
{
    dri_conf();
    if (!strcmp(dri_driver, "software")) return DRI_SOFTWARE;
    if (!strcmp(dri_driver, "gpu") || (c && c->word && !strcmp(dri_driver, c->word))) return DRI_FORCE;
    for (int i = 0; dri_words[i]; i++) if (!strcmp(dri_driver, dri_words[i])) return DRI_SOFTWARE;   /* another card was chosen */
    return DRI_AUTO;                                                    /* auto, nothing, or a word nobody knows */
}

const char *dri_cpu_list(void) { if (!dri_conf_at) dri_conf(); return dri_cpu; }

int dri_may_open(const struct dri_card *c, const char *prog)
{
    static int told;
    if (!dri_conf_at) dri_conf();                       /* as read at the card's last dri_mode(): `gpu cpu` tells the cards ("apply") */
    for (const char *p = dri_cpu; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        const char *t = p;
        while (*p && *p != ' ' && *p != ',') p++;
        if (p > t && prog && !strncmp(prog, t, (size_t)(p - t))) {
            if (told++ < 20) klog(KLOG_INFO, "dri: %s stays on the CPU (%s)", prog, DRI_CONF);
            return -EACCES;
        }
    }
    (void)c;
    return 0;
}

const char *dri_render_path(const struct dri_card *c, char *buf, int cap)
{
    if (c->minor < 0) { if (cap) buf[0] = 0; return buf; }
    ksnprintf(buf, (size_t)cap, "/dev/dri/renderD%d", 128 + c->minor);
    return buf;
}

/* ------------------------------------------------------------ the /sys files libdrm reads */
static ssize_t dri_str_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    const char *s = ctx;
    size_t l = strlen(s);
    if (off >= l) return 0;
    if (n > l - off) n = l - (size_t)off;
    memcpy(buf, s + off, n);
    return (ssize_t)n;
}
static uint64_t dri_str_size(void *ctx) { return strlen((const char *)ctx); }
static const struct vfs_node_ops dri_str_ops = { .read = dri_str_read, .size = dri_str_size };

static ssize_t dri_cfg_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    const struct dri_card *c = ctx;
    if (off >= 256) return 0;
    if (n > 256 - off) n = 256 - (size_t)off;
    for (size_t i = 0; i < n; i++) {
        uint32_t o = (uint32_t)(off + i);
        ((uint8_t *)buf)[i] = (uint8_t)(pci_read32(c->pd, (uint16_t)(o & ~3u)) >> ((o & 3) * 8));
    }
    return (ssize_t)n;
}
static uint64_t dri_cfg_size(void *ctx) { (void)ctx; return 256; }
static const struct vfs_node_ops dri_cfg_ops = { .read = dri_cfg_read, .size = dri_cfg_size };

/* "subsystem": a link that ends in "pci" (libdrm's drmParseSubsystemType) */
static ssize_t dri_link_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    static const char to[] = "/sys/bus/pci";
    size_t l = sizeof to - 1 < n ? sizeof to - 1 : n;
    memcpy(buf, to, l);
    return (ssize_t)l;
}
static const struct vfs_node_ops dri_link_ops = { .read = dri_link_read };

static const char *const dri_sys_names[8] = { "uevent", "vendor", "device", "subsystem_vendor", "subsystem_device", "revision",
                                              "config", "subsystem" };

static void dri_sys_off(struct dri_card *c, int m)
{
    char p[96];
    for (int n = 0; n < 2; n++) {
        int minor = n ? 128 + m : m;
        for (int i = 0; i < 8; i++) {
            ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/%s", DRI_MAJOR, minor, dri_sys_names[i]);
            vfs_synth_remove(p);
        }
        ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/drm/%s%d/dev", DRI_MAJOR, minor, n ? "renderD" : "card", minor);
        vfs_synth_remove(p);
    }
    (void)c;
}

static int dri_sys_on(struct dri_card *c, int m)
{
    const struct pci_dev *pd = c->pd;
    int r = 0;
    ksnprintf(c->sys[0], sizeof c->sys[0], "DRIVER=%s\nPCI_CLASS=%X%02X%02X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n"
              "PCI_SLOT_NAME=0000:%02x:%02x.%x\n", c->driver, pd->class_code, pd->subclass, pd->prog_if, pd->vendor, pd->device,
              pd->subsys_vendor, pd->subsys_id, pd->bus, pd->dev, pd->fn);
    ksnprintf(c->sys[1], sizeof c->sys[1], "0x%04x\n", pd->vendor);
    ksnprintf(c->sys[2], sizeof c->sys[2], "0x%04x\n", pd->device);
    ksnprintf(c->sys[3], sizeof c->sys[3], "0x%04x\n", pd->subsys_vendor);
    ksnprintf(c->sys[4], sizeof c->sys[4], "0x%04x\n", pd->subsys_id);
    ksnprintf(c->sys[5], sizeof c->sys[5], "0x%02x\n", pd->revision);
    for (int n = 0; n < 2 && !r; n++) {
        int minor = n ? 128 + m : m;
        char p[96];
        ksnprintf(c->dev[n], sizeof c->dev[n], "%d:%d\n", DRI_MAJOR, minor);
        for (int i = 0; i < 6 && !r; i++) {
            ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/%s", DRI_MAJOR, minor, dri_sys_names[i]);
            r = vfs_synth_node_mod(p, S_IFREG | 0444, 0, &dri_str_ops, c->sys[i], c->owner);
        }
        ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/config", DRI_MAJOR, minor);
        if (!r) r = vfs_synth_node_mod(p, S_IFREG | 0444, 0, &dri_cfg_ops, c, c->owner);
        ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/subsystem", DRI_MAJOR, minor);
        if (!r) r = vfs_synth_node_mod(p, S_IFLNK | 0777, 0, &dri_link_ops, 0, c->owner);
        ksnprintf(p, sizeof p, "/sys/dev/char/%d:%d/device/drm/%s%d/dev", DRI_MAJOR, minor, n ? "renderD" : "card", minor);
        if (!r) r = vfs_synth_node_mod(p, S_IFREG | 0444, 0, &dri_str_ops, c->dev[n], c->owner);
    }
    if (r) dri_sys_off(c, m);
    return r;
}

/* ------------------------------------------------------------ the device nodes */
int dri_nodes_on(struct dri_card *c)
{
    char a[32], b[32];
    int r = -EEXIST;
    if (c->minor >= 0) return 0;
    if (!c->ops || !c->pd) return -EINVAL;
    for (int m = 0; m < DRI_MAX && r == -EEXIST; m++) {
        ksnprintf(a, sizeof a, "/dev/dri/card%d", m);
        ksnprintf(b, sizeof b, "/dev/dri/renderD%d", 128 + m);
        r = vfs_synth_node_mod(a, S_IFCHR | 0666, (DRI_MAJOR << 8) | (uint32_t)m, c->ops, c->ctx_primary, c->owner);
        if (r) continue;                                                /* -EEXIST: another card's, the next one */
        r = vfs_synth_node_mod(b, S_IFCHR | 0666, (DRI_MAJOR << 8) | (uint32_t)(128 + m), c->ops, c->ctx_render, c->owner);
        if (r) { vfs_synth_remove(a); continue; }                       /* (a render node of another card's: not ours either) */
        if ((r = dri_sys_on(c, m))) {
            vfs_synth_remove(a);
            vfs_synth_remove(b);
            continue;
        }
        c->minor = m;
    }
    if (r) klog(KLOG_WARN, "dri: %s: the device nodes could not be made (%d)", c->driver, r);
    return r;
}

void dri_nodes_off(struct dri_card *c)
{
    char p[32];
    if (c->minor < 0) return;
    dri_sys_off(c, c->minor);
    ksnprintf(p, sizeof p, "/dev/dri/card%d", c->minor);
    vfs_synth_remove(p);
    ksnprintf(p, sizeof p, "/dev/dri/renderD%d", 128 + c->minor);
    vfs_synth_remove(p);
    c->minor = -1;
}

/* ------------------------------------------------------------ /proc/gpu/N */
static char dri_text[2048];
static size_t dri_len;
static void dri_put(const char *s)
{
    size_t l = strlen(s);
    if (dri_len + l + 1 >= sizeof dri_text) return;
    memcpy(dri_text + dri_len, s, l);
    dri_len += l;
    dri_text[dri_len++] = '\n';
    dri_text[dri_len] = 0;
}
static void dri_say(const char *s)
{
    char l[300];
    ksnprintf(l, sizeof l, "say %s", s);
    dri_put(l);
}

static void dri_facts(struct dri_card *c)
{
    static const char *const modes[3] = { "software", "auto", "gpu" };
    const struct pci_dev *pd = c->pd;
    char l[200];
    int mode = dri_mode(c);
    dri_len = 0;
    dri_text[0] = 0;
    ksnprintf(l, sizeof l, "driver %s", c->driver); dri_put(l);
    ksnprintf(l, sizeof l, "word %s", c->word ? c->word : "-"); dri_put(l);
    ksnprintf(l, sizeof l, "name %s", c->name ? c->name : c->driver); dri_put(l);
    if (pd) { ksnprintf(l, sizeof l, "pci 0000:%02x:%02x.%x %04x:%04x", pd->bus, pd->dev, pd->fn, pd->vendor, pd->device); dri_put(l); }
    ksnprintf(l, sizeof l, "mode %s", modes[mode]); dri_put(l);
    if (c->minor >= 0) ksnprintf(l, sizeof l, "nodes /dev/dri/card%d /dev/dri/renderD%d", c->minor, 128 + c->minor);
    else strlcpy(l, "nodes none", sizeof l);
    dri_put(l);
    ksnprintf(l, sizeof l, "cpu %s", dri_cpu[0] ? dri_cpu : "none"); dri_put(l);
    if (c->status) c->status(dri_say);
}

static ssize_t dri_proc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    if (!off) dri_facts(ctx);                                           /* each read from the start is a new snapshot */
    if (off >= dri_len) return 0;
    if (n > dri_len - off) n = dri_len - (size_t)off;
    memcpy(buf, dri_text + off, n);
    return (ssize_t)n;
}

static ssize_t dri_proc_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct dri_card *c = ctx;
    char w[16];
    size_t k = 0;
    while (k < n && k + 1 < sizeof w && ((const char *)buf)[k] != '\n') { w[k] = ((const char *)buf)[k]; k++; }
    w[k] = 0;
    int asked = !strcmp(w, "asked");
    if (!asked && strcmp(w, "apply")) return -EINVAL;
    int r = c->apply ? c->apply(asked) : 0;
    klog(KLOG_INFO, "dri: %s: gl.conf %s (driver = %s)%s", c->driver, asked ? "set by the owner" : "changed", dri_driver,
         c->minor >= 0 ? "; /dev/dri is there" : "; no /dev/dri from it");
    return r < 0 ? r : (ssize_t)n;
}
static uint64_t dri_proc_size(void *ctx) { (void)ctx; return 0; }
static const struct vfs_node_ops dri_proc_ops = { .read = dri_proc_read, .write = dri_proc_write, .size = dri_proc_size };

int dri_register(struct dri_card *c, struct module *owner)
{
    int r = -EEXIST;
    c->owner = owner;
    if (c->slot >= 0 && c->proc[0]) return 0;
    for (int n = 0; n < DRI_MAX && r == -EEXIST; n++) {
        ksnprintf(c->proc, sizeof c->proc, DRI_PROC "%d", n);
        r = vfs_synth_node_mod(c->proc, S_IFREG | 0644, 0, &dri_proc_ops, c, owner);
        if (!r) c->slot = n;
    }
    if (r) { c->proc[0] = 0; c->slot = -1; klog(KLOG_WARN, "dri: %s: no /proc/gpu file (%d)", c->driver, r); return r; }
    klog(KLOG_INFO, "dri: %s (%s) is card %d of the system's switch (%s)", c->name ? c->name : c->driver, c->driver, c->slot, DRI_CONF);
    return 0;
}

void dri_unregister(struct dri_card *c)
{
    if (c->slot < 0 || !c->proc[0]) return;
    vfs_synth_remove(c->proc);
    c->proc[0] = 0;
    c->slot = -1;
}
