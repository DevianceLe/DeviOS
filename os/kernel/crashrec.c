/* crashrec.c -- crash reports that survive the restart.
 *
 * A kernel panic (panic.c, the watchdog's included) saves its report -- the
 * panic text, the registers, the backtrace and the log lines before it, as
 * the last CR_LINES log lines -- in up to two places, both written from the
 * panic path without locks, the heap or a filesystem:
 *
 *   RAM   CR_RAM_BASE (4 GiB), when the BIOS map has usable RAM there: mem.c
 *         keeps [4 GiB, +CR_RAM_LEN) out of its arenas (crashrec_ram_reserve).
 *         Page 0 is the canary: every boot writes its boot id there, and the
 *         next boot logs whether it was still there ("crashrec: RAM was kept
 *         across the restart" or "... was not kept"), so a machine's log says
 *         whether its firmware keeps RAM.  The record starts at +4 KiB;
 *         the caches are written back (wbinvd) before the restart.
 *   disk  LBA CR_LBA (65280), CR_SECTORS (128) sectors, on the AHCI drive an
 *         installed system booted from, only with layout 2 (every partition
 *         at LBA 65536 or later: the boot area's free stretch between slot B,
 *         which ends by LBA 61456, and the boot-control sector at 65535).
 *         One polled write and a FLUSH CACHE (blk.h: panic_write, ahci.c).
 *
 * THIS FILE is the panic's half; it stays in the core: a new
 * core's one try may be given up before any add-on is there (trywd.c), and
 * the add-on itself may be what crashed.  The start's half is
 * crashrec_boot.c, in panic.ko:
 *
 * The next boot (crashrec_boot, after the disks and the root) logs a saved
 * report as "panic: previous boot: <line>" -- the log gets it like any
 * other line -- keeps it in /var/log/devios-crash.txt on an installed system,
 * and clears it ("kernel: PANIC" in it becomes "kernel- PANIC": the release tool and
 * the test tools take that string as this boot's own panic).  A record is one
 * 512-byte header and the text:
 *   +0 "DVCRASH1", +8 u32 text bytes, +12 u32 text check (FNV-1a),
 *   +16 u32 uptime ms, +20 u32 build number, +24 char build[24],
 *   +48 u64 boot id, +56 char what[200], +508 u32 header check (FNV-1a of +0..+507).
 * Cmdline: crashrec=0 (neither), crashrec.ram=0, crashrec.disk=0.
 * Markers: "crashrec: ...", "panic: previous boot: ...". */
#include <stdint.h>
#include "crashrec.h"
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"     /* klog_tail */
#include "clock.h"

#define CR_LINES    240

struct crashrec crashrec_st;
static int saved;
static uint8_t rec[CR_BYTES] __attribute__((aligned(4096)));
static char lines[CR_LINES][160];

void crashrec_ram_reserve(uint64_t base)
{
    crashrec_st.ram_base = base;
}

/* ------------------------------------------------------------- the panic */
void crashrec_panic_save(const char *what)
{
    struct crashrec *c = &crashrec_st;
    if (saved || (!c->ram_base && !c->disk)) return;
    saved = 1;
    struct cr_hdr *h = (struct cr_hdr *)rec;
    char *t = (char *)rec + 512;
    memset(rec, 0, 512);
    int n = klog_tail(lines, CR_LINES);
    uint32_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(lines[i]);
        if (len + l + 1 > CR_TEXT) break;
        memcpy(t + len, lines[i], l);
        len += (uint32_t)l;
        t[len++] = '\n';
    }
    memcpy(h->magic, CR_MAGIC, 8);
    h->len = len;
    h->tcheck = crashrec_fnv(t, len);
    h->up_ms = clock_tsc_hz() ? (uint32_t)clock_ms() : 0;
    h->number = (uint32_t)(debug_build_number() > 0 ? debug_build_number() : 0);
    strlcpy(h->build, debug_build_id(), sizeof h->build);
    h->boot_id = c->boot_id;
    strlcpy(h->what, what ? what : "?", sizeof h->what);
    h->hcheck = crashrec_fnv(h, 508);
    uint32_t sectors = (512 + len + 511) / 512;
    if (c->ram_base && !c->no_ram) {
        memcpy((void *)(uintptr_t)(c->ram_base + 4096), rec, (size_t)sectors * 512);
        __asm__ volatile ("wbinvd" ::: "memory");          /* a warm restart does not write the caches back */
        klog(KLOG_EMERG, "crashrec: the report is saved in RAM (%u lines)", (unsigned)n);
    }
    if (c->disk && !c->no_disk) {               /* last: the disk's driver may be what broke */
        int rc = c->disk->ops->panic_write ? c->disk->ops->panic_write(c->disk, CR_LBA, sectors, rec) : -ENODEV;
        if (rc) klog(KLOG_EMERG, "crashrec: the report could not be written to /dev/%s: %s", c->disk->name, kstrerror(rc));
        else klog(KLOG_EMERG, "crashrec: the report is saved on /dev/%s at LBA %u", c->disk->name, CR_LBA);
    }
}

const char *crashrec_prev(void) { return crashrec_st.prev; }
