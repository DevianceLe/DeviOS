/* lptest.c -- the functions the live-patch tests
 * replace.  The load that keeps calling them while they are replaced and the
 * `lptest` command are in lptest_cmd.c, part of the selftest module
 * stays here, in the core.
 *
 * Built with -DLPTEST_V=1 (the default), 2 or 3 (make LPTEST_V=N), the test
 * makes three cores and two stacked patches (dvpatch r1 -> r2 -> r3):
 *   lptest_probe(x) = 4x + V             every caller can tell which body ran
 *   lptest_hold(ms)                      sleeps inside itself: a patch waits
 *   V >= 3: lptest_probe also calls a new function that counts in a new
 *           variable, and `lptest stats` prints it (lptest_report: new code,
 *           new data)
 * Callers (their code is the same in every version, so they are never
 * replaced, only what they call):
 *   - a kernel task on CPU 0 (yields every 256 calls);
 *   - a long job on an AP (smp_spawn_ap: the patcher holds it with an NMI);
 *   - programs, through the private system call 0x4C50 (linux.c, on any CPU).
 * `lptest start|stop|stats|probe|hold MS` (livepatch.h's tests drive it).
 *
 * lptest.c is compiled -O0 (kernel/mk/coreswap.mk) so nothing is inlined. */
#include "livepatch.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "proc.h"
#include "kexports_add.h"

#ifndef LPTEST_V
#define LPTEST_V 1
#endif

/* calls through the system call, by version (lptest_cmd.c prints them) */
volatile uint64_t lptest_sys_v[8];

#if LPTEST_V >= 3
static volatile uint64_t lpt_new_calls;
static int lptest_new_fn(int x)
{
    __atomic_add_fetch(&lpt_new_calls, 1, __ATOMIC_RELAXED);
    return x;
}
#endif

int lptest_probe(int x)
{
#if LPTEST_V >= 3
    return lptest_new_fn(x) * 4 + LPTEST_V;
#else
    return x * 4 + LPTEST_V;
#endif
}

#if LPTEST_V >= 2
/* an additive export (kexports_add.h): the patch r1 -> r2 adds it to the
 * running core, and test/coreswap/src/lpmod.c (a module) uses it */
int lptest_export_probe(int x)
{
    return 1000 * LPTEST_V + x;
}
#endif

int lptest_hold(int ms)
{
    task_sleep_ms((uint32_t)ms);
    return LPTEST_V;
}

long lptest_syscall(long x)
{
    int r = lptest_probe((int)x);
    int k = r - 4 * (int)x;
    if (k < 0 || k >= 8) k = 0;
    __atomic_add_fetch(&lptest_sys_v[k], 1, __ATOMIC_RELAXED);
    return r;
}

/* the end of `lptest stats`: what only this core's version knows */
void lptest_report(void)
{
#if LPTEST_V >= 3
    p_printf("lptest: new function calls %llu\n", (unsigned long long)lpt_new_calls);
#endif
    p_printf("lptest: probe(10) = %d\n", lptest_probe(10));
}
