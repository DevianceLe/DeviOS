// SPDX-License-Identifier: MIT
/* nvkms_os.c -- what NVIDIA's nvidia-modeset core (nv-modeset-kernel.o, built from NVIDIA's open source by
 * tools/nvidia/heads.sh) asks of its operating system: the 64 functions of nvidia-modeset-os-interface.h, for the add-on
 * nvidia-heads.ko (docs/multi-monitor.md).  On Linux they are nvidia-modeset-linux.c (NVIDIA, MIT); the shape of the
 * timers, the reference pointers and the kernel client's open/ioctl/close follows that file, written for DeviOS.
 *
 * ONE LOCK, ONE THREAD.  nvkms_lock (a semaphore) is held around every call into the core: the KAPI client's ioctls,
 * opens and closes, and every timer.  Timers and the KAPI's event work run on one task of the add-on, "nv-kms": the
 * core's callbacks from NVIDIA's RM (hotplug, DisplayPort IRQ) may come in any context, and only put a timer on the list
 * (nvkms_alloc_timer_with_ref_ptr): interrupts are closed around the list, kmalloc is safe anywhere.
 *
 * NO USER SPACE.  The only client is our own (nvheads.c, through the KAPI), so copyin/copyout are plain copies, and
 * nothing of /dev/nvidia-modeset exists.  The core reaches NVIDIA's RM through nvidia.ko's nvdv_rmapi, as nvidia-desk.ko
 * does (nvidia_get_rm_ops on Linux).  The GPU list comes from RM's own controls. */
#include "nvheads.h"
#include "nvidia-modeset-os-interface.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "class/cl0000.h"

int nvdv_rmapi(void *ops) __attribute__((weak));
int nvdv_ready(void) __attribute__((weak));

/* ------------------------------------------------------------ a semaphore */
struct nvkms_sema_t { volatile int count; struct waitq q; };

static void sema_down(struct nvkms_sema_t *s)
{
    for (;;) {
        int c = s->count;
        if (c > 0 && __atomic_compare_exchange_n(&s->count, &c, c - 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        if (task_in_main()) { __asm__ volatile ("pause"); continue; }     /* never on the main loop; a spin if it ever is */
        waitq_wait_ms(&s->q, 5);
    }
}

static void sema_up(struct nvkms_sema_t *s)
{
    __atomic_add_fetch(&s->count, 1, __ATOMIC_RELEASE);
    waitq_wake_all(&s->q);
}

static struct nvkms_sema_t nvkms_lock = { 1, { 0 } };

nvkms_sema_handle_t *nvkms_sema_alloc(void)
{
    struct nvkms_sema_t *s = kzalloc(sizeof *s);
    if (s) s->count = 1;
    return s;
}
void nvkms_sema_free(nvkms_sema_handle_t *s) { kmfree(s); }
void nvkms_sema_down(nvkms_sema_handle_t *s) { sema_down(s); }
void nvkms_sema_up(nvkms_sema_handle_t *s) { sema_up(s); }

/* ------------------------------------------------------------ the module's settings (nvidia-modeset's parameters, all at their defaults) */
NvBool nvkms_test_fail_alloc_core_channel(enum NvKmsFailAllocCoreChannelMethod m) { (void)m; return NV_FALSE; }
enum NvKmsFrlRateForce nvkms_force_frl_rate(void) { return NVKMS_FRL_RATE_FORCE_NONE; }
NvBool nvkms_conceal_vrr_caps(void) { return NV_FALSE; }
NvBool nvkms_enhanced_pcon_support(void) { return NV_FALSE; }
NvBool nvkms_output_rounding_fix(void) { return NV_TRUE; }
NvBool nvkms_disable_hdmi_frl(void) { return NV_FALSE; }
NvBool nvkms_disable_vrr_memclk_switch(void) { return NV_FALSE; }
NvBool nvkms_hdmi_deepcolor(void) { return NV_TRUE; }
NvU32 nvkms_max_output_color_bpc(void) { return 0; }
NvBool nvkms_opportunistic_display_sync(void) { return NV_TRUE; }
enum NvKmsDebugForceColorSpace nvkms_debug_force_color_space(void) { return NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE; }
NvBool nvkms_enable_overlay_layers(void) { return NV_TRUE; }
NvBool nvkms_opportunistic_flip_sync(void) { return NV_FALSE; }
NvBool nvkms_debug_logging(void) { return nvh_debug ? NV_TRUE : NV_FALSE; }
void nvkms_extcon_report_hdmi(NvBool state) { (void)state; }
void nvkms_extcon_report_hdmi_audio(NvBool state) { (void)state; }
NvBool nvkms_kernel_supports_syncpts(void) { return NV_FALSE; }
NvBool nvkms_syncpt_op(enum NvKmsSyncPtOp op, NvKmsSyncPtOpParams *p) { (void)op; (void)p; return NV_FALSE; }
NvBool nvkms_fd_is_nvidia_chardev(int fd) { (void)fd; return NV_FALSE; }
void *nvkms_get_per_open_data(int fd) { (void)fd; return 0; }
NvBool nvkms_allow_write_combining(void) { return NV_TRUE; }
struct nvkms_backlight_device *nvkms_register_backlight(NvU32 gpu, NvU32 dpy, void *priv, NvU32 cur)
{
    (void)gpu; (void)dpy; (void)priv; (void)cur;
    return 0;                                   /* the monitors are external: no backlight */
}
void nvkms_unregister_backlight(struct nvkms_backlight_device *bd) { (void)bd; }
/* the core's C++ part (the DisplayPort library) names this for new[] of a negative size; never reached */
void __cxa_throw_bad_array_new_length(void) { klog(KLOG_ERR, "nvidia-heads: nvkms: new[] of an impossible size"); for (;;) __asm__ volatile ("ud2"); }

/* ------------------------------------------------------------ memory, strings, time */
void *nvkms_alloc(size_t size, NvBool zero)
{
    void *p = zero ? kzalloc(size ? size : 1) : kmalloc(size ? size : 1);
    if (p) __atomic_add_fetch(&nvh_kms.allocs, 1, __ATOMIC_RELAXED);
    return p;
}
void nvkms_free(void *p, size_t size)
{
    (void)size;
    if (!p) return;
    __atomic_sub_fetch(&nvh_kms.allocs, 1, __ATOMIC_RELAXED);
    kmfree(p);
}
void *nvkms_memset(void *p, NvU8 c, size_t n) { return memset(p, c, n); }
void *nvkms_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *nvkms_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
int nvkms_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t nvkms_strlen(const char *s) { return strlen(s); }
int nvkms_strcmp(const char *a, const char *b) { return strcmp(a, b); }
NvU64 nvkms_get_usec(void) { return clock_us(); }
void nvkms_yield(void) { task_yield(); }
void nvkms_dump_stack(void) { klog(KLOG_WARN, "nvidia-heads: nvkms asked for a stack dump (none here)"); }

void nvkms_usleep(NvU64 us)
{
    uint64_t until = clock_us() + us;
    if (us >= 2000 && !task_in_main()) task_sleep_ms((uint32_t)(us / 1000 > 4095 ? 4095 : us / 1000));
    while (clock_us() < until) __asm__ volatile ("pause");
}

/* only kernel clients (ours): their "user" addresses are the kernel's */
int nvkms_copyin(void *k, NvU64 u, size_t n) { if (!u) return -EFAULT; memcpy(k, (const void *)(uintptr_t)u, n); return 0; }
int nvkms_copyout(NvU64 u, const void *k, size_t n) { if (!u) return -EFAULT; memcpy((void *)(uintptr_t)u, k, n); return 0; }

int nvkms_vsnprintf(char *s, size_t n, const char *f, va_list ap) { return kvsnprintf(s, n, f, ap); }
int nvkms_snprintf(char *s, size_t n, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = kvsnprintf(s, n, f, ap);
    va_end(ap);
    return r;
}

void nvkms_log(const int level, const char *gpu, const char *msg)
{
    int l = level == NVKMS_LOG_LEVEL_ERROR ? KLOG_ERR : level == NVKMS_LOG_LEVEL_WARN ? KLOG_WARN : KLOG_INFO;
    if (l == KLOG_INFO && !nvh_debug && ++nvh_kms.info_lines > 400) return;   /* the core is talkative at its start */
    klog(l, "nvidia-heads: nvkms: %s%s", gpu ? gpu : "", msg);
}

/* ------------------------------------------------------------ RM */
void nvkms_call_rm(void *ops)
{
    nvidia_kernel_rmapi_ops_t *o = ops;
    __atomic_add_fetch(&nvh_kms.rm_calls, 1, __ATOMIC_RELAXED);
    if (!nvdv_rmapi || nvdv_rmapi(ops)) {
        /* did not get there: the core reads the status of the operation */
        switch (o->op) {
        case NV01_FREE: o->params.free.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_CONTROL: o->params.control.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_ALLOC: o->params.alloc.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_MAP_MEMORY: o->params.mapMemory.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_UNMAP_MEMORY: o->params.unmapMemory.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_MAP_MEMORY_DMA: o->params.mapMemoryDma.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_UNMAP_MEMORY_DMA: o->params.unmapMemoryDma.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_DUP_OBJECT: o->params.dupObject.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_SHARE: o->params.share.status = NV_ERR_OPERATING_SYSTEM; break;
        /* NVKMS reads these too (nvkms-rmapi-dgpu.c: its system memory, its card memory); a status left at 0 would be
         * taken as done.  The last three NVKMS does not send today (its context DMAs, which Ada's display classes need,
         * go through NV04_ALLOC), they are here so that no operation comes back looking done */
        case NV01_ALLOC_MEMORY: o->params.allocMemory64.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_VID_HEAP_CONTROL: if (o->params.pVidHeapControl) o->params.pVidHeapControl->status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_ALLOC_CONTEXT_DMA: o->params.allocContextDma2.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_BIND_CONTEXT_DMA: o->params.bindContextDma.status = NV_ERR_OPERATING_SYSTEM; break;
        case NV04_ADD_VBLANK_CALLBACK: o->params.addVblankCallback.status = NV_ERR_OPERATING_SYSTEM; break;
        default: break;
        }
        __atomic_add_fetch(&nvh_kms.rm_failed, 1, __ATOMIC_RELAXED);
    }
}

/* nvidia.ko stays up at step 11 whether a client has the card open or not: opening it is a check only */
NvBool nvkms_open_gpu(NvU32 gpu, NvBool reset_aware) { (void)reset_aware; return gpu == nvh_gpu_id && nvdv_ready && nvdv_ready() ? NV_TRUE : NV_FALSE; }
void nvkms_close_gpu(NvU32 gpu, NvBool reset_aware) { (void)gpu; (void)reset_aware; }

NvU32 nvkms_enumerate_gpus(nv_gpu_info_t *g)
{
    if (!nvh_gpu_id) return 0;
    memset(&g[0], 0, sizeof g[0]);
    g[0].gpu_id = nvh_gpu_id;
    g[0].pci_info.domain = 0;
    g[0].pci_info.bus = nvh_pci_bus;
    g[0].pci_info.slot = nvh_pci_slot;
    g[0].pci_info.function = 0;
    return 1;
}

/* ------------------------------------------------------------ reference pointers */
struct nvkms_ref_ptr { volatile int refs; void *ptr; };

struct nvkms_ref_ptr *nvkms_alloc_ref_ptr(void *ptr)
{
    struct nvkms_ref_ptr *r = kmalloc(sizeof *r);
    if (r) { r->refs = 1; r->ptr = ptr; }
    return r;
}
void nvkms_inc_ref(struct nvkms_ref_ptr *r) { __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED); }
void *nvkms_dec_ref(struct nvkms_ref_ptr *r)
{
    void *p = r->ptr;
    if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0) kmfree(r);
    return p;
}
void nvkms_free_ref_ptr(struct nvkms_ref_ptr *r)
{
    if (!r) return;
    r->ptr = 0;
    nvkms_dec_ref(r);
}

/* ------------------------------------------------------------ timers and work */
struct nvkms_timer_t {
    struct nvkms_timer_t *next;
    uint64_t due;                       /* clock_us */
    nvkms_timer_proc_t *proc;           /* a timer of the core */
    void (*work)(void *);               /* or work of ours (the KAPI's events) */
    void *data;
    NvU32 u32;
    volatile int cancel, complete;
    int ref, queued;
};

static struct nvkms_timer_t *timers;    /* sorted by due */
static struct waitq kick;
static volatile int stopping, worker_up;

static uint64_t irq_off(void) { uint64_t f; __asm__ volatile ("pushfq; popq %0; cli" : "=r"(f) :: "memory"); return f; }
static void irq_on(uint64_t f) { if (f & 0x200) __asm__ volatile ("sti" ::: "memory"); }

static void put_timer(struct nvkms_timer_t *t)
{
    uint64_t f = irq_off();
    struct nvkms_timer_t **p = &timers;
    while (*p && (*p)->due <= t->due) p = &(*p)->next;
    t->next = *p;
    *p = t;
    t->queued = 1;
    irq_on(f);
    __atomic_add_fetch(&nvh_kms.timers, 1, __ATOMIC_RELAXED);
    if (!task_in_main() && (f & 0x200)) waitq_wake_all(&kick);   /* from a task: wake the worker now; else it looks within 5 ms */
}

static struct nvkms_timer_t *take_due(uint64_t now, uint64_t *next)
{
    uint64_t f = irq_off();
    struct nvkms_timer_t *t = timers;
    if (t && t->due <= now) { timers = t->next; t->queued = 0; }
    else { *next = t ? t->due : 0; t = 0; }
    irq_on(f);
    return t;
}

static void run_one(struct nvkms_timer_t *t)
{
    if (t->work) {                              /* the KAPI's event work takes the lock itself (its ioctls) */
        t->work(t->data);
        kmfree(t);
        return;
    }
    sema_down(&nvkms_lock);
    void *data = t->data;
    if (t->ref) {
        data = nvkms_dec_ref(t->data);
        if (!data) t->cancel = 1;
    }
    if (!t->cancel) {
        t->proc(data, t->u32);
        t->complete = 1;
        __atomic_add_fetch(&nvh_kms.timers_run, 1, __ATOMIC_RELAXED);
    }
    if (t->ref || t->cancel) kmfree(t);  /* a plain timer that ran is freed by nvkms_free_timer */
    sema_up(&nvkms_lock);
}

static void worker(void *arg)
{
    (void)arg;
    worker_up = 1;
    while (!stopping) {
        uint64_t next = 0, now = clock_us();
        struct nvkms_timer_t *t = take_due(now, &next);
        if (t) { run_one(t); continue; }
        uint32_t ms = next ? (uint32_t)((next - now) / 1000) : 5;
        if (ms > 5) ms = 5;                     /* work from interrupt context is noticed within 5 ms */
        if (ms) waitq_wait_ms(&kick, ms); else task_yield();
    }
    worker_up = 0;
}

static struct nvkms_timer_t *new_timer(nvkms_timer_proc_t *proc, void *data, NvU32 u32, NvU64 us, int ref)
{
    struct nvkms_timer_t *t = kzalloc(sizeof *t);
    if (!t) return 0;
    t->proc = proc;
    t->data = data;
    t->u32 = u32;
    t->ref = ref;
    t->due = clock_us() + us;
    put_timer(t);
    return t;
}

nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *proc, void *data, NvU32 u32, NvU64 us)
{
    return new_timer(proc, data, u32, us, 0);
}

NvBool nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *proc, struct nvkms_ref_ptr *r, NvU32 u32, NvU64 us)
{
    nvkms_inc_ref(r);
    if (new_timer(proc, r, u32, us, 1)) return NV_TRUE;
    nvkms_dec_ref(r);
    return NV_FALSE;
}

void nvkms_free_timer(nvkms_timer_handle_t *t)
{
    if (!t) return;
    if (t->complete) { kmfree(t); return; }
    t->cancel = 1;                              /* the worker frees it when it comes due */
}

static void queue_work(void (*fn)(void *), void *data)
{
    struct nvkms_timer_t *t = kzalloc(sizeof *t);
    if (!t) { klog(KLOG_ERR, "nvidia-heads: nvkms: no memory for work"); return; }
    t->work = fn;
    t->data = data;
    t->due = clock_us();
    put_timer(t);
}

/* ------------------------------------------------------------ the kernel client (the KAPI's open, ioctl, close) */
struct nvkms_per_open { void *data; struct NvKmsKapiDevice *device; };

static void kapi_events(void *arg) { nvKmsKapiHandleEventQueueChange(arg); }

void nvkms_event_queue_changed(nvkms_per_open_handle_t *p, NvBool avail)
{
    if (p && avail && p->device) queue_work(kapi_events, p->device);
}

struct nvkms_per_open *nvkms_open_from_kapi(struct NvKmsKapiDevice *device)
{
    struct nvkms_per_open *p = kzalloc(sizeof *p);
    if (!p) return 0;
    p->device = device;
    sema_down(&nvkms_lock);
    p->data = nvKmsOpen(0, NVKMS_CLIENT_KERNEL_SPACE, p);
    sema_up(&nvkms_lock);
    if (!p->data) { kmfree(p); return 0; }
    return p;
}

void nvkms_close_from_kapi(struct nvkms_per_open *p)
{
    sema_down(&nvkms_lock);
    nvKmsClose(p->data);
    p->data = 0;
    p->device = 0;
    sema_up(&nvkms_lock);
    kmfree(p);                                  /* queued event work names the device, not p */
}

NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *p, NvU32 cmd, void *params, const size_t size)
{
    sema_down(&nvkms_lock);
    NvBool r = p->data ? nvKmsIoctl(p->data, cmd, (NvU64)(uintptr_t)params, size) : NV_FALSE;
    sema_up(&nvkms_lock);
    return r;
}
NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *p, NvU32 cmd, void *params, const size_t size)
{
    return nvkms_ioctl_from_kapi(p, cmd, params, size);
}
/* no suspend and resume in DeviOS: the power lock is not needed */
void nvkms_lock_pm_from_kapi(void) {}
void nvkms_unlock_pm_from_kapi(void) {}

/* ------------------------------------------------------------ start and end */
int nvkms_os_start(struct module *self)
{
    stopping = 0;
    int r = mod_task_spawn(self, "nv-kms", worker, 0, 256 * 1024);
    if (r < 0) return r;
    sema_down(&nvkms_lock);
    NvBool ok = nvKmsModuleLoad();
    sema_up(&nvkms_lock);
    if (!ok) { stopping = 1; return -ENOMEM; }
    nvh_kms.loaded = 1;
    return 0;
}

void nvkms_os_stop(void)
{
    if (nvh_kms.loaded) {
        sema_down(&nvkms_lock);
        nvKmsModuleUnload();
        sema_up(&nvkms_lock);
        nvh_kms.loaded = 0;
    }
    /* what is left is cancelled; run it out so that nothing of the core runs after the unload */
    uint64_t until = clock_us() + 2000000;
    for (;;) {
        uint64_t f = irq_off();
        struct nvkms_timer_t *t = timers;
        if (t) { timers = t->next; t->queued = 0; }
        irq_on(f);
        if (!t) break;
        if (t->ref) { nvkms_dec_ref(t->data); kmfree(t); }
        else if (t->work) kmfree(t);
        else if (t->cancel) kmfree(t);
        else t->cancel = 1;                     /* the core still holds it: nvkms_free_timer frees it */
        if (clock_us() > until) break;
    }
    stopping = 1;
    waitq_wake_all(&kick);
}

NvBool nvkms_os_functions(struct NvKmsKapiFunctionsTable *t)
{
    t->versionString = "620.85.02";
    return nvKmsKapiGetFunctionsTableInternal(t);
}
