/* lptest.c -- the functions the live-patch tests
 * replace.  The load that keeps calling them while they are replaced and the
 * `lptest` command are in lptest_cmd.c, part of the selftest module
 * (`modload selftest` first); what a patch replaces
 * stays here, in the core.
 *
 * Built with -DLPTEST_V=1 (the default), 2 or 3 (make LPTEST_V=N), the test
 * makes three cores and two stacked patches (dvpatch r1 -> r2 -> r3):
 *   lptest_probe(x) = 4x + V             every caller can tell which body ran
 *   lptest_hold(ms)                      sleeps inside itself: a patch waits
 *   V >= 3: lptest_probe also calls a new function that counts in a new
 *           variable, and `lptest stats` prints it (lptest_report: new code,
 *           new data)
 *   a patch of the second kind (livepatch.h):
 *           lptest_table is a constant that differs in every version, and
 *           only the unchanged lptest_values() reads it; lptest_limit has
 *           DV_NEWVAL; V >= 4: DV_ATPATCH doubles lptest_state (such a patch
 *           cannot be reverted), and lptest_hold may be in use (DV_INUSE_OK)
 * Callers (their code is the same in every version, so they are never
 * replaced, only what they call):
 *   - a kernel task on CPU 0 (yields every 256 calls);
 *   - a long job on an AP (smp_spawn_ap: the patcher holds it with an NMI);
 *   - programs, through the private system call 0x4C50 (linux.c, on any CPU).
 * `lptest start|stop|stats|probe|hold MS` (livepatch.h's tests drive it).
 *
 * lptest.c is compiled -O0 (mk/kernel.mk) so nothing is inlined. */
#include "livepatch.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "proc.h"
#include "kexports_add.h"

#ifndef LPTEST_V
#define LPTEST_V 1
#endif

const int lptest_table[2] = { 100 * LPTEST_V, 1000 * LPTEST_V };
int lptest_limit = 10 * LPTEST_V;
DV_NEWVAL(lptest_limit);
int lptest_state = LPTEST_V >= 4 ? 6 : 3;
#if LPTEST_V >= 4
DV_ATPATCH(lptest_state) { lptest_state *= 2; }
#endif
void lptest_values(void)
{
    p_printf("lptest: table %d %d limit %d state %d\n", ((const volatile int *)lptest_table)[0], ((const volatile int *)lptest_table)[1],
             lptest_limit, lptest_state);
}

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
 * running core */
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
#if LPTEST_V >= 4
DV_INUSE_OK(lptest_hold, "r4: only the number");
#endif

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
    lptest_values();
}
