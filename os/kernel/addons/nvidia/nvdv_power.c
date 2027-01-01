// SPDX-License-Identifier: MIT
/* nvdv_power.c -- the card's power limit: `echo "power 170" > /proc/driver/nvidia/devios` (or "power max"), what `nvidia-smi -pl` does under Linux.
 * "max" is the card's usual limit.  A number above it, up to the card's own maximum, is set only when a machine's nvidia.on names it: the
 * owner's word for that machine (the second test PC's 198 W, "if we can do 198, let's do it"; every other machine stays at its usual limit)
 * (docs/nvidia.md).  Programs cannot set it: to NVIDIA's core every program is an ordinary user here (os_is_administrator).  This goes in from the
 * kernel's own side, as nvidia-desk.ko does (nvdv_rmapi).
 *
 * TWO REQUESTS WITHOUT A PUBLIC DESCRIPTION.  NVIDIA's open source passes them on to the card's firmware and says nothing about what is in them.
 *   P_INFO  20512 bytes, all 0 when asked; the answer has the smallest, the usual and the largest limit in milliwatts in the words 573, 574, 575
 *   P_SET   12 bytes: 0xfe01, the limit in milliwatts, 0
 * So this is for that chip only (NVC_POWER in nvdv_cards.c: the GB206 desktop boards), and nothing is set when the answer does not look as it did then.  What
 * the limit is now comes from the page of figures that the core shares with programs (class 0xde), and that one is described. */
#include "nvdv_core.h"
#include "nv-kernel-rmapi-ops.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#define RUSD_CUSTOM_INTRINSICS 1
static inline void RusdFenceFunction(void) { __asm__ volatile ("lfence" ::: "memory"); }
static inline void RusdCopyFunction(void *d, const void *s, NvLength n) { memcpy(d, s, n); }
#include "class/cl00de.h"

#define P_INFO  0x2080a618u
#define P_SET   0x2080e61eu
#define P_WORDS (20512 / 4)
#define P_FIRST 0x0000fe01u
#define P_WAIT  3000                    /* the core renews the page of figures every second or so */
enum { H_DEV = 0xde510001, H_SUB, H_PAGE };

static NvHandle cl;                     /* our client of the core, while one is open */

static NV_STATUS p_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = cl;
    o.params.alloc.hObjectParent = parent;
    o.params.alloc.hObjectNew = h;
    o.params.alloc.hClass = cls;
    o.params.alloc.pAllocParms = NV_PTR_TO_NvP64(p);
    o.params.alloc.paramsSize = n;
    return nvdv_rmapi(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.alloc.status;
}
static NV_STATUS p_ask(NvU32 cmd, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_CONTROL;
    o.params.control.hClient = cl;
    o.params.control.hObject = H_SUB;
    o.params.control.cmd = cmd;
    o.params.control.params = NV_PTR_TO_NvP64(p);
    o.params.control.paramsSize = n;
    return nvdv_rmapi(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.control.status;
}
static void p_close(void)               /* the client goes with all that is in it */
{
    nvidia_kernel_rmapi_ops_t o;
    if (!cl) return;
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = cl;
    o.params.free.hObjectOld = cl;
    nvdv_rmapi(&o);
    cl = 0;
}
static int p_open(void)
{
    NvHandle c = 0;
    NV0080_ALLOC_PARAMETERS d;
    NV2080_ALLOC_PARAMETERS s;
    memset(&d, 0, sizeof d);
    memset(&s, 0, sizeof s);
    if (p_alloc(0, 0, NV01_ROOT, &c, sizeof c) || !c) return 0;
    cl = c;
    if (!p_alloc(cl, H_DEV, NV01_DEVICE_0, &d, sizeof d) && !p_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &s, sizeof s)) return 1;
    p_close();
    return 0;
}

/* the limit that was asked for last, in milliwatts; 0: the card does not tell.  want: wait until it is that one */
static uint32_t p_now(uint32_t want)
{
    NV00DE_ALLOC_PARAMETERS a;
    nvidia_kernel_rmapi_ops_t o;
    RUSD_POWER_LIMITS l;
    uint32_t got = 0;
    memset(&a, 0, sizeof a);
    a.polledDataMask = NV00DE_RUSD_POLL_POWER;
    if (p_alloc(H_SUB, H_PAGE, RM_USER_SHARED_DATA, &a, sizeof a)) return 0;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = cl;
    o.params.mapMemory.hDevice = H_SUB;
    o.params.mapMemory.hMemory = H_PAGE;
    o.params.mapMemory.length = sizeof(NV00DE_SHARED_DATA);
    o.params.mapMemory.flags = NVOS33_FLAGS_ACCESS_READ_ONLY;
    if (nvdv_rmapi(&o) || o.params.mapMemory.status || !NvP64_VALUE(o.params.mapMemory.pLinearAddress)) return 0;
    NV00DE_SHARED_DATA *p = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    for (uint64_t end = clock_ms() + P_WAIT; ; task_sleep_ms(50)) {
        memset(&l, 0, sizeof l);
        if (RUSD_READ_DATA(p, powerLimitGpu, &l) && l.lastModifiedTimestamp != RUSD_TIMESTAMP_INVALID) got = l.info.requestedmW;
        if ((got && (!want || got == want)) || clock_ms() > end || !nvdv_ready()) break;
    }
    memset(&o, 0, sizeof o);
    o.op = NV04_UNMAP_MEMORY;
    o.params.unmapMemory.hClient = cl;
    o.params.unmapMemory.hDevice = H_SUB;
    o.params.unmapMemory.hMemory = H_PAGE;
    o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(p);
    nvdv_rmapi(&o);
    return got;
}

/* the answer looks as it did when it was seen, and these are its three limits */
static int p_limits(const uint32_t *w, uint32_t *min, uint32_t *usual, uint32_t *max)
{
    if (w[569] != 0xffff0000 || w[570] != 0xffff || w[571] != 0x40 || w[576] != 0xffffffff) return 0;
    *min = w[573];
    *usual = w[574];
    *max = w[575];
    return *min >= 50000 && *min <= w[574] && w[574] <= *max && *max <= 600000;
}

static int p_set(uint32_t watts)        /* 0: the card's usual limit */
{
    uint32_t min = 0, usual = 0, max = 0, was, now, set[3] = { P_FIRST, 0, 0 }, *w;
    NV_STATUS s;
    if (!p_open()) { NVLOG(KLOG_ERR, "power limit: no client of NVIDIA's core: nothing was set"); return -EIO; }
    if (!(w = kzalloc(P_WORDS * 4))) return -ENOMEM;
    s = p_ask(P_INFO, w, P_WORDS * 4);
    int known = !s && p_limits(w, &min, &usual, &max);
    kmfree(w);
    if (!known) { NVLOG(KLOG_ERR, "power limit: the card does not describe its limits in the way that is known (status 0x%x): nothing was set", s); return -EIO; }
    set[1] = watts ? watts * 1000 : usual;   /* "max" is the usual limit: nothing goes above it unless a number says so */
    if (set[1] < min || set[1] > max) { NVLOG(KLOG_WARN, "power limit: %u W is not between the card's %u and %u W: nothing was set", watts, min / 1000, max / 1000); return -EINVAL; }
    was = p_now(0);
    if (was == set[1]) { NVLOG(KLOG_INFO, "power limit %u W (it was that already)", set[1] / 1000); return 0; }
    if ((s = p_ask(P_SET, set, sizeof set))) { NVLOG(KLOG_ERR, "power limit: the card refused %u W (status 0x%x)", set[1] / 1000, s); return -EIO; }
    p_close();                          /* and it has to stay when the one who set it is gone */
    now = p_open() ? p_now(set[1]) : 0;
    if (now && now != set[1]) { NVLOG(KLOG_ERR, "power limit: the card took %u W, but its limit is %u W", set[1] / 1000, now / 1000); return -EIO; }
    char b[16] = "not told";
    if (was) ksnprintf(b, sizeof b, "%u", was / 1000);
    NVLOG(KLOG_INFO, "power limit %u W (was %s)%s%s", set[1] / 1000, b, set[1] > usual ? ", above the card's usual limit: this machine's own setting" : "",
          now ? "" : "; the card has not confirmed it");
    return 0;
}

static int busy;
int nv_power(const char *v)
{
    uint32_t w = 0;
    int n = 0;
    while (v[n] >= '0' && v[n] <= '9' && n < 5) w = w * 10 + (uint32_t)(v[n++] - '0');
    if (strcmp(v, "max") && (!n || n > 4 || v[n] || !w)) { NVLOG(KLOG_WARN, "power limit: say it in watts, or max: nothing was set"); return -EINVAL; }
    if (!nvdv_ready() || !nx.d) { NVLOG(KLOG_WARN, "power limit: the card is not ready: nothing was set"); return -ENODEV; }
    if (!nx.card || !(nx.card->flags & NVC_POWER)) { NVLOG(KLOG_WARN, "power limit: only for a GB206 desktop card (10de:2d04), not for 10de:%04x: nothing was set", nx.d->device); return -ENODEV; }
    if (busy) return -EBUSY;
    busy = 1;
    int r = p_set(w);
    p_close();
    busy = 0;
    return r;
}
