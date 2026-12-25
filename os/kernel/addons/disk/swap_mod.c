/* swap_mod.c -- THE MODULE swap (swap.ko, package mod-swap): paging
 * out program memory, kswapd, the low-memory warning and the out-of-memory
 * killer (swap.c), out of the core.  vm.c calls the core's hooks (devhook.c);
 * without this module a machine whose RAM is full drops file pages and then
 * says "out of memory" to the program that asks for more.
 *
 * MOD_F_LIVE: swapped pages, a swap-in that waits for the disk and kswapd
 * belong to running programs, so a new version takes over with the running
 * one's data.  Raise state_version when struct sw or swext changes: that
 * version then waits for the next start.
 *
 * What moves pages (vm.c's calls, kswapd, swapoff) runs outside the module
 * guard: a crash there is a kernel panic, as when this was in the core.  A
 * crash anywhere else (swapon) only restarts the module; it holds no lock. */
#if defined(__GNUC__) && !defined(__DEVIOS_CC__)
/* gcc otherwise reads lock-protected statics before it takes the lock (as linux_mod.c) */
#pragma GCC optimize("no-ipa-reference", "no-ipa-modref")
#endif
#include "swap.c"
#include "module.h"
#include "modlive.h"

static const struct swap_ops swap_ko_ops = {
    .version = DEVHOOK_VERSION, .size = sizeof(struct swap_ops),
    .reclaim = swap_reclaim, .exhausted = swap_exhausted, .free_slot = swap_free_slot, .dup_slot = swap_dup_slot,
    .in = swap_in, .wait_io = swap_wait_io, .kick = swap_kick, .totals = swap_totals, .oom = oom_kill,
};

static struct ptext_file swaps_file, memstat_file;

static int sw_init(struct module *self)
{
    int rc = devhook_set(DEVHOOK_SWAP, self, &swap_ko_ops);
    if (rc) return rc;
    /* set here, not in the declaration: a reload keeps the variables of the version before */
    swaps_file = (struct ptext_file){ "/proc/swaps", swaps_text, swaps_cmd, 1, 0 };
    memstat_file = (struct ptext_file){ "/proc/memstat", memstat_text, memstat_cmd, 0, 0 };
    ptext_add(&swaps_file, self);
    ptext_add(&memstat_file, self);
    mod_poller_add(self, kpoll, 0);
    /* a reload: the kswapd of the version before ends (kswapd_gen), its swap area stays on */
    task_spawn("kswapd", kswapd, (void *)(uintptr_t)++kswapd_gen, 32768);
    if (!mod_live_reason(self)) task_spawn("swapboot", swap_boot, 0, 16384);
    return 0;
}

/* modunload: only while no swap area is on */
static int sw_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    if (reload || !sw_on) return 0;
    strlcpy(msg, "swap is on (swapoff -a first)", (size_t)cap);
    return -EBUSY;
}
static void sw_exit(struct module *self, int handover)
{
    (void)self;
    if (handover) return;
    devhook_set(DEVHOOK_SWAP, self, 0);
    kswapd_gen++;
}
static const struct mod_hook sw_hooks[] = { { "busy", (const void *)sw_busy }, { 0, 0 } };

#ifndef SWAPKO_VERSION
#define SWAPKO_VERSION "1.0"             /* test builds: -DSWAPKO_VERSION='"1.1"' */
#endif
MOD_INFO_BEGIN("swap", SWAPKO_VERSION, "Swap, the low-memory warning and the out-of-memory killer")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = sw_init,
    .exit = sw_exit,
    .hooks = sw_hooks,
MOD_INFO_END
