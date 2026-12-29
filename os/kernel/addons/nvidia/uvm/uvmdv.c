// SPDX-License-Identifier: MIT
/* uvmdv.c -- the add-on nvidia-uvm.ko, NVIDIA's memory module UVM for CUDA (docs/nvidia-uvm.md): what our small "Linux" (lx.c)
 * needs from DeviOS, the device /dev/nvidia-uvm and the work queues. */
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "module.h"
#include "vfs.h"
#include "proc.h"
#include "uproc.h"
#include "mem.h"
#include "ptext.h"
#include "tls.h"
#include "nvdv_lock.h"
#include "uvmdv.h"
#include "nv-kthread-q.h"

static struct module *self;
static int started, nodes, nopen;
uint32_t os_alloc_mem(void **p, unsigned long long n);
void os_free_mem(void *p);
uint32_t os_delay_us(uint32_t us);
void nv_uvm_loaded(int on);
void nv_uvm_card_of(const void *(*fn)(const struct pci_dev *d));
void nv_stack_text(struct ptext *t);
uint64_t nv_row(uint64_t n, uint64_t align);            /* nvdv_pages.c: frames that are counted as ours */
int  nv_frame_get(uint64_t pa);
int  nv_frame_put(uint64_t pa);
int  nv_fails(const char *what);

#define UVMLOG(lvl, ...) klog(lvl, "nvidia-uvm: " __VA_ARGS__)
void dv_log(int level, const char *line) { UVMLOG(level <= 3 ? KLOG_ERR : level == 4 ? KLOG_WARN : level == 5 ? KLOG_NOTICE : KLOG_INFO, "%s", line); }
int dv_vsnprintf(char *b, size_t n, const char *f, va_list a) { return kvsnprintf(b, n, f, a); }

/* ------------------------------------------------------------ memory */
void *dv_alloc(size_t n) { void *p; return os_alloc_mem(&p, n) ? 0 : p; }
void dv_free(void *p) { os_free_mem(p); }
uint64_t dv_pages(uint64_t n) { nv_breathe(); return nv_row(n, 1); }
void dv_page_get(uint64_t pa) { if (!nv_frame_get(pa)) UVMLOG(KLOG_ERR, "frame %llx is not there: no second user for it", (unsigned long long)pa); }
void dv_page_put(uint64_t pa) { nv_frame_put(pa); }         /* logs and leaves what is not ours: pm_free would stop the computer */
int dv_page_count(uint64_t pa) { struct frame *f = pm_frame(pa); return f ? f->ref : 0; }
uint64_t dv_mem_pages(void) { return mem_top() >> 12; }

/* ------------------------------------------------------------ the calling program */
int dv_in(void *d, uint64_t u, size_t n) { struct mm *mm = nv_mm(); return mm ? ucopy_in(mm, d, u, n, nv_may_sleep()) : -EFAULT; }
int dv_out(uint64_t u, const void *s, size_t n) { struct mm *mm = nv_mm(); return mm ? ucopy_out(mm, u, s, n, nv_may_sleep()) : -EFAULT; }
int dv_self(void) { return task_self(); }
uint32_t dv_mm(void **mm) { struct mm *m = nv_mm(); *mm = m; return m ? m->id : 0; }
int dv_mm_lives(uint32_t id, void *mm) { struct mm *m = mm_by_id(id); return m && m == mm && m->users > 0; }
int dv_pid(void) { struct proc *p = nv_mm() ? proc_cur() : 0; return p ? proc_pid(p) : task_self(); }
const char *dv_name(void) { struct proc *p = nv_mm() ? proc_cur() : 0; return p ? proc_name(p) : "nvidia-uvm"; }
int dv_dying(void) { return nv_mm() && task_stop_requested(); }

/* Ours: the page table still names the page that we put there.  The program may have unmapped it and put something else at
 * that address; that stays.  Looking and taking out is one step under the program's own lock, since its other threads can
 * change its memory on another CPU meanwhile.  The addresses stay taken, but nothing may touch them any more (else a touch
 * would get an empty page there).  UVM still has its own reference on each page here, so nobody else gets one too early. */
long dv_take_out(uint32_t id, void *was, uint64_t addr, uint64_t n, const uint64_t *pa)
{
    long out = 0;
    uint64_t end = addr + (n << 12);
    if (!dv_mm_lives(id, was)) return 0;
    struct mm *mm = was;
    kspin_lock(&mm->lock);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t *e = pa[i] ? pte_walk(mm, addr + (i << 12), 0) : 0;
        if (!e || !(*e & PTE_P) || (*e & PTE_ADDR) != pa[i]) continue;
        *e = 0;
        struct frame *f = pm_frame(pa[i]);                          /* the program's own reference, the kernel took it with the mapping */
        if (f && f->ref) pm_free(pa[i]); else UVMLOG(KLOG_ERR, "frame %llx had no user left", (unsigned long long)pa[i]);
        if (mm->rss) mm->rss--;
        out++;
    }
    for (struct vma *v = mm->vmas; v && v->start < end; v = v->next) {
        int empty = v->start >= addr && v->end <= end && (v->flags & VM_SHARED) && !v->file;
        for (uint64_t a = v->start; empty && a < v->end; a += 4096) { uint64_t *e = pte_walk(mm, a, 0); if (e && *e) empty = 0; }
        if (empty) v->prot = 0;                                      /* PROT_NONE */
    }
    if (out) tlb_shootdown(mm);
    kspin_unlock(&mm->lock);
    return out;
}

int dv_all_ours(uint32_t id, void *was, uint64_t addr, uint64_t n, const uint64_t *pa)
{
    struct mm *mm = was;
    uint64_t i = 0;
    if (!dv_mm_lives(id, was)) return 0;
    kspin_lock(&mm->lock);
    for (; i < n; i++) {
        uint64_t *e = pte_walk(mm, addr + (i << 12), 0);
        if (!e || !(*e & PTE_P) || (*e & PTE_ADDR) != pa[i]) break;
    }
    kspin_unlock(&mm->lock);
    return i == n;
}

/* ------------------------------------------------------------ time, chance */
uint64_t dv_ns(void) { return clock_ns(); }
void dv_delay(unsigned long us) { while (us > 1000000) { os_delay_us(1000000); us -= 1000000; } os_delay_us((uint32_t)us); }
void dv_random(void *b, size_t n) { rng_bytes(b, n); }

/* ------------------------------------------------------------ work queues (nv-kthread-q.h): a task for each, while there is work and a little after */
#define IDLE_US 1500000ull
static int q_has(void *a) { struct nv_kthread_q *q = a; return q->head || q->stop || nv_is_down(); }
static long q_run(void *a, void *b) { (void)b; struct nv_kthread_q_item *i = a; i->function_to_run(i->function_args); return 0; }
static void q_task(void *a)
{
    struct nv_kthread_q *q = a;
    while (!nv_is_down()) {
        struct nv_kthread_q_item *i = q->head;
        if (!i) {
            if (q->stop) break;
            if (task_io_wait(q_has, q, clock_us() + IDLE_US) == -EAGAIN) task_yield();
            if (!q->head) break;
            continue;
        }
        if (!(q->head = i->next)) q->tail = 0;
        i->next = 0;
        i->queued = 0;                                          /* from here on it may be queued again, or freed by its own work */
        q->busy = 1;
        nv_enter_for(self, q->name, CX_TASK, 0, q_run, i, 0);
        q->busy = 0;
        q->done++;
        task_yield();
    }
    q->running = 0;
    lx_held.tasks--;
}
int nv_kthread_q_init(nv_kthread_q_t *q, const char *name)
{
    memset(q, 0, sizeof *q);
    strlcpy(q->name, name, sizeof q->name);
    q->q_kthread = q;
    return 0;
}
int nv_kthread_q_init_on_node(nv_kthread_q_t *q, const char *name, int node) { (void)node; return nv_kthread_q_init(q, name); }
void nv_kthread_q_item_init(nv_kthread_q_item_t *i, nv_q_func_t f, void *a) { *i = (nv_kthread_q_item_t){ 0, 0, f, a }; }
int nv_kthread_q_schedule_q_item(nv_kthread_q_t *q, nv_kthread_q_item_t *i)
{
    if (i->queued || q->stop || !q->q_kthread || nv_is_down()) return 0;
    i->queued = 1;
    i->next = 0;
    if (q->tail) q->tail->next = i; else q->head = i;
    q->tail = i;
    if (!q->running) {
        q->running = 1;
        lx_held.tasks++;
        int r = mod_task_spawn(self, q->name, q_task, q, 128 * 1024);
        if (r < 0) { q->running = 0; lx_held.tasks--; UVMLOG(KLOG_ERR, "%s: no task (%d): its work waits for the next piece", q->name, r); }
    }
    return 1;
}
static int q_idle(void *a) { struct nv_kthread_q *q = a; return (!q->head && !q->busy) || nv_is_down(); }
static int q_gone(void *a) { struct nv_kthread_q *q = a; return !q->running; }
void nv_kthread_q_flush(nv_kthread_q_t *q) { if (q->q_kthread) nv_wait(q_idle, q, 0); }
void nv_kthread_q_stop(nv_kthread_q_t *q)
{
    if (!q->q_kthread) return;
    nv_kthread_q_flush(q);
    q->stop = 1;
    nv_wait(q_gone, q, 0);
    q->q_kthread = 0;
}

/* once, later */
struct later { struct nv_kthread_q_item item; void **slot; void (*fn)(void *); void *arg; uint64_t at; int off; };
static int l_time(void *a) { struct later *l = a; return l->off || clock_us() >= l->at || nv_is_down(); }
static long l_run(void *a, void *b) { (void)b; struct later *l = a; l->fn(l->arg); return 0; }
static void l_task(void *a)
{
    struct later *l = a;
    while (!l_time(l)) if (task_io_wait(l_time, l, l->at) == -EAGAIN) task_yield();
    if (!l->off) { *l->slot = 0; if (!nv_is_down()) nv_enter_for(self, "later", CX_TASK, 0, l_run, l, 0); }
    kmfree(l);
    lx_held.tasks--;
}
int dv_later(void **t, void (*fn)(void *), void *arg, unsigned ms)
{
    if (*t) return -EBUSY;
    struct later *l = nv_fails("uvm later") ? 0 : kzalloc(sizeof *l);
    if (!l) return -ENOMEM;
    l->slot = t; l->fn = fn; l->arg = arg; l->at = clock_us() + ms * 1000ull;
    int r = mod_task_spawn(self, "uvm-later", l_task, l, 128 * 1024);
    if (r < 0) { kmfree(l); return r; }
    lx_held.tasks++;
    *t = l;
    return 0;
}
int dv_later_off(void **t) { struct later *l = *t; if (!l) return 0; l->off = 1; *t = 0; return 1; }

/* ------------------------------------------------------------ /dev/nvidia-uvm */
#define FILE_GET 0x55564D47u            /* our own request on such a file: lx's file */
struct call { void *f; uint32_t req; uint64_t arg, addr, len; int prot, err; uint64_t *pages; struct mm *mm; };
static long c_open(void *a, void *b) { struct call *c = a; (void)b; c->f = lx_open(&c->err); return 0; }
static long c_close(void *a, void *b) { (void)b; lx_close(a); return 0; }
static long c_ioctl(void *a, void *b) { struct call *c = a; (void)b; nv_set_mm(c->mm); return lx_ioctl(c->f, c->req, c->arg); }
static long c_map(void *a, void *b) { struct call *c = a; (void)b; nv_set_mm(c->mm); return lx_mmap(c->f, c->addr, c->len, c->prot, &c->pages); }
static long c_gone(void *a, void *b) { (void)a; (void)b; lx_files_gone(); return 0; }

static void *dev_open(void *ctx, int flags, int *err)
{
    struct call c = { 0 };
    (void)ctx; (void)flags;
    long r = nv_enter_for(self, "uvm open", CX_TASK, 0, c_open, &c, 0);
    if (r || !c.f) { *err = r ? -EIO : c.err; return 0; }
    nopen++;
    mod_get(self);
    return c.f;
}
static struct nv_kthread_q closing;
static struct cl { struct nv_kthread_q_item i; void *f; } *cl_new(void *f) { struct cl *c = kzalloc(sizeof *c); if (c) c->f = f; return c; }
static void cl_run(void *a) { struct cl *c = a; void *f = c->f; kmfree(c); lx_close(f); if (!nopen) lx_files_gone(); }
static void dev_close(void *f)
{
    nopen--;
    if (!nv_is_down()) {
        if (task_self() && !nv_inside()) {
            nv_enter_for(self, "uvm close", CX_TASK, 0, c_close, f, 0);
            if (!nopen) nv_enter_for(self, "uvm close", CX_TASK, 0, c_gone, 0, 0);
        } else {
            struct cl *c = cl_new(f);
            if (c) { nv_kthread_q_item_init(&c->i, cl_run, c); nv_kthread_q_schedule_q_item(&closing, &c->i); }
        }
    }
    mod_put(self);
}
static int dev_ioctl(void *f, uint32_t req, void *arg)
{
    if (req == FILE_GET) { *(void **)arg = f; return 0; }
    if (req == VFS_IOC_LINUX) {
        struct vfs_linux_ioctl *l = arg;
        struct call c = { .f = f, .req = l->req, .arg = l->arg, .mm = l->mm };
        long r = nv_enter_for(self, "uvm request", CX_TASK, 0, c_ioctl, &c, 0);
        return r == -ENODEV || r == -ETIMEDOUT ? -EIO : (int)r;
    }
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        struct uthread *t = ux_cur();
        struct call c = { .f = f, .addr = m->off, .len = m->len, .prot = (int)m->prot, .mm = t && t->up ? t->up->mm : 0 };
        long r = nv_enter_for(self, "uvm mmap", CX_TASK, 0, c_map, &c, 0);
        m->err = r == -ENODEV || r == -ETIMEDOUT ? -EIO : (int)r;
        if (r || !c.pages) return 0;
        uint64_t n = (m->len + 4095) >> 12;
        if (!(m->pages = nv_fails("uvm mmap") ? 0 : kmalloc(n * 8))) m->err = -ENOMEM;     /* the kernel frees this one with kmfree */
        else memcpy(m->pages, c.pages, n * 8);
        dv_free(c.pages);
        return 0;
    }
    return -ENOTTY;
}
void *dv_file(int fd)
{
    vfs_file *v = nv_mm() ? p_file(fd) : 0;
    void *f = 0;
    return v && !vfs_ioctl(v, FILE_GET, &f) ? f : 0;
}
static const struct vfs_node_ops ops = { .ioctl = dev_ioctl, .close = dev_close, .open_priv = dev_open };
static void live(struct ptext *t) { ptext_printf(t, "live\n"); }
static struct ptext_file state = { "/sys/module/nvidia_uvm/initstate", live, 0, 0, 0 };
/* NVIDIA's second device, for its profilers: libcuda looks whether it is there; it cannot be opened */
static void *tools_open(void *ctx, int flags, int *err) { (void)ctx; (void)flags; *err = -ENODEV; return 0; }
static const struct vfs_node_ops tools = { .open_priv = tools_open };
int dv_node(int on)
{
    if (!on && nodes) { vfs_synth_remove("/dev/nvidia-uvm-tools"); vfs_synth_remove(state.path); }
    if (!on) { if (nodes) vfs_synth_remove("/dev/nvidia-uvm"); nodes = 0; return 0; }
    int r = vfs_synth_node_mod("/dev/nvidia-uvm", S_IFCHR | 0666, 510 << 8, &ops, 0, self);
    nodes = !r;
    if (nodes) { vfs_synth_node_mod("/dev/nvidia-uvm-tools", S_IFCHR | 0666, 510 << 8 | 1, &tools, 0, self); ptext_add(&state, self); }
    return r;
}

static const void *card_of(const struct pci_dev *d)
{
    /* the card's windows: registers, its memory, page tables (nvdv_look.c finds the same) */
    struct dv_pci p = { d, d->bus, (unsigned)d->dev << 3 | d->fn, d->vendor, d->device, { d->bar[0], d->bar[1], d->bar[3] }, { d->bar_size[0], d->bar_size[1], d->bar_size[3] } };
    return lx_card(&p);
}

/* ------------------------------------------------------------ the add-on */
static void text(struct ptext *t)
{
    ptext_printf(t, "ready %d\nfiles %d\nblocks %ld bytes %ld\npages %ld peak %ld\nprograms %ld maps %ld put_in %ld taken_out %ld already_gone %ld\ntasks %ld\ndown %d\n",
                 started, nopen, lx_held.blocks, lx_held.bytes, lx_held.pages, lx_held.pages_peak, lx_held.programs, lx_held.maps, lx_held.put_in, lx_held.taken_out, lx_held.not_ours, lx_held.tasks, nv_is_down());
    nv_stack_text(t);
}
/* what goes wrong inside UVM ends by itself, the driver is down after it */
static long bad_fault(void *a, void *b) { (void)a; (void)b; *(volatile int *)0xdead000000002000ull = 1; return 0; }
static long bad_loop(void *a, void *b) { (void)a; (void)b; for (;;) nv_breathe(); return 0; }
static int cmd(struct ptext *t, char *line)
{
    char *w[2];
    int n = ptext_words(line, w, 2), loop = n > 1 && !strcmp(w[1], "loop");
    if (n < 2 || strcmp(w[0], "test") || (!loop && strcmp(w[1], "fault"))) { ptext_printf(t, "test fault, test loop\n"); return -EINVAL; }
    long r = nv_enter_for(self, "uvm test", CX_TASK, 1, loop ? bad_loop : bad_fault, 0, 0);
    ptext_printf(t, "uvm test %s: %ld, the driver is %s\n", w[1], r, nv_is_down() ? "down" : "up");
    return 0;
}
static struct ptext_file file = { "/proc/driver/nvidia/devios-uvm", text, cmd, 0, 0 };

static long do_start(void *a, void *b) { (void)a; (void)b; return lx_start(); }
static long do_stop(void *a, void *b) { (void)a; (void)b; lx_stop(); return 0; }
static int uvm_init(struct module *m)
{
    self = m;
    if (!nv_core_awake()) { UVMLOG(KLOG_ERR, "NVIDIA's core is not awake: first `echo steps 7 > /proc/driver/nvidia/devios`, or 11 for the card"); return -ENODEV; }
    nv_kthread_q_init(&closing, "uvm-close");
    nv_uvm_card_of(card_of);
    long r = nv_enter_for(self, "uvm start", CX_TASK, 0, do_start, 0, 0);
    if (r) { UVMLOG(KLOG_ERR, "UVM did not start (%ld)", r); nv_uvm_card_of(0); return r == -EFAULT ? -EFAULT : -ENODEV; }
    started = 1;
    nv_uvm_loaded(1);
    ptext_add(&file, m);
    UVMLOG(KLOG_INFO, "ready: UVM 620.85.02, step A (no managed memory), %ld blocks, %ld KiB", lx_held.blocks, lx_held.bytes >> 10);
    return 0;
}
static void uvm_exit(struct module *m, int handover)
{
    (void)m; (void)handover;
    if (started && !nv_is_down()) nv_enter_for(self, "uvm stop", CX_TASK, 0, do_stop, 0, 0);
    nv_uvm_card_of(0);
    nv_uvm_loaded(0);
    UVMLOG(lx_held.blocks || lx_held.pages ? KLOG_WARN : KLOG_INFO, "unloaded; %ld blocks, %ld bytes and %ld pages are left", lx_held.blocks, lx_held.bytes, lx_held.pages);
}
MOD_INFO_BEGIN("nvidia-uvm", "620.85.02", "NVIDIA's memory module for computing (UVM)")
    .init = uvm_init, .exit = uvm_exit, .depends = "nvidia",
MOD_INFO_END
