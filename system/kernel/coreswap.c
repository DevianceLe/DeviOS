/* coreswap.c -- the quick core swap, layer 4 of
 * the modular contract (5.3, 5.5, 5.6).  handover.h says what it does and
 * which markers it logs; this file is both halves:
 *
 *   the old core   coreswap_restart(): stage the new image, end the session,
 *                  write the handover record, stop the other CPUs (INIT) and
 *                  every device's DMA (PCI bus mastering off), switch to an
 *                  identity map below 1 MiB and jump through the trampoline;
 *   the new core   handover_reserved() (mem.c, before the arenas exist) finds
 *                  and checks the record; vga.c keeps the screen; kern.c skips
 *                  the intro; coreswap_desktop_up() brings the session back.
 *
 * Low memory used by the jump (nothing else uses it after stage 2):
 *   CS_TRAMP  0x20000  the trampoline (cs_tramp below) and its stack
 *   CS_PML4   0x21000  the identity map it switches to: 0-4 GiB in 2 MiB pages
 *   CS_PDPT   0x22000  (PDs at 0x23000-0x26FFF), the rest of RAM in 1 GiB pages
 * The new core runs on that map until its mem_init builds its own. */
#include "handover.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"
#include "mem.h"
#include "smp.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "pci.h"
#include "task.h"
#include "tls.h"
#include "net.h"
#include "vga.h"
#include "session.h"
#include "livepatch.h"
#include "ui_priv.h"       /* wm_win_by_index */
#include "image.h"
#include "io.h"
#include "module.h"        /* KABI_HASH (kabi.h) */
#include "modset.h"        /* mod_core_id */
#include "bootmods.h"

DV_NOPATCH_FILE;           /* runs while the core is being replaced */

/* ------------------------------------------------------------ the core info block */
/* kernel.bin's header dword at +12 holds this block's offset (pm.asm). */
const struct dvci dvci_block __attribute__((used, aligned(16))) = {
    DVCI_MAGIC, 1, KABI_HASH, DVCI_F_LIVEPATCH | DVCI_F_SWAP4, 1, 7,
    { { "MEMMAP", 1, 1 }, { "BOOTINFO", 1, 1 }, { "CMDLINE", 1, 1 }, { "FB", 1, 1 },
      { "SESSION", 1, 1 }, { "TERMS", 1, 1 }, { "WALLPAPR", 1, 1 } }
};

#define CS_TRAMP   0x20000ul
#define CS_PML4    0x21000ul
#define CS_PDPT    0x22000ul
#define CS_PD      0x23000ul
#define CS_REC_MIN 0x10000000ul          /* the record lies above 256 MiB */
#define CS_IMG_MAX (15ul << 20)
#define CS_SESS    (256u << 10)
#define CS_TERMS   (1024u << 10)

/* in: RDI record, RSI staged image, RDX its bytes, RCX the CR3 to switch to. cli; load CR3; a stack in its
 * own page; its own GDT (0x08 64-bit code, 0x10 data, as stage 2's) and an empty IDT; copy the image to
 * 0x100000; enter it with RDI = the record, RSI = "DVHO". */
static const uint8_t cs_tramp[144] = {
    0xfa, 0x0f, 0x22, 0xd9, 0x48, 0x8d, 0x25, 0x85, 0x01, 0x00, 0x00, 0x0f, 0x01, 0x15, 0x5e, 0x00,
    0x00, 0x00, 0x0f, 0x01, 0x1d, 0x67, 0x00, 0x00, 0x00, 0x6a, 0x08, 0x48, 0x8d, 0x05, 0x03, 0x00,
    0x00, 0x00, 0x50, 0x48, 0xcb, 0xb8, 0x10, 0x00, 0x00, 0x00, 0x8e, 0xd8, 0x8e, 0xc0, 0x8e, 0xd0,
    0x8e, 0xe0, 0x8e, 0xe8, 0x49, 0x89, 0xf8, 0xbf, 0x00, 0x00, 0x10, 0x00, 0x48, 0x89, 0xd1, 0xfc,
    0xf3, 0xa4, 0x4c, 0x89, 0xc7, 0xbe, 0x44, 0x56, 0x48, 0x4f, 0xb8, 0x00, 0x00, 0x10, 0x00, 0xff,
    0xe0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0x00, 0x00, 0x00, 0x9a, 0xaf, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x92, 0xcf, 0x00,
    0x17, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
};
#define CS_TR_GDT   0x58                 /* offsets in cs_tramp */
#define CS_TR_GDTR  0x70

extern uint64_t ho_entry_rdi, ho_entry_rsi;   /* pm.asm: what _start found */

/* ------------------------------------------------------------ small helpers */
static void cs_copy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static void put_name(char *dst, size_t cap, const char *s)
{
    size_t i = 0;
    for (; s && s[i] && i < cap; i++) dst[i] = s[i];
    for (; i < cap; i++) dst[i] = 0;
}
static int has_1g_pages(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
    if (a < 0x80000001u) return 0;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0));
    return (int)((d >> 26) & 1);
}
static uint64_t rdtsc64(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

/* the image's DVKL header and DVCI */
int coreswap_dvci(const void *image, size_t len, struct dvci *out)
{
    const uint8_t *p = image;
    if (len < 16 || get_le32(p + 4) != 0x4C4B5644u) return -ENOENT;       /* "DVKL" */
    uint32_t off = get_le32(p + 12);
    if (!off || off > len || len - off < sizeof *out) return -ENOENT;
    cs_copy(out, p + off, sizeof *out);
    if (out->magic != DVCI_MAGIC || out->version < 1 || out->ncaps > 64) return -ENOENT;
    return 0;
}

/* ------------------------------------------------------------ the record (old core) */
struct cs_sect { const char *type; const void *data; uint64_t len; };

static uint64_t rec_size(const struct cs_sect *s, int n)
{
    uint64_t at = sizeof(struct ho_header) + (uint64_t)n * sizeof(struct ho_sect);
    for (int i = 0; i < n; i++) at = ((at + 15) & ~15ul) + s[i].len;
    return (at + 4095) & ~4095ul;
}

static void rec_write(uint8_t *rec, uint64_t bytes, const struct cs_sect *s, int n, const char *to)
{
    struct ho_header *h = (struct ho_header *)rec;
    struct ho_sect *t = (struct ho_sect *)(rec + sizeof *h);
    memset(rec, 0, bytes);
    cs_copy(h->magic, HO_MAGIC, 8);
    h->version = 1;
    h->layer = 4;
    h->bytes = bytes;
    put_name(h->from_build, sizeof h->from_build, debug_build_id());
    put_name(h->to_build, sizeof h->to_build, to);
    put_name(h->from_abi, sizeof h->from_abi, KABI_HASH);
    h->freeze_mono_ns = clock_ns();
    h->freeze_real_ns = (int64_t)clock_time_ms() * 1000000;
    h->nsect = (uint32_t)n;
    uint64_t at = sizeof *h + (uint64_t)n * sizeof *t;
    for (int i = 0; i < n; i++) {
        at = (at + 15) & ~15ul;
        put_name(t[i].type, sizeof t[i].type, s[i].type);
        t[i].version = 1;
        t[i].flags = 0;
        t[i].off = at;
        t[i].len = s[i].len;
        if (s[i].len) cs_copy(rec + at, s[i].data, s[i].len);
        at += s[i].len;
    }
}

static void rec_seal(uint8_t *rec)
{
    struct ho_header *h = (struct ho_header *)rec;
    h->freeze_tsc = rdtsc64();
    memset(h->sha256, 0, 32);
    uint8_t d[32];
    sha256(rec, h->bytes, d);
    cs_copy(h->sha256, d, 32);
}

/* ------------------------------------------------------------ the jump (old core) */
static void build_map(int big)
{
    uint64_t *pml4 = (uint64_t *)CS_PML4, *pdpt = (uint64_t *)CS_PDPT;
    memset(pml4, 0, 4096);
    memset(pdpt, 0, 4096);
    pml4[0] = CS_PDPT | 3;
    for (uint64_t g = 0; g < 4; g++) {
        uint64_t *pd = (uint64_t *)(CS_PD + g * 4096);
        for (uint64_t i = 0; i < 512; i++) pd[i] = (g << 30 | i << 21) | 0x83;    /* P RW PS */
        pdpt[g] = (CS_PD + g * 4096) | 3;
    }
    if (big)
        for (uint64_t g = 4; g < 512; g++) pdpt[g] = (g << 30) | 0x83;            /* 1 GiB pages */
}

/* every PCI function but bridges and the display: bus mastering off, so no
 * DMA or MSI reaches memory the new core is about to reuse */
static int quiet_devices(void)
{
    int n = 0;
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        if (!d || d->class_code == 0x06 || d->class_code == 0x03) continue;
        uint16_t cmd = pci_read16(d, 0x04);
        if (cmd & PCI_EN_MASTER) { pci_write16(d, 0x04, (uint16_t)(cmd & ~PCI_EN_MASTER)); n++; }
    }
    return n;
}

static void stop_cpus(void)
{
    volatile uint32_t *L = smp_lapic_base();
    if (!L) return;
    if (smp_cpus() > 1) {
        for (int t = 0; t < 1000000 && (L[0x300 / 4] & (1u << 12)); t++) __asm__ volatile ("pause");
        L[0x310 / 4] = 0;
        L[0x300 / 4] = 0x000C4500u;          /* INIT, level assert, all excluding self */
        for (int t = 0; t < 1000000 && (L[0x300 / 4] & (1u << 12)); t++) __asm__ volatile ("pause");
        delay_us(10000);                     /* they sit in wait-for-SIPI: the new core's smp_init starts them */
    }
    L[0x320 / 4] = L[0x320 / 4] | 0x10000u;  /* this CPU's APIC timer: masked */
    L[0x380 / 4] = 0;
}

static void jump(uint8_t *rec, const uint8_t *img, uint64_t len)
{
    uint8_t *tp = (uint8_t *)CS_TRAMP;
    memset(tp, 0, 4096);
    cs_copy(tp, cs_tramp, sizeof cs_tramp);
    put_le64(tp + CS_TR_GDTR + 2, CS_TRAMP + CS_TR_GDT);
    build_map(has_1g_pages());
    outb(0x21, 0xFF);                        /* the PICs: everything masked */
    outb(0xA1, 0xFF);
    void (*go)(uint64_t, uint64_t, uint64_t, uint64_t) = (void (*)(uint64_t, uint64_t, uint64_t, uint64_t))CS_TRAMP;
    go((uint64_t)(uintptr_t)rec, (uint64_t)(uintptr_t)img, len, CS_PML4);
}

/* module.c : every module's devices stopped as an unload stops
 * them; declared here, not in module.h, whose text is in the module ABI hash */
int mod_quiesce_all(void);

/* ------------------------------------------------------------ coreswap_restart */
static volatile int cs_busy;

static int stage(const char *path, uint8_t **img, uint64_t *ilen, char *why, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    struct dvci ci;
    int rc = vfs_read_all(path, &d, &n, CS_IMG_MAX + 4096);
    if (rc) { ksnprintf(why, cap, "cannot read %s: %s", path, kstrerror(rc)); return rc; }
    uint32_t end = n >= 16 ? get_le32((uint8_t *)d + 8) : 0;
    if (end <= 0x100000u || end - 0x100000u > n || end - 0x100000u > CS_IMG_MAX) {
        kmfree(d);
        ksnprintf(why, cap, "%s is not a layout-2 core image", path);
        return -ENOEXEC;
    }
    if (coreswap_dvci(d, n, &ci) || !(ci.features & DVCI_F_SWAP4) || ci.ho_version != 1) {
        kmfree(d);
        ksnprintf(why, cap, "the new core cannot take a core swap (no DVCI with layer 4)");
        return -ENOEXEC;
    }
    *ilen = end - 0x100000u;
    *img = kalloc_big_aligned(*ilen, 4096);
    if (!*img) { kmfree(d); ksnprintf(why, cap, "no memory for the new core"); return -ENOMEM; }
    cs_copy(*img, d, *ilen);
    kmfree(d);
    return 0;
}

/* layer 4, step 2: the apps save their state and end  */
static int end_session(char *sess, size_t cap, uint64_t *slen)
{
    int napps = session_prepare_all(SESS_WHY_CORESWAP);
    uint64_t t0 = clock_ms();
    while (session_pending() > 0 && clock_ms() - t0 < 2000u * (uint64_t)(napps + 1) && clock_ms() - t0 < 8000)
        task_sleep_ms(20);
    int k = session_record(sess, cap);
    *slen = k > 0 && (size_t)k < cap ? (uint64_t)k : 0;
    session_end_all();
    t0 = clock_ms();
    while (session_pending() > 0 && clock_ms() - t0 < 5000) task_sleep_ms(20);
    return napps;
}

/* the image is this core (code and constants as loaded, its header's end address
 * aside), with other boot modules after it: module.c's core id over the same bytes */
static int same_core(const uint8_t *img, uint64_t len)
{
    extern char __core_ro_end[];         /* __kernel_start, __image_end: debug_int.h */
    size_t core = (size_t)(__image_end - __kernel_start), ro = (size_t)(__core_ro_end - __kernel_start);
    core = (core + 4095) & ~(size_t)4095;           /* the archive starts on the next page (linker.ld) */
    if (bootmods_core_len(img, (size_t)len) != core || ro > core || ro < 16) return 0;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < ro; i++) {
        h ^= i >= 8 && i < 12 ? 0 : img[i];
        h *= 0x100000001b3ull;
    }
    char id[17];
    ksnprintf(id, sizeof id, "%016llx", (unsigned long long)h);
    return !strcmp(id, mod_core_id());
}

int coreswap_restart(const char *path, const char *to, char *why, size_t cap)
{
    uint8_t *img = 0, *rec = 0;
    uint64_t ilen = 0, slen = 0;
    char *sess = 0, *terms = 0;
    int rc;
    if (!path || !*path) path = "/boot/kernel.bin";
    if (!to || !*to) to = "new";
    if (task_self() == 0) { ksnprintf(why, cap, "called on the main loop"); return -EBUSY; }
    if (__atomic_exchange_n(&cs_busy, 1, __ATOMIC_ACQUIRE)) { ksnprintf(why, cap, "a core swap is under way"); return -EBUSY; }
    if ((rc = stage(path, &img, &ilen, why, cap))) goto out;
    if (same_core(img, ilen)) {
        /* only the boot modules at the image's end are new (an XFS-only update): they are
         * written to the kernel slot, and a full restart loads them; swapping in the same core would
         * not (the mounted root's XFS cannot be replaced while it runs) */
        rc = -EALREADY;
        ksnprintf(why, cap, "the new image has this very core; only its boot modules are new: they load at a full "
                  "restart");
        klog(KLOG_NOTICE, "coreswap: not swapping: %s", why);
        goto out;
    }
    klog(KLOG_NOTICE, "coreswap: start %s -> %s layer 4", debug_build_id(), to);
    uint64_t t0 = clock_ms();

    /* step 2: the session (apps prepare, save, end); the Terminals' text */
    sess = kmalloc(CS_SESS);
    terms = kmalloc(CS_TERMS);
    if (!sess || !terms) { rc = -ENOMEM; ksnprintf(why, cap, "no memory for the session"); goto out; }
    int napps = end_session(sess, CS_SESS, &slen);
    int tl = 0;                     /* no kernel Terminals any more (dv-term keeps its own state) */
    vfs_sync();

    /* step 5: the record */
    struct ho_fb fb;
    memset(&fb, 0, sizeof fb);
    fb.addr = (uint64_t)(uintptr_t)vga_fb();
    fb.width = (uint32_t)vga_w;
    fb.height = (uint32_t)vga_h;
    fb.bpp = 32;
    fb.dispi = vga_dispi_mode();
    fb.pitch = (uint32_t)vga_fb_pitch() * 4;
    const char *cl = kcmdline();
    struct cs_sect s[7];
    s[0].type = "MEMMAP";   s[0].data = (const void *)(uintptr_t)E820_BLOCK; s[0].len = 8 + (uint64_t)24 * E820_MAX;
    s[1].type = "BOOTINFO"; s[1].data = (const void *)(uintptr_t)0x520;      s[1].len = 64;
    s[2].type = "CMDLINE";  s[2].data = cl;                                   s[2].len = cl ? strlen(cl) : 0;
    s[3].type = "FB";       s[3].data = &fb;                                  s[3].len = sizeof fb;
    s[4].type = "SESSION";  s[4].data = sess;                                 s[4].len = slen;
    s[5].type = "TERMS";    s[5].data = terms;                                s[5].len = (uint64_t)tl;
    s[6].type = "WALLPAPR"; s[6].data = 0;       /* the compositor has the wallpaper  */
    s[6].len = 0;
    uint64_t bytes = rec_size(s, 7);
    rec = kalloc_big_aligned(bytes, 4096);
    if (!rec || (uint64_t)(uintptr_t)rec < CS_REC_MIN) {
        rc = -ENOMEM;
        ksnprintf(why, cap, "no memory above 256 MiB for the handover record");
        goto out;
    }
    if ((uint64_t)(uintptr_t)rec + bytes > (4ull << 30) || (uint64_t)(uintptr_t)img + ilen > (4ull << 30))
        if (!has_1g_pages()) { rc = -ENOMEM; ksnprintf(why, cap, "the record is above 4 GiB and this CPU has no 1 GiB pages"); goto out; }
    rec_write(rec, bytes, s, 7, to);
    klog(KLOG_NOTICE, "coreswap: freeze %llu ms: %d apps, session %llu bytes, terminals %d bytes, record %llu KiB at %p",
         (unsigned long long)(clock_ms() - t0), napps, (unsigned long long)slen, tl,
         (unsigned long long)(bytes >> 10), (void *)rec);
    net_flush();

    /* step 6: from here on there is no way back. the new core binds them afresh */
    int nm = mod_quiesce_all();
    __asm__ volatile ("cli");                /* for good */
    stop_cpus();
    int nq = quiet_devices();
    dbg_print("coreswap: jump (");
    dbg_dec((uint32_t)nm);
    dbg_print(" module devices stopped, ");
    dbg_dec((uint32_t)nq);
    dbg_print(" devices quiet)\n");
    rec_seal(rec);
    jump(rec, img, ilen);
    for (;;) __asm__ volatile ("hlt");

out:
    kmfree(sess);
    kmfree(terms);
    klog(KLOG_WARN, "coreswap: aborted %s", why);
    __atomic_store_n(&cs_busy, 0, __ATOMIC_RELEASE);
    return rc;
}

/* Software's "Restart now" (update.c upd_restart): the swap in a task of its
 * own; if it is refused, the BIOS restart as before */
static char rq_path[128], rq_to[24];
static void request_task(void *arg)
{
    char why[160];
    (void)arg;
    if (coreswap_restart(rq_path, rq_to, why, sizeof why) < 0) {
        vfs_sync();
        net_flush();
        power_request(1);
    }
}

/* /etc/devios/coreswap: the machines whose hardware has passed a swap (the NIC,
 * sound, USB and the display came back in the new core).  One machine per
 * line, "pci VVVV:DDDD ...": the PCI IDs it must all have; '#' starts a
 * comment.  A file without such a line is a mark for whatever machine has it.
 * It is read at each request, so an update that brings it (package data-etc)
 * turns the swap on with no restart.  1 listed, 0 not (why says so). */
static int hw_listed(const char **why)
{
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all("/etc/devios/coreswap", &data, &len, 16384) || !data) return 0;
    const char *t = (const char *)data, *e = t + len;
    int lines = 0, hit = 0;
    while (t < e && !hit) {
        const char *nl = t;
        while (nl < e && *nl != '\n') nl++;
        const char *p = t;
        while (p < nl && (*p == ' ' || *p == '\t')) p++;
        if (nl - p >= 4 && !memcmp(p, "pci", 3) && (p[3] == ' ' || p[3] == '\t')) {
            int all = 1, ids = 0;
            p += 3;
            for (;;) {
                while (p < nl && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
                if (p >= nl || *p == '#') break;
                uint32_t v = 0, dv = 0;
                int k = 0, bad = 0;
                for (; k < 9 && p < nl; k++, p++) {
                    char c = *p;
                    int x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                    if (k == 4) { if (c != ':') bad = 1; continue; }
                    if (x < 0) { bad = 1; break; }
                    if (k < 4) v = v << 4 | (uint32_t)x; else dv = dv << 4 | (uint32_t)x;
                }
                if (p < nl && *p != ' ' && *p != '\t' && *p != '\r') bad = 1;
                if (bad || k != 9) { all = 0; while (p < nl && *p != ' ' && *p != '\t') p++; continue; }
                ids++;
                if (!pci_find_id((uint16_t)v, (uint16_t)dv, 0)) all = 0;
            }
            lines++;
            if (all && ids) hit = 1;
        }
        t = nl + 1;
    }
    kmfree(data);
    if (hit || !lines) return 1;
    *why = "this machine is not in /etc/devios/coreswap's list of hardware that has passed a swap";
    return 0;
}

/* Where the swap is on: in a virtual machine (QEMU, where it is checked), with
 * coreswap=1 on the command line, or on a machine /etc/devios/coreswap lists
 * (hw_listed).  Elsewhere Restart now goes through the BIOS, as before. */
static int swap_on(const char **why)
{
    uint32_t a, b, c, d;
    long v = kcmdline_int("coreswap", -1);
    if (v == 0) { *why = "coreswap=0"; return 0; }
    if (v == 1) return 1;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    (void)a; (void)b; (void)d;
    if (c & (1u << 31)) return 1;
    *why = "not checked on this machine's hardware yet (coreswap=1 or /etc/devios/coreswap turns it on)";
    return hw_listed(why);
}

int coreswap_request(const char *path, const char *to)
{
    const char *why = "";
    if (!swap_on(&why)) {
        klog(KLOG_NOTICE, "coreswap: off: %s; the restart goes through the BIOS", why);
        return -EPERM;
    }
    put_name(rq_path, sizeof rq_path - 1, path ? path : "/boot/kernel.bin");
    put_name(rq_to, sizeof rq_to - 1, to ? to : "new");
    return task_spawn("coreswap", request_task, 0, 64 * 1024) < 0 ? -ENOMEM : 0;
}

/* ------------------------------------------------------------ the new core */
static int ho_state;                     /* 0 not checked, 1 good, -1 none or bad */
static const struct ho_header *ho;
static char ho_bad[64];

static int ho_check(void)
{
    if (ho_state) return ho_state > 0;
    ho_state = -1;
    if ((uint32_t)ho_entry_rsi != HO_ENTRY_MAGIC || ho_entry_rdi < CS_REC_MIN || (ho_entry_rdi & 0xFFF)) return 0;
    const struct ho_header *h = (const struct ho_header *)(uintptr_t)ho_entry_rdi;
    if (memcmp(h->magic, HO_MAGIC, 8) || h->version != 1 || h->bytes < sizeof *h || h->bytes > (64ul << 20) ||
        h->nsect > 64 || sizeof *h + (uint64_t)h->nsect * sizeof(struct ho_sect) > h->bytes) {
        put_name(ho_bad, sizeof ho_bad - 1, "the record's header is damaged");
        return 0;
    }
    struct sha256_ctx c;
    struct ho_header hh;
    uint8_t d[32];
    cs_copy(&hh, h, sizeof hh);
    memset(hh.sha256, 0, 32);
    sha256_init(&c);
    sha256_update(&c, &hh, sizeof hh);
    sha256_update(&c, (const uint8_t *)h + sizeof hh, h->bytes - sizeof hh);
    sha256_final(&c, d);
    if (memcmp(d, h->sha256, 32)) { put_name(ho_bad, sizeof ho_bad - 1, "the record's SHA-256 does not match"); return 0; }
    const struct ho_sect *t = (const struct ho_sect *)(h + 1);
    for (uint32_t i = 0; i < h->nsect; i++)
        if (t[i].off > h->bytes || t[i].len > h->bytes - t[i].off) {
            put_name(ho_bad, sizeof ho_bad - 1, "a section lies outside the record");
            return 0;
        }
    ho = h;
    ho_state = 1;
    return 1;
}

int handover_active(void) { return ho_check(); }

int handover_reserved(uint64_t *base, uint64_t *len)
{
    if (!ho_check()) return 0;
    *base = (uint64_t)(uintptr_t)ho;
    *len = (ho->bytes + 4095) & ~4095ul;
    return 1;
}

const void *handover_find(const char *type, uint32_t *version, uint64_t *len)
{
    if (!ho_check()) return 0;
    const struct ho_sect *t = (const struct ho_sect *)(ho + 1);
    for (uint32_t i = 0; i < ho->nsect; i++) {
        if (strncmp(t[i].type, type, 8)) continue;
        if (version) *version = t[i].version;
        if (len) *len = t[i].len;
        return (const uint8_t *)ho + t[i].off;
    }
    return 0;
}

/* the screen to keep (vga.c): 1 and the mode when the old core used DISPI */
int handover_fb(uint32_t *w, uint32_t *h, int *dispi)
{
    uint64_t n = 0;
    const struct ho_fb *f = handover_find("FB", 0, &n);
    if (!f || n < sizeof *f) return 0;
    *w = f->width;
    *h = f->height;
    *dispi = (int)f->dispi;
    return 1;
}

static char *dup_z(const void *p, uint64_t n)
{
    char *s = kmalloc((size_t)n + 1);
    if (!s) return 0;
    cs_copy(s, p, (size_t)n);
    s[n] = 0;
    return s;
}

/* The watchdog (contract 5.6): the new core must reach `coreswap: up` within coreswap.watchdog seconds (20,
 * as the contract says). 60 s for DHCP). Else the new core restarts through the BIOS, which starts the
 * drive's core. */
static volatile int cs_up_done;
static void watchdog_task(void *arg)
{
    long i, secs = 20;
    int console = 0;
    (void)arg;
    for (i = 0;; i++) {
        /* read each time round: on a machine without fw_cfg the command line
         * grows at desktop up (/etc/devios/cmdline) */
        console = kcmdline_get("coreswap.test") != 0;
        secs = kcmdline_int("coreswap.watchdog", console ? 60 : 20);
        if (!i)
            klog(KLOG_INFO, "coreswap: watchdog armed: %ld s for coreswap: up%s", secs,
                 console ? " and the network log" : "");
        if (cs_up_done && (!console || debug_console_seen())) {
            klog(KLOG_INFO, "coreswap: watchdog: passed in %ld ms%s", i * 250,
                 console ? " (the PC read the log)" : "");
            return;
        }
        if (i >= secs * 4) break;
        task_sleep_ms(250);
    }
    klog(KLOG_ERR, "coreswap: watchdog: %s in %ld s; restarting through the BIOS",
         cs_up_done ? "the PC has not read the log" : "the new core did not come up", secs);
    task_sleep_ms(500);
    power_reboot();
}

/* the new core does not repeat it */
static void test_task(void *arg)
{
    const char *f = kcmdline_get("coreswap.test");
    (void)arg;
    task_sleep_ms((uint32_t)kcmdline_int("coreswap.test_s", 20) * 1000);
    klog(KLOG_NOTICE, "coreswap: test: swapping to %s", f);
    coreswap_request(f, "test");
}

void coreswap_desktop_up(void)
{
    if (!handover_active()) {
        static int tested;
        const char *f = kcmdline_get("coreswap.test");
        if (f && f[0] && !tested && (tested = 1) && task_spawn("coreswap-test", test_task, 0, 0) < 0)
            klog(KLOG_WARN, "coreswap: test: no task");
    }
    if (!ho_check()) return;
    static int done;
    if (done) return;
    done = 1;
    uint64_t n = 0;
    int before = 0, after = 0;
    for (int k = 0; wm_win_by_index(k); k++) before++;
    const void *p = handover_find("SESSION", 0, &n);
    if (p && n) {
        char *s = dup_z(p, n);
        if (s) { session_restore_record(s, (size_t)n); kmfree(s); }
    }
    for (int k = 0; wm_win_by_index(k); k++) after++;
    uint64_t hz = clock_tsc_hz(), dt = rdtsc64() - ho->freeze_tsc;
    uint64_t ms = hz ? dt / (hz / 1000) : 0;
    klog(KLOG_NOTICE, "coreswap: up %s layer 4 in %llu ms apps %d", debug_build_id(), (unsigned long long)ms,
         after - before);
    cs_up_done = 1;
}

/* ------------------------------------------------------------ the command */
static int cs_main(int argc, char **argv)
{
    char why[160];
    if (argc >= 2 && !strcmp(argv[1], "swap")) {
        const char *path = argc >= 3 ? argv[2] : "/boot/kernel.bin";
        int rc = coreswap_restart(path, argc >= 4 ? argv[3] : "new", why, sizeof why);
        p_printf("coreswap: not swapped: %s\n", why);
        return rc < 0 ? 1 : 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "dvci")) {
        void *d = 0;
        size_t n = 0;
        struct dvci ci;
        if (vfs_read_all(argv[2], &d, &n, CS_IMG_MAX + 4096)) { p_printf("coreswap: cannot read %s\n", argv[2]); return 1; }
        int rc = coreswap_dvci(d, n, &ci);
        kmfree(d);
        if (rc) { p_printf("%s: no core info block (an older core: a swap to it is refused)\n", argv[2]); return 1; }
        p_printf("%s: DVCI v%u kabi %.16s features%s%s%s, handover v%u, %u section types\n", argv[2], ci.version,
                 ci.kabi, ci.features & DVCI_F_LIVEPATCH ? " livepatch" : "", ci.features & DVCI_F_SWAP4 ? " swap4" : "",
                 ci.features & DVCI_F_SWAP3 ? " swap3" : "", ci.ho_version, ci.ncaps);
        return 0;
    }
    if (ho_check())
        p_printf("This core came from a core swap: %.16s -> %s (layer %u), record %llu KiB.\n", ho->from_build,
                 debug_build_id(), ho->layer, (unsigned long long)(ho->bytes >> 10));
    else
        p_printf("This core started from the BIOS%s%s.\n", ho_bad[0] ? "; a handover record was refused: " : "", ho_bad);
    p_printf("Core %s, DVCI features%s%s, layer 3 %s.\n", debug_build_id(),
             dvci_block.features & DVCI_F_LIVEPATCH ? " livepatch" : "", dvci_block.features & DVCI_F_SWAP4 ? " swap4" : "",
             dvci_block.features & DVCI_F_SWAP3 ? "yes" : "not yet (every swap is layer 4)");
    return 0;
}

static const struct proc_prog cs_prog = {
    "coreswap", cs_main, "swap to a new core without the BIOS",
    "coreswap [status] | swap [FILE] [ID] | dvci FILE\n"
};

void coreswap_init(void)
{
    proc_register(&cs_prog);
    if (ho_check()) {
        klog(KLOG_NOTICE, "boot: core swap build %s layer %u", debug_build_id(), ho->layer);
        if (task_spawn("coreswap-wd", watchdog_task, 0, 0) < 0) klog(KLOG_WARN, "coreswap: no watchdog task");
    } else if (ho_bad[0]) klog(KLOG_WARN, "coreswap: fallback layer 4: %s (a fresh start)", ho_bad);
}
