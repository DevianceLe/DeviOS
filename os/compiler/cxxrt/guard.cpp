/* guard.cpp -- a function's static variable is made once, also with several threads
 * (the guard's first byte: it is there; the second half: 0 free, 1 being made, 2 and others wait) */
#include "rt.h"
#include <sys/syscall.h>
#include <unistd.h>

namespace __cxxabiv1 {

static const int MOST = 16;
static thread_local unsigned long *mine[MOST];              /* what this thread is making just now */
static thread_local int mines;

static int *word(unsigned long *g) { return reinterpret_cast<int *>(g) + 1; }
static long futex(int *p, int op, int v) { return syscall(SYS_futex, p, op, v, nullptr, nullptr, 0); }

extern "C" int __cxa_guard_acquire(unsigned long *g)
{
    char *done = reinterpret_cast<char *>(g);
    int *w = word(g);
    if (__atomic_load_n(done, __ATOMIC_ACQUIRE)) return 0;
    for (;;) {
        int seen = 0;
        if (__atomic_compare_exchange_n(w, &seen, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(done, __ATOMIC_ACQUIRE)) {   /* made since we looked */
                if (__atomic_exchange_n(w, 0, __ATOMIC_ACQ_REL) == 2) futex(w, 1, 1 << 30);
                return 0;
            }
            if (mines < MOST) mine[mines] = g;
            mines++;
            return 1;
        }
        for (int k = 0; k < mines && k < MOST; k++) if (mine[k] == g) __dv_stop("the program ends: a static variable needs itself to be made", nullptr);
        if (seen == 1 && !__atomic_compare_exchange_n(w, &seen, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && seen != 2) continue;
        futex(w, 0, 2);
        if (__atomic_load_n(done, __ATOMIC_ACQUIRE)) return 0;
    }
}
static void finish(unsigned long *g)
{
    int *w = word(g);
    if (mines) mines--;
    if (__atomic_exchange_n(w, 0, __ATOMIC_ACQ_REL) == 2) futex(w, 1, 1 << 30);
}
extern "C" void __cxa_guard_release(unsigned long *g) noexcept { __atomic_store_n(reinterpret_cast<char *>(g), 1, __ATOMIC_RELEASE); finish(g); }
extern "C" void __cxa_guard_abort(unsigned long *g) noexcept { finish(g); }

}
