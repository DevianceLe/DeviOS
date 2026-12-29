/* nvdv_lock.h -- the layer's locks and waits (nvdv_ctx.c), for both add-ons: nvidia.ko and nvidia-uvm.ko.  No header of
 * DeviOS or NVIDIA is needed here, so UVM's small "Linux" can use it too.  All zero is a free lock.
 * One kernel lock and tasks that give the CPU away by themselves: between two waits nothing else runs, so plain numbers do.
 * Whoever waits waits in line; a wait that goes past the call's limit does not come back (nvdv_core.h: GIVING UP). */
#ifndef NVDV_LOCK_H
#define NVDV_LOCK_H
#include <stdint.h>
struct nwait { struct nwait *next; int got, wr; };
struct nsem { int count; struct nwait *head, *tail; };
struct nrw { int readers, writer; struct nwait *head, *tail; };
struct nspin { int held, tid; };
void nv_sem_down(struct nsem *s);
int  nv_sem_try(struct nsem *s);
void nv_sem_up(struct nsem *s);
void nv_rw_take(struct nrw *l, int wr);
int  nv_rw_try(struct nrw *l, int wr);
void nv_rw_give(struct nrw *l, int wr);
void nv_rw_downgrade(struct nrw *l);    /* a writer becomes a reader, with nobody in between */
void nv_spin_lock(struct nspin *l);
void nv_spin_unlock(struct nspin *l);
int  nv_wait(int (*cond)(void *), void *arg, uint64_t until_us);        /* 0 cond, -ETIMEDOUT; does not come back when the driver is down */
void nv_breathe(void);                  /* gives the CPU away when this task has had it for 2 ms and holds no spinlock */
int  nv_inside(void);                   /* this task is inside a call (nv_enter) */
int  nv_may_sleep(void);
int  nv_in_isr(void);
void nv_isr_wait(void);                 /* until the interrupts that are being handled are done: their task may give the CPU away in the middle */

/* ------------------------------------------------------------ calls (nvdv_core.h: EVERY WAY INTO THE CORE) */
struct module;
struct mm;
enum { CX_TASK, CX_ISR };
typedef long (*nv_fn)(void *a, void *b);
long nv_enter_for(struct module *m, const char *what, int kind, uint32_t limit_s, nv_fn fn, void *a, void *b);  /* in m's guard; limit 0: the usual one */
void nv_driver_down(const char *why);
int  nv_is_down(void);
void nv_end_call(const char *why) __attribute__((noreturn));    /* the driver goes down, the call ends (-ETIMEDOUT) */
int  nv_ctx_of(int tid);                /* that task is inside a call */
struct mm *nv_mm(void);                 /* the calling program's memory, 0: a task of ours */
void nv_set_mm(struct mm *mm);
int  nv_core_awake(void);               /* step 7 is done, and no step or stop is on its way */
#endif
