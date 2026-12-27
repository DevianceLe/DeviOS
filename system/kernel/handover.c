/* It runs before any add-on is loaded, so it stays in the core: handover_reserved() (mem.c, before the
 * arenas exist) finds and checks the record, vga.c keeps the screen, kern.c skips the intro,
 * coreswap_desktop_up() brings the session back, and a watchdog restarts through the BIOS when the desktop
 * does not come up. The old core's half (the record's writer, the jump) is coreswap.c in update.ko. */
#include "handover.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "tls.h"
#include "net.h"
#include "session.h"
#include "livepatch.h"
#include "kabi.h"          /* KABI_HASH */
#include "updmod.h"

DV_NOPATCH_FILE;           /* runs before the core can be patched */

#define CS_REC_MIN 0x10000000ul          /* the record lies above 256 MiB */
extern uint64_t ho_entry_rdi, ho_entry_rsi;   /* pm.asm: what _start found */

static void put_name(char *dst, size_t cap, const char *s)
{
    size_t i = 0;
    for (; s && s[i] && i < cap; i++) dst[i] = s[i];
    for (; i < cap; i++) dst[i] = 0;
}
static uint64_t rdtsc64(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

/* ------------------------------------------------------------ the core info block */
/* kernel.bin's header dword at +12 holds this block's offset (pm.asm). */
const struct dvci dvci_block __attribute__((used, aligned(16))) = {
    DVCI_MAGIC, 1, KABI_HASH, DVCI_F_LIVEPATCH | DVCI_F_SWAP4, 1, 7,
    { { "MEMMAP", 1, 1 }, { "BOOTINFO", 1, 1 }, { "CMDLINE", 1, 1 }, { "FB", 1, 1 },
      { "SESSION", 1, 1 }, { "TERMS", 1, 1 }, { "WALLPAPR", 1, 1 } }
};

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
    memcpy(&hh, h, sizeof hh);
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

/* The watchdog (contract 5.6): the new core must reach `coreswap: up` within coreswap.watchdog seconds (20,
 * as the contract says). 60 s for DHCP). Else the new core restarts through the BIOS, which starts the
 * drive's core. */
static volatile int cs_up_done;
#define CS_READER "the network log"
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
                 console ? " and " CS_READER : "");
        if (cs_up_done && (!console || debug_console_seen())) {
            klog(KLOG_INFO, "coreswap: watchdog: passed in %ld ms%s", i * 250,
                 console ? " (" CS_READER " read the log)" : "");
            return;
        }
        if (i >= secs * 4) break;
        task_sleep_ms(250);
    }
    klog(KLOG_ERR, "coreswap: watchdog: %s in %ld s; restarting through the BIOS",
         cs_up_done ? CS_READER " has not read the log" : "the new core did not come up", secs);
    task_sleep_ms(500);
    power_reboot();
}

void coreswap_desktop_up(void)
{
    if (!ho_check()) return;
    static int done;
    if (done) return;
    done = 1;
    uint64_t n = 0;
    int apps = 0;
    const void *p = handover_find("SESSION", 0, &n);
    char *s = p && n ? kmalloc((size_t)n + 1) : 0;
    if (s) {                    /* dv-session opens the record's apps again, on its own time */
        memcpy(s, p, (size_t)n);
        s[n] = 0;
        for (const char *q = s; (q = strstr(q, "{\"id\":")); q++) apps++;
        session_restore_record(s, (size_t)n);
        kmfree(s);
    }
    uint64_t hz = clock_tsc_hz(), dt = rdtsc64() - ho->freeze_tsc;
    uint64_t ms = hz ? dt / (hz / 1000) : 0;
    klog(KLOG_NOTICE, "coreswap: up %s layer 4 in %llu ms apps %d", debug_build_id(), (unsigned long long)ms, apps);
    cs_up_done = 1;
}

const struct ho_header *handover_record(const char **bad)
{
    if (bad) *bad = ho_bad;
    return ho_check() ? ho : 0;
}

void handover_init(void)
{
    if (ho_check()) {
        klog(KLOG_NOTICE, "boot: core swap build %s layer %u", debug_build_id(), ho->layer);
        if (task_spawn("coreswap-wd", watchdog_task, 0, 0) < 0) klog(KLOG_WARN, "coreswap: no watchdog task");
    } else if (ho_bad[0]) klog(KLOG_WARN, "coreswap: fallback layer 4: %s (a fresh start)", ho_bad);
}
