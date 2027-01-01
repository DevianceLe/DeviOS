/* linux_mod.c -- the Linux program layer as the module
 * linux.ko (package sys-linux).  uxmod.h has the design.
 *
 * One translation unit: linux.c (the Linux system calls, signals, futexes,
 * mmap and the file page cache, clone/exec/wait, /proc), linux_fs.c (the
 * file system calls), elf.c (the ELF loader) and,, the
 * kernel objects behind fds: ux_event.c (epoll, eventfd, timerfd, signalfd,
 * the poll wake-ups), ux_memfd.c (memfd, /dev/shm), ux_sock.c (AF_UNIX,
 * AF_INET/6 and ICMP sockets) with net_linux.c (its interface ioctls,
 * /proc/net/*).  They come LAST so linux.c's static locals
 * keep their section names.  proc.c reaches kobj_file_gone/kpoll_kick_obj
 * through uxmod_ops (version 2).  This file imports net_icmp_send and the
 * other ux_sock.c needs that only a core without its own ux_sock.c exports:
 * an older core refuses it at link time and keeps its running version.
 * dvseat.c is not the Linux layer's: a device for dv-compositor that needs no change to the core.
 * All unchanged but for the few calls the macros below send elsewhere:
 *  - what ux_init registers (pollers, /proc nodes) belongs to this instance,
 *    so module.c drops it when the instance goes;
 *  - task_exit inside the module first leaves the gate (uxc_task_exit).
 *
 * MOD_F_LIVE: a new version adopts the running version's statics (modlive.h).
 * RAISE state_version when a struct this code keeps in memory between system
 * calls changes (struct fwait, fcache, piwait, the park list, ux_insys ...):
 * such a version then waits until no Linux program runs.  A static that
 * changes size does the same by itself.
 *
 * Test builds: -DLINUXKO_VERSION='"1.1"';
 * -DLINUXKO_STATE=2 (waits for idle); -DLINUXKO_CRASHTEST=1 crashes in
 * uname (CPU 0's path), =2 in getppid (an AP's fast path), =3 in init. */
#if defined(__GNUC__) && !defined(__DEVIOS_CC__)
/* as mk/kernel.mk's flags for linux.c: with kspin_lock out of line,
 * gcc otherwise reads lock-protected statics before taking the lock */
#pragma GCC optimize("no-ipa-reference", "no-ipa-modref")
#endif
#include "module.h"
#include "debug.h"
#include "modlive.h"
#include "uxmod.h"
#include "klib.h"
#include "task.h"
#include "vfs.h"
#include "uproc.h"
#include "proc.h"
#include "r3apps.h"
#include "kobj.h"
#include "ux_int.h"
#include "linux_int.h"
#include "ux_fence.h"                /* an app that nobody has read, kept in its folder */
#include "ux_cage.h"

#ifndef LINUXKO_VERSION
#define LINUXKO_VERSION "1.0"
#endif
#ifndef LINUXKO_STATE
#define LINUXKO_STATE 1             /* the state_version (see above) */
#endif

static struct module *uxm_self;

static int uxm_poller(const char *name, int (*fn)(void *), void *arg)
{
    int r = mod_poller_add(uxm_self, fn, arg);
    if (r) klog(KLOG_ERR, "linux: poller %s has no room and never runs (%d)", name, r);
    return r;
}
#define kloop_add(name, fn, arg) uxm_poller((name), (fn), (arg))
#define vfs_synth_node(path, mode, rdev, ops, ctx) vfs_synth_node_mod((path), (mode), (rdev), (ops), (ctx), uxm_self)
#define task_exit(code) uxc_task_exit(code)
#define ux_init uxm_init

#include "linux_int.h"
#include "proc.h"
#include "vfs.h"
#include "klib.h"
#include "clock.h"
#include "ux_pcm.c"                  /* ALSA's shared pages */
#include "ux_itimer.c"               /* setitimer, alarm */
#include "linux.c"
#include "ux_ptrace.c"               /* owner ptrace, /proc/PID/mem, gdb and strace */
#define put64 fs_put64              /* linux_fs.c's own copies of linux.c's helpers */
#define put32 fs_put32
#include "linux_fs.c"
#include "ux_lock.c"                 /* locks of open files */
#undef put64
#undef put32
#include "elf.c"
#include "ux_event.c"
#include "ux_memfd.c"
#include "net_linux.c"
#include "ux_sock.c"
#include "ux_netlink.c"              /* windscribe: AF_NETLINK (ip, openvpn, wireguard-go, Windscribe's helper) */
#include "ux_lane.c"                 /* sockets and eventfds without the kernel's lock */
#include "ux_lane_poll.c"            /* smp-linux: poll, ppoll and epoll waits without it, pipes in them */
#include "net_tun.c"                 /* /dev/net/tun, a virtual machine's network cable */
#include "dvseat.c"                  /* /dev/dvseat */
/* what every ring-3 program may need, with the desktop or without it: /proc/devctl, kmsg, procs and
 * cmdline, /dev/applog (devctl.c), and the daemons the kernel keeps running (svc.c) */
#include "devctl.c"
#include "svc.c"
#include "ux_fence.c"
#include "ux_cage.c"                 /* chroot to the empty folder, seccomp filters (sshd) */

#undef task_exit

MOD_EXPORT(ux_park_halt) MOD_EXPORT(ux_unpark_halt) MOD_EXPORT(ux_set_efd_hook)
MOD_EXPORT(ux_set_kvm_fork)
MOD_EXPORT(ux_set_kvm)                /* kvm.ko's way in (linux.c) */
MOD_EXPORT(ux_set_netfast)            /* smp-net: net.ko's TCP calls without the kernel's lock (netfast.h, ux_lane.c) */

#if defined(LINUXKO_CRASHTEST) && LINUXKO_CRASHTEST == 1
static void uxm_trap(struct uthread *t, int v)
{
    if (v == UV_SYSCALL && t->regs.rax == 63) *(volatile int *)(uintptr_t)0x8000000000000000ull = 1;   /* not canonical: #GP (low memory is mapped) */   /* uname */
    ux_trap(t, v);
}
#define UXM_TRAP uxm_trap
#else
#define UXM_TRAP ux_trap
#endif
#if defined(LINUXKO_CRASHTEST) && LINUXKO_CRASHTEST == 2
static int uxm_fast(struct percpu *pc, struct uthread *t)
{
    if (t->regs.rax == 110) *(volatile int *)(uintptr_t)0x8000000000000000ull = 1;   /* not canonical: #GP (low memory is mapped) */                     /* getppid */
    return ux_fast_syscall(pc, t);
}
#define UXM_FAST uxm_fast
#else
#define UXM_FAST ux_fast_syscall
#endif

static const struct uxmod_ops uxm_ops = {
    .version = UXMOD_OPS_VERSION,
    .size = sizeof(struct uxmod_ops),
    .check = ux_check,
    .trap = UXM_TRAP,
    .put_ts = put_ts,
    .fast_syscall = UXM_FAST,
    .unpark_kick = ux_unpark_kick,
    .all = &ux_all,
    .exec_main = ux_exec_main,
    .real_ns = ux_real_ns,
    .version_str = LINUXKO_VERSION,
    .file_gone = kobj_file_gone,    /* ux_event.c, for proc.c */
    .kick_obj = kpoll_kick_obj,
};

static int uxm_mod_init(struct module *self)
{
    uxm_self = self;
#if defined(LINUXKO_CRASHTEST) && LINUXKO_CRASHTEST == 3
    *(volatile int *)(uintptr_t)0x8000000000000000ull = 1;   /* not canonical: #GP (low memory is mapped) */
#endif
    if (mod_live_reason(self) == 2) {
        /* after a crash nobody else is inside: a lock the crashed call held is free */
        fw_lock.locked = 0;
        ln_lock.locked = 0;
        lnw_head = 0;               /* its entries stood on the stacks of calls that are over */
        ln_ep_busy = 0;             /* smp-linux: a scan of the old way that crashed is over */
        vv_lock.locked = 0;
        ln_nf_in = 0;               /* smp-net: a call into net.ko's fast way that crashed (ux_lane.c) */
    }
    fence_back(self);               /* before anything here can give up the CPU */
    dvseat_init();
    tun_init();
    devctl_init(mod_live_reason(self) == 0);
    svc_init();
    uxm_init();                     /* linux.c's ux_init: pollers, the file cache's hooks, /proc files, resolv.conf */
    return uxc_register(self, &uxm_ops);
}

static void uxm_mod_exit(struct module *self, int handover)
{
    if (handover) { fence_hold(); return; }      /* a reload: the next version takes over */
    ln_nf_end();                    /* smp-net: net.ko's kick back (ux_lane.c) */
    net_icmp_tap = 0;               /* ux_sock.c's ICMP sockets */
    vm_vfile_fill = 0;
    vm_vfile_trim = 0;
    vm_vfile_clean = 0;
    uxc_unregister(self);
}

MOD_EXPORT(ux_own_who)                  /* update.ko and desktop.ko look them up with mod_symbol */
MOD_EXPORT(ux_own_starting)

MOD_INFO_BEGIN("linux", LINUXKO_VERSION, "Linux programs: system calls, signals, ELF loading")
    .flags = MOD_F_LIVE,
    .state_version = LINUXKO_STATE,
    .init = uxm_mod_init,
    .exit = uxm_mod_exit,
MOD_INFO_END
