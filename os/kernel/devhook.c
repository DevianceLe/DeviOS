/* devhook.c -- the core's side of swap.ko, sound.ko and acpi.ko
 * (devhook.h has the design and what happens without them).  power_reboot is
 * the core's own: a restart needs no module. */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "io.h"
#include "clock.h"
#include "task.h"
#include "module.h"
#include "modlive.h"
#include "uproc.h"
#include "vfs.h"
#include "blk.h"
#include "proc.h"
#include "net.h"
#include "sound.h"
#include "hda.h"
#include "trywd.h"
#include "fanguard.h"
#include "devhook.h"

static const struct swap_ops *swo;
static const struct sound_ops *sno;
static const struct power_ops *pwo;
static struct module *pwo_mod;

/* modlive.h: > 0 = in use, so a version whose kept data changed shape waits for the next start */
static int swap_busy(char *msg, int cap)
{
    uint64_t t, f;
    swap_totals(&t, &f);
    strlcpy(msg, "swap is on", (size_t)cap);
    return t != 0;
}
static int always_busy(char *msg, int cap) { strlcpy(msg, "the system uses it", (size_t)cap); return 1; }
static const struct mod_live_ops live_swap = { 0, 0, swap_busy }, live_other = { 0, 0, always_busy };

int power_stopping(void);
static volatile int power_going;             /* 1 a restart, 2 a power off */

/* acpi.ko went away (its struct module is freed next) */
static void acpi_gone(struct module *m, int handover)
{
    (void)handover;
    if (!m || m != pwo_mod) return;
    pwo = 0;
    pwo_mod = 0;
}

int devhook_set(int which, struct module *self, const void *ops)
{
    static const uint16_t size[3] = { sizeof(struct swap_ops), sizeof(struct sound_ops), sizeof(struct power_ops) };
    static int hooked;
    const struct { uint32_t version, size; } *h = ops;
    if (h && (h->version != DEVHOOK_VERSION || h->size != size[which])) {
        klog(KLOG_ERR, "module: %s speaks version %u to this core's %u: not used", mod_name(self), h->version, DEVHOOK_VERSION);
        return -EPROTO;
    }
    if (which == DEVHOOK_SWAP) swo = ops;
    else if (which == DEVHOOK_SOUND) sno = ops;
    else {
        pwo = ops;
        pwo_mod = ops ? self : 0;
        if (!hooked) hooked = mod_on_gone(acpi_gone) == 0;
    }
    return ops ? mod_live_register(mod_name(self), which == DEVHOOK_SWAP ? &live_swap : &live_other) : 0;
}

/* --------------------------------------------------------------- swap.ko */
int swap_reclaim(int want)
{
    if (swo) return swo->reclaim(want);
    if (task_in_main()) return 0;
    int n = vm_drop_file(want, 0);           /* no swap: only what can be read again from its file */
    return n < want ? n + vm_drop_file(want - n, 1) : n;
}
int  swap_exhausted(void) { return swo ? swo->exhausted() : 1; }
void swap_free_slot(uint64_t slot) { if (swo) swo->free_slot(slot); }
void swap_dup_slot(uint64_t slot) { if (swo) swo->dup_slot(slot); }
int  swap_in(struct mm *mm, uint64_t va) { return swo ? swo->in(mm, va) : -EIO; }
void swap_wait_io(void) { if (swo) swo->wait_io(); else if (!task_in_main()) task_sleep_ms(1); }
void swap_kick(void) { if (swo) swo->kick(); }
void swap_totals(uint64_t *total, uint64_t *fr) { *total = *fr = 0; if (swo) swo->totals(total, fr); }
void oom_kill(void) { if (swo) swo->oom(); }

/* -------------------------------------------------------------- sound.ko */
#define VOID(name, op, args, call) void name args { if (sno) sno->op call; }
#define RET(type, name, op, args, call, none) type name args { return sno ? sno->op call : (type)(none); }
RET(int, sound_ready, ready, (void), (), 0)
RET(int, sound_startup, startup, (void), (), 0)
VOID(sound_play_event, play_event, (int ev), (ev))
RET(uint32_t, sound_start_shutdown, start_shutdown, (void), (), 0)
RET(int, sound_volume, volume, (void), (), 0)
VOID(sound_set_volume, set_volume, (int pct), (pct))
RET(int, sound_muted, muted, (void), (), 0)
VOID(sound_set_mute, set_mute, (int on), (on))
RET(int16_t *, sound_dma_ring, dma_ring, (void), (), 0)
RET(int, sound_attach, attach, (const struct sound_drv *d, struct module *owner, int resumed), (d, owner, resumed), -ENODEV)
VOID(sound_detach, detach, (const struct sound_drv *d), (d))

/* --------------------------------------------------------------- acpi.ko */
/* proc.c, svc.c: no new programs while this is not 0 */
int  power_stopping(void) { return power_going; }
static int off_now(void) { return pwo ? (int)mod_call(pwo_mod, (const void *)(uintptr_t)pwo->off, 0, 0, 0, 0) : -ENODEV; }
void power_off(void) { off_now(); }

/* the reset as the computer's own ACPI table (FADT) names it: an I/O port and a value.  First of all ways, as in Linux:
 * on the test PC (Intel's 300 series) the 8042's pulse leaves the computer standing */
const volatile uint8_t *smp_acpi_table(const char *sig);                        /* smp.c */
void acpi_reset(void)
{
    const volatile uint8_t *t = smp_acpi_table("FACP");
    if (!t || (t[4] | t[5] << 8) < 129 || !(t[113] & 4) || t[116] != 1) return; /* RESET_REG_SUP; an I/O port */
    uint32_t port = t[120] | t[121] << 8 | t[122] << 16;
    if (!port || port > 0xFFFF) return;
    outb((uint16_t)port, t[128]);
}

void power_reboot(void)
{
    fanguard_restore("reset", 1);
    dbg_print("power: reboot\n");
    trywd_off(0);                             /* no NMI timer into the firmware */
    acpi_reset();
    delay_us(200000);
    for (int t = 0; t < 1000 && (inb(0x64) & 0x02); t++) delay_us(10);
    outb(0x64, 0xFE);                         /* 8042: pulse the reset line */
    delay_us(200000);
    outb(0xCF9, 0x02);                        /* PCI reset control: full reset */
    delay_us(10);
    outb(0xCF9, 0x06);
    delay_us(200000);
    struct { uint16_t lim; uint64_t base; } __attribute__((packed)) idt0 = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" :: "m"(idt0));   /* triple fault */
    for (;;) __asm__ volatile ("hlt");
}

int intro_status(const char *head, const char *line, int permille);      /* intro.c */

/* the shutdown without acpi.ko (had: it was there, and a crash ended its own way): the programs end, the files are on
 * the disks */
static void plain_stop(int reboot, int had)
{
    klog(KLOG_WARN, "power: the module acpi %s: a plain %s", had ? "did not finish" : "is not there", reboot ? "restart" : "stop");
    intro_status(reboot ? "Restarting" : "Powering Off", "The programs end, the files go to the disk.", -1);
    vfs_sync();
    for (int sig = SIGTERM; sig; sig = sig == SIGTERM ? SIGKILL : 0) {
        struct proc_info *pi = kmalloc(96 * sizeof *pi);
        int n = pi ? proc_list(pi, 96) : 0;
        for (int i = 0; i < n && i < 96; i++)
            if (pi[i].ring3 && pi[i].pid > 1 && pi[i].state != 'Z') proc_kill(pi[i].pid, sig);
        kmfree(pi);
        if (n) task_sleep_ms(1000);
    }
    int rc = vfs_freeze_all(1);
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if (d && !d->parent && (d->flags & BLK_WRITABLE) && d->ops && d->ops->flush) blk_flush(d);
    }
    klog(KLOG_NOTICE, "power: the files are on the disks (%s)", rc ? kstrerror(rc) : "clean");
    if (reboot) power_reboot();
    for (int i = 0; off_now() == -ENODEV && had && i < 30; i++) task_sleep_ms(100);    /* it is back a second after a crash */
    intro_status("You can switch the computer off now", "Hold the power button for a few seconds.", -1);
}

/* The task is the core's, not acpi.ko's: whatever crashes in there (also another module it calls), the call
 * comes back here and the machine still goes off. */
static void power_main(void *arg)
{
    (void)arg;
    int reboot = power_going == 1, had = pwo != 0;
    if (had && !(int)mod_call(pwo_mod, (const void *)(uintptr_t)pwo->run, reboot, 0, 0, 0)) power_going = 0;
    else plain_stop(reboot, had);
}

/* the user turned the machine off or restarted it (power.c has the safe shutdown);
 * safe to call from task 0; a second request while one runs is ignored */
void power_request(int reboot)
{
    if (power_going) return;
    power_going = reboot ? 1 : 2;
    fanguard_restore(reboot ? "restart" : "shutdown", 0);
    if (task_spawn("power", power_main, 0, 0) < 0) plain_stop(reboot, 0);
}
