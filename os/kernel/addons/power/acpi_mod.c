/* acpi_mod.c -- THE MODULE acpi (acpi.ko, package mod-acpi): what
 * the machine's power needs beyond the reset, out of the core.  One
 * translation unit:
 *   aml.c     the AML interpreter (aml.h), for what Linux runs before S5
 *   power.c   ACPI S5, the safe shutdown with its screen and sound, the
 *             record of the last shutdown, the power button; it includes
 *   s5prep.c  _TTS, _PTS and the network cards' _PRW before S5, the boot check
 *   powerd.c  /dev/dvpower and /proc/powerplan for the ring-3 daemon dv-power,
 *             its supervision
 *   osmode.c  the OS mode (acpi.osmode=1, off by default): ACPI mode at the
 *             start, the embedded controller's _REG, _PSR and events
 * The core's side is devhook.c: power_request, power_reboot, and the plain
 * shutdown for a machine where this module is missing or crashed.
 *
 * MOD_F_LIVE: a new version takes over while dv-power has /dev/dvpower open.
 * The nodes are this module's (vfs_synth_node_mod): a crash in a call of theirs
 * is its own, and the next instance takes them over, open files too.  A shutdown runs in a task of the
 * core's inside the module's guard (devhook.c), so nothing replaces it then
 * and a crash ends in the core's plain shutdown.  Its helpers (the fade, the
 * steps) are plain tasks. */
#if defined(__GNUC__) && !defined(__DEVIOS_CC__)
/* gcc otherwise reads lock-protected statics before it takes the lock (as linux_mod.c) */
#pragma GCC optimize("no-ipa-reference", "no-ipa-modref")
#endif
#include "module.h"
#include "modlive.h"
static struct module *ac_self;
#define AML_WITH_EC 1               /* osmode.c: the embedded controller's space, Notify to the host; off unless set */
#define AML_WITH_NOTIFY 1
#include "aml.c"
#include "power.c"
#include "powerd.c"
#include "osmode.c"

static const struct power_ops acpi_ko_ops = {
    .version = DEVHOOK_VERSION, .size = sizeof(struct power_ops), .run = pw_run, .off = pw_off,
};

static int ac_init(struct module *self)
{
    int how = mod_live_reason(self);
    ac_self = self;
    if (how == 2) memset(&lk, 0, sizeof lk);
    int rc = devhook_set(DEVHOOK_POWER, self, &acpi_ko_ops);
    if (rc) return rc;
    mod_poller_add(self, power_poll, 0);
    mod_poller_add(self, pd_poll, 0);
    input_add_filter_mod(on_input, 0, self);
    if (!how) {                              /* fresh data: files open from another version are not for it */
        vfs_synth_remove(POWERD_DEV);
        vfs_synth_remove("/proc/powerplan");
    }
    vfs_synth_node_mod(POWERD_DEV, S_IFCHR | 0600, (10u << 8) | 212, &pd_ops, 0, self);
    vfs_synth_node_mod("/proc/powerplan", S_IFREG | 0644, 0, &pp_ops, 0, self);
    mod_task_spawn(self, "power-aml", s5_probe, 0, 0);     /* s5prep.c: what the power-off's AML will do, read-only */
    mod_poller_add(self, osm_poll, 0);                    /* osmode.c: nothing unless the OS mode is on */
    osm_init(how);
    if (how) return 0;
    last_in = clock_ms();
    power_last_shutdown();
    button_init();
    return 0;
}

/* modunload: never; dv-power holds its state, and the machine could not be switched off */
static int ac_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    if (reload && !vw_on) return 0;
    if (reload) { strlcpy(msg, "DeviOS is about to turn off and waits for a virtual machine", (size_t)cap); return -EBUSY; }
    strlcpy(msg, "the power button and the power daemon need it (modreload acpi swaps in another version)", (size_t)cap);
    return -EBUSY;
}
static const struct mod_hook ac_hooks[] = { { "busy", (const void *)ac_busy }, { 0, 0 } };

/* the sensors module (the taskbar's fan menu) */
MOD_EXPORT(powerd_post)
MOD_EXPORT(powerd_daemon_up)
MOD_EXPORT(power_machines)               /* devupd.c */
/* sensors.ko: around each of its own transactions with the embedded controller (osmode.c) */
MOD_EXPORT(acpi_ec_lock)
MOD_EXPORT(acpi_ec_unlock)

#ifndef ACPIKO_VERSION
#define ACPIKO_VERSION "1.0"             /* test builds: -DACPIKO_VERSION='"1.1"' */
#endif
MOD_INFO_BEGIN("acpi", ACPIKO_VERSION, "Power off, the safe shutdown, the button, the power daemon")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = ac_init,
    .hooks = ac_hooks,
MOD_INFO_END
