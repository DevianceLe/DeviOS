// SPDX-License-Identifier: MIT
/* nvdv_heat.c -- the card's temperatures and fans for `sensors` (kernel/gpuheat.h, docs/fans.md "The graphics cards").
 *
 * WHERE THEY COME FROM.  NVIDIA's core shares a page of figures with whoever asks (class 0xde, RM_USER_SHARED_DATA,
 * cl00de.h, described there): the card's firmware writes them into it every 250 ms while a client of the page asks for
 * that group.  nvidia-smi reads its temperatures the same way.  We ask for two groups:
 *   POLL_THERMAL  temperatures[]: the chip (GPU), its memory; NvTemp, signed 24.8 fixed point, degrees C
 *   POLL_FAN      fanCoolerStatus.rpmCurr[16]: each cooler's speed now, rpm
 * Nothing in either group sets anything, and nothing here touches clocks or power.
 *
 * HOW.  The first reading from a task (`ask`) after the card is ready starts the task nv-heat: a client of the core from the
 * kernel's own side (nvdv_rmapi, as nvdv_power.c), the page with those two groups, mapped read only into the kernel.  From then
 * on a reading only copies from that page (no lock, no wait, no call into the core), so sensors' poller may read it on
 * CPU 0.  core_stop() calls nv_heat_end() before the core goes: the page goes with our client, after the last reader.
 *
 * WHAT IS NOT KNOWN.  How many fans a card has, and the duty they run at, are in requests that NVIDIA's open source does not
 * describe (ctrl2080fan.h is empty).  So a fan is counted once it has turned since the card started; a card whose fans all
 * stand (desktop cards stop them while cool) shows one line "stopped".  A laptop's chip (NVC_LAPTOP) has no fans of its own:
 * the embedded controller runs them (sensors_asus.c). */
#include "nvdv_core.h"
#include "gpuheat.h"
#include "nv-kernel-rmapi-ops.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#define RUSD_CUSTOM_INTRINSICS 1
static inline void RusdFenceFunction(void) { __asm__ volatile ("lfence" ::: "memory"); }
static inline void RusdCopyFunction(void *d, const void *s, NvLength n) { memcpy(d, s, n); }
#include "class/cl00de.h"

enum { H_DEV = 0xde520001, H_SUB, H_PAGE };
#define STALE_MS   10000                /* the firmware renews the page every 250 ms: 10 s without a new figure is a stop */
#define RETRY_MS   60000                /* a try that failed: the next one after a minute */

static struct {
    NvHandle cl;                        /* our client of the core, 0: none */
    NV00DE_SHARED_DATA *volatile page;  /* mapped read only, 0: not (yet) */
    void *mapped;                       /* the mapping, while there is one (the page above is 0 while it goes) */
    volatile int opening, readers;
    volatile int stopping;              /* core_stop() has begun: nothing opens until the card is down (and up again) */
    uint64_t tried_ms;                  /* the last try to open */
    int failed;                         /* the last try failed: its status, logged once */
    uint64_t t_seen, t_ms;              /* the temperature's own time stamp, and when it last changed (ours) */
    int hi_fan;                         /* the highest cooler that has turned since the card started, -1 none */
} H = { .hi_fan = -1 };

static NV_STATUS h_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = H.cl;
    o.params.alloc.hObjectParent = parent;
    o.params.alloc.hObjectNew = h;
    o.params.alloc.hClass = cls;
    o.params.alloc.pAllocParms = NV_PTR_TO_NvP64(p);
    o.params.alloc.paramsSize = n;
    return nvdv_rmapi(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.alloc.status;
}
static void h_close(void)               /* the page's mapping first (as nvdv_power.c), then the client with all that is in it */
{
    nvidia_kernel_rmapi_ops_t o;
    if (!H.cl) return;
    if (H.mapped) {
        memset(&o, 0, sizeof o);
        o.op = NV04_UNMAP_MEMORY;
        o.params.unmapMemory.hClient = H.cl;
        o.params.unmapMemory.hDevice = H_SUB;
        o.params.unmapMemory.hMemory = H_PAGE;
        o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(H.mapped);
        nvdv_rmapi(&o);
        H.mapped = 0;
    }
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = H.cl;
    o.params.free.hObjectOld = H.cl;
    nvdv_rmapi(&o);
    H.cl = 0;
}

static void h_open(void *unused)        /* the task nv-heat: one try */
{
    (void)unused;
    NvHandle c = 0;
    NV0080_ALLOC_PARAMETERS d;
    NV2080_ALLOC_PARAMETERS s;
    NV00DE_ALLOC_PARAMETERS a;
    nvidia_kernel_rmapi_ops_t o;
    NV_STATUS st;
    const char *at = "client";
    memset(&d, 0, sizeof d);
    memset(&s, 0, sizeof s);
    memset(&a, 0, sizeof a);
    a.polledDataMask = NV00DE_RUSD_POLL_THERMAL | NV00DE_RUSD_POLL_FAN;
    if ((st = h_alloc(0, 0, NV01_ROOT, &c, sizeof c)) || !c) goto out;
    H.cl = c;
    at = "device";
    if ((st = h_alloc(H.cl, H_DEV, NV01_DEVICE_0, &d, sizeof d))) goto out;
    at = "subdevice";
    if ((st = h_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &s, sizeof s))) goto out;
    at = "page of figures";
    if ((st = h_alloc(H_SUB, H_PAGE, RM_USER_SHARED_DATA, &a, sizeof a))) goto out;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = H.cl;
    o.params.mapMemory.hDevice = H_SUB;
    o.params.mapMemory.hMemory = H_PAGE;
    o.params.mapMemory.length = sizeof(NV00DE_SHARED_DATA);
    o.params.mapMemory.flags = NVOS33_FLAGS_ACCESS_READ_ONLY;
    at = "mapping";
    if (nvdv_rmapi(&o)) st = NV_ERR_OPERATING_SYSTEM;
    else if (!(st = o.params.mapMemory.status) && !NvP64_VALUE(o.params.mapMemory.pLinearAddress)) st = NV_ERR_INVALID_ADDRESS;
    if (st) goto out;
    H.mapped = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    H.t_seen = 0;
    H.t_ms = clock_ms();
    __atomic_store_n(&H.page, (NV00DE_SHARED_DATA *)NvP64_VALUE(o.params.mapMemory.pLinearAddress), __ATOMIC_RELEASE);
    if (H.failed) NVLOG(KLOG_INFO, "heat: the card's temperatures and fans read now");
    H.failed = 0;
    __atomic_store_n(&H.opening, 0, __ATOMIC_RELEASE);
    return;
out:
    h_close();
    if (!H.failed) NVLOG(KLOG_WARN, "heat: the card's temperatures cannot be read (%s: status 0x%x); tried again every minute", at, st);
    H.failed = st ? (int)st : -1;
    __atomic_store_n(&H.opening, 0, __ATOMIC_RELEASE);
}

/* core_stop(): before the core goes.  Readers that are inside finish first (they only copy a few bytes) */
void nv_heat_end(void)
{
    H.stopping = 1;
    __atomic_store_n(&H.page, (NV00DE_SHARED_DATA *)0, __ATOMIC_RELEASE);
    for (int i = 0; i < 5000 && __atomic_load_n(&H.opening, __ATOMIC_ACQUIRE); i++) task_sleep_ms(1);       /* a try under way ends first */
    __atomic_store_n(&H.page, (NV00DE_SHARED_DATA *)0, __ATOMIC_RELEASE);
    for (int i = 0; i < 1000 && __atomic_load_n(&H.readers, __ATOMIC_ACQUIRE); i++) task_sleep_ms(1);
    h_close();
    H.hi_fan = -1;
    H.tried_ms = 0;
}

static int temp_mc(const RUSD_TEMPERATURE *t)
{
    if (t->lastModifiedTimestamp == RUSD_TIMESTAMP_INVALID || t->lastModifiedTimestamp == RUSD_TIMESTAMP_WRITE_IN_PROGRESS) return GPU_HEAT_NONE;
    int64_t mc = (int64_t)t->temperature * 1000 / 256;
    return mc < -40000 || mc > 150000 ? GPU_HEAT_NONE : (int)mc;
}

static int h_read(struct gpu_heat *h, NV00DE_SHARED_DATA *p)
{
    RUSD_TEMPERATURE g, m;
    RUSD_FAN_COOLER_STATUS f;
    memset(&g, 0, sizeof g);
    memset(&m, 0, sizeof m);
    memset(&f, 0, sizeof f);
    if (!RUSD_READ_DATA(p, temperatures[RUSD_TEMPERATURE_TYPE_GPU], &g)) return 0;
    RUSD_READ_DATA(p, temperatures[RUSD_TEMPERATURE_TYPE_MEMORY], &m);
    int fans = RUSD_READ_DATA(p, fanCoolerStatus, &f) && f.lastModifiedTimestamp != RUSD_TIMESTAMP_INVALID;
    uint64_t now = clock_ms();
    if (g.lastModifiedTimestamp != H.t_seen) { H.t_seen = g.lastModifiedTimestamp; H.t_ms = now; }
    else if (now - H.t_ms > STALE_MS) return 0;             /* the firmware stopped renewing it: no figure rather than an old one */
    if ((h->temp_mc = temp_mc(&g)) == GPU_HEAT_NONE) return 0;
    h->mem_mc = temp_mc(&m);
    ksnprintf(h->name, sizeof h->name, "NVIDIA %s", nx.card ? nx.card->name : "");
    if (!nx.card) ksnprintf(h->name, sizeof h->name, "NVIDIA 10de:%04x", nx.d ? nx.d->device : 0);
    strlcpy(h->src, "nvidia", sizeof h->src);
    for (int i = 0; i < GPU_HEAT_FANS; i++) h->fan_rpm[i] = h->fan_pct[i] = -1;
    if (nx.card && nx.card->flags & NVC_LAPTOP) {
        strlcpy(h->ctl, "the laptop's embedded controller", sizeof h->ctl);
        return 1;
    }
    if (!fans) { strlcpy(h->note, "the card reports no fan speeds", sizeof h->note); return 1; }
    for (int i = 0; i < (int)RUSD_FAN_COOLER_MAX_COOLERS && i < GPU_HEAT_FANS; i++)
        if (f.info.rpmCurr[i] && f.info.rpmCurr[i] < 20000 && i > H.hi_fan) H.hi_fan = i;
    h->nfan = H.hi_fan + 1 > 0 ? H.hi_fan + 1 : 1;
    h->fans_stopped = 1;
    for (int i = 0; i < h->nfan; i++) {
        h->fan_rpm[i] = f.info.rpmCurr[i] < 20000 ? (int)f.info.rpmCurr[i] : -1;
        if (h->fan_rpm[i] != 0) h->fans_stopped = 0;
    }
    strlcpy(h->ctl, "the card's own curve (NVIDIA's firmware)", sizeof h->ctl);
    return 1;
}

int nv_heat(struct gpu_heat *h, int max, int ask)
{
    if (max < 1 || !nx.d) return 0;
    if (!nvdv_ready()) {
        if (nx.at < ST_READY) H.stopping = 0;          /* down: the next start of the card may open it again */
        return 0;
    }
    memset(h, 0, sizeof *h);
    __atomic_add_fetch(&H.readers, 1, __ATOMIC_ACQ_REL);
    NV00DE_SHARED_DATA *p = __atomic_load_n(&H.page, __ATOMIC_ACQUIRE);
    int r = p && nvdv_ready() ? h_read(h, p) : 0;
    __atomic_sub_fetch(&H.readers, 1, __ATOMIC_ACQ_REL);
    if (!p && ask && !H.cl && !H.stopping && (!H.tried_ms || clock_ms() - H.tried_ms > (H.failed ? RETRY_MS : 2000)) && !__atomic_exchange_n(&H.opening, 1, __ATOMIC_ACQ_REL)) {
        H.tried_ms = clock_ms();
        if (nv_spawn("nv-heat", h_open, 0, 64 * 1024)) __atomic_store_n(&H.opening, 0, __ATOMIC_RELEASE);
    }
    return r;
}
MOD_EXPORT(nv_heat)

void nv_heat_text(struct ptext *t)      /* a line of /proc/driver/nvidia/devios */
{
    struct gpu_heat h;
    if (!nv_heat(&h, 1, 1)) { ptext_printf(t, "heat %s\n", H.failed ? "cannot be read" : "not read yet"); return; }
    ptext_printf(t, "heat gpu %d", h.temp_mc / 1000);
    if (h.mem_mc != GPU_HEAT_NONE) ptext_printf(t, " memory %d", h.mem_mc / 1000);
    ptext_printf(t, " C");
    for (int i = 0; i < h.nfan; i++) ptext_printf(t, "%s%d", i ? " " : ", fans ", h.fan_rpm[i]);
    ptext_printf(t, "%s\n", h.nfan ? " rpm" : "");
}
