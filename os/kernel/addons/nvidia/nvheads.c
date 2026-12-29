// SPDX-License-Identifier: MIT
/* nvheads.c -- the add-on nvidia-heads.ko: the monitors of an NVIDIA card (GB206, AD107) lit by NVIDIA's nvidia-modeset, each
 * head with a picture of its own for dv-compositor (docs/multi-monitor.md), or only the monitor of the kernel's own screen.
 *
 * THE WAY.  NVIDIA's own nvidia-modeset core (NVKMS, nv-modeset-kernel.o: NVIDIA's open source, built unchanged but for one
 * member's name, by tools/nvidia/heads.sh) runs inside this add-on on our operating-system layer (nvkms_os.c), and this file
 * is a client of its kernel interface (the KAPI that nvidia-drm uses on Linux).  NVKMS does the mode sets: output resources,
 * timings, the memory check for all heads, HDMI and the DisplayPort link training.  It reaches NVIDIA's RM through the
 * running nvidia.ko (nvdv_rmapi), which does not change.
 *
 * STAGES (heads.stage=N, or "stage N" in /etc/devios/nvidia-heads.on; default 1, see ONE MONITOR):
 *   1 look   through RM only, with a client of our own: the card's displays, which have a monitor, which are lit, the
 *            connector, each monitor's EDID (maker, product, year, size, own mode); changes nothing
 *   2 take   NVKMS takes the display; every connected display gets its preferred mode, a head and a picture in the card's
 *            memory, all in one mode set; /dev/nvheads gives the pictures to dv-compositor (nvheads_io.h)
 * Stage 1 always runs first: its names ("DP-1", "HDMI-A-1": the kind and the count in the order of the display ids, as
 * Linux's nvidia-drm numbers them) are the names stage 2 and outputs.conf use.
 *
 * GOING BACK.  A failure in stage 2 undoes what NVKMS has (heads off, pictures freed, the device freed, its core unloaded).
 * /var/lib/devios/nvidia-heads.start is written before stage 2 and goes after 120 s with the heads up, or at an unload in
 * order: while it is there a load does nothing ("the last start did not last").  An unload turns the heads off first.
 *
 * ONE MONITOR.  Without nvidia-heads.on ("Use multiple monitors" in Settings > Displays) only the display that shows the kernel's
 * own screen gets a head (the one the firmware lit); the others stay dark, as with the firmware.  Up to stage 2 by itself only on
 * a chip where stage 2 has run (NVC_KMS_RAN), else stage 1 (look) until somebody asks for stage 2 while looking at the monitor;
 * nothing on a laptop whose screen another chip shows (its panel is not this card's).  dv-nvidia loads it unless
 * /etc/devios/nvidia-heads.off is there.
 *
 * THE KERNEL'S SCREEN STAYS SEEN.  On a card that shows the screen, stage 2 goes on only when one head shows the kernel's own
 * screen (the console head: the taskbar, the panic screen, Recovery); else it gives the display back to the firmware's picture.
 *
 * THE SHUTDOWN.  power.ko fades the kernel's screen at a power-off or restart; the other heads fade with it
 * (nvheads_shutdown_level), so no monitor keeps the last desktop until the power goes.
 *
 * WHERE IT RUNS.  Only beside nvidia.ko at step 11, a card with NVC_KMS in nvdv_cards.c, and not beside nvidia-desk.ko (both
 * want the display).  It names no PCI ids, so no computer loads it by itself. */
#include "nvheads.h"
#include "nvheads_io.h"
#include "nvdv_cards.h"
#include "vfs.h"
#include "uproc.h"
#include "vga.h"
#include "class/cl0000.h"
#include "class/cl0073.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl0073/ctrl0073system.h"
#include "ctrl/ctrl0073/ctrl0073specific.h"
#include "ctrl/ctrl0073/ctrl0073dfp.h"
#include "nvkms-api-types.h"
#include "nvkms-format.h"

int nvdv_rmapi(void *ops) __attribute__((weak));
int nvdv_ready(void) __attribute__((weak));
struct NvKmsKapiMemory *nvh_console_memory(struct NvKmsKapiDevice *device, NvU64 size);     /* nvheads_con.c */

#define ON_FILE   "/etc/devios/nvidia-heads.on"
#define MARK      "/var/lib/devios/nvidia-heads.start"
#define LAST_S    120u
#define MAX_DPY   16

int nvh_debug;
NvU32 nvh_gpu_id;
uint8_t nvh_pci_bus, nvh_pci_slot;
struct nvh_kms_stats nvh_kms;

enum { H_DEV = 0x4e480001, H_SUB, H_COMMON };

struct dpy {
    uint32_t id;
    int kind;                           /* 0 other, 1 DP, 2 HDMI, 3 DVI */
    int connected, lit;                 /* lit: the head it is lit on + 1 */
    char name[16];
    char mfr[4];
    uint16_t product;
    int year, cw, ch;                   /* EDID: the year it was made, cm */
    int mw, mh, mhz;                    /* its own mode (the first detailed timing) */
    /* stage 2: the modes NVKMS offers for it (Settings > Displays lists them) */
#define NVH_MODES 24
    int nm, pm;                         /* how many, the preferred one's index (-1) */
    uint16_t m_w[NVH_MODES], m_h[NVH_MODES];
    uint32_t m_mhz[NVH_MODES];
};

/* Settings > Displays (nvidia-heads.on): "mode NAME WxH[@HZ]" a mode of its own, "off NAME" no head for it */
#define NVH_WANT 8
static struct want { char name[16]; int w, h, hz, off; } want[NVH_WANT];
static int nwant;
static struct want *want_of(const char *name)
{
    for (int i = 0; i < nwant; i++) if (!strcmp(want[i].name, name)) return &want[i];
    return 0;
}
static struct want *want_add(const char *name)
{
    struct want *w = want_of(name);
    if (w || nwant == NVH_WANT) return w;
    w = &want[nwant++];
    memset(w, 0, sizeof *w);
    strlcpy(w->name, name, sizeof w->name);
    return w;
}

struct head {
    int used, hw, dpy;                  /* the card's head, the display's index in D.d */
    int console;                        /* it shows the kernel's own screen (the firmware's picture, vga.c draws there) */
    uint32_t display;
    struct NvKmsKapiDisplayMode mode;
    struct NvKmsKapiMemory *mem;
    struct NvKmsKapiSurface *surf;
    void *cpu;
    uint32_t pitch;
    uint64_t size;
    uint64_t frames, rects;
};

static struct {
    struct module *self;
    int stage, at;
    char why[160];
    NvHandle cl;
    int nd;
    struct dpy d[MAX_DPY];
    /* stage 2 */
    struct NvKmsKapiFunctionsTable f;
    struct NvKmsKapiDevice *dev;
    int owned, nh, numHeads;
    struct head h[NVH_MAX];
    int marked, devnode;
    uint64_t up_at;
    uint32_t events;
    char console[16];                   /* "console NAME": the display that shows the kernel's screen; default the one the firmware lit */
    int con_dpy;                        /* its index in D.d, -1: the first that can show the kernel's size */
    int one;                            /* no nvidia-heads.on: only the display of the kernel's screen gets a head */
    int shows;                          /* the firmware's picture lies in this card's BAR1: the card shows the kernel's screen */
    int stage_set;                      /* heads.stage= or "stage N" was given */
} D = { .stage = 1, .con_dpy = -1 };

static const char *const stage_name[] = { "nothing", "look", "take" };
#define LAST_STAGE 2

static int failed(int stage, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int failed(int stage, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(D.why, sizeof D.why, fmt, ap);
    va_end(ap);
    HLOG(KLOG_ERR, "[%d %s] stops here: %s", stage, stage_name[stage], D.why);
    return -EIO;
}

/* ------------------------------------------------------------ RM, with a client of our own (stage 1) */
static NV_STATUS rm_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = D.cl;
    o.params.alloc.hObjectParent = parent;
    o.params.alloc.hObjectNew = h;
    o.params.alloc.hClass = cls;
    o.params.alloc.pAllocParms = NV_PTR_TO_NvP64(p);
    o.params.alloc.paramsSize = n;
    return nvdv_rmapi(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.alloc.status;
}

static NV_STATUS rm_ctrl(NvHandle obj, NvU32 cmd, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_CONTROL;
    o.params.control.hClient = D.cl;
    o.params.control.hObject = obj;
    o.params.control.cmd = cmd;
    o.params.control.params = NV_PTR_TO_NvP64(p);
    o.params.control.paramsSize = n;
    return nvdv_rmapi(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.control.status;
}

static void rm_drop_client(void)
{
    if (!D.cl) return;
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = D.cl;
    o.params.free.hObjectParent = D.cl;
    o.params.free.hObjectOld = D.cl;
    nvdv_rmapi(&o);
    D.cl = 0;
}

/* ------------------------------------------------------------ stage 1: look */
static void edid_parse(struct dpy *d, const uint8_t *b, unsigned n)
{
    static const uint8_t magic[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (n < 128 || memcmp(b, magic, 8)) return;
    uint16_t id = (uint16_t)(b[8] << 8 | b[9]);
    d->mfr[0] = (char)('@' + (id >> 10 & 31)); d->mfr[1] = (char)('@' + (id >> 5 & 31)); d->mfr[2] = (char)('@' + (id & 31)); d->mfr[3] = 0;
    d->product = (uint16_t)(b[10] | b[11] << 8);
    d->year = b[17] ? 1990 + b[17] : 0;
    d->cw = b[21]; d->ch = b[22];
    const uint8_t *t = b + 54;                         /* the first detailed timing: the monitor's own mode */
    uint32_t clk = (uint32_t)(t[0] | t[1] << 8) * 10000u;
    uint32_t ha = (uint32_t)(t[2] | (t[4] & 0xf0) << 4), hb = (uint32_t)(t[3] | (t[4] & 0x0f) << 8);
    uint32_t va = (uint32_t)(t[5] | (t[7] & 0xf0) << 4), vb = (uint32_t)(t[6] | (t[7] & 0x0f) << 8);
    if (clk && ha && va) {
        d->mw = (int)ha; d->mh = (int)va;
        d->mhz = (int)(((uint64_t)clk * 1000 + (uint64_t)(ha + hb) * (va + vb) / 2) / ((uint64_t)(ha + hb) * (va + vb)));
    }
}

static int st_look(void)
{
    NvHandle cl = 0;
    D.cl = 0;
    D.nd = 0;
    if (rm_alloc(0, 0, NV01_ROOT, &cl, sizeof cl) || !cl) return failed(1, "no client of NVIDIA's core");
    D.cl = cl;
    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids;
    memset(&ids, 0, sizeof ids);
    NV_STATUS s = rm_ctrl(D.cl, NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS, &ids, sizeof ids);
    if (s || ids.gpuIds[0] == NV0000_CTRL_GPU_INVALID_ID) return failed(1, "the card's id: status 0x%x", s);
    nvh_gpu_id = ids.gpuIds[0];
    NV0080_ALLOC_PARAMETERS dp;
    memset(&dp, 0, sizeof dp);
    NV2080_ALLOC_PARAMETERS sp;
    memset(&sp, 0, sizeof sp);
    if ((s = rm_alloc(D.cl, H_DEV, NV01_DEVICE_0, &dp, sizeof dp))) return failed(1, "device: status 0x%x", s);
    if ((s = rm_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &sp, sizeof sp))) return failed(1, "subdevice: status 0x%x", s);
    if ((s = rm_alloc(H_DEV, H_COMMON, NV04_DISPLAY_COMMON, 0, 0))) return failed(1, "display common: status 0x%x", s);

    NV0073_CTRL_SYSTEM_GET_SUPPORTED_PARAMS sup;
    memset(&sup, 0, sizeof sup);
    if ((s = rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SYSTEM_GET_SUPPORTED, &sup, sizeof sup))) return failed(1, "the card's displays: status 0x%x", s);
    NV0073_CTRL_SYSTEM_GET_CONNECT_STATE_PARAMS con;
    memset(&con, 0, sizeof con);
    con.displayMask = sup.displayMask;
    if ((s = rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SYSTEM_GET_CONNECT_STATE, &con, sizeof con)))
        HLOG(KLOG_WARN, "[1 look] which displays have a monitor: status 0x%x", s);
    uint32_t lit[8] = { 0 };
    for (int h = 0; h < 8; h++) {
        NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS a;
        memset(&a, 0, sizeof a);
        a.head = (NvU32)h;
        if (!rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SYSTEM_GET_ACTIVE, &a, sizeof a)) lit[h] = a.displayId;
    }
    int count[4] = { 0 };
    static const char *const kname[4] = { "OUT", "DP", "HDMI-A", "DVI-D" };
    for (int bit = 0; bit < 32 && D.nd < MAX_DPY; bit++) {
        uint32_t id = 1u << bit;
        if (!(sup.displayMask & id)) continue;
        struct dpy *d = &D.d[D.nd++];
        memset(d, 0, sizeof *d);
        d->id = id;
        d->connected = (con.displayMask & id) != 0;
        for (int h = 0; h < 8; h++) if (lit[h] == id) d->lit = h + 1;
        NV0073_CTRL_DFP_GET_INFO_PARAMS fi;
        memset(&fi, 0, sizeof fi);
        fi.displayId = id;
        if (!rm_ctrl(H_COMMON, NV0073_CTRL_CMD_DFP_GET_INFO, &fi, sizeof fi)) {
            uint32_t sig = DRF_VAL(0073, _CTRL_DFP_FLAGS, _SIGNAL, fi.flags);
            d->kind = sig == NV0073_CTRL_DFP_FLAGS_SIGNAL_DISPLAYPORT ? 1 :
                      FLD_TEST_DRF(0073, _CTRL_DFP_FLAGS, _HDMI_CAPABLE, _TRUE, fi.flags) ? 2 : sig == NV0073_CTRL_DFP_FLAGS_SIGNAL_TMDS ? 3 : 0;
        }
        ksnprintf(d->name, sizeof d->name, "%s-%d", kname[d->kind], ++count[d->kind]);
        if (d->connected) {
            static NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS e;
            memset(&e, 0, sizeof e);
            e.displayId = id;
            e.bufferSize = sizeof e.edidBuffer;
            if (!rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2, &e, sizeof e)) edid_parse(d, e.edidBuffer, e.bufferSize);
        }
        /* no name and no serial number of a monitor in the log: its maker's three letters, product number, year and mode */
        if (d->connected && d->mfr[0])
            HLOG(KLOG_INFO, "[1 look] display %08x %s connected%s: monitor %s %u (%d), %dx%d cm, its own mode %dx%d at %d.%03d Hz", id, d->name,
                 d->lit ? (d->lit == 1 ? ", lit on head 0" : d->lit == 2 ? ", lit on head 1" : d->lit == 3 ? ", lit on head 2" : ", lit on head 3") : "",
                 d->mfr, d->product, d->year, d->cw, d->ch, d->mw, d->mh, d->mhz / 1000, d->mhz % 1000);
        else
            HLOG(KLOG_INFO, "[1 look] display %08x %s %s", id, d->name, d->connected ? "connected, no EDID" : "no monitor");
    }
    int nc = 0;
    for (int i = 0; i < D.nd; i++) nc += D.d[i].connected;
    HLOG(KLOG_INFO, "[1 look] %d displays, %d with a monitor (card %x)", D.nd, nc, nvh_gpu_id);
    rm_drop_client();
    return nc ? 0 : failed(1, "no monitor on the card");
}

/* ------------------------------------------------------------ stage 2: take (NVKMS) */
static struct dpy *dpy_of(uint32_t id)
{
    for (int i = 0; i < D.nd; i++) if (D.d[i].id == id) return &D.d[i];
    return 0;
}

static void ev_cb(const struct NvKmsKapiEvent *e)
{
    D.events++;
    if (e->type == NVKMS_EVENT_TYPE_DPY_CHANGED) HLOG(KLOG_INFO, "display %08x changed (a monitor came or went)", e->u.displayChanged.display);
}

/* one mode set: every used head on (on = 1) with its picture, or off */
static int modeset(int on)
{
    static struct NvKmsKapiRequestedModeSetConfig rq;
    static struct NvKmsKapiModeSetReplyConfig rp;
    memset(&rq, 0, sizeof rq);
    memset(&rp, 0, sizeof rp);
    for (int i = 0; i < NVH_MAX; i++) {
        struct head *h = &D.h[i];
        if (!h->used) continue;
        rq.headsMask |= 1u << h->hw;
        struct NvKmsKapiHeadRequestedConfig *hc = &rq.headRequestedConfig[h->hw];
        hc->modeSetConfig.bActive = on ? NV_TRUE : NV_FALSE;
        hc->modeSetConfig.numDisplays = on ? 1 : 0;
        hc->modeSetConfig.displays[0] = h->display;
        hc->modeSetConfig.mode = h->mode;
        hc->modeSetConfig.olutFpNormScale = NVKMS_OLUT_FP_NORM_SCALE_DEFAULT;
        hc->flags.activeChanged = NV_TRUE;
        hc->flags.displaysChanged = NV_TRUE;
        hc->flags.modeChanged = NV_TRUE;
        struct NvKmsKapiLayerRequestedConfig *l = &hc->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
        struct NvKmsKapiLayerConfig *c = &l->config;
        struct NvKmsCscMatrix id = NVKMS_IDENTITY_CSC_MATRIX;
        c->csc = id;
        if (on) {
            int w = (int)h->mode.timings.hVisible, hh = (int)h->mode.timings.vVisible;
            c->surface = h->surf;
            c->compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
            c->compParams.surfaceAlpha = 0xff;
            c->rrParams.rotation = NVKMS_ROTATION_0;
            c->minPresentInterval = 1;
            c->srcWidth = (NvU16)w; c->srcHeight = (NvU16)hh;
            c->dstWidth = (NvU16)w; c->dstHeight = (NvU16)hh;
            c->inputColorSpace = NVKMS_INPUT_COLOR_SPACE_NONE;
            c->inputColorRange = NVKMS_INPUT_COLOR_RANGE_DEFAULT;
            c->inputTf = NVKMS_INPUT_TF_LINEAR;
            c->outputTf = NVKMS_OUTPUT_TF_NONE;
        }
        l->flags.surfaceChanged = l->flags.srcXYChanged = l->flags.srcWHChanged = NV_TRUE;
        l->flags.dstXYChanged = l->flags.dstWHChanged = l->flags.cscChanged = NV_TRUE;
        l->flags.inputTfChanged = l->flags.outputTfChanged = NV_TRUE;
        l->flags.inputColorSpaceChanged = l->flags.inputColorRangeChanged = NV_TRUE;
    }
    if (!rq.headsMask) return 0;
    return D.f.applyModeSetConfig(D.dev, &rq, &rp, NV_TRUE) ? 0 : -EIO;
}

static void mode_cache_drop(void);
static void sd_reset(void);

static void take_down(const char *why)
{
    if (D.devnode) { vfs_synth_remove(NVH_DEV); D.devnode = 0; }
    sd_reset();
    mode_cache_drop();
    if (D.dev) {
        if (D.at >= 2 && D.owned) {
            if (modeset(0)) HLOG(KLOG_WARN, "the heads could not be turned off before their pictures go");
        }
        for (int i = 0; i < NVH_MAX; i++) {
            struct head *h = &D.h[i];
            if (h->surf) D.f.destroySurface(D.dev, h->surf);
            if (h->cpu && !h->console) D.f.unmapMemory(D.dev, h->mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, h->cpu);
            if (h->mem) D.f.freeMemory(D.dev, h->mem);
            memset(h, 0, sizeof *h);
        }
        if (D.owned) D.f.releaseOwnership(D.dev);
        D.owned = 0;
        D.f.freeDevice(D.dev);
        D.dev = 0;
    }
    nvkms_os_stop();
    D.nh = 0;
    if (D.at >= 2) D.at = 1;
    if (why) HLOG(KLOG_INFO, "the heads are given back (%s)", why);
}

/* Every mode NVKMS offers for the display being taken, asked once.  Each answer is a validation inside NVKMS (with the memory
 * check of a head in that mode), and the list was walked three times for each display (the list for Settings, the mode asked
 * for, the preferred one): most of the second in which no monitor has a picture (from nvidia-modeset's take of the card to the
 * mode set).  Past MC_MAX (or without the memory) NVKMS is asked directly, as before. */
#define MC_MAX 128
static struct mcache {
    NvKmsKapiDisplay dpy;
    int n, end, err;                    /* modes held; the list ended at n (end), with err (< 0) or 0 */
    struct NvKmsKapiDisplayMode m[MC_MAX];
    NvBool valid[MC_MAX], pref[MC_MAX];
} *mc;
static void mode_cache_drop(void) { if (mc) kmfree(mc); mc = 0; }

/* as getDisplayMode: 1 a mode, 0 the end of the list, < 0 an error */
static int mode_at(NvKmsKapiDisplay dpy, NvU32 i, struct NvKmsKapiDisplayMode *m, NvBool *valid, NvBool *pref)
{
    int fresh = !mc;
    if (!mc && !(mc = kmalloc(sizeof *mc))) return D.f.getDisplayMode(D.dev, dpy, i, m, valid, pref);
    if (fresh || mc->dpy != dpy) { mc->dpy = dpy; mc->n = mc->end = mc->err = 0; }
    while (!mc->end && mc->n < MC_MAX && (int)i >= mc->n) {
        int k = mc->n;
        mc->valid[k] = mc->pref[k] = NV_FALSE;
        int r = D.f.getDisplayMode(D.dev, dpy, (NvU32)k, &mc->m[k], &mc->valid[k], &mc->pref[k]);
        if (r <= 0) { mc->end = 1; mc->err = r; break; }
        mc->n++;
    }
    if ((int)i < mc->n) { *m = mc->m[i]; *valid = mc->valid[i]; *pref = mc->pref[i]; return 1; }
    if (mc->end) return mc->err;
    return D.f.getDisplayMode(D.dev, dpy, i, m, valid, pref);
}

/* the modes it offers, for /proc/driver/nvidia/heads (one of each size and refresh) */
static void list_modes(struct head *h, struct dpy *d)
{
    struct NvKmsKapiDisplayMode m;
    if (!d) return;
    d->nm = 0;
    d->pm = -1;
    for (NvU32 i = 0; i < 512 && d->nm < NVH_MODES; i++) {
        NvBool valid = NV_FALSE, preferred = NV_FALSE;
        int r = mode_at(h->display, i, &m, &valid, &preferred);
        if (r <= 0) break;
        if (!valid || m.timings.flags.interlaced || m.timings.hVisible > 4096 || m.timings.vVisible > 2160) continue;
        int k = 0;
        for (; k < d->nm; k++)
            if (d->m_w[k] == m.timings.hVisible && d->m_h[k] == m.timings.vVisible && d->m_mhz[k] / 100 == m.timings.refreshRate / 100) break;
        if (k < d->nm) { if (preferred && d->pm < 0) d->pm = k; continue; }
        d->m_w[d->nm] = (uint16_t)m.timings.hVisible;
        d->m_h[d->nm] = (uint16_t)m.timings.vVisible;
        d->m_mhz[d->nm] = m.timings.refreshRate;
        if (preferred && d->pm < 0) d->pm = d->nm;
        d->nm++;
    }
}

/* the mode Settings asked for (exactly w x h, the refresh nearest hz; 0: the highest) */
static int pick_wanted(struct head *h, int w, int hh, int hz)
{
    struct NvKmsKapiDisplayMode m, best;
    int have = 0;
    long bd = 0;
    for (NvU32 i = 0; i < 512; i++) {
        NvBool valid = NV_FALSE, preferred = NV_FALSE;
        int r = mode_at(h->display, i, &m, &valid, &preferred);
        if (r < 0) return -EIO;
        if (r == 0) break;
        if (!valid || m.timings.flags.interlaced || (int)m.timings.hVisible != w || (int)m.timings.vVisible != hh) continue;
        long dd = hz ? (long)m.timings.refreshRate - (long)hz * 1000 : -(long)m.timings.refreshRate;
        if (dd < 0 && hz) dd = -dd;
        if (!have || dd < bd) { best = m; bd = dd; have = 1; }
    }
    if (!have) return -ENOENT;
    h->mode = best;
    return 0;
}

/* the preferred mode (else the monitor's own size, else the largest); with w: only modes of exactly w x h */
static int pick_mode(struct head *h, struct dpy *d, int w, int hh)
{
    struct NvKmsKapiDisplayMode m, best;
    int have = 0, pref = 0;
    for (NvU32 i = 0; i < 512; i++) {
        NvBool valid = NV_FALSE, preferred = NV_FALSE;
        int r = mode_at(h->display, i, &m, &valid, &preferred);
        if (r < 0) return -EIO;
        if (r == 0) break;
        if (!valid) continue;
        if (m.timings.hVisible > 4096 || m.timings.vVisible > 2160) continue;
        if (w && ((int)m.timings.hVisible != w || (int)m.timings.vVisible != hh)) continue;
        if (m.timings.flags.interlaced) continue;
        if (preferred && !pref) { best = m; have = pref = 1; continue; }
        if (pref) continue;
        /* without a preferred mode: the monitor's own size (EDID), else the largest */
        int own = d && d->mw && (int)m.timings.hVisible == d->mw && (int)m.timings.vVisible == d->mh;
        uint64_t a = (uint64_t)m.timings.hVisible * m.timings.vVisible, b = have ? (uint64_t)best.timings.hVisible * best.timings.vVisible : 0;
        if (!have || own || (a > b) || (a == b && m.timings.refreshRate > best.timings.refreshRate)) { best = m; have = 1; }
    }
    if (!have) return -ENOENT;
    h->mode = best;
    return 0;
}

static int head_picture(struct head *h, uint32_t pitch_align)
{
    int w = (int)h->mode.timings.hVisible, hh = (int)h->mode.timings.vVisible;
    uint32_t a = pitch_align ? pitch_align : 256;
    h->pitch = ((uint32_t)w * 4 + a - 1) / a * a;
    h->size = ((uint64_t)h->pitch * (uint64_t)hh + 0xffff) & ~0xffffull;
    struct NvKmsKapiAllocateMemoryParams mp;
    memset(&mp, 0, sizeof mp);
    mp.layout = NvKmsSurfaceMemoryLayoutPitch;
    mp.type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
    mp.size = h->size;
    mp.useVideoMemory = NV_TRUE;
    if (!(h->mem = D.f.allocateMemory(D.dev, &mp))) return -ENOMEM;
    if (!D.f.mapMemory(D.dev, h->mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &h->cpu) || !h->cpu) { h->cpu = 0; return -EIO; }
    /* black, so that the monitor shows no old content of the card's memory when it lights.  The kernel's mapping of BAR1 is
     * uncached: each store is one trip over the bus, so 8 bytes a store (half the trips of 4), and only the rows it shows */
    volatile uint64_t *p = h->cpu;
    for (uint64_t o = 0, n = (uint64_t)h->pitch * (uint64_t)hh / 8; o < n; o++) p[o] = 0;
    struct NvKmsKapiCreateSurfaceParams sp;
    memset(&sp, 0, sizeof sp);
    sp.planes[0].memory = h->mem;
    sp.planes[0].offset = 0;
    sp.planes[0].pitch = h->pitch;
    sp.width = (NvU32)w;
    sp.height = (NvU32)hh;
    sp.format = NvKmsSurfaceMemoryFormatX8R8G8B8;
    sp.explicit_layout = NV_TRUE;
    sp.layout = NvKmsSurfaceMemoryLayoutPitch;
    if (!(h->surf = D.f.createSurface(D.dev, &sp))) return -EIO;
    return 0;
}

/* the kernel's own screen as the head's picture: the memory RM kept for the firmware's picture, where vga.c draws */
static int console_picture(struct head *h)
{
    h->pitch = (uint32_t)vga_fb_pitch() * 4u;
    if (h->pitch & 255) return -EINVAL;        /* the display engine wants rows of 256 bytes */
    h->size = (uint64_t)h->pitch * (uint64_t)vga_h;
    if (!(h->mem = nvh_console_memory(D.dev, h->size))) return -ENOENT;
    struct NvKmsKapiCreateSurfaceParams sp;
    memset(&sp, 0, sizeof sp);
    sp.planes[0].memory = h->mem;
    sp.planes[0].pitch = h->pitch;
    sp.width = (NvU32)vga_w;
    sp.height = (NvU32)vga_h;
    sp.format = NvKmsSurfaceMemoryFormatX8R8G8B8;
    sp.explicit_layout = NV_TRUE;
    sp.layout = NvKmsSurfaceMemoryLayoutPitch;
    if (!(h->surf = D.f.createSurface(D.dev, &sp))) { D.f.freeMemory(D.dev, h->mem); h->mem = 0; return -EIO; }
    h->console = 1;
    return 0;
}

/* After the mode set, what RM itself says is lit: a line a head, nothing depends on it (a monitor that stays dark although NVKMS
 * reported its mode set shows here as a head RM does not list, which is the first thing the next try needs).  Its own client,
 * read only, as stage 1; RM gives several clients the display's common object (nvidia-settings does so beside nvidia-modeset). */
static void rm_lit_note(void)
{
    NvHandle cl = 0;
    uint32_t lit[8] = { 0 };
    D.cl = 0;
    if (rm_alloc(0, 0, NV01_ROOT, &cl, sizeof cl) || !cl) { HLOG(KLOG_NOTICE, "[2 take] RM's own view of the heads: no client"); return; }
    D.cl = cl;
    NV0080_ALLOC_PARAMETERS dp;
    NV2080_ALLOC_PARAMETERS sp;
    memset(&dp, 0, sizeof dp);
    memset(&sp, 0, sizeof sp);
    NV_STATUS s = rm_alloc(D.cl, H_DEV, NV01_DEVICE_0, &dp, sizeof dp);
    if (!s) s = rm_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &sp, sizeof sp);
    if (!s) s = rm_alloc(H_DEV, H_COMMON, NV04_DISPLAY_COMMON, 0, 0);
    if (s) { HLOG(KLOG_NOTICE, "[2 take] RM's own view of the heads: status 0x%x", s); rm_drop_client(); return; }
    for (int hw = 0; hw < 8; hw++) {
        NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS a;
        memset(&a, 0, sizeof a);
        a.head = (NvU32)hw;
        if (!rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SYSTEM_GET_ACTIVE, &a, sizeof a)) lit[hw] = a.displayId;
    }
    rm_drop_client();
    for (int i = 0; i < D.nh; i++) {
        const struct head *h = &D.h[i];
        const struct dpy *d = h->dpy >= 0 ? &D.d[h->dpy] : 0;
        if (h->hw < 8 && lit[h->hw] == h->display)
            HLOG(KLOG_INFO, "[2 take] RM: head %d shows %08x %s", h->hw, h->display, d ? d->name : "?");
        else
            HLOG(KLOG_WARN, "[2 take] RM: head %d does not show %08x %s (it says %08x): if that monitor is dark, this is why",
                 h->hw, h->display, d ? d->name : "?", h->hw < 8 ? lit[h->hw] : 0);
    }
}

static int dev_node(void);

static int st_take(void)
{
    vfs_mkdir_p("/var/lib/devios", 0755);
    if (vfs_write_all(MARK, "nvidia-heads was started\n", 25)) return failed(2, "%s cannot be written", MARK);
    D.marked = 1;
    int r = nvkms_os_start(D.self);
    if (r) return failed(2, "NVIDIA's nvidia-modeset core did not load (%d)", r);
    memset(&D.f, 0, sizeof D.f);
    if (!nvkms_os_functions(&D.f)) return failed(2, "nvidia-modeset's kernel interface refused its version");
    struct NvKmsKapiAllocateDeviceParams ap;
    memset(&ap, 0, sizeof ap);
    ap.gpuId = nvh_gpu_id;
    ap.eventCallback = ev_cb;
    if (!(D.dev = D.f.allocateDevice(&ap))) return failed(2, "nvidia-modeset did not take the card %x", nvh_gpu_id);
    HLOG(KLOG_INFO, "[2 take] nvidia-modeset has the card: the firmware's picture goes now");
    D.at = 2;                                   /* from here on take_down turns the heads off */
    if (!D.f.grabOwnership(D.dev)) return failed(2, "nvidia-modeset gave no ownership of the display");
    D.owned = 1;
    D.f.declareEventInterest(D.dev, (1u << NVKMS_EVENT_TYPE_DPY_CHANGED) | (1u << NVKMS_EVENT_TYPE_DYNAMIC_DPY_CONNECTED));
    static struct NvKmsKapiDeviceResourcesInfo ri;
    memset(&ri, 0, sizeof ri);
    if (!D.f.getDeviceResourcesInfo(D.dev, &ri)) return failed(2, "what the display engine has");
    D.numHeads = (int)ri.numHeads;
    NvKmsKapiDisplay dh[32];
    NvU32 nd = 0;
    if (!D.f.getDisplays(D.dev, &nd, 0) || !nd) return failed(2, "nvidia-modeset sees no display");
    if (nd > 32) return failed(2, "%u displays: more than nvidia-modeset can name", nd);
    if (!D.f.getDisplays(D.dev, &nd, dh)) return failed(2, "the list of displays");
    uint32_t heads_free = ri.numHeads >= 32 ? ~0u : (1u << ri.numHeads) - 1u;
    int have_con = 0;
    for (NvU32 i = 0; i < nd && D.nh < NVH_MAX; i++) {
        static struct NvKmsKapiStaticDisplayInfo si;
        static struct NvKmsKapiDynamicDisplayParams dyn;
        memset(&si, 0, sizeof si);
        memset(&dyn, 0, sizeof dyn);
        if (!D.f.getStaticDisplayInfo(D.dev, dh[i], &si)) continue;
        dyn.handle = dh[i];
        if (!D.f.getDynamicDisplayInfo(D.dev, &dyn) || !dyn.connected) continue;
        struct dpy *d = dpy_of(dh[i]);
        struct want *wt = d ? want_of(d->name) : 0;
        if (wt && wt->off) { HLOG(KLOG_INFO, "[2 take] %s: off, as asked", d->name); continue; }
        if (D.one && (have_con || (D.con_dpy >= 0 && (!d || d - D.d != D.con_dpy)))) {
            HLOG(KLOG_INFO, "[2 take] %s: dark, as with the firmware (one monitor: \"Use multiple monitors\" lights it)", d ? d->name : "?");
            continue;
        }
        uint32_t m = si.headMask & heads_free;
        if (!m) { HLOG(KLOG_WARN, "[2 take] display %08x %s: no head is left for it", dh[i], d ? d->name : "?"); continue; }
        struct head *h = &D.h[D.nh];
        memset(h, 0, sizeof *h);
        h->hw = __builtin_ctz(m);
        h->display = dh[i];
        h->dpy = d ? (int)(d - D.d) : -1;
        /* the console: the chosen display (else the first) that has a mode of the kernel's size shows the kernel's screen */
        int want_con = !have_con && (D.con_dpy < 0 || (d && d - D.d == D.con_dpy));
        if (want_con && (r = pick_mode(h, d, vga_w, vga_h)))
            HLOG(KLOG_WARN, "[2 take] %s offers no mode of the kernel's size %dx%d (%d)", d ? d->name : "?", vga_w, vga_h, r);
        else if (want_con) {
            if (!(r = console_picture(h))) have_con = 1;
            else HLOG(KLOG_WARN, "[2 take] %s cannot show the kernel's screen (%d)%s", d ? d->name : "?", r, D.one ? "" : ": a picture of its own");
        }
        if (D.one && !h->console) continue;     /* one monitor: the kernel's screen or nothing */
        list_modes(h, d);
        int got = 0;                            /* the mode Settings asked for */
        if (!h->console && wt && wt->w && !(got = !pick_wanted(h, wt->w, wt->h, wt->hz)))
            HLOG(KLOG_WARN, "[2 take] %s: no mode %dx%d: its preferred one", d->name, wt->w, wt->h);
        if (!h->console && !got && pick_mode(h, d, 0, 0)) { HLOG(KLOG_WARN, "[2 take] display %08x %s: no mode it can show", dh[i], d ? d->name : "?"); continue; }
        if (!h->console && (r = head_picture(h, ri.caps.pitchAlignment))) {
            h->used = 1;                        /* so that take_down frees what it got */
            return failed(2, "a picture of %ux%u in the card's memory for %s (%d)", h->mode.timings.hVisible, h->mode.timings.vVisible, d ? d->name : "?", r);
        }
        h->used = 1;
        heads_free &= ~(1u << h->hw);
        D.nh++;
    }
    mode_cache_drop();                          /* the modes are asked for at a take only */
    if (D.shows && !have_con)                   /* the taskbar, the panic screen and Recovery would be on no monitor */
        return failed(2, "no monitor can show the kernel's own screen (%dx%d): the firmware's picture comes back", vga_w, vga_h);
    if (!D.nh) return failed(2, "no display with a monitor got a head");
    if (modeset(1)) return failed(2, "the mode set of %d heads was refused", D.nh);
    for (int i = 0; i < D.nh; i++) {
        struct head *h = &D.h[i];
        struct dpy *d = h->dpy >= 0 ? &D.d[h->dpy] : 0;
        HLOG(KLOG_INFO, "[2 take] %s on head %d: %ux%u at %u.%03u Hz, %u bytes a row%s", d ? d->name : "?", h->hw, h->mode.timings.hVisible,
             h->mode.timings.vVisible, h->mode.timings.refreshRate / 1000, h->mode.timings.refreshRate % 1000, h->pitch,
             h->console ? ": the kernel's own screen (the desktop goes on there)" : ": black until dv-compositor draws on it");
    }
    if ((r = dev_node())) return failed(2, "%s could not be made (%d)", NVH_DEV, r);
    rm_lit_note();
    D.up_at = clock_us();
    HLOG(KLOG_INFO, "[2 take] %d heads up: dv-compositor finds them in %s", D.nh, NVH_DEV);
    return 0;
}

/* ------------------------------------------------------------ the shutdown: every monitor fades with the kernel's screen
 * power.ko (power.c) shows the shutdown screen on the kernel's own screen and fades it to black while the machine powers off
 * or restarts; at each of its frames it calls nvheads_shutdown_level with the same brightness (4096 full .. 0 black; -1: the
 * power-off did not happen after all).  The console head shows that screen itself.  The other heads would keep the last
 * desktop dv-compositor drew until the power goes, so from the first call on they are the kernel's: NVH_DAMAGE answers
 * NVH_HELD and the compositor draws there no more (a frame it drew after that call is put right at the next).  They darken
 * in step with the kernel's screen by an ordered dissolve: an 8 x 8 Bayer pattern of pixel pairs, a pair black once the
 * brightness is below its threshold, the last pair at black.  Only stores: the kernel's mapping of BAR1 is uncached, and
 * reading a picture back through it would take far longer than a frame.  Each call does what 6 ms allow (the kernel's own
 * frame comes first, at about 60 a second); the call at black finishes.  Every pair of every head is stored once in all. */
static const uint8_t bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,  48, 16, 56, 24, 50, 18, 58, 26,  12, 44,  4, 36, 14, 46,  6, 38,  60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,  51, 19, 59, 27, 49, 17, 57, 25,  15, 47,  7, 39, 13, 45,  5, 37,  63, 31, 55, 23, 61, 29, 53, 21 };
#define SD_BUDGET_US 6000
static struct { int on, done, said; uint64_t frames[NVH_MAX]; } SD;     /* done: cells black, the highest thresholds first */
static void sd_reset(void) { memset(&SD, 0, sizeof SD); }

/* the cell of threshold v (a pair in every 16 x 8 pixels) black on one head */
static void sd_cell(const struct head *h, int v)
{
    int at = 0;
    while (at < 63 && bayer8[at] != v) at++;
    int w2 = (int)h->mode.timings.hVisible / 2, hh = (int)h->mode.timings.vVisible;
    for (int y = at / 8; y < hh; y += 8) {
        volatile uint64_t *row = (volatile uint64_t *)((uint8_t *)h->cpu + (uint64_t)y * h->pitch);
        for (int x = at % 8; x < w2; x += 8) row[x] = 0;
    }
}

static int sd_head(const struct head *h) { return h->used && !h->console && h->cpu; }

void nvheads_shutdown_level(int k);
void nvheads_shutdown_level(int k)
{
    if (!D.devnode || D.at < 2) return;                     /* no heads up (or they are going) */
    if (k < 0) {
        if (SD.on) HLOG(KLOG_INFO, "the power-off did not happen: the monitors are dv-compositor's again");
        sd_reset();
        return;
    }
    if (!SD.on) {
        int n = 0;
        for (int i = 0; i < D.nh; i++) { SD.frames[i] = D.h[i].frames; n += sd_head(&D.h[i]); }
        SD.on = 1;
        HLOG(KLOG_INFO, "the machine stops: %d monitor%s fade%s with the kernel's screen", n, n == 1 ? "" : "s", n == 1 ? "s" : "");
    }
    int want = 64 - ((k > 4096 ? 4096 : k) * 64 + 2048) / 4096;
    uint64_t t0 = clock_us();
    for (int i = 0; i < D.nh; i++) {                        /* a frame the compositor drew after it was told: the black again */
        if (SD.frames[i] == D.h[i].frames) continue;
        SD.frames[i] = D.h[i].frames;
        if (sd_head(&D.h[i])) for (int d = 0; d < SD.done; d++) sd_cell(&D.h[i], 63 - d);
    }
    while (SD.done < want) {
        for (int i = 0; i < D.nh; i++) if (sd_head(&D.h[i])) sd_cell(&D.h[i], 63 - SD.done);
        SD.done++;
        if (k > 0 && clock_us() - t0 > SD_BUDGET_US) break;
    }
    if (SD.done == 64 && !SD.said) {
        SD.said = 1;
        HLOG(KLOG_INFO, "the monitors are black");
    }
}
MOD_EXPORT(nvheads_shutdown_level)

/* ------------------------------------------------------------ /dev/nvheads */
static void fill_info(struct nvh_info *in)
{
    memset(in, 0, sizeof *in);
    in->stage = (uint32_t)D.at;
    if (D.at < 2) return;
    for (int i = 0; i < D.nh; i++) {
        const struct head *h = &D.h[i];
        const struct dpy *d = h->dpy >= 0 ? &D.d[h->dpy] : 0;
        struct nvh_head *o = &in->h[in->n++];
        if (d) { strlcpy(o->name, d->name, sizeof o->name); memcpy(o->mfr, d->mfr, 4); o->mm_w = (uint32_t)d->cw * 10; o->mm_h = (uint32_t)d->ch * 10; }
        else ksnprintf(o->name, sizeof o->name, "HEAD-%d", h->hw);
        o->w = (int32_t)h->mode.timings.hVisible;
        o->h = (int32_t)h->mode.timings.vVisible;
        o->pitch = h->pitch;
        o->mhz = h->mode.timings.refreshRate;
        o->display = h->display;
        o->head = h->hw;
        o->flags = h->console ? NVH_CONSOLE : 0;
    }
}

static int dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    (void)ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t i = m->off >> 28, n = (m->len + 4095) >> 12;
        if (D.at < 2 || (m->off & ((1ull << 28) - 1)) || i >= (uint64_t)D.nh) { m->err = -ENXIO; return 0; }
        const struct head *h = &D.h[i];
        if (!n || n > (h->size >> 12)) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        /* RM's kernel mapping of the card's memory is BAR1 at its physical address (nvdv_mem.c, os_map_kernel_space); the
         * console head's picture is the firmware's framebuffer, vga_fb(), also at its physical address */
        uint64_t base = h->console ? (uint64_t)(uintptr_t)vga_fb() : (uint64_t)(uintptr_t)h->cpu;
        for (uint64_t k = 0; k < n; k++) m->pages[k] = base + (k << 12);
        m->wc = 1;
        m->err = 0;
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (li->req == NVH_INFO) {
        static struct nvh_info in;
        fill_info(&in);
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    if (li->req == NVH_DAMAGE) {
        struct nvh_damage dm;
        if (ucopy_in(li->mm, &dm, li->arg, sizeof dm, 1)) return -EFAULT;
        if (dm.head >= (uint32_t)D.nh) return -EINVAL;
        if (dm.rects) {                         /* 0 rectangles: only the question below, no frame */
            D.h[dm.head].frames++;
            D.h[dm.head].rects += dm.rects;
        }
        return SD.on ? NVH_HELD : 0;            /* a shutdown fades the head (below): the compositor draws there no more */
    }
    return -ENOTTY;
}

static const struct vfs_node_ops dev_ops = { .ioctl = dev_ioctl };

static int dev_node(void)
{
    int r = vfs_synth_node_mod(NVH_DEV, S_IFCHR | 0666, (234u << 8) | 0, &dev_ops, 0, D.self);
    if (!r) D.devnode = 1;
    return r;
}

/* ------------------------------------------------------------ /proc/driver/nvidia/heads */
static void h_text(struct ptext *t)
{
    ptext_printf(t, "stage %d %s (asked %d)\n", D.at, stage_name[D.at], D.stage);
    ptext_printf(t, "kernel %dx%d\n", vga_w, vga_h);        /* the kernel's own screen: the console's size (Settings > Displays) */
    if (D.why[0]) ptext_printf(t, "why %s\n", D.why);
    for (int i = 0; i < D.nd; i++) {
        const struct dpy *d = &D.d[i];
        ptext_printf(t, "display %08x %s %s%s %s %dx%d\n", d->id, d->name, d->connected ? "connected" : "-", d->lit ? " lit" : "",
                     d->mfr[0] ? d->mfr : "-", d->mw, d->mh);
    }
    for (int i = 0; i < D.nd; i++) {                    /* Settings > Displays: what each monitor can show (stage 2) */
        const struct dpy *d = &D.d[i];
        if (!d->nm) continue;
        ptext_printf(t, "modes %s", d->name);
        for (int k = 0; k < d->nm; k++) ptext_printf(t, " %ux%u@%u%s", d->m_w[k], d->m_h[k], d->m_mhz[k], k == d->pm ? "*" : "");
        ptext_printf(t, "\n");
    }
    for (int i = 0; i < D.nh; i++) {
        const struct head *h = &D.h[i];
        ptext_printf(t, "head %d %s %ux%u %u mHz pitch %u frames %llu rects %llu\n", h->hw, h->dpy >= 0 ? D.d[h->dpy].name : "?",
                     h->mode.timings.hVisible, h->mode.timings.vVisible, h->mode.timings.refreshRate, h->pitch,
                     (unsigned long long)h->frames, (unsigned long long)h->rects);
    }
    ptext_printf(t, "nvkms loaded %d allocs %ld timers %ld run %ld rm %ld failed %ld events %u\n", nvh_kms.loaded, nvh_kms.allocs,
                 nvh_kms.timers, nvh_kms.timers_run, nvh_kms.rm_calls, nvh_kms.rm_failed, D.events);
}

static int h_cmd(struct ptext *t, char *line)
{
    if (!strcmp(line, "stop")) { take_down("asked (stop)"); return 0; }
    ptext_printf(t, "stop\n");
    return -EINVAL;
}
static struct ptext_file h_file = { "/proc/driver/nvidia/heads", h_text, h_cmd, 0, 0 };

/* ------------------------------------------------------------ the add-on */
static int poller(void *arg)
{
    (void)arg;
    if (D.marked && D.at >= 2 && clock_us() - D.up_at > LAST_S * 1000000ull) {
        vfs_unlink(MARK);
        D.marked = 0;
        HLOG(KLOG_INFO, "%d heads up for %u s: it lasted", D.nh, LAST_S);
    }
    return 0;
}

static void stages_task(void *arg)
{
    (void)arg;
    int r = st_look();
    if (!r) D.at = 1;
    for (int i = 0; !r && i < D.nd; i++) {             /* the display that keeps the kernel's screen */
        if (D.console[0] ? !strcmp(D.d[i].name, D.console) : D.d[i].lit && D.d[i].connected) { D.con_dpy = i; break; }
    }
    if (!r && D.console[0] && D.con_dpy < 0) HLOG(KLOG_WARN, "console %s: no display of that name; the first that can show %dx%d", D.console, vga_w, vga_h);
    if (!r && D.con_dpy >= 0 && D.d[D.con_dpy].mw * D.d[D.con_dpy].mh > vga_w * vga_h)     /* the firmware's 800x600 */
        HLOG(KLOG_NOTICE, "[1 look] %s's own mode is %dx%d, the kernel's screen %dx%d (the firmware's picture at the start): its head shows "
             "the kernel's screen in a mode of that size; a larger desktop needs a larger picture at the start (docs/nvidia.md, \"The cards\")",
             D.d[D.con_dpy].name, D.d[D.con_dpy].mw, D.d[D.con_dpy].mh, vga_w, vga_h);
    if (!r && D.stage >= 2) {
        if ((r = st_take())) take_down(0);
    }
    if (!r && D.at < D.stage) HLOG(KLOG_INFO, "stopped after stage %d (%s)", D.at, stage_name[D.at]);
    else if (!r && D.at == D.stage && D.stage == 1) HLOG(KLOG_INFO, "stopped after stage 1 (look), as asked");
}

static void setting(const char *k, const char *v)
{
    if (!strcmp(k, "stage")) { D.stage = (int)kstrtoul(v, 0, 0); if (D.stage < 1) D.stage = 1; if (D.stage > LAST_STAGE) D.stage = LAST_STAGE; D.stage_set = 1; }
    else if (!strcmp(k, "debug")) nvh_debug = (int)kstrtoul(v, 0, 0) == 1;
    else if (!strcmp(k, "console")) strlcpy(D.console, v, sizeof D.console);
    else if (!strcmp(k, "off")) { struct want *w = want_add(v); if (w) w->off = 1; }
}

/* "mode NAME WxH[@HZ]" */
static void setting3(const char *k, const char *name, const char *v)
{
    if (strcmp(k, "mode")) return;
    char *e;
    int w = (int)kstrtoul(v, &e, 10), h = 0, hz = 0;
    if (*e == 'x') h = (int)kstrtoul(e + 1, &e, 10);
    if (*e == '@') hz = (int)kstrtoul(e + 1, &e, 10);
    if (w < 320 || h < 200 || w > 8192 || h > 8192 || hz < 0 || hz > 500) return;
    struct want *wt = want_add(name);
    if (wt) { wt->w = w; wt->h = h; wt->hz = hz; }
}

static int on_file(void)
{
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all(ON_FILE, (void **)&d, &n, 4096)) return 0;
    for (char *l = d, *e; d && l && *l; l = e) {
        char *w[3];
        if ((e = strchr(l, '\n'))) *e++ = 0;
        int nw = *l != '#' ? ptext_words(l, w, 3) : 0;
        if (nw == 2) setting(w[0], w[1]);
        else if (nw == 3) setting3(w[0], w[1], w[2]);
    }
    if (d) kmfree(d);
    return 1;
}

static const struct pci_dev *heads_card(const struct nvcard **row)
{
    const struct pci_dev *d = 0;
    const struct nvcard *c = 0;
    for (int i = 0; i < pci_count() && !c; i++) {
        const struct pci_dev *p = pci_get(i);
        if (!p || p->vendor != 0x10de || p->class_code != 3) continue;
        if (!d) d = p;
        if ((c = nvcard_find(p->vendor, p->device, p->subsys_vendor, p->subsys_id))) d = p;
    }
    if (row) *row = c;
    return d;
}

static int heads_init(struct module *self)
{
    D.self = self;
    int on = on_file();
    static const char *const k[] = { "stage", "debug", "console" };
    char key[24];
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        ksnprintf(key, sizeof key, "heads.%s", k[i]);
        const char *v = kcmdline_get(key);
        if (v && *v) setting(k[i], v);
    }
    const struct nvcard *row = 0;
    const struct pci_dev *card = heads_card(&row);
    if (!card) { HLOG(KLOG_INFO, "no NVIDIA card here: nothing done"); return -ENODEV; }
    if (!row || !(row->flags & NVC_KMS)) {
        HLOG(KLOG_INFO, "10de:%04x (%s): its display engine is not one nvidia-heads knows: nothing done", card->device, row ? row->name : "not a card DeviOS knows");
        return -ENODEV;
    }
    uint64_t fb = (uint64_t)(uintptr_t)vga_fb();
    D.shows = card->bar_size[1] && fb >= card->bar[1] && fb < card->bar[1] + card->bar_size[1];
    if (!on) {
        if (!D.shows) {                         /* a hybrid laptop: the panel is the other chip's; the card's own outputs only on request */
            HLOG(KLOG_INFO, "the screen is shown by another graphics chip, not the %s, and %s is not there: nothing done", row->name, ON_FILE);
            return -ENODEV;
        }
        D.one = 1;
        if (!D.stage_set) {
            D.stage = row->flags & NVC_KMS_RAN ? 2 : 1;
            if (D.stage < 2)
                HLOG(KLOG_NOTICE, "stage 2 has not run on the %s (%s) yet: stage 1 only; \"stage 2\" in %s (looking at the monitor) tries it",
                     row->name, row->chip, ON_FILE);
        }
    }
    if (!nvdv_ready || !nvdv_rmapi || !nvdv_ready()) { HLOG(KLOG_NOTICE, "nvidia.ko is not at step 11: nothing done"); return -ENODEV; }
    struct vfs_stat st;
    if (!vfs_stat("/proc/driver/nvidia/desk", &st)) { HLOG(KLOG_NOTICE, "nvidia-desk.ko has the display: nothing done"); return -EBUSY; }
    nvh_pci_bus = card->bus;
    nvh_pci_slot = card->dev;
    if (D.stage >= 2 && !vfs_stat(MARK, &st)) {
        HLOG(KLOG_WARN, "the last start did not last (%s is there): stage 1 only; remove it to try again", MARK);
        D.stage = 1;
    }
    ptext_add(&h_file, self);
    mod_poller_add(self, poller, 0);
    HLOG(KLOG_INFO, "%s on the %s, up to stage %d (%s)", D.one ? "the monitor of the kernel's screen" : "every monitor", row->name, D.stage,
         stage_name[D.stage]);
    int r = mod_task_spawn(self, "nv-heads", stages_task, 0, 256 * 1024);
    return r < 0 ? r : 0;
}

static void heads_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    take_down(D.at >= 2 ? "the add-on is unloaded" : 0);
    if (D.marked && !D.why[0]) { vfs_unlink(MARK); D.marked = 0; }      /* an unload in order; after a failure the mark stays */
}

MOD_INFO_BEGIN("nvidia-heads", "1.0", "every monitor on the NVIDIA card (NVIDIA's nvidia-modeset)")
    .depends = "",
    .init = heads_init, .exit = heads_exit,
MOD_INFO_END
