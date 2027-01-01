/* power.c -- power off (ACPI S5); the safe shutdown with the shutdown screen
 * behind power_request; the record of the last shutdown; the power button.
 * part of the module acpi (acpi_mod.c).  The core (devhook.c) has
 * the reset itself, power_request's front and a plain shutdown without us.
 *
 * Power off: the FADT gives the PM1a/PM1b control ports, the DSDT's \_S5_
 * package gives the SLP_TYP values, and writing SLP_TYP | SLP_EN puts the
 * machine in S5.  Before that, as Linux: the AML's _TTS(5) and _PTS(5) and the
 * network cards' _PRW (s5prep.c, with the interpreter aml.c), and the NIC is
 * armed for wake-on-LAN, so the PC can wake it again. */
#include <stdint.h>
#include "io.h"
#include "net.h"
#include "fanguard.h"
#include "task.h"
#include "vfs.h"
#include "sound.h"
#include "proc.h"
#include "clock.h"
#include "debug.h"
#include "trywd.h"
#include "blk.h"
#include "session.h"
#include "update.h"
#include "devhook.h"
#include "r3apps.h"        /* proc_exit_status, proc_reap */
#include "pci.h"
#include "smp.h"            /* machine-color: smp_cpus (the animated shutdown's pace) */

static int eq(const volatile uint8_t *p, const char *s, int n)
{
    for (int i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return 0;
    return 1;
}
static int sum_ok(const volatile uint8_t *p, uint32_t n)
{
    uint8_t s = 0;
    for (uint32_t i = 0; i < n; i++) s = (uint8_t)(s + p[i]);
    return s == 0;
}
static uint32_t rd32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t rd64(const volatile uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static const volatile uint8_t *rsdp_scan(uint32_t from, uint32_t to)
{
    for (uint32_t a = from; a + 20 <= to; a += 16) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)a;
        if (eq(p, "RSD PTR ", 8) && sum_ok(p, 20)) return p;
    }
    return 0;
}

static const volatile uint8_t *find_table(const char *sig)
{
    uint32_t ebda = (uint32_t)(*(volatile uint16_t *)0x40E) << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = rsdp_scan(ebda, ebda + 1024);
    if (!rsdp) rsdp = rsdp_scan(0xE0000, 0x100000);
    if (!rsdp) return 0;
    const volatile uint8_t *rsdt = (const volatile uint8_t *)(uintptr_t)rd32(rsdp + 16);
    if (rd32(rsdp + 16) && eq(rsdt, "RSDT", 4)) {
        uint32_t n = (rd32(rsdt + 4) - 36) / 4;
        for (uint32_t i = 0; i < n; i++) {
            const volatile uint8_t *t = (const volatile uint8_t *)(uintptr_t)rd32(rsdt + 36 + 4 * i);
            if (eq(t, sig, 4)) return t;
        }
    }
    if (rsdp[15] >= 2 && rd64(rsdp + 24)) {
        const volatile uint8_t *x = (const volatile uint8_t *)(uintptr_t)rd64(rsdp + 24);
        if (eq(x, "XSDT", 4)) {
            uint32_t n = (rd32(x + 4) - 36) / 8;
            for (uint32_t i = 0; i < n; i++) {
                const volatile uint8_t *t = (const volatile uint8_t *)(uintptr_t)rd64(x + 36 + 8 * i);
                if (eq(t, sig, 4)) return t;
            }
        }
    }
    return 0;
}

/* Intel's PCH: the BIOS's _PTS (its SPTS) clears SLP_SMI_STS and sets SLP_SMI_EN (SMI_EN at the PM1 event block + 0x30,
 * bit 4) before every sleep, so that its own SMI handler carries out the transition.  A B360M board stayed on after
 * SLP_EN with that handler, black; pw_off's try 1 there is the chipset alone (after _PTS, which sets SLP_SMI_EN
 * again: the try clears it).  Dell's boards try the handler first (s5prep.c). */
static int cpu_intel(void)
{
    uint32_t a = 0, b, c, d;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return b == 0x756e6547u && d == 0x49656e69u && c == 0x6c65746eu;  /* GenuineIntel */
}

/* What the chipset says about the power, for a computer that stays on after switching off: PM1 status (bit 15 WAK:
 * the machine came back from a sleep state such as S5; bit 11 PWRBTNOR: the power button was held 4 s; bit 8 the button),
 * PM1 enable, and on Intel SMI_EN/SMI_STS at the PM base + 0x30/0x34 and the PMC's GEN_PMCON_A/B (00:1f.2, A0h/A4h). */
static void pw_state_log(const volatile uint8_t *facp, const char *when)
{
    uint32_t evt = rd32(facp + 56), gpe0 = rd32(facp + 80);
    if (!evt || evt > 0xFF00) return;
    int glen = facp[92] / 2, gon = 0;
    if (gpe0 > 0xFFFF) glen = 0;
    for (int i = 0; i < glen && i < 16; i++) if (inb((uint16_t)(gpe0 + glen + i))) gon++;
    uint32_t smi_en = 0, smi_sts = 0, pa = 0, pb = 0;
    int intel = cpu_intel() && !(evt & 0x7F);
    if (intel) {
        smi_en = inl((uint16_t)(evt + 0x30));
        smi_sts = inl((uint16_t)(evt + 0x34));
        for (int i = 0; pci_get(i); i++) {
            const struct pci_dev *d = pci_get(i);
            if (d->bus == 0 && d->dev == 31 && d->fn == 2) { pa = pci_read32(d, 0xA0); pb = pci_read32(d, 0xA4); break; }
        }
    }
    klog(KLOG_NOTICE, "power: %s: PM1 status %04x enable %04x, GPE0 enable bytes on %d of %d%s, SMI_EN %08x SMI_STS %08x, GEN_PMCON_A %08x B %08x",
         when, inw((uint16_t)evt), inw((uint16_t)(evt + facp[88] / 2)), gon, glen, intel ? "" : " (not Intel)", smi_en, smi_sts, pa, pb);
}

/* The chipset's own network port (Intel's 100 to 400 series: 00:1f.6, the I219) wakes the computer through the PME_B0
 * event, GPE 0x6D (bit 13 of GPE0_EN[127:96]).  All GPEs go off before S5 (below), as in Linux, and Linux does not turn
 * this one on again for S5 (the port's _PRW says S4 at most).  Under Linux and Windows the BIOS does it: its own sleep
 * handler (try 2, SLP_SMI_EN) turns PME_B0 on when wake-on-LAN is on in its setup, as Intel's reference code does, or it
 * set WOL_EN_OVRD at start, which wakes on LAN without PME_B0_EN.  Which of the two the test PC's BIOS does is not known
 * (its PMC is hidden: GEN_PMCON_B reads 0).  Try 1 does not call that handler, so PME_B0 stays on here when the port's
 * driver armed it (net_arm_wol: i219.ko sets PME_En in the port's power management register).  The GPE, or -1 */
static int lan_wake_gpe(int gpe0_n)
{
    if (!cpu_intel() || gpe0_n != 16) return -1;                    /* the 128-bit GPE0 block of those chipsets */
    for (int i = 0; pci_get(i); i++) {
        const struct pci_dev *d = pci_get(i);
        if (d->bus || d->dev != 31 || d->vendor != 0x8086 || d->class_code != 2) continue;
        int pm = pci_find_cap(d, PCI_CAP_PM);
        if (pm && pci_read16(d, (uint16_t)(pm + 4)) & 0x100) return 0x6D;
    }
    return -1;
}

#include "s5prep.c"                 /* _TTS, _PTS, the cards' _PRW before S5; the BIOS handler's turn */

/* GPE n on in its block's enable register (GPE0 from 0, GPE1 from the FADT's GPE1_BASE) */
static void gpe_on(int n, uint32_t gpe0, int gpe0_n, uint32_t gpe1, int gpe1_n, int gpe1_base)
{
    if (n < 0) return;
    if (gpe0 && n < gpe0_n * 8) {
        uint16_t r = (uint16_t)(gpe0 + (uint32_t)gpe0_n + (uint32_t)n / 8);
        outb(r, (uint8_t)(inb(r) | 1u << (n & 7)));
    } else if (gpe1 && gpe1 <= 0xFFFF && n >= gpe1_base && n < gpe1_base + gpe1_n * 8) {
        int m = n - gpe1_base;
        uint16_t r = (uint16_t)(gpe1 + (uint32_t)gpe1_n + (uint32_t)m / 8);
        outb(r, (uint8_t)(inb(r) | 1u << (m & 7)));
    }
}

static struct s5plan pw_plan;       /* static: no allocation while the machine goes off */

static int pw_off(void)
{
    fanguard_restore("power off", 1);
    const volatile uint8_t *facp = find_table("FACP");
    if (!facp) { dbg_print("power: no FADT\n"); return 0; }
    uint32_t flen = rd32(facp + 4);
    const volatile uint8_t *dsdt = (const volatile uint8_t *)(uintptr_t)rd32(facp + 40);
    if (flen >= 148 && rd64(facp + 140)) dsdt = (const volatile uint8_t *)(uintptr_t)rd64(facp + 140);
    uint32_t smi_cmd = rd32(facp + 48);
    uint8_t acpi_on = facp[52];
    uint32_t pm1a = rd32(facp + 64), pm1b = rd32(facp + 68);
    if (!dsdt || !eq(dsdt, "DSDT", 4) || !pm1a) { dbg_print("power: no DSDT or PM1a\n"); return 0; }

    /* \_S5_: NameOp "_S5_" PackageOp PkgLength NumElements SLP_TYPa SLP_TYPb */
    uint32_t len = rd32(dsdt + 4);
    int typa = -1, typb = 0;
    for (uint32_t i = 36; i + 8 < len; i++) {
        const volatile uint8_t *p = dsdt + i;
        if (!eq(p, "_S5_", 4) || p[4] != 0x12) continue;
        if (!(p[-1] == 0x08 || (p[-2] == 0x08 && p[-1] == '\\'))) continue;
        p += 5;
        p += ((*p & 0xC0) >> 6) + 1;        /* PkgLength */
        p++;                                /* NumElements */
        if (*p == 0x0A) p++;                /* BytePrefix */
        typa = *p++;
        if (*p == 0x0A) p++;
        typb = *p;
        break;
    }
    if (typa < 0) { dbg_print("power: no \\_S5_ in the DSDT\n"); return 0; }

    if (!(inw((uint16_t)pm1a) & 1) && smi_cmd && acpi_on) {        /* SCI_EN: enter ACPI mode */
        outb((uint16_t)smi_cmd, acpi_on);
        for (int t = 0; t < 300 && !(inw((uint16_t)pm1a) & 1); t++) delay_us(1000);
    }

    /* the AML, as Linux before S5 (s5prep.c): _TTS(5), the cards' _PRW (and for S5 their _DSW and GPE), _PTS(5), _SST;
     * a failure there is logged and the power-off goes on as it did without the interpreter */
    struct s5plan *plan = &pw_plan;
    s5_prepare(facp, plan);
    klog(KLOG_INFO, "%s", plan->line);

    /* As Linux (acpi_hw_legacy_sleep): the status bits cleared first, then SLP_TYP alone, then SLP_EN with it, each time
     * into what the control register holds, so SCI_EN and the BIOS's own bits stay.  Writing SLP_TYP | SLP_EN alone
     * cleared SCI_EN: a Dell OptiPlex 7060 and a Dell laptop went off all the same, a B360M desktop stayed on, black and
     * with no programs.  What the register held goes to the log first. */
    uint32_t pm1a_evt = rd32(facp + 56), pm1b_evt = rd32(facp + 60), gpe0 = rd32(facp + 80), gpe1 = rd32(facp + 84);
    int gpe0_n = facp[92] / 2, gpe1_n = facp[93] / 2, gpe1_base = facp[94];
    if (gpe0 > 0xFFFF) gpe0_n = 0;
    if (gpe1 > 0xFFFF) gpe1_n = 0;
    char g[2 * 16 + 1];
    int gn = 0;
    for (int i = 0; i < gpe0_n && i < 16; i++) {                     /* the wake events that are on: status AND enable */
        uint8_t on = inb((uint16_t)(gpe0 + i)) & inb((uint16_t)(gpe0 + gpe0_n + i));
        g[gn++] = "0123456789abcdef"[on >> 4];
        g[gn++] = "0123456789abcdef"[on & 15];
    }
    g[gn] = 0;
    uint16_t smi = cpu_intel() && pm1a_evt && pm1a_evt <= 0xFF00 && !(pm1a_evt & 0x7F) ? (uint16_t)(pm1a_evt + 0x30) : 0;
    klog(KLOG_NOTICE, "power: ACPI S5: SLP_TYP %d/%d, PM1a control %04x at %x, status %04x, PM1b %x, GPE0 %d bytes pending %s, SMI_EN %08x%s%s%s%s",
         typa, typb, inw((uint16_t)pm1a), pm1a, pm1a_evt ? inw((uint16_t)pm1a_evt) : 0, pm1b, gpe0_n, gn ? g : "-",
         smi ? inl(smi) : 0, !smi ? "" : plan->bios_first ? " (try 1 the BIOS's sleep handler, try 2 the chipset alone, then a restart"
                                                          : " (try 1 the chipset alone, try 2 the BIOS's sleep handler, then a restart",
         smi && plan->order_why ? "; " : "", smi && plan->order_why ? plan->order_why : "", smi ? ")" : "");
    pw_state_log(facp, "before S5");
    net_arm_wol();
    int lan_gpe = gpe0 ? lan_wake_gpe(gpe0_n) : -1;
    if (lan_gpe >= 0) klog(KLOG_INFO, "power: the built-in network port may wake the computer: GPE %02x (PME_B0) stays on through S5", lan_gpe);
    /* As Linux's acpi_power_off: interrupts off; all GPEs off and their status cleared (acpi_hw_disable_all_gpes,
     * acpi_hw_clear_acpi_status), the wake GPEs on again (acpi_hw_enable_all_wakeup_gpes: those a _PRW keeps for S5,
     * and lan_wake_gpe's); SLP_TYP, the caches written back (ACPI_FLUSH_CPU_CACHE), SLP_EN.  One try is the chipset
     * alone (SLP_SMI_EN off, so the BIOS's sleep handler is not called), the other the BIOS's handler (SLP_SMI_EN on,
     * as under Linux).  Try 1 is the chipset alone: a B360M desktop stayed on, cold and with no restart, three
     * times with the BIOS's handler first.  On Dell's boards with a card in a slot the handler goes first (s5prep.c's
     * s5_bios_first).  If the machine still runs after both, it restarts instead of hanging black. */
    __asm__ volatile ("cli" ::: "memory");
    for (int round = 0; round < (smi ? 2 : 1); round++) {
        if (smi) {
            int bios = plan->bios_first ? round == 0 : round == 1;
            outl(smi + 4, 1u << 4);                                     /* SLP_SMI_STS cleared */
            outl(smi, bios ? inl(smi) | 1u << 4 : inl(smi) & ~(1u << 4));      /* SLP_SMI_EN: the BIOS's handler or not */
        }
        for (int i = 0; i < gpe0_n; i++) outb((uint16_t)(gpe0 + gpe0_n + i), 0);
        for (int i = 0; i < gpe1_n && gpe1 && gpe1 <= 0xFFFF; i++) outb((uint16_t)(gpe1 + gpe1_n + i), 0);
        for (int i = 0; i < gpe0_n; i++) outb((uint16_t)(gpe0 + i), 0xFF);
        for (int i = 0; i < gpe1_n && gpe1 && gpe1 <= 0xFFFF; i++) outb((uint16_t)(gpe1 + i), 0xFF);
        for (int k = 0; k < plan->nkeep; k++) gpe_on(plan->keep[k], gpe0, gpe0_n, gpe1, gpe1_n, gpe1_base);  /* a _PRW's, for S5 */
        gpe_on(lan_gpe, gpe0, gpe0_n, gpe1, gpe1_n, gpe1_base);     /* lan_wake_gpe */
        if (pm1a_evt) outw((uint16_t)pm1a_evt, 0xCF31);             /* WAK, PCIEXP_WAKE, PWRBTNOR, RTC, buttons, GBL, BM, TMR */
        if (pm1b_evt) outw((uint16_t)pm1b_evt, 0xCF31);
        for (int en = 0; en < 2; en++) {
            uint16_t a = (uint16_t)((inw((uint16_t)pm1a) & ~(7u << 10 | 1u << 13)) | (unsigned)(typa & 7) << 10);
            uint16_t b = pm1b ? (uint16_t)((inw((uint16_t)pm1b) & ~(7u << 10 | 1u << 13)) | (unsigned)(typb & 7) << 10) : 0;
            if (en) { a |= 1u << 13; b |= 1u << 13; __asm__ volatile ("wbinvd" ::: "memory"); }
            outw((uint16_t)pm1a, a);
            if (pm1b) outw((uint16_t)pm1b, b);
        }
        delay_us(1000000);
    }
    dbg_print("power: still on after S5: restarting instead\n");
    power_reboot();
    return 0;
}

/* power_request(reboot): the user turned the machine off or restarted it
 * (the Start menu, Software Update, the installer, devios-rebuild, the
 * shell's `reboot` and `poweroff`, the power button).  A task shuts down safely, in this order, while the shutdown
 * screen (intro.c: the intro's logo and "Powering Off" or "Restarting…")
 * and the shutdown sound run:
 *   a) no new work: no new programs (proc.c asks power_stopping) and no new
 *      update or package operation (the updater's lock is taken and kept);
 *      an update that is applying finishes first (at most SD_A_APPLY_MS);
 *   b) the apps save and close: the prepare (each app writes its
 *      state and answers ready), the session record is taken, the apps get
 *      SIGTERM (SIGKILL at 2 s); then every other ring-3 program (started
 *      from a Terminal or by hand, compositor clients the session does not
 *      know): SIGTERM, a short wait, SIGKILL; the session record is written
 *      to /var/lib/devios/session.json once the session manager's own save
 *      (1 s after an app ends, without the ended apps) has passed;
 *   c) every file system is synced (vfs_sync);
 *   d) every disk that is written has its write cache flushed (AHCI FLUSH
 *      CACHE EXT, USB SYNCHRONIZE CACHE; IDE is never written here, there
 *      is no NVMe driver);
 *   e) the file systems are left clean: /var/lib/devios/shutdown records
 *      "clean" (or the first step that was not), then every mounted disk
 *      is synced once more and made read-only (vfs_freeze_all): nothing is
 *      written after this, XFS's log stays clean (DeviOS never writes it)
 *      and FAT is only ever mounted read-only;
 *   f) then S5 or the reset.
 * Before all of it, while the desktop is still there, virtual machines are shut
 * down (vw_first, below).
 * Each step has its own cap; a step that runs out is logged ("power: step c
 * timed out after ...") and recorded, and the next step still runs, so the
 * sync and the flush are always tried before the power goes.  Steps c-e
 * run in a helper task so a stuck disk cannot hold the rest.
 *
 * The screen: sound_start_shutdown says how long the sound plays (2.4 s for
 * shutdown.wav, counted in the sound card's own frames).  The fade takes the
 * last SD_FADE_MS of it (less for a short sound), timed by clock_ms like the
 * intro's frames (a task draws about 60 a second).  It stops at SD_FLOOR
 * (dim, still readable) until step e is done, then goes on to black: black
 * comes when the sound has ended AND the disks are clean.  With no sound
 * (muted, no sound card) the plan is SD_QUIET_MS.  The backstop timer (power
 * off anyway SD_SLACK_MS past the planned black) starts only after step e.
 * The monitors on nvidia-heads.ko's other heads fade with it, at the same
 * brightness (sd_heads); they would keep the last desktop otherwise.
 * The panic reboot (panic.c) does not come here.
 *
 * The session (desktop.ko), the updater and the boot slots (update.ko) are
 * asked through the core's hooks (deskhook.c, updhook.c), which answer "nothing
 * to wait for" while such an add-on is not there. */
#define SD_FADE_MS   1300
#define SD_QUIET_MS  1700
#define SD_MAX_MS    4000
#define SD_SLACK_MS  2500
#define SD_TAIL_MS   500        /* from SD_FLOOR to black once step e is done late */
#define SD_FLOOR     1536       /* of 4096: the dimmest the screen goes before step e is done */
#define SD_A_APPLY_MS  60000    /* step a: an update that is applying */
#define SD_A_OTHER_MS  3000     /* step a: an update check, download or build (not waited for) */
#define SD_B_PREP_MS   8000     /* step b: the apps save (2 s each, 8 s at most) */
#define SD_B_END_MS    5000     /* step b: the session's apps end (SIGTERM, SIGKILL at 2 s) */
#define SD_B_TERM_MS   1500     /* step b: other programs after SIGTERM */
#define SD_B_KILL_MS   1000     /* ... and after SIGKILL */
#define SD_B_SETTLE_MS 1200     /* step b: the session manager's own save, 1 s after an app ends */
#define SD_C_MS      10000
#define SD_D_MS      10000
#define SD_E_MS      10000
#define SD_SESSION_FILE  "/var/lib/devios/session.json"     /* the SESS_FILE */
#define SD_RECORD        "/var/lib/devios/shutdown"

int  intro_shutdown_show(int reboot);           /* intro.c: 0, or -1 (no screen) */
/* intro.ko (machine-color): a frame of the animated shutdown, found with mod_symbol; 0, or -1 (the still goes on) */
typedef int (*sd_anim_fn)(uint32_t t, uint32_t total, int level, int reboot);
static sd_anim_fn sd_anim;
/* nvidia-heads.ko (docs/multi-monitor.md): the monitors on its other heads fade with the screen (the same brightness at each
 * frame; -1: the power-off did not happen), found with mod_symbol; without it the kernel's screen is the only one */
typedef void (*sd_heads_fn)(int level);
static sd_heads_fn sd_heads;
void intro_shutdown_level(int k);               /* brightness 0..4096 */
void intro_shutdown_end(void);
int  upd_enter(void);                           /* updhook.c: the updater's one-operation lock */
void upd_leave(void);
int  handover_active(void);                     /* handover.c: this core came from a core swap */
void bootslot_shutdown(void);                   /* updhook.c */

static volatile int power_reboot_req;
static int power_timer;

/* the safe shutdown's state (pw_run, its helper and the fade task) */
static volatile int sd_steps_done, sd_fade_on, sd_black;
static volatile int sd_job_done[3], sd_job_rc[3];
static uint64_t sd_t0;
static uint32_t sd_total, sd_fade;
static int sd_upd_held, sd_disk_root;
static char sd_bad[96];                         /* the first step that was not clean */

static void power_now(int reboot)
{
    if (reboot)
        power_reboot();
    pw_off();
}

static void power_late(void *arg)
{
    (void)arg;
    power_timer = 0;
    dbg_print("power: the shutdown screen is late, going on without it\n");
    power_now(power_reboot_req);
}

static void sd_fail(char step, const char *what)
{
    klog(KLOG_ERR, "power: step %c: %s", step, what);
    if (!sd_bad[0])
        ksnprintf(sd_bad, sizeof sd_bad, "step %c: %s", step, what);
}

/* 1 when / is a disk file system that is written (an installed DeviOS) */
static int sd_root_on_disk(void)
{
    struct vfs_mountinfo *mi = kmalloc(16 * sizeof *mi);
    int n = mi ? vfs_mounts(mi, 16) : 0, on = 0;
    for (int i = 0; i < n && i < 16; i++)
        if (!strcmp(mi[i].target, "/"))
            on = (!strcmp(mi[i].fstype, "xfs") || !strcmp(mi[i].fstype, "ext4")) && !(mi[i].flags & VFS_MNT_RDONLY);
    kmfree(mi);
    return on;
}

static int sd_write_file(const char *path, const void *data, size_t len)
{
    char tmp[64];
    ksnprintf(tmp, sizeof tmp, "%s.tmp", path);
    vfs_mkdir_p("/var/lib/devios", 0755);
    int e = vfs_write_all(tmp, data, len);
    if (!e)
        e = vfs_rename(tmp, path);
    return e;
}

static void sd_record(const char *what)
{
    char b[128];
    int n = ksnprintf(b, sizeof b, "%s\n", what);
    int e = sd_write_file(SD_RECORD, b, (size_t)n);
    if (e)
        klog(KLOG_WARN, "power: could not record the shutdown: %s", kstrerror(e));
}

/* the screen: brightness for time t (ms since the sound started).  Animated (intro.ko), the story darkens by itself:
 * full until 85 % of the plan, then to black at its end */
static int sd_curve(uint32_t t)
{
    uint32_t hold = sd_anim ? sd_total * 85 / 100 : sd_total - sd_fade;
    if (sd_anim && t >= hold && t < sd_total) {
        int u = (int)((uint64_t)(t - hold) * 1024 / (sd_total - hold));
        int s = (int)(((int64_t)u * u * (3 * 1024 - 2 * u)) >> 20);
        return (1024 - s) * 4;
    }
    if (t < hold)
        return 4096;
    if (t >= sd_total || !sd_fade)
        return 0;
    int u = (int)((uint64_t)(t - hold) * 1024 / sd_fade);
    int s = (int)(((int64_t)u * u * (3 * 1024 - 2 * u)) >> 20);
    return (1024 - s) * 4;
}

static void power_fade_task(void *arg)
{
    (void)arg;
    uint64_t tdone = 0, tend = 0;
    int frames = 0, k = 4096, tail = 0;
    for (;;) {
        uint64_t now = clock_ms();
        uint32_t t = (uint32_t)(now - sd_t0);
        int c = sd_curve(t);
        if (!sd_steps_done) {
            if (c < SD_FLOOR)
                c = SD_FLOOR;
        } else {
            if (!tdone) {
                tdone = now;
                tail = k <= SD_FLOOR && c < k;  /* the floor held it: fade on from there */
                tend = sd_t0 + sd_total;
                if (tend < now + SD_TAIL_MS)
                    tend = now + SD_TAIL_MS;
            }
            if (tail) {
                int u = now >= tend ? 1024 : (int)((now - tdone) * 1024 / (tend - tdone));
                int s = (int)(((int64_t)u * u * (3 * 1024 - 2 * u)) >> 20);
                c = (int)((int64_t)SD_FLOOR * (1024 - s) >> 10);
            }
        }
        if (sd_anim) {                          /* every frame: the story moves; a failed one gives the still back */
            if (sd_anim(t, sd_total, c, power_reboot_req)) {
                sd_anim = 0;
                intro_shutdown_level(c);
            }
            frames++;
        } else if (c != k || frames == 0) {
            intro_shutdown_level(c);
            frames++;
        }
        if (sd_heads)
            sd_heads(c);                        /* the other monitors with it */
        k = c;
        if (k == 0)
            break;
        uint32_t spent = (uint32_t)(clock_ms() - now);
        if (sd_anim)                            /* about 60 a second; a slow machine draws at most every other moment */
            task_sleep_ms(spent < 16 ? 16 - spent : smp_cpus() > 2 ? 2 : spent);
        else
            task_sleep_ms(k == 4096 ? 20 : spent < 16 ? 16 - spent : 1);
    }
    klog(KLOG_INFO, "power: shutdown screen black at %u ms, %d frames", (unsigned)(clock_ms() - sd_t0), frames);
    sd_black = 1;
}

/* ---- step a: no new work; an update that is applying finishes first */
static void sd_step_a(void)
{
    uint64_t t0 = clock_ms();
    int said = 0;
    struct upd_status *u = kmalloc(sizeof *u);
    for (;;) {
        if (upd_enter() == 0) {
            sd_upd_held = 1;
            break;
        }
        int applying = 1;
        if (u) {
            upd_get_status(u);
            applying = u->state == UPD_APPLYING;
        }
        uint32_t t = (uint32_t)(clock_ms() - t0);
        if (!said) {
            klog(KLOG_NOTICE, "power: step a: waiting for the update (%s)", applying ? "applying" : "checking, downloading or building");
            said = 1;
        }
        if (applying && t >= SD_A_APPLY_MS) {
            sd_fail('a', "timed out: an update was still applying after 60 s");
            break;
        }
        if (!applying && t >= SD_A_OTHER_MS) {
            klog(KLOG_NOTICE, "power: step a: an update check or download is left behind (it starts again later)");
            break;
        }
        task_sleep_ms(50);
    }
    kmfree(u);
    klog(KLOG_INFO, "power: step a: no new programs or updates (%u ms)", (unsigned)(clock_ms() - t0));
}

/* ---- step b: the apps save and close */
#define SD_PMAX 96
/* shutdown-sound ("what happened to the startup sound and shutdown?"): dv-sound plays the shutdown sound, and
 * step b ended it with every other program: on the test PC (no apps open) 87 ms into the 2.4 s sound.  What it had mixed ahead
 * might play on, but that is a guess on every output (a USB headset's ring, a side ring); so dv-sound is left alone until the
 * sound has ended (sd_spare), and ended after that, last of the programs.  The shutdown waits for the sound's end anyway (f). */
static int sd_spare, sd_heard;
static int sd_signal_programs(int sig, int *left)
{
    struct proc_info *pi = kmalloc(SD_PMAX * sizeof *pi);
    if (!pi)
        return 0;
    int n = proc_list(pi, SD_PMAX), k = 0;
    for (int i = 0; i < n && i < SD_PMAX; i++) {
        if (!pi[i].ring3 || pi[i].pid <= 1 || pi[i].state == 'Z' || pi[i].pid == sd_spare)
            continue;
        if (sig)
            proc_kill(pi[i].pid, sig);
        k++;
    }
    kmfree(pi);
    if (left)
        *left = k;
    return k;
}

static void sd_wait_programs(uint32_t cap)
{
    uint64_t t0 = clock_ms();
    int left = 0;
    while (sd_signal_programs(0, &left) > 0 && clock_ms() - t0 < cap)
        task_sleep_ms(20);
}

static void sd_step_b(int reboot)
{
    uint64_t t0 = clock_ms();
    int napps = session_prepare_all(reboot ? SESS_WHY_RESTART : SESS_WHY_LOGOUT);
    while (session_pending() > 0 && clock_ms() - t0 < 2000u * (uint64_t)(napps + 1) && clock_ms() - t0 < SD_B_PREP_MS)
        task_sleep_ms(20);
    uint32_t tprep = (uint32_t)(clock_ms() - t0);
    char *rec = kmalloc(32768);
    int rl = rec ? session_record(rec, 32768) : -ENOMEM;
    uint64_t t1 = clock_ms();
    session_end_all();
    while (session_pending() > 0 && clock_ms() - t1 < SD_B_END_MS)
        task_sleep_ms(20);
    int stuck_apps = session_pending();
    uint64_t gone = clock_ms();
    int (*mixer_pid)(void) = sd_heard ? (int (*)(void))(uintptr_t)mod_symbol("sound_mixer_pid") : 0;
    sd_spare = mixer_pid && clock_ms() - sd_t0 < sd_total ? mixer_pid() : 0;    /* shutdown-sound: dv-sound last, after its sound */
    int nterm = sd_signal_programs(SIGTERM, 0), nkill = 0, left = 0;
    if (nterm) {
        sd_wait_programs(SD_B_TERM_MS);
        nkill = sd_signal_programs(SIGKILL, 0);
        if (nkill)
            sd_wait_programs(SD_B_KILL_MS);
        sd_signal_programs(0, &left);
    }
    if (sd_spare) {
        uint64_t end = (uint64_t)sd_total + 100;        /* the sound's end and what the codec still holds */
        while (clock_ms() - sd_t0 < end)
            task_sleep_ms(10);
        klog(KLOG_INFO, "power: step b: the shutdown sound has played (%u ms): dv-sound ends now", (unsigned)(clock_ms() - sd_t0));
        sd_spare = 0;
        int n = sd_signal_programs(SIGTERM, 0);
        nterm += n;
        if (n) {
            sd_wait_programs(SD_B_TERM_MS);
            n = sd_signal_programs(SIGKILL, 0);
            nkill += n;
            if (n)
                sd_wait_programs(SD_B_KILL_MS);
        }
        sd_signal_programs(0, &left);
    }
    if (napps)
        while (clock_ms() - gone < SD_B_SETTLE_MS)
            task_sleep_ms(20);
    if (sd_disk_root && rl > 0 && rl < 32768) {
        int e = sd_write_file(SD_SESSION_FILE, rec, (size_t)rl);
        if (e)
            klog(KLOG_WARN, "power: step b: the session record was not written: %s", kstrerror(e));
    }
    kmfree(rec);
    klog(KLOG_INFO, "power: step b: %d apps saved (%u ms) and closed, %d other programs ended (%d killed), in %u ms",
         napps, (unsigned)tprep, nterm, nkill, (unsigned)(clock_ms() - t0));
    if (stuck_apps || left) {
        char b[80];
        ksnprintf(b, sizeof b, "timed out: %d programs would not end", stuck_apps + left);
        sd_fail('b', b);
    }
}

/* ---- steps c, d, e: in a helper task each, with a cap */
static int sd_flush_disks(void)
{
    int rc = 0, n = 0;
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if (!d || d->parent || !(d->flags & BLK_WRITABLE) || !d->ops || !d->ops->flush)
            continue;
        uint64_t t = clock_ms();
        int r = blk_flush(d);
        klog(KLOG_INFO, "power: step d: %s write cache flushed in %u ms%s%s", d->name, (unsigned)(clock_ms() - t),
             r ? ": " : "", r ? kstrerror(r) : "");
        if (r && !rc)
            rc = r;
        n++;
    }
    if (!n)
        klog(KLOG_INFO, "power: step d: no disk is written (nothing to flush)");
    return rc;
}

static int sd_clean(void)
{
    if (sd_disk_root) {
        char b[128];
        if (sd_bad[0])
            ksnprintf(b, sizeof b, "not clean (%s)", sd_bad);
        else
            ksnprintf(b, sizeof b, "clean %s", power_reboot_req ? "restart" : "power off");
        sd_record(b);
    }
    int rc = vfs_freeze_all(0);
    if (rc) {
        if (sd_disk_root)
            sd_record("not clean (step e: a file system did not sync)");
        vfs_freeze_all(1);
    }
    return rc;
}

static void sd_job(void *arg)
{
    int i = (int)(uintptr_t)arg;
    int rc = i == 0 ? vfs_sync() : i == 1 ? sd_flush_disks() : sd_clean();
    sd_job_rc[i] = rc;
    sd_job_done[i] = 1;
}

static void sd_step(int i, uint32_t cap, const char *what)
{
    char step = (char)('c' + i), b[80];
    uint64_t t0 = clock_ms();
    sd_job_done[i] = 0;
    sd_job_rc[i] = 0;
    if (task_spawn("power-step", sd_job, (void *)(uintptr_t)i, 0) < 0)
        sd_job((void *)(uintptr_t)i);
    while (!sd_job_done[i] && clock_ms() - t0 < cap)
        task_sleep_ms(5);
    uint32_t t = (uint32_t)(clock_ms() - t0);
    if (!sd_job_done[i]) {
        ksnprintf(b, sizeof b, "timed out after %u ms (%s)", (unsigned)t, what);
        sd_fail(step, b);
        return;
    }
    if (sd_job_rc[i]) {
        ksnprintf(b, sizeof b, "%s failed: %s", what, kstrerror(sd_job_rc[i]));
        sd_fail(step, b);
        return;
    }
    klog(KLOG_INFO, "power: step %c: %s in %u ms", step, what, (unsigned)t);
}

/* ---- virtual machines first ----
 * A virtual machine that runs is a computer of its own, with open files and databases: step b would pull its plug.
 * So the request is put off: pw_run answers "the machine goes on" (devhook.c: programs may start again, the desktop
 * stays), /usr/bin/dv-vm (user/vm/vm_off.c, package app-vm) presses the machines' power buttons, shows what DeviOS waits
 * for and ends when they are off, or when the owner does not want to wait, or after 90 s; then the request comes again
 * and goes through.  Every way of turning off or restarting ends in pw_run, so it holds for all of them.  With no
 * QEMU running it costs one look at the list of programs.  Not waited for: a computer that is about to overheat. */
#define VW_PROG    "/usr/bin/dv-vm"
#define VW_CAP_MS  150000                       /* it ends by itself before that; a request must not be lost if it hangs */
#define VW_NPROC   512
#define VW_HOT_MC  95000
int  thermal_last_mc(void);                     /* fanguard.c */
int  power_stopping(void);                      /* devhook.c */
static volatile int vw_on, vw_go, vw_reboot;    /* it waits; the next request goes through; what was asked for last */

/* does a virtual machine run?  devupd.c asks too (mod_symbol): the quick core swap would cut it off as well */
int power_machines(void);
int power_machines(void)
{
    struct proc_info *pi = kmalloc(VW_NPROC * sizeof *pi);
    int n = pi ? proc_list(pi, VW_NPROC) : 0, k = 0;
    for (int i = 0; i < n && i < VW_NPROC; i++)
        k += pi[i].ring3 && pi[i].state != 'Z' && strstr(pi[i].name, "qemu-system") != 0;
    kmfree(pi);
    return k;
}

static void vw_task(void *arg)
{
    static char *const envp[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", "XDG_RUNTIME_DIR=/run/user/0", "WAYLAND_DISPLAY=wayland-0", 0 };
    char *argv[] = { "dv-vm", "before-off", vw_reboot ? "restart" : "off", 0 };
    struct proc_spawn_opts o;
    uint64_t t0 = clock_ms();
    int pid, st = 0, r = 0;
    (void)arg;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.cwd = "/";
    o.flags = PROC_SPAWN_NO_TTY;
    while (power_stopping() && clock_ms() - t0 < 2000) task_sleep_ms(5);        /* pw_run's answer is still on its way */
    pid = proc_spawn(VW_PROG, argv, envp, &o);
    if (pid > 0) {
        while (!(r = proc_exit_status(pid, &st)) && clock_ms() - t0 < VW_CAP_MS) task_sleep_ms(50);
        if (!r) proc_kill(pid, SIGKILL);
        else if (r > 0) proc_reap(pid);
    }
    int code = pid <= 0 ? -1 : !r ? -2 : PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : -3;
    klog(code ? KLOG_WARN : KLOG_NOTICE, "power: the virtual machines had %u ms: %s, %d still on", (unsigned)(clock_ms() - t0),
         !code ? "they shut down" : code == 3 ? "the owner did not wait" : code == 4 ? "longer is not waited" : code == -1 ? "dv-vm did not start" :
         code == -2 ? "dv-vm hung" : "dv-vm failed", power_machines());
    vw_go = 1;
    vw_on = 0;
    power_request(vw_reboot);
}

/* 1: the request waits for them */
static int vw_first(int reboot)
{
    struct vfs_stat st;
    if (vw_go) { vw_go = 0; return 0; }
    vw_reboot = reboot;
    if (vw_on) return 1;                        /* asked again while it waits: what was asked for last counts */
    if (!power_machines() || vfs_stat(VW_PROG, &st) || thermal_last_mc() >= VW_HOT_MC) return 0;
    vw_on = 1;
    if (mod_task_spawn(ac_self, "power-machines", vw_task, 0, 0) < 0) { vw_on = 0; return 0; }
    klog(KLOG_NOTICE, "power: %s waits for the virtual machines", reboot ? "the restart" : "power off");
    return 1;
}

/* devhook.c's task "power" calls it.  It returns only when the machine did not go off: 0, all is as before */
static int pw_run(int reboot)
{
    if (vw_first(reboot)) return 0;
    power_reboot_req = reboot;
    klog(KLOG_NOTICE, "power: %s: the safe shutdown starts", reboot ? "restart" : "power off");
    bootslot_shutdown();                        /* a new core on its try that ran this far confirms */
    sd_bad[0] = 0;
    sd_steps_done = sd_black = 0;
    int shown = intro_shutdown_show(reboot) == 0;
    sd_anim = shown ? (sd_anim_fn)(uintptr_t)mod_symbol("intro_sd_frame") : 0;
    sd_heads = shown ? (sd_heads_fn)(uintptr_t)mod_symbol("nvheads_shutdown_level") : 0;
    if (sd_heads)
        sd_heads(4096);                         /* the desktop stops on the other monitors too, as on this one */
    uint32_t total = sound_start_shutdown();
    sd_t0 = clock_ms();
    int heard = total > 0;
    sd_heard = heard;
    if (!heard)
        total = shown ? SD_QUIET_MS : 0;
    if (total > SD_MAX_MS)
        total = SD_MAX_MS;
    sd_total = total;
    sd_fade = total < SD_FADE_MS * 3 / 2 ? total * 2 / 3 : SD_FADE_MS;
    sd_fade_on = shown && task_spawn("power-fade", power_fade_task, 0, 0) >= 0;
    if (shown)
        klog(KLOG_INFO, "power: shutdown screen up, the sound ends in %u ms (fade %u)%s", (unsigned)total,
             (unsigned)sd_fade, heard ? "" : ", no sound");

    sd_disk_root = sd_root_on_disk();
    sd_step_a();
    sd_step_b(reboot);
    {   /* nvidia-heads (docs/multi-monitor.md): its "the last start did not last" mark is for a start that hung; a stop in order
         * while its heads are up (/dev/nvheads there) is not one, so stage 2 comes back on the next start by itself */
        struct vfs_stat hs;
        if (!vfs_stat("/dev/nvheads", &hs) && !vfs_unlink("/var/lib/devios/nvidia-heads.start"))
            klog(KLOG_INFO, "power: the monitors' start mark cleared (a stop in order)");
    }
    sd_step(0, SD_C_MS, "file systems synced");
    sd_step(1, SD_D_MS, "disk write caches flushed");
    sd_step(2, SD_E_MS, "file systems clean and read-only");
    sd_steps_done = 1;
    uint32_t t = (uint32_t)(clock_ms() - sd_t0);
    klog(KLOG_NOTICE, "power: steps a-e done at %u ms: %s", (unsigned)t, sd_bad[0] ? "NOT clean" : "clean");

    /* f: only now the backstop, then wait for the sound's end and black */
    uint32_t left = t < total ? total - t : 0;
    power_timer = ktimer_start(left + SD_TAIL_MS + SD_SLACK_MS, power_late, 0);
    while (clock_ms() - sd_t0 < total || (sd_fade_on && !sd_black))
        task_sleep_ms(10);
    if (heard)
        task_sleep_ms(100);                     /* what the codec still holds */
    if (power_timer)
        ktimer_cancel(power_timer);
    power_timer = 0;
    void (*drives)(void) = (void (*)(void))(uintptr_t)mod_symbol("nvme_power_off");    /* nvme.ko: its drives hear of it */
    if (drives)
        drives();
    power_now(reboot);
    dbg_print("power: power off failed, still running\n");
    vfs_thaw_all();
    if (sd_upd_held)
        upd_leave();
    sd_upd_held = 0;
    if (sd_heads)
        sd_heads(-1);
    sd_heads = 0;
    intro_shutdown_end();
    return 0;
}

/* the next boot: what the last shutdown left in /var/lib/devios/shutdown
 * (acpi.ko's first start; the log line goes to the log), then "running" there,
 * which a power cut, a crash or a panic leaves behind */
static void power_last_shutdown(void)
{
    if (!sd_root_on_disk()) {
        klog(KLOG_INFO, "power: last shutdown: not recorded (the root is not a disk that is written)");
        return;
    }
    if (handover_active()) {
        klog(KLOG_NOTICE, "power: last shutdown: none (a core swap: this core took over the running system)");
        return;
    }
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all(SD_RECORD, &data, &len, 1024) || !data) {
        klog(KLOG_NOTICE, "power: last shutdown: unknown (no record yet)");
    } else {
        char b[128];
        size_t n = len < sizeof b - 1 ? len : sizeof b - 1;
        memcpy(b, data, n);
        b[n] = 0;
        for (size_t i = 0; i < n; i++)
            if (b[i] == '\n' || b[i] == '\r') { b[i] = 0; break; }
        if (!strncmp(b, "clean ", 6))
            klog(KLOG_NOTICE, "power: last shutdown: clean (%s)", b + 6);
        else if (!strncmp(b, "running", 7))
            klog(KLOG_WARN, "power: last shutdown: not clean (the safe shutdown did not run to its end: a power cut, a crash, a panic or a forced restart)");
        else
            klog(KLOG_WARN, "power: last shutdown: %s", b);
    }
    kmfree(data);
    sd_record("running");
    vfs_sync();
}

/* ---- the power button ----
 * ACPI's fixed-feature power button: the chipset sets PWRBTN_STS (bit 8 of
 * the PM1 status register) when it is pressed.  A poller looks every
 * 100 ms, clears the bit and calls power_request(0).  The bit is cleared at
 * start-up first (the press that turned the machine on); if it will not
 * clear, or the FADT says the button is a control-method one, there is no
 * button.  QEMU sets the bit only while PWRBTN_EN is set, so in a virtual
 * machine the enable bit is set too (its SCI, IRQ 9, stays masked); on real
 * hardware the enable bits stay as the firmware left them. */
static uint16_t pm1_sts;
static uint64_t button_next;

static int power_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (!pm1_sts || now < button_next)
        return 0;
    button_next = now + 100;
    if (!(inw(pm1_sts) & 0x100))
        return 0;
    outw(pm1_sts, 0x100);
    klog(KLOG_NOTICE, "power: the power button");
    power_request(0);
    return 0;
}

static void button_init(void)
{
    const volatile uint8_t *facp = find_table("FACP");
    if (!facp || rd32(facp + 4) < 116) return;
    uint32_t evt = rd32(facp + 56), flags = rd32(facp + 112);
    uint8_t len = facp[88];
    /* laptop-cap: whether the firmware handed over in ACPI mode (PM1a control's SCI_EN).  Read only. */
    uint32_t cnt = rd32(facp + 64), smi = rd32(facp + 48);
    if (cnt && cnt <= 0xFFFF) {
        uint16_t c = inw((uint16_t)cnt);
        klog(KLOG_INFO, "power: ACPI mode %s at the start (PM1a control %04x at %x; SMI_CMD %x, ACPI_ENABLE %02x)",
             c & 1 ? "on" : "off (no ACPI OS as far as the firmware knows)", c, cnt, smi, facp[52]);
    }
    if (!evt || evt > 0xFFFF || len < 4 || (flags & (1u << 4))) {
        klog(KLOG_INFO, "power: no fixed power button (PM1 events %x, flags %x)", evt, flags);
        return;
    }
    uint16_t sts = (uint16_t)evt, en = (uint16_t)(evt + len / 2);
    pw_state_log(facp, "at start");
    outw(sts, 0x100);
    if (inw(sts) & 0x100) {
        klog(KLOG_INFO, "power: the power button's status will not clear; no button");
        return;
    }
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (c & (1u << 31))
        outw(en, (uint16_t)(inw(en) | 0x100));
    pm1_sts = sts;
    klog(KLOG_INFO, "power: power button at port %x%s", (unsigned)sts, c & (1u << 31) ? " (enabled: virtual machine)" : "");
}
