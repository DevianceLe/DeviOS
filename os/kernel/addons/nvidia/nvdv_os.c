// SPDX-License-Identifier: MIT
/* nvdv_os.c -- what NVIDIA's core asks of any system: memory, text, time, PCI, its settings, its firmware. */
#include "nvdv_core.h"
#include "modlive.h"         /* mod_addr_format */
#include "tls.h"                   /* rng_bytes */

NvU64 os_page_size = 4096, os_max_page_size = 4096ull << 10, os_page_mask = ~4095ull;
NvU8 os_page_shift = 12;
NvBool os_cc_enabled, os_cc_sev_snp_enabled, os_cc_sme_enabled, os_cc_snp_vtom_enabled, os_cc_tdx_enabled, os_tdisp_enabled;
NvBool os_dma_buf_enabled, os_imex_channel_is_supported;
nv_cap_t *nvidia_caps_root;

/* ------------------------------------------------------------ the log: NVIDIA's lines, whole ones, not too many */
int nv_loud = NV_DBG_ERRORS;
char nv_msg[64] = "@2";                        /* NVIDIA's own rule for its messages (RmMsg), read when the core wakes: "@2" all but the chatter, ":" everything */
static char lb[400];
static int ll, llev, lines;
#define LINES_MAX (nv_msg[0] ? 20000 : 1500)
/* what NVIDIA's core says at every start when all is well.  out_string has no level of its own, so these came
 * as warnings: 9 at each start.  Words of
 * the line, not its function's name, and with the number where there is one (another error there is still a warning) */
static const char *const nv_routine[] = {
    "Starting to boot GSP via FSP", "Loading GSP-RM image using FSP", "FSP has clock boost capability",
    "Kernel OOB logging is disabled because OOBHUB FW does not support", "TDISP is disabled: unsupported platform",
    "RTD3 ACPI support is not available", "Disabling dynamic power management either due to lack of system support or due to error (0)",
    "RM Access Sys Cap creation failed: 0x56", "Unnecessary tlsIsrInit() call", 0 };
static int nv_is_routine(const char *s)
{
    for (int i = 0; nv_routine[i]; i++) if (strstr(s, nv_routine[i])) return 1;
    return 0;
}
/* NVIDIA's DisplayPort library talks to every connector over AUX (NV0073_CTRL_CMD_DP_AUXCH_CTRL), also where nothing is plugged in
 * or a monitor sleeps;  The first two are said, then one line in a hundred with the count */
static unsigned aux_fails;
static void put_line(void)
{
    lb[ll] = 0;
    const char *s = strncmp(lb, "NVRM: ", 6) ? lb : lb + 6;
    if (ll && strstr(s, "GspRmControl failed") && strstr(s, "cmd=0x00731341")) {
        if (++aux_fails <= 2 || !(aux_fails % 100))
            klog(KLOG_INFO, "nvidia: %s (DisplayPort AUX: %u failed so far, normal where nothing answers; one line in 100)", s, aux_fails);
        ll = 0;
        return;
    }
    if (ll && lines++ < LINES_MAX) klog(llev >= NV_DBG_ERRORS && !nv_is_routine(s) ? KLOG_WARN : KLOG_INFO, "nvidia: %s", s);
    if (ll && lines == LINES_MAX) NVLOG(KLOG_WARN, "%d lines from NVIDIA's core: no more of them", LINES_MAX);
    ll = 0;
}
static void put_text(int lev, const char *s)
{
    for (llev = lev; *s; s++) {
        if (*s == '\n' || ll >= (int)sizeof lb - 1) put_line();
        if (*s != '\n' && *s != '\r') lb[ll++] = *s;
    }
}
int nv_vprintf(NvU32 lev, const char *f, va_list ap)
{
    if ((int)lev < nv_loud) return 0;
    char b[400];
    int n = kvsnprintf(b, sizeof b, f, ap);
    put_text((int)lev, b);
    return n;
}
int nv_printf(NvU32 lev, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = nv_vprintf(lev, f, ap);
    va_end(ap);
    return n;
}
int nv_dev_vprintf(struct nv_state_t *nv, NV_LOG_LEVEL lev, const char *f, va_list ap) { (void)nv; return nv_vprintf((NvU32)lev, f, ap); }
void out_string(const char *s) { put_text(NV_DBG_ERRORS, s); }
void os_log_error(const char *f, va_list ap) { nv_vprintf(NV_DBG_ERRORS, f, ap); }
NV_STATUS nv_log_error(nv_state_t *nv, NvU32 num, const char *f, va_list ap)
{
    char b[300];
    (void)nv;
    kvsnprintf(b, sizeof b, f, ap);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n')) b[--n] = 0;
    NVLOG(KLOG_ERR, "the card reports Xid %u: %s", num, b);
    return NV_OK;
}
void os_dbg_init(void) { }
void os_dbg_set_level(NvU32 l) { (void)l; }
void os_dbg_breakpoint(void) { NVLOG(KLOG_ERR, "the core stopped at a check of its own (%p)", __builtin_return_address(0)); }
void os_dump_stack(void) { NVLOG(KLOG_ERR, "called from %p", __builtin_return_address(0)); }
void os_bug_check(NvU32 c, const char *s) { NVLOG(KLOG_ERR, "bug check %u: %s", c, s); nv_driver_down("the core gave up by itself"); }

/* ------------------------------------------------------------ memory: small from the kernel's heap, large as frames in a row
 * Each block knows its size and has a mark behind its end.  One that was written past its end, or that is given back
 * twice, is logged and stays: the heap around it may be damaged. */
#define BIG (256u << 10)
#define MARK 0x4e56454e444d4b21ull
struct big { struct big *next; uint64_t pa, n, bytes; };
struct small { uint64_t bytes, live; struct small *next, *prev; uint64_t nr, from[3]; };       /* 64 bytes: the data stays at a multiple of 16 */
static struct big *bigs;
static struct small smalls = { .next = &smalls, .prev = &smalls };
static uint64_t small_nr;
static uint64_t n_big_bytes;
static long n_small, n_hurt;
long nv_big_bytes(void) { return (long)n_big_bytes; }
long nv_small_blocks(void) { return n_small; }
static void hurt(const void *p, uint64_t n, const char *what, const void *from)
{
    if (n_hurt++ < 8) NVLOG(KLOG_ERR, "memory of the core at %p, %llu bytes: %s (given back from %p)", p, (unsigned long long)n, what, from);
}

NV_STATUS os_alloc_mem(void **p, NvU64 n)
{
    static const uint64_t mark = MARK;
    nv_breathe();
    *p = 0;
    if (!n || n > 1ull << 40) return NV_ERR_INVALID_ARGUMENT;
    if (n < BIG) {
        struct small *s = nv_fails("memory") ? 0 : kmalloc((size_t)n + sizeof *s + sizeof mark);
        if (!s) return NV_ERR_NO_MEMORY;
        s->bytes = n;
        s->live = MARK;
        const uint64_t *fp = __builtin_frame_address(0);        /* the core is built with frame pointers: who called whom */
        for (int i = 0; i < 3; i++) { s->from[i] = fp[1]; if (fp[0] <= (uint64_t)(uintptr_t)fp || fp[0] - (uint64_t)(uintptr_t)fp > 4096) { while (++i < 3) s->from[i] = 0; break; } fp = (const uint64_t *)(uintptr_t)fp[0]; }
        s->nr = ++small_nr;
        s->next = &smalls;
        s->prev = smalls.prev;
        smalls.prev->next = s;
        smalls.prev = s;
        memcpy((char *)(s + 1) + n, &mark, sizeof mark);
        n_small++;
        *p = s + 1;
        return NV_OK;
    }
    struct big *b = nv_kzalloc(sizeof *b, "memory");
    if (!b) return NV_ERR_NO_MEMORY;
    b->bytes = n;
    b->n = (n + sizeof mark + 4095) >> 12;
    if (!(b->pa = nv_row(b->n, 1))) {
        kmfree(b);
        NVLOG(KLOG_ERR, "no %llu KiB in a row for the core", (unsigned long long)(n >> 10));
        return NV_ERR_NO_MEMORY;
    }
    memcpy((char *)(uintptr_t)b->pa + n, &mark, sizeof mark);
    b->next = bigs;
    bigs = b;
    n_big_bytes += b->n << 12;
    *p = (void *)(uintptr_t)b->pa;
    return NV_OK;
}
void os_free_mem(void *p)
{
    const void *from = __builtin_return_address(0);
    uint64_t m;
    if (!p) return;
    if (!((uintptr_t)p & 4095))
        for (struct big **q = &bigs; *q; q = &(*q)->next)
            if ((*q)->pa == (uintptr_t)p) {
                struct big *b = *q;
                *q = b->next;
                memcpy(&m, (char *)p + b->bytes, sizeof m);
                if (m != MARK) hurt(p, b->bytes, "written past its end", from);
                nv_row_put(b->pa, b->n);
                n_big_bytes -= b->n << 12;
                kmfree(b);
                return;
            }
    struct small *s = (struct small *)p - 1;
    if ((uintptr_t)p & 15 || s->live != MARK) { hurt(p, 0, "is no block, or was given back before", from); return; }
    s->live = 0;
    s->prev->next = s->next;
    s->next->prev = s->prev;
    n_small--;
    memcpy(&m, (char *)p + s->bytes, sizeof m);
    if (m != MARK) { hurt(p, s->bytes, "written past its end, it stays", from); return; }
    kmfree(s);
}
/* blocks taken after number `nr` that are still there: how large, and who took them */
uint64_t nv_small_nr(void) { return small_nr; }
void nv_small_list(uint64_t nr, int most)
{
    for (struct small *b = smalls.next; b != &smalls && most; b = b->next) {
        if (b->nr <= nr) continue;
        char w[3][64] = { "", "", "" };
        for (int i = 0; i < 3; i++) if (b->from[i]) mod_addr_format(b->from[i], w[i], (int)sizeof w[i]);
        NVLOG(KLOG_WARN, "left: a block of %llu bytes: %s < %s < %s", (unsigned long long)b->bytes, w[0], w[1], w[2]);
        most--;
    }
}
void nv_os_text(struct ptext *t)
{
    ptext_printf(t, "core_blocks %llu core_large_kib %llu\n", (unsigned long long)n_small, (unsigned long long)(n_big_bytes >> 10));
}
void *os_mem_copy(void *d, const void *s, NvU32 n) { return memcpy(d, s, n); }
void *os_mem_set(void *d, NvU8 c, NvU32 n) { return memset(d, c, n); }
NvS32 os_mem_cmp(const NvU8 *a, const NvU8 *b, NvU32 n) { return memcmp(a, b, n); }
NV_STATUS os_memcpy_from_user(void *d, const void *s, NvU32 n)
{
    struct mm *mm = nv_mm();
    return mm && !ucopy_in(mm, d, (uint64_t)(uintptr_t)s, n, 1) ? NV_OK : NV_ERR_INVALID_POINTER;
}
NV_STATUS os_memcpy_to_user(void *d, const void *s, NvU32 n)
{
    struct mm *mm = nv_mm();
    return mm && !ucopy_out(mm, (uint64_t)(uintptr_t)d, s, n, 1) ? NV_OK : NV_ERR_INVALID_POINTER;
}

/* ------------------------------------------------------------ text */
char *os_string_copy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }
NvU32 os_string_length(const char *s) { return (NvU32)strlen(s); }
NvU32 os_strtoul(const char *s, char **e, NvU32 b) { return (NvU32)kstrtoul(s, e, (int)b); }
NvS32 os_string_compare(const char *a, const char *b) { return strcmp(a, b); }
NvS32 os_vsnprintf(char *b, NvU32 n, const char *f, va_list ap) { return kvsnprintf(b, n, f, ap); }
NvS32 os_snprintf(char *b, NvU32 n, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = kvsnprintf(b, n, f, ap);
    va_end(ap);
    return r;
}

/* ------------------------------------------------------------ time, processor, who asks */
NV_STATUS os_get_system_time(NvU32 *s, NvU32 *us)
{
    uint64_t ms = nv_is_fake(nx.d) ? nv_fake_ns() / 1000000 : (uint64_t)clock_time_ms();
    *s = (NvU32)(ms / 1000);
    *us = (NvU32)(ms % 1000) * 1000;
    return NV_OK;
}
NvU64 os_get_cpu_frequency(void) { return clock_tsc_hz(); }
void os_flush_cpu_write_combine_buffer(void) { __asm__ volatile ("sfence" ::: "memory"); }
NV_STATUS os_flush_cpu_cache_all(void) { return NV_ERR_NOT_SUPPORTED; }     /* x86-64: the card sees the caches */
NV_STATUS os_flush_user_cache(void) { return NV_ERR_NOT_SUPPORTED; }
NvU64 os_get_max_user_va(void) { return 0x7FFFFFFFF000ull; }
/* FB_INFO's HEAP_RECLAIMABLE (CUDA asks it): what the system could take back of the card's memory, as Linux's
 * nv_get_reclaimable_memory_usage, which counts only a NUMA-coherent card's memory: a card on PCIe has none */
NvU64 os_get_reclaimable_memory_usage(void) { return 0; }
NvBool os_is_administrator(void) { return !nv_for_program(); }       /* our own calls; a program is an ordinary user here */
NvBool os_check_access(RsAccessRight r) { (void)r; return !nv_for_program(); }
NV_STATUS os_get_euid(NvU32 *u) { *u = nv_for_program() ? 1000 : 0; return NV_OK; }
NvU32 os_get_current_process_flags(void) { return nv_for_program() ? OS_CURRENT_PROCESS_FLAG_NONE : OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD; }
/* no groups of programs with limits of their own on the card's memory */
NvU32 (os_cgroup_implementation)(void) { return OS_CGROUP_IMPL_NONE; }
void *(os_cgroup_for_pid)(int pid, void *info, int impl) { (void)pid; (void)info; (void)impl; return 0; }
/* The core reads this as "not started once and for all by the driver itself".  Ours is: it starts the card, and the card stays
 * awake without a program (as with Linux's init_on_probe).  So nvidia-smi's persistence mode changes nothing. */
NvBool os_is_bif_reset_supported(void *p) { (void)p; return NV_FALSE; }
void *os_get_pid_info(void) { return (void *)(uintptr_t)os_get_current_process(); }
void os_put_pid_info(void *p) { (void)p; }
NV_STATUS os_find_ns_pid(void *p, NvU32 *n) { if (!p || !n) return NV_ERR_INVALID_ARGUMENT; *n = (NvU32)(uintptr_t)p; return NV_OK; }
NvBool os_is_init_ns(void) { return NV_TRUE; }
NV_STATUS os_get_random_bytes(NvU8 *b, NvU16 n) { rng_bytes(b, n); return NV_OK; }
NV_STATUS os_get_version_info(os_version_info *v)
{
    static const char ver[] = "7.0.0-devios";
    memset(v, 0, sizeof *v);
    v->os_major_version = 7;
    v->os_build_version_str = ver;
    v->os_build_date_plus_str = "DeviOS";
    return NV_OK;
}
NV_STATUS os_get_is_openrm(NvBool *b) { *b = NV_TRUE; return NV_OK; }
void os_disable_console_access(void) { }
void os_enable_console_access(void) { }
NvU32 nv_get_dev_minor(nv_state_t *nv) { return nv == &nv_ctl ? 255 : 0; }

NvU8 os_io_read_byte(NvU32 p) { return inb((uint16_t)p); }
NvU16 os_io_read_word(NvU32 p) { return inw((uint16_t)p); }
NvU32 os_io_read_dword(NvU32 p) { return inl((uint16_t)p); }
static int io_ok(NvU32 p)           /* writes go to the card's own ports only */
{
    static int said;
    for (int i = 0; nx.d && i < 6; i++) if (nx.d->bar_io[i] && p >= nx.d->bar[i] && p < nx.d->bar[i] + nx.d->bar_size[i]) return 1;
    if (said++ < 8) NVLOG(KLOG_NOTICE, "port %x: not written, it is not the card's", p);
    return 0;
}
void os_io_write_byte(NvU32 p, NvU8 v) { if (io_ok(p)) outb((uint16_t)p, v); }
void os_io_write_word(NvU32 p, NvU16 v) { if (io_ok(p)) outw((uint16_t)p, v); }
void os_io_write_dword(NvU32 p, NvU32 v) { if (io_ok(p)) outl((uint16_t)p, v); }

/* ------------------------------------------------------------ PCI: reads everywhere, writes to the card alone
 * (Linux lets the core set up the chipset's bridges too; here a line in the log says what it wanted) */
void *os_pci_init_handle(NvU32 dom, NvU8 bus, NvU8 dev, NvU8 fn, NvU16 *v, NvU16 *id)
{
    if (dom) return 0;
    for (int i = -1; i < pci_count(); i++) {
        const struct pci_dev *p = i < 0 ? nx.d : pci_get(i);
        if (!p || p->bus != bus || p->dev != dev || p->fn != fn) continue;
        if (v) *v = p->vendor;
        if (id) *id = p->device;
        return (void *)(uintptr_t)p;
    }
    return 0;
}
static int cfg_ok(void *h, NvU32 off, NvU32 v, NvU32 n)
{
    static int said;
    const struct pci_dev *p = h;
    if (off >= 4096) return 0;
    if (p == nx.d) {
        /* the card's windows stay where the firmware put them, as large as they are, and open: the picture lies in one */
        int win = (off + n > 0x10 && off < 0x28) || (off + n > 0x30 && off < 0x34) || (nx.rebar && off + n > nx.rebar && off < nx.rebar + 4u + 8u * 6u) ||
                  (off == 4 && !(v & 2));
        /* the ROM's window (0x30) closed at every start: as meant, a notice (it was a warning at each start) */
        if (win && said++ < 24) NVLOG(off >= 0x30 && off < 0x34 ? KLOG_NOTICE : KLOG_WARN, "config %03x: %x is not written, the card's windows stay as they are", off, v);
        /* a card whose link must never see a recovery (NVC_FRAGILE): no reset of it, no retraining, its link stays on */
        const char *no = !win && nx.card && (nx.card->flags & NVC_FRAGILE) ? nvc_cfg_refused(pci_find_cap(p, PCI_CAP_PCIE), off, v, n) : 0;
        if (no && said++ < 24) NVLOG(KLOG_WARN, "config %03x: %x is not written: it would be %s, and this card's link must not see that", off, v, no);
        return !win && !no;
    }
    if (said++ < 24) NVLOG(KLOG_NOTICE, "%02x:%02x.%u, config %03x: %x is not written, it is not the card", p->bus, p->dev, p->fn, off, v);
    return 0;
}
NV_STATUS os_pci_read_byte(void *h, NvU32 o, NvU8 *v) { *v = 0xFF; if (o >= 4096) return NV_ERR_NOT_SUPPORTED; *v = (NvU8)nv_cfg_read(h, o, 1); return NV_OK; }
NV_STATUS os_pci_read_word(void *h, NvU32 o, NvU16 *v) { *v = 0xFFFF; if (o >= 4096) return NV_ERR_NOT_SUPPORTED; *v = (NvU16)nv_cfg_read(h, o, 2); return NV_OK; }
NV_STATUS os_pci_read_dword(void *h, NvU32 o, NvU32 *v) { *v = ~0u; if (o >= 4096) return NV_ERR_NOT_SUPPORTED; *v = (NvU32)nv_cfg_read(h, o, 4); return NV_OK; }
NV_STATUS os_pci_write_byte(void *h, NvU32 o, NvU8 v) { if (cfg_ok(h, o, v, 1)) nv_cfg_write(h, o, v, 1); return NV_OK; }
NV_STATUS os_pci_write_word(void *h, NvU32 o, NvU16 v) { if (cfg_ok(h, o, v, 2)) nv_cfg_write(h, o, v, 2); return NV_OK; }
NV_STATUS os_pci_write_dword(void *h, NvU32 o, NvU32 v) { if (cfg_ok(h, o, v, 4)) nv_cfg_write(h, o, v, 4); return NV_OK; }
NvBool os_pci_remove_supported(void) { return NV_FALSE; }

/* ------------------------------------------------------------ settings of the core ("registry") */
const struct { const char *name; NvU32 *data; } nv_parms[1] = { { 0, 0 } };     /* Linux's module parameters: none, os_registry_init sets ours */
NV_STATUS os_registry_init(void)
{
    static const struct { const char *k; NvU32 v; } def[] = {
        { "ResmanDebugLevel", ~0u }, { "RmLogonRC", 1 }, { "EnableMSI", 1 }, { "RmProfilingAdminOnly", 1 },
        { "InitializeSystemMemoryAllocations", 1 }, { "EnableGpuFirmware", 18 }, { "EnableGpuFirmwareLogs", 0 },
        { "OpenRmEnableUnsupportedGpus", 1 }, { "DynamicPowerManagement", 0 }, { "EnableS0ixPowerManagement", 0 },
        { "PreserveVideoMemoryAllocations", 0 }, { "EnableResizableBar", 0 }, { "EnableNUMA", 0 },
    };
    for (unsigned i = 0; i < sizeof def / sizeof *def; i++) rm_write_registry_dword(nv_stack(), 0, def[i].k, def[i].v);
    if (nv_msg[0]) rm_write_registry_string(nv_stack(), 0, "RmMsg", nv_msg, (NvU32)strlen(nv_msg) + 1);
    const char *more = kcmdline_get("nvidia.reg");              /* "Name=1;Name=2" */
    if (more && *more) rm_parse_option_string(nv_stack(), more);
    return NV_OK;
}

/* ------------------------------------------------------------ firmware files */
const void *nv_get_firmware(nv_state_t *nv, nv_firmware_type_t ty, nv_firmware_chip_family_t fam, const void **buf, NvU32 *size)
{
    char p[200];
    int err = 0;
    (void)nv;
    /* the family the core found has to be the one our table says (a stand-in in a guest: GB20x, as the first card); both take the
     * same two files of that version */
    int want = !nx.card ? NV_FIRMWARE_CHIP_FAMILY_GB20X : nx.card->fam == NVC_FAM_AD10X ? NV_FIRMWARE_CHIP_FAMILY_AD10X : NV_FIRMWARE_CHIP_FAMILY_GB20X;
    if ((int)fam != want || (ty != NV_FIRMWARE_TYPE_GSP && ty != NV_FIRMWARE_TYPE_UCODES)) {
        NVLOG(KLOG_NOTICE, "no firmware of type %d for family %d (this card's is %d)", ty, fam, want);
        return 0;
    }
    ksnprintf(p, sizeof p, "%s/%s_ga10x.bin", nx.fw, ty == NV_FIRMWARE_TYPE_GSP ? "gsp" : "ucodes");
    vfs_file *f = vfs_open(p, 0, 0, &err);
    struct vfs_stat st;
    void *m = 0;
    uint64_t t = clock_us(), got = 0;
    if (!f || (err = vfs_fstat(f, &st))) { NVLOG(KLOG_ERR, "%s: error %d", p, err); if (f) vfs_close(f); return 0; }
    if (os_alloc_mem(&m, st.size) != NV_OK) { vfs_close(f); return 0; }
    while (got < st.size) {
        uint64_t n = st.size - got < (1u << 20) ? st.size - got : 1u << 20;
        long r = vfs_pread(f, (char *)m + got, (size_t)n, got);
        if (r <= 0) break;
        got += (uint64_t)r;
        nv_breathe();
    }
    vfs_close(f);
    if (got != st.size) { NVLOG(KLOG_ERR, "%s: only %llu bytes could be read", p, (unsigned long long)got); os_free_mem(m); return 0; }
    NVLOG(KLOG_INFO, "%s: %llu bytes in %llu ms", p, (unsigned long long)got, (unsigned long long)((clock_us() - t) / 1000));
    *buf = m;
    *size = (NvU32)got;
    return m;
}
void nv_put_firmware(const void *h) { os_free_mem((void *)(uintptr_t)h); }
