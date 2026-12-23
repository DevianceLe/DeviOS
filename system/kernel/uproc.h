/* uproc.h -- programs in their own address spaces, on every CPU,
 * with the Linux x86-64 system call ABI, demand paging and swap.
 *
 * proc.c, pm.asm, smp.c, kern.c).  Users: proc.c (spawning ELF programs),
 * cmd_sys.c (free), install.c (the swap file).
 *
 * THE MODEL
 *  - The kernel is unchanged: cooperative tasks on CPU 0 own all kernel state.
 *  - A program thread (struct uthread) = its registers + its process's address
 *    space (struct mm) + a CPU-0 kernel task, its "kernel half" (K).
 *  - User code runs on any CPU.  Every entry from the program (syscall,
 *    fault, interrupt) lands on the CPU's entry stack (pm.asm utrap_user),
 *    switches to the kernel's page tables and returns to whoever started the
 *    run (run_user): K itself on CPU 0, the scheduler loop on an AP.
 *    time, ids) are handled in place; anything else sends the thread to CPU 0
 *    (to_cpu0), where K runs the call with the normal kernel API and may block
 *    like any task.  Then the thread runs on: on CPU 0 until the next timer
 *    tick, then back on the APs' run queue.
 *  - A program's page tables map the user half (PML4 0-255) and the entry
 *    area alias (PML4 511) only.  The kernel touches program memory by walking
 *    those tables (all RAM is identity-mapped in the kernel's). */
#ifndef UPROC_H
#define UPROC_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "task.h"
#include "smp.h"

#define UE_SIZE      8192                     /* = UE_SIZE in pm.asm */
#define ALIAS_DELTA  0x80000000ull
#define UALIAS(x)    ((uint64_t)(uintptr_t)(x) - ALIAS_DELTA)

#define UCODE64_SEL  0x2B
#define UDATA_SEL    0x23
#define UV_SYSCALL   0x100                    /* "vector" of the syscall instruction */
#define UV_IPI       0x40
#define UV_WDTIMER   0x41
#define UV_TICK      0x42

#define PAGE_SIZE    4096ull
#define USER_TOP     0x0000800000000000ull    /* end of the user half */
#define STACK_TOP    0x00007ffffffff000ull
#define STACK_SIZE   (8ull << 20)
#define MMAP_TOP     0x00007f0000000000ull
#define USER_MIN     0x10000ull
#ifndef E2BIG
#define E2BIG        7
#endif

/* the registers of a program thread, as pm.asm's utrap_user pushes them */
struct uregs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vec, err;
    uint64_t rip, cs, rflags, rsp, ss;
};
struct kctx { uint64_t rbx, rbp, r12, r13, r14, r15, rsp, rip; };

/* ------------------------------------------------------------- memory */
#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4
#define VM_SHARED   0x1                       /* MAP_SHARED: fork shares, no COW */
#define VM_STACK    0x2
#define VM_FWRITE   0x40                      /* a writable shared file mapping (counted in vfile.wmaps) */
#define VM_HEAP     0x4

struct vfile;
struct vma {
    uint64_t start, end;
    uint32_t prot, flags;
    struct vma *next;                         /* address order */
    struct vfile *file;                       /* pages come from this file (memfd), or 0 */
    uint64_t pgoff;                           /* the file page at `start` */
};

/* a file whose pages can be mapped (memfd, /dev/shm).
 * The VMA holds a reference (get/put, any CPU).  page() runs with mm->lock
 * held, on any CPU, and must not block: it returns the frame of page idx
 * with one more reference for the page table, VFILE_EOF past the end of the
 * file (the program gets SIGBUS), or 0 when it needs a free frame and has
 * none (it may take one from spare[--*nspare]: a zeroed frame). */
#define VFILE_EOF 1ull
struct vfile_ops {
    uint64_t (*page)(struct vfile *f, uint64_t idx, uint64_t *spare, int *nspare);
    void (*get)(struct vfile *f);
    void (*put)(struct vfile *f);
};
struct vfile { const struct vfile_ops *ops; int wmaps; };   /* wmaps: VM_FWRITE mappings (memfd F_SEAL_WRITE: EBUSY) */
struct mm {
    uint64_t *pml4;                           /* = physical address (identity) */
    kspinlock lock;
    int users;                                /* processes sharing it (vfork, CLONE_VM) */
    uint32_t id;                              /* frame owners name their mm by id */
    struct vma *vmas;
    uint64_t brk_start, brk, mmap_top;
    uint64_t rss, swapped, ptpages;           /* in pages */
    volatile int io;                          /* swap I/O in flight on its pages */
};

/* physical page frames for programs (vm.c) */
#define FR_USED   0x01
#define FR_ANON   0x02                        /* a program page, owner (mmid, va) */
#define FR_PT     0x04                        /* a page table */
#define FR_BUSY   0x08                        /* swap I/O in progress */
struct frame {
    uint32_t mmid;
    uint16_t ref;
    uint8_t  flags, age;
    uint64_t va;
};

struct mm *mm_new(void);
void mm_put(struct mm *mm);                   /* drops a user; frees at 0 */
struct mm *mm_by_id(uint32_t id);
struct mm *mm_fork(struct mm *src);           /* copy-on-write copy; 0 on ENOMEM */
int  mm_map(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags);
int  mm_map_file(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags,
                 struct vfile *file, uint64_t pgoff);  /* takes a reference on file */
uint64_t pm_alloc_contig(uint64_t pages);     /* zeroed, physically contiguous frames (ref 1 each), 0 = none */
uint64_t pm_alloc_row(uint64_t pages);        /* the same, moving program pages away if it must (kernel lock held) */
void vm_file_truncated(struct vfile *f, uint64_t from);   /* unmap file pages >= from everywhere */
uint64_t vm_user_pa(struct mm *mm, uint64_t va, int write);   /* the frame under va (faulted in), 0 */
int  mm_unmap(struct mm *mm, uint64_t start, uint64_t len);
int  mm_protect(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot);
uint64_t mm_find_free(struct mm *mm, uint64_t len, uint64_t hint);
uint64_t mm_reserve(struct mm *mm, uint64_t len, uint64_t hint);   /* find + hold (PROT_NONE) */
int  mm_discard(struct mm *mm, uint64_t start, uint64_t len);   /* MADV_DONTNEED */
struct vma *mm_vma(struct mm *mm, uint64_t va);

/* A page fault at va (err = the CPU's error code bits: 1 present, 2 write,
 * 4 user).  0 handled; -EFAULT not mapped (SIGSEGV); -EAGAIN needs CPU 0
 * (an AP could not do it without blocking); -ENOMEM.  can_block: on CPU 0
 * in a kernel task (swap-in, waiting for memory). */
int  vm_fault(struct mm *mm, uint64_t va, uint32_t err, int can_block);

/* Copy between the kernel and a program's memory; faults pages in (on CPU 0
 * with can_block).  0 or -EFAULT (or -EAGAIN on an AP). */
int  ucopy_in(struct mm *mm, void *dst, uint64_t src, size_t n, int can_block);
int  ucopy_out(struct mm *mm, uint64_t dst, const void *src, size_t n, int can_block);
int  ustr_in(struct mm *mm, char *dst, uint64_t src, size_t cap, int can_block);  /* length or -EFAULT/-ENAMETOOLONG */
int  uzero(struct mm *mm, uint64_t dst, size_t n, int can_block);

/* frames (vm.c) */
uint64_t pm_alloc(int flags, int can_block);  /* a zeroed frame, 0 when none */
void pm_free(uint64_t pa);                    /* drops a reference */
void pm_get(uint64_t pa);                     /* takes one more reference */
struct frame *pm_frame(uint64_t pa);
void pm_stats(uint64_t *total_pages, uint64_t *free_pages, uint64_t *used_pages);
uint64_t pm_limit_pages(void);

/* TLB: make every other CPU that runs mm in user mode reload its tables */
void tlb_shootdown(struct mm *mm);

/* page-table entries (vm.c) */
#define PTE_P     0x001ull
#define PTE_RW    0x002ull
#define PTE_US    0x004ull
#define PTE_A     0x020ull
#define PTE_D     0x040ull
#define PTE_ADDR  0x000FFFFFFFFFF000ull
/* not present (P=0): */
#define PTE_SWAP  0x002ull                    /* (slot << 12) | PTE_SWAP */
#define PTE_IOOUT 0x004ull                    /* (frame) | PTE_IOOUT: being written to swap */
#define PTE_IOIN  0x008ull                    /* (slot << 12) | PTE_IOIN: being read from swap */
uint64_t *pte_walk(struct mm *mm, uint64_t va, int create);   /* mm->lock held */
/* n device pages (pages[i]: physical address) into a VM_SHARED area mm_map made at addr.
 * Program-pool frames get a reference; other memory (VRAM) is not counted.  wc: write-combining. */
int mm_insert_pages(struct mm *mm, uint64_t addr, const uint64_t *pages, uint64_t n, uint32_t prot, int wc);

/* memory pressure (vm.c, swap.c).  The compositor's focus change
 * (any CPU, no lock) names the foreground process: it and its descendants are
 * swapped out last, their file pages dropped last, and the OOM killer spares
 * them.  0 = none. */
void vm_set_foreground(int pid);
int  vm_foreground(void);
struct vm_use {                               /* pages */
    uint64_t rss, priv, cow, file, shm, device, swapped, ptpages;
    uint64_t pss_b;                           /* bytes */
};
void vm_mm_usage(struct mm *mm, struct vm_use *u);
struct vm_frames {                            /* the program frame pool, in pages (arena_free, reserve: bytes) */
    uint64_t total, free, anon, ptables, other, arena_free, reserve;
    int pool_full;
};
void vm_frame_counts(struct vm_frames *c);
uint64_t vm_cache_pages(void);                /* the shared file cache's pages */
int  vm_drop_file(int want, int pass);        /* CPU 0 task: frames freed */
int  vm_meminfo_text(char *b, size_t cap);    /* /proc/meminfo */
struct vm_summary {                           /* bytes, for free and the reports */
    uint64_t total, used, free, avail, kernel, programs, anon, cache, shm, ptables, swap_total, swap_free;
};
void vm_mem_summary(struct vm_summary *s);

/* ------------------------------------------------------------- swap.c */
void swap_init(void);
int  swap_on(const char *path);               /* 0 or -errno */
int  swap_off(const char *path);
void swap_totals(uint64_t *total_pages, uint64_t *free_pages);
void swap_free_slot(uint64_t slot);
void swap_dup_slot(uint64_t slot);            /* fork: one more page-table entry holds it */
int  swap_in(struct mm *mm, uint64_t va);     /* CPU 0 task: 0, -EAGAIN (retry), -ENOMEM, -EIO */
int  swap_reclaim(int want);                  /* CPU 0 task: pages freed */
void swap_kick(void);                         /* any CPU: memory is short */
void swap_wait_io(void);                      /* CPU 0 task: wait for a page under I/O */
int  swap_create_file(const char *path, uint64_t bytes);   /* the installer */
void swap_mem_report(uint64_t *prog_bytes, uint64_t *swap_total, uint64_t *swap_free);
void oom_kill(void);                          /* CPU 0 task: end the biggest program (linux.c) */

/* ------------------------------------------------------------- threads */
struct proc;
struct uproc;
#define T_CPU0   0                            /* K owns it (CPU 0, kernel or user mode) */
#define T_AP     1                            /* on the APs' run queue or running there */
#define T_TOCPU0 2                            /* an AP handed it back; K not woken yet */

struct ksigaction { uint64_t handler, flags, restorer, mask; };

struct uthread {
    struct uregs regs;
    uint8_t *fpu;                             /* XSAVE/FXSAVE area, 64-byte aligned */
    void *fpu_mem;
    uint64_t fsbase, gsbase;
    struct uproc *up;
    struct proc *p;
    int tid;                                  /* Linux thread id */
    int ktid;                                 /* the K task */
    volatile int where;                       /* T_* */
    volatile int kick;                        /* leave user mode at the next chance */
    int fpu_cpu;                              /* CPU holding its live FPU state, -1 = in fpu */
    int pending;                              /* a trap K still has to handle (vector), -1 none */
    long restart_nr;                          /* the syscall to restart after a signal, -1 none */
    int exit_code;                            /* SYS_exit's code */
    uint64_t cr2;
    uint64_t sigmask;                         /* blocked signals, bit s-1 */
    uint64_t sigpend;                         /* thread-directed (tkill, faults), bit s-1 */
    uint64_t saved_mask;                      /* sigsuspend: the mask to restore after the handler */
    int has_saved_mask;
    uint64_t ss_sp, ss_size;                  /* sigaltstack */
    int ss_flags;
    uint64_t clear_tid;                       /* CLONE_CHILD_CLEARTID / set_tid_address */
    int dead;
    uint64_t user_us, sys_us, start_us, slice_us;
    struct waitq kwq;                         /* K waits here while it runs elsewhere */
    struct waitq *blocked_on;                 /* a signal wakes this */
    struct waitq vfork_q;                     /* vfork: the parent waits for the child's exec/exit */
    volatile int vfork_done;
    struct uproc *vfork_child;
    struct uthread *rq_next;                  /* run queue / to-CPU-0 list */
    struct uthread *next;                     /* the process's threads */
    /* a FUTEX_WAIT parked on an AP: no K work, on linux.c's park list
     * under its fw_lock; a wake, the timeout or a kick takes it off */
    int parked;
    struct mm *pk_mm;
    uint64_t pk_uaddr, pk_deadline_ns;        /* deadline 0 = none */
    uint32_t pk_bits;
    int pk_sleep;                             /* a nanosleep: the time up returns 0 */
    uint64_t pk_rem_uaddr, pk_rem_ns;         /* a signal: CPU 0 writes the time left there */
    struct uthread *pk_next;
};
#define UX_PARKED (-100001L)                  /* sys_fast: the thread is parked, leave it */
int ux_unpark_kick(struct uthread *t);       /* 1 if t was parked (now off to CPU 0) */
uint64_t ux_vdso_map(struct mm *mm);         /* maps vvar + the vDSO; its ELF header's address, 0 = none */

struct uproc {
    struct mm *mm;
    struct uthread *threads;
    struct uthread *main;                     /* the thread whose K is the process's task */
    int nthreads;
    int exiting;                              /* exit_group or a fatal signal: wait status + 1 */
    struct ksigaction sa[65];
    struct waitq exitq;                       /* a thread ended */
    struct uthread *vfork_parent;             /* the vfork parent thread waiting for us */
    struct proc *p;
    int oom;                                  /* the OOM handler ended it */
    int si_from[32];                          /* who sent each pending process signal (si_pid) */
    struct uproc *next_all;                   /* every program (OOM, ps) */
};

/* ------------------------------------------------------------- per CPU */
struct percpu {
    int idx;
    struct uthread *cur;                      /* the thread in user mode here */
    struct kctx kctx;
    struct mm *volatile user_mm;              /* the mm in user mode here (shootdowns) */
    volatile uint32_t entries;                /* utrap count */
    struct uthread *fpu_owner;
    uint8_t *tss;                             /* this CPU's TSS (identity) */
    uint64_t user_us, sys_us, idle_us, mark_us;
    volatile int sched;                       /* 1: runs program threads */
    volatile int idle;                        /* halted, waiting for work */
    volatile int away;                        /* running a long smp.c job (the watchdog) */
    uint64_t tick_init;                       /* the LAPIC timer count for one slice */
};
extern struct percpu percpu[SMP_MAX_CPUS];

void uentry_init(void);                       /* CPU 0, after debug_init */
void uentry_cpu_init(int cpu);                /* every AP, from ap_main */
int  run_user(struct percpu *pc, struct uthread *t);   /* -> the trap vector */
void fpu_save_here(struct uthread *t);        /* before t leaves this CPU */
void fpu_init_thread(struct uthread *t);      /* the initial state (CPU 0, or a thread live nowhere) */
void fpu_sanitize(uint8_t *area);             /* make a state from a program safe to load */
void fpu_flush_cpu0(void);                    /* CPU 0: save the live program state (before legacy ring 3) */
void fpu_copy(struct uthread *dst, struct uthread *src);
uint32_t fpu_area_size(void);
void sched_enqueue(struct uthread *t);        /* onto the APs' run queue */
void sched_to_cpu0(struct uthread *t);        /* from an AP: K takes over */
int  sched_ap_count(void);                    /* APs that run program threads */
void sched_ap_away(int cpu, int away);        /* smp.c: an AP starts (1) / ends (0) a smp_spawn_ap job */
void sched_kick(struct uthread *t);           /* get t out of user mode soon */
void smp_ipi(int cpu, int vec);               /* smp.c */
int  sched_cpu_stats(int cpu, uint64_t *user_us, uint64_t *sys_us, uint64_t *idle_us);
void sched_loop_stats(uint64_t *passes, uint64_t *max_gap_us, uint64_t *over33ms, uint64_t *over100ms);   /* and reset */

/* ------------------------------------------------------------- linux.c */
int  ux_exec_main(struct proc *p, const char *path, char **argv, char **envp);   /* the new process's task */
int  ux_fork_main(struct proc *p);           /* the forked child's task */
int  ux_fast_syscall(struct percpu *pc, struct uthread *t);   /* on an AP: 1 handled, 0 needs CPU 0 */
void ux_signal_notify(struct proc *p, int sig, int from);   /* proc.c's sig_send: sig is pending, from pid */
void ux_thread_loop(struct uthread *t) __attribute__((noreturn));
struct uthread *ux_cur(void);                 /* the thread whose K is running (CPU 0), or 0 */
int  ux_is_elf(const char *head, int n);
int  ux_should_stop(void);                   /* proc_block: the current thread must unwind (exit_group) */
uint32_t ux_blocked_sigs(void);              /* proc.c signal bits the current thread blocks */
uint32_t ux_rss_kb(struct proc *p);
void ux_init(void);                          /* after proc_init: commands, /proc files, swap at boot */

/* elf.c */
struct elf_image {
    uint64_t entry, phdr, phent, phnum, brk, base;
};
int  elf_load(struct mm *mm, const char *path, struct elf_image *img);
int  elf_stack(struct mm *mm, struct elf_image *img, char *const argv[], char *const envp[],
               const char *execfn, uint64_t *rsp_out);

int  proc_alloc_pid(void);
struct proc *proc_fork_new(struct proc *parent);       /* a copy of the parent (fds, env, cwd, signals), not started */
int  proc_start_task(struct proc *p, size_t stack);    /* the task id, or -errno (p freed) */
void proc_discard(struct proc *p);                     /* a proc_fork_new child that never started */
void proc_set_ux(struct proc *p, struct uproc *up);
struct uproc *proc_ux(struct proc *p);
struct proc *proc_cur(void);
int  proc_pid(struct proc *p);
int  proc_ppid(struct proc *p);
const char *proc_name(struct proc *p);
uint32_t *proc_sigpend_ptr(struct proc *p);
void proc_sig_set_disp(struct proc *p, int sig, int disp);   /* PROC_SIG_DFL/IGN/CATCH */
int  proc_sig_disp(struct proc *p, int sig);
/* the check point for programs: 0 nothing, s > 0 a caught signal (cleared),
 * -s a fatal one (stop signals stop the caller here) */
int  proc_ux_signal(struct proc *p, uint32_t blocked);
/* execve's point of no return: argv, environ, name, cmdline, exe; close-on-
 * exec fds closed; caught signals back to the default */
void proc_exec_reset(struct proc *p, const char *path, char *const argv[], char *const envp[]);
/* what a path is: 0 a native /bin program, 1 a "#!" script (interp, iarg),
 * 2 a flat ring-3 binary, 3 an ELF; or -errno.  full: the absolute path. */
int  proc_exec_kind(const char *path, char *full, size_t cap, char *interp, size_t icap, char *iarg, size_t acap);
/* run a native program or a flat binary in the current process (after
 * proc_exec_reset); never returns */
void proc_run_image(struct proc *p, int kind, const char *full) __attribute__((noreturn));
void proc_finish_status(struct proc *p, int wstatus) __attribute__((noreturn));
int  proc_fd_poll(int fd);                    /* VFS_POLL* bits, -EBADF */
int  proc_fd_getflags(int fd);
int  proc_fd_setflags(int fd, int flags);     /* O_NONBLOCK, O_APPEND */
int  proc_fd_getcloexec(int fd);
int  proc_fd_path(int fd, char *buf, size_t cap);   /* fd -1: the program's own path */

#endif /* UPROC_H */
