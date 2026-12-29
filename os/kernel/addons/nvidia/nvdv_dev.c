// SPDX-License-Identifier: MIT
/* nvdv_dev.c -- what programs see: /dev/nvidiactl (195:255), /dev/nvidia0 (195:0), /proc/driver/nvidia.  libcuda and
 * nvidia-smi open them, send requests (ioctl) and map what a request has prepared (mmap); the requests go to the core. */
#include "nvdv_core.h"
#include "proc.h"

#define NFILE_MAGIC 0x4E56464Cu
#define NV_FILE_GET 0x4E564647u         /* our own request on such a file: its struct nfile */
#define MAX_ARG     (256u << 10)

struct nevent { struct nevent *next; nv_event_t e; };
struct nfile {
    uint32_t magic;
    int ctl, held, closing;
    nv_file_private_t nvfp;             /* the core's part */
    nv_alloc_mapping_list_node_t *maps; /* what the next mmap maps */
    struct nevent *ev, *ev_tail;
    int plain;                          /* an event without data came */
    NvU32 *gpus;
    int ngpus;
    uint32_t pid;                       /* who opened it */
};
static int nopen, card_open;
int nv_dev_open_files(void) { return nopen; }
#define NF(p) ((struct nfile *)((char *)(p) - offsetof(struct nfile, nvfp)))
static nv_state_t *st_of(const struct nfile *f) { return f->ctl ? &nv_ctl : &nv_card; }

/* ------------------------------------------------------------ what the core asks about files */
nv_state_t *nv_get_state_ptr_from_nvfp(nv_file_private_t *p) { return p ? st_of(NF(p)) : 0; }
nv_state_t *nv_get_ctl_state(void) { return &nv_ctl; }
nv_state_t *nv_get_adapter_state(NvU32 dom, NvU8 bus, NvU8 slot)
{
    return nx.d && nx.at >= ST_CORE && !dom && nx.d->bus == bus && nx.d->dev == slot ? &nv_card : 0;
}
nv_alloc_mapping_list_node_t **nv_acquire_file_va(nv_file_private_t *p, NvBool wr) { (void)wr; return &NF(p)->maps; }  /* no yield until the release: no lock */
void nv_release_file_va(nv_file_private_t *p, NvBool wr) { (void)p; (void)wr; }

static long file_end(void *a, void *b);
static void file_drop(struct nfile *f)
{
    if (f->held || !f->closing) return;
    for (struct nevent *e; (e = f->ev); ) { f->ev = e->next; kmfree(e); }
    for (nv_alloc_mapping_list_node_t *n; (n = f->maps); ) {
        f->maps = n->pNext;
        if (n->context.memArea.pRanges) os_free_mem(n->context.memArea.pRanges);
        os_free_mem(n);
    }
    if (f->gpus) kmfree(f->gpus);
    if (!f->ctl) card_open--;
    nopen--;
    f->magic = 0;
    kmfree(f);
}
nv_file_private_t *nv_get_file_private(NvS32 fd, void **priv)
{
    vfs_file *v = nv_mm() ? p_file(fd) : 0;
    struct nfile *f = 0;
    if (!v || vfs_ioctl(v, NV_FILE_GET, &f) || !f || f->magic != NFILE_MAGIC || f->closing) return 0;
    f->held++;
    *priv = f;
    return &f->nvfp;
}
void nv_put_file_private(void *p) { struct nfile *f = p; f->held--; file_drop(f); }

void nv_post_event(nv_event_t *ev, NvHandle h, NvU32 index, NvU32 info32, NvU16 info16, NvBool data)
{
    struct nfile *f = NF(ev->nvfp);
    if (!data) { f->plain = 1; return; }
    struct nevent *n = nv_kzalloc(sizeof *n, "event");
    if (!n) return;
    n->next = 0;
    n->e = *ev;
    n->e.hObject = h;
    n->e.index = index;
    n->e.info32 = info32;
    n->e.info16 = info16;
    if (f->ev) f->ev_tail->next = n; else f->ev = n;
    f->ev_tail = n;
}
NvS32 nv_get_event(nv_file_private_t *p, nv_event_t *ev, NvU32 *pending)
{
    struct nfile *f = NF(p);
    struct nevent *n = f->ev;
    if (!n) return NV_ERR_GENERIC;
    *ev = n->e;
    if (!(f->ev = n->next)) f->ev_tail = 0;
    *pending = f->ev != 0;
    kmfree(n);
    return NV_OK;
}

static int may_map = 1, revoked = 1;
void nv_acquire_mmap_lock(nv_state_t *nv) { (void)nv; }
void nv_release_mmap_lock(nv_state_t *nv) { (void)nv; }
NvBool nv_get_all_mappings_revoked_locked(nv_state_t *nv) { (void)nv; return revoked; }
void nv_set_safe_to_mmap_locked(nv_state_t *nv, NvBool ok) { (void)nv; may_map = ok; }
NV_STATUS nv_revoke_gpu_mappings(nv_state_t *nv)        /* only for a card that sleeps: ours does not (DynamicPowerManagement 0) */
{
    if (nv == &nv_ctl) return NV_ERR_NOT_SUPPORTED;
    if (!revoked) NVLOG(KLOG_WARN, "the core wants the programs' views of the card taken away: not possible yet");
    return revoked ? NV_OK : NV_ERR_NOT_SUPPORTED;
}

/* the picture the firmware set up lies in the card's memory: the core must leave that memory alone */
#include "vga.h"
void nv_get_screen_info(nv_state_t *nv, NvU64 *pa, NvU32 *w, NvU32 *h, NvU32 *bpp, NvU32 *pitch, NvU64 *size)
{
    uint64_t fb = (uint64_t)(uintptr_t)vga_fb();
    *pa = *size = 0;
    *w = *h = *bpp = *pitch = 0;
    if (!nv->fb || fb < nv->fb->cpu_address || fb >= nv->fb->cpu_address + nv->fb->size) return;
    *pa = fb;
    *w = (NvU32)vga_w;
    *h = (NvU32)vga_h;
    *bpp = 32;
    *pitch = (NvU32)vga_fb_pitch() * 4;
    *size = (NvU64)*pitch * *h;
    NVLOG(KLOG_INFO, "told the core of the picture at %llx, %ux%u, %u bytes a line", (unsigned long long)fb, *w, *h, *pitch);
}
NvBool nv_is_gpu_accessible(nv_state_t *nv) { (void)nv; return NV_TRUE; }
NvBool nv_match_gpu_os_info(nv_state_t *nv, void *info) { return nv->os_state == info; }
NvBool nv_is_rm_firmware_active(nv_state_t *nv) { (void)nv; return NV_FALSE; }

/* ------------------------------------------------------------ open and close */
static void *dev_open(void *ctx, int flags, int *err)
{
    int ctl = ctx != 0;
    (void)flags;
    if (nx.down) { *err = -EIO; return 0; }
    if (nx.at < (ctl ? ST_CORE : ST_READY)) { *err = -ENXIO; return 0; }
    struct nfile *f = nv_kzalloc(sizeof *f, "open file");
    if (!f) { *err = -ENOMEM; return 0; }
    f->magic = NFILE_MAGIC;
    f->ctl = ctl;
    if (proc_cur()) f->pid = (uint32_t)proc_pid(proc_cur());
    nopen++;
    if (!ctl) card_open++;
    mod_get(nx.self);                                       /* not unloaded under a program */
    return f;
}
static long file_end(void *a, void *b)
{
    struct nfile *f = a;
    (void)b;
    nv_for(f->pid);
    rm_cleanup_file_private(nv_stack(), st_of(f), &f->nvfp);
    return 0;
}
static int unheld(void *a) { struct nfile *f = a; return !f->nvfp.event_posting_refcount || nx.down; }
static void file_close(void *a)
{
    struct nfile *f = a;
    if (!nx.down) nv_enter("close", CX_TASK, 0, file_end, f, 0);
    if (!nx.down && !unheld(f)) task_io_wait(unheld, f, clock_us() + 5000000);
    f->closing = 1;
    file_drop(f);
}
static void dev_close(void *ctx)
{
    if (task_self() && !nv_inside()) file_close(ctx);
    else if (nv_queue_fn(&nv_q_all, file_close, ctx)) NVLOG(KLOG_WARN, "a closed file stays in memory: the driver is down");
    mod_put(nx.self);
}

/* ------------------------------------------------------------ requests */
struct req { struct nfile *f; uint32_t nr, size; void *arg; struct mm *mm; int rc; };

static int card_info(nv_ioctl_card_info_t *c, uint32_t n)
{
    memset(c, 0, n * sizeof *c);
    if (nx.at < ST_CARD) return 0;
    if (!n) return -EINVAL;
    c->valid = NV_TRUE;
    c->pci_info.domain = nv_card.pci_info.domain;
    c->pci_info.bus = nv_card.pci_info.bus;
    c->pci_info.slot = nv_card.pci_info.slot;
    c->pci_info.vendor_id = nv_card.pci_info.vendor_id;
    c->pci_info.device_id = nv_card.pci_info.device_id;
    c->gpu_id = nv_card.gpu_id;
    c->interrupt_line = (NvU16)nv_card.interrupt_line;
    c->reg_address = nv_card.regs->cpu_address;
    c->reg_size = nv_card.regs->size;
    c->fb_address = nv_card.fb->cpu_address;
    c->fb_size = nv_card.fb->size;
    c->minor_number = 0;
    return 0;
}
/* the size a request of the layer's own must have (0: not one of them), arrays: a multiple of it */
static uint32_t own_size(uint32_t nr, int *arr)
{
    *arr = 0;
    switch (nr) {
    case NV_ESC_CHECK_VERSION_STR:   return sizeof(nv_ioctl_rm_api_version_t);
    case NV_ESC_ATTACH_GPUS_TO_FD:   *arr = 1; return sizeof(NvU32);
    case NV_ESC_CARD_INFO:           *arr = 1; return sizeof(nv_ioctl_card_info_t);
    case NV_ESC_QUERY_DEVICE_INTR:   return sizeof(nv_ioctl_query_device_intr_t);
    case NV_ESC_SYS_PARAMS:          return sizeof(nv_ioctl_sys_params_t);
    case NV_ESC_WAIT_OPEN_COMPLETE:  return sizeof(nv_ioctl_wait_open_complete_t);
    case NV_ESC_NUMA_INFO:           return sizeof(nv_ioctl_numa_info_t);
    }
    return 0;
}
static long req_run(void *a, void *b)
{
    struct req *r = a;
    struct nfile *f = r->f;
    nvidia_stack_t *sp = nv_stack();
    int arr, only_ctl = r->nr == NV_ESC_CARD_INFO || r->nr == NV_ESC_ATTACH_GPUS_TO_FD || r->nr == NV_ESC_CHECK_VERSION_STR || r->nr == NV_ESC_SYS_PARAMS;
    int only_card = r->nr == NV_ESC_QUERY_DEVICE_INTR || r->nr == NV_ESC_NUMA_INFO;
    (void)b;
    nv_set_mm(r->mm);
    uint32_t own = own_size(r->nr, &arr);
    NV_STATUS s = rm_validate_ioctls(sp, r->nr, r->size);
    if (s == NV_ERR_INVALID_COMMAND) s = own && (arr ? r->size && r->size % own == 0 : r->size == own) ? NV_OK : NV_ERR_INVALID_ARGUMENT;
    if (s != NV_OK || (only_ctl && !f->ctl) || (only_card && f->ctl)) return -EINVAL;
    switch (r->nr) {
    case NV_ESC_CARD_INFO: return card_info(r->arg, r->size / (uint32_t)sizeof(nv_ioctl_card_info_t));
    case NV_ESC_ATTACH_GPUS_TO_FD:
        if (f->gpus) return -EINVAL;
        for (uint32_t i = 0; i < r->size / 4; i++) if (((NvU32 *)r->arg)[i] && (nx.at < ST_READY || ((NvU32 *)r->arg)[i] != nv_card.gpu_id)) return -EINVAL;
        if (!(f->gpus = nv_kzalloc(r->size, "list of cards"))) return -ENOMEM;
        memcpy(f->gpus, r->arg, r->size);
        f->ngpus = (int)(r->size / 4);
        return 0;
    case NV_ESC_CHECK_VERSION_STR: return rm_perform_version_check(sp, r->arg, r->size) == NV_OK ? 0 : -EINVAL;
    case NV_ESC_SYS_PARAMS: return 0;                       /* no memory blocks to put on or off line here */
    case NV_ESC_WAIT_OPEN_COMPLETE: {
        nv_ioctl_wait_open_complete_t *w = r->arg;
        w->rc = 0;
        w->adapterStatus = NV_OK;
        return 0;
    }
    case NV_ESC_NUMA_INFO: {
        nv_ioctl_numa_info_t *n = r->arg;
        if (rm_get_gpu_numa_info(sp, &nv_card, n) != NV_OK) return -EBUSY;
        n->status = NV_IOCTL_NUMA_STATUS_DISABLED;
        n->use_auto_online = 0;
        n->memblock_size = 0;
        return 0;
    }
    case NV_ESC_QUERY_DEVICE_INTR: return -EINVAL;
    }
    return rm_ioctl(sp, st_of(f), &f->nvfp, r->nr, r->arg, r->size) == NV_OK ? 0 : -EINVAL;
}

static int dev_linux(struct nfile *f, struct vfs_linux_ioctl *l)
{
    uint32_t nr = l->req & 0xFF, size = (l->req >> 16) & 0x3FFF;
    uint64_t arg = l->arg;
    if (((l->req >> 8) & 0xFF) != NV_IOCTL_MAGIC) return -ENOTTY;
    if (nr == NV_ESC_IOCTL_XFER_CMD) {
        nv_ioctl_xfer_t x;
        if (size != sizeof x) return -EINVAL;
        if (ucopy_in(l->mm, &x, arg, sizeof x, 1)) return -EFAULT;
        nr = x.cmd;
        size = x.size;
        arg = (uint64_t)NvP64_VALUE(x.ptr);
    }
    if (size > MAX_ARG) return -EINVAL;
    struct req r = { f, nr, size, nv_kzalloc(size ? size : 8, "request"), l->mm, 0 };
    if (!r.arg) return -ENOMEM;
    long rc = ucopy_in(l->mm, r.arg, arg, size, 1) ? -EFAULT : nv_enter("request", CX_TASK, 0, req_run, &r, 0);
    if (rc == -ENODEV || rc == -ETIMEDOUT) rc = -EIO;
    else if (rc != -EFAULT && ucopy_out(l->mm, arg, r.arg, size, 1)) rc = -EFAULT;
    kmfree(r.arg);
    return (int)rc;
}

/* the pages of what the last request prepared; the program gets no more than that request allowed */
static int dev_map(struct nfile *f, struct vfs_mmap *m)
{
    nv_alloc_mapping_list_node_t *n = f->maps;
    uint64_t np = (m->len + 4095) >> 12, i = 0;
    m->err = -EINVAL;
    if (nx.down || f->nvfp.handles || !n || m->off || !np) return 0;
    const nv_alloc_mapping_context_t *c = &n->context;
    if (!(c->prot & NV_PROTECT_WRITEABLE) && (m->prot & 2)) { m->err = -EACCES; return 0; }
    uint64_t *p = 0;
    if (f->ctl) {
        const struct nalloc *a = c->alloc;
        if (!a || c->page_index + np > a->n) { m->err = -ERANGE; return 0; }
        if (!(p = nv_kzalloc((size_t)np * 8, "list of pages"))) { m->err = -ENOMEM; return 0; }
        for (; i < np; i++) p[i] = nalloc_pa(a, c->page_index + i);
        m->wc = a->cache != NV_MEMORY_CACHED;
    } else {
        uint64_t sum = 0;
        for (NvU64 k = 0; k < c->memArea.numRanges; k++) {
            uint64_t s = c->memArea.pRanges[k].start, l = c->memArea.pRanges[k].size;
            int in = 0;
            if ((s | l) & 4095) return 0;
            for (int b = 0; b < NV_GPU_NUM_BARS; b++)       /* only the card's own windows */
                if (nv_card.bars[b].size && s >= nv_card.bars[b].cpu_address && s + l <= nv_card.bars[b].cpu_address + nv_card.bars[b].size) in = 1;
            if (!in) return 0;
            sum += l;
        }
        if (sum != np << 12) { m->err = -ENXIO; return 0; }
        if (!may_map) { m->err = -EAGAIN; return 0; }
        if (!(p = nv_kzalloc((size_t)np * 8, "list of pages"))) { m->err = -ENOMEM; return 0; }
        for (NvU64 k = 0; k < c->memArea.numRanges; k++)
            for (uint64_t o = 0; o < c->memArea.pRanges[k].size; o += 4096) p[i++] = c->memArea.pRanges[k].start + o;
        m->wc = c->caching == NV_MEMORY_WRITECOMBINED;
        revoked = 0;
    }
    m->pages = p;
    m->err = 0;
    return 0;
}

static int dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct nfile *f = ctx;
    if (req == NV_FILE_GET) { *(struct nfile **)arg = f; return 0; }
    if (nx.down) return req == VFS_IOC_LINUX ? -EIO : -ENOTTY;
    if (req == VFS_IOC_LINUX) return dev_linux(f, arg);
    if (req == VFS_IOC_MMAP) return dev_map(f, arg);
    return -ENOTTY;
}
static int dev_poll(void *ctx)
{
    struct nfile *f = ctx;
    if (nx.down) return VFS_POLLHUP;
    if (f->ev) return VFS_POLLIN;
    if (!f->plain) return 0;
    f->plain = 0;
    return VFS_POLLIN;
}
static const struct vfs_node_ops dev_ops = { .ioctl = dev_ioctl, .poll = dev_poll, .close = dev_close, .open_priv = dev_open };

/* ------------------------------------------------------------ /proc/driver/nvidia */
static void version_text(struct ptext *t)
{
    ptext_printf(t, "NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  620.85.02  Release Build  (DeviOS)\nGCC version:  gcc\n");
}
static void params_text(struct ptext *t)
{
    ptext_printf(t, "ResmanDebugLevel: 4294967295\nRmLogonRC: 1\nModifyDeviceFiles: 0\nDeviceFileUID: 0\nDeviceFileGID: 0\nDeviceFileMode: 438\n"
                 "InitializeSystemMemoryAllocations: 1\nEnableMSI: 1\nEnableGpuFirmware: 18\nDynamicPowerManagement: 0\nRegistryDwords: \"\"\n");
}
static void info_text(struct ptext *t)
{
    const NvU8 *u = nv_card.nv_uuid_cache.uuid;
    const char *name = nx.d ? rm_get_device_name(nx.d->device, nx.d->subsys_vendor, nx.d->subsys_id) : 0;
    ptext_printf(t, "Model: \t\t %s\nIRQ:   \t\t %u\n", name ? name : "Unknown", nv_card.interrupt_line);
    if (nv_card.nv_uuid_cache.valid) {
        ptext_printf(t, "GPU UUID: \t GPU-");
        for (int i = 0; i < 16; i++) ptext_printf(t, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", u[i]);
        ptext_printf(t, "\n");
    }
    ptext_printf(t, "Video BIOS: \t %s\nBus Type: \t PCIe\nBus Location: \t 0000:%02x:%02x.%x\nDevice Minor: \t 0\nGPU Firmware: \t %s\nGPU Excluded:\t No\n",
                 nv_card.cached_gpu_info.vbios_version, nx.d ? nx.d->bus : 0, nx.d ? nx.d->dev : 0, nx.d ? nx.d->fn : 0, nv_card.cached_gpu_info.firmware_version);
}
static struct ptext_file p_version = { "/proc/driver/nvidia/version", version_text, 0, 0, 0 }, p_params = { "/proc/driver/nvidia/params", params_text, 0, 0, 0 };
static char info_path[64];
static struct ptext_file p_info = { info_path, info_text, 0, 0, 0 };

static int nodes;                       /* 1 nvidiactl, 2 nvidia0 */
int nv_dev_add(void)
{
    int r = 0;
    if (!(nodes & 1)) {
        r = vfs_synth_node_mod("/dev/nvidiactl", S_IFCHR | 0666, 195 << 8 | 255, &dev_ops, (void *)1, nx.self);
        if (r) return r;
        nodes |= 1;
        ptext_add(&p_version, nx.self);
        ptext_add(&p_params, nx.self);
        nv_names(1);
    }
    if (nx.at < ST_START || (nodes & 2)) return 0;
    r = vfs_synth_node_mod("/dev/nvidia0", S_IFCHR | 0666, 195 << 8, &dev_ops, 0, nx.self);
    if (r) return r;
    nodes |= 2;
    ksnprintf(info_path, sizeof info_path, "/proc/driver/nvidia/gpus/0000:%02x:%02x.%u/information", nx.d->bus, nx.d->dev, nx.d->fn);
    ptext_add(&p_info, nx.self);
    return 0;
}
void nv_dev_remove(void)
{
    if (nodes & 2) { vfs_synth_remove("/dev/nvidia0"); vfs_synth_remove(info_path); }
    if (nodes & 1) { nv_names(0); vfs_synth_remove("/dev/nvidiactl"); vfs_synth_remove("/proc/driver/nvidia/version"); vfs_synth_remove("/proc/driver/nvidia/params"); }
    nodes = 0;
}
