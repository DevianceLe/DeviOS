/* dvwsi: a Vulkan layer that shows Vulkan windows on DeviOS's desktop (VK_LAYER_DEVIOS_present).
 *
 * NVIDIA's Vulkan driver presents to Wayland only through a DRM device (nvidia-drm), which DeviOS does not have: it says
 * no Wayland surface can be presented to, and programs stop there. This layer takes over the window-system part of
 * Vulkan for Wayland surfaces and leaves everything else to the driver:
 *   - vkCreateWaylandSurfaceKHR and the surface queries answer from here (B8G8R8A8, FIFO / MAILBOX / IMMEDIATE);
 *   - a swapchain's images are ordinary images in the card's memory, made by the driver;
 *   - vkQueuePresentKHR has the card copy the image into host memory (one copy on a queue of the layer's own, after the
 *     program's wait semaphores), and a thread of the swapchain copies those rows into a wl_shm buffer and commits it
 *     to the program's wl_surface (XRGB8888 when the program asked for an opaque window, else ARGB8888);
 *   - FIFO waits for the compositor's frame callback before each commit (at most 100 ms: a hidden window gets none).
 * Surfaces and swapchains of other kinds (X11, VK_KHR_display) are passed on to the driver unchanged.
 * Device extensions whose calls take a swapchain and that this layer does not do (present wait, low latency, HDR
 * metadata, display timing, swapchain maintenance) are hidden from vkEnumerateDeviceExtensionProperties.
 *
 * DVWSI_LOG=1: a line for each swapchain and every 5 s of frames on stderr. DVWSI_OFF=1 (the manifest): the layer stays out.
 * A glibc library (build.sh): built with clang -target x86_64-linux-gnu against lib-debian's C library, no libc headers where
 * glibc and musl differ (threads are declared here), and only symbol versions of glibc 2.2.5 to 2.17, so that it also loads
 * into a program that runs on an older C library (a Steam runtime's). */
#include "dvvk_wsi.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <poll.h>
#include <sys/mman.h>

/* ---- glibc pieces declared by hand (their types differ from musl's headers) ---- */
typedef union { char b[64]; long align; } dv_mutex;
typedef union { char b[64]; long align; } dv_cond;
extern int pthread_mutex_init(void *, const void *);
extern int pthread_mutex_lock(void *);
extern int pthread_mutex_unlock(void *);
extern int pthread_mutex_destroy(void *);
extern int pthread_cond_init(void *, const void *);
extern int pthread_cond_wait(void *, void *);
extern int pthread_cond_timedwait(void *, void *, const struct timespec *);
extern int pthread_cond_broadcast(void *);
extern int pthread_cond_destroy(void *);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
/* glibc 2.34 moved these into libc.so.6 under a new version; the old one is still there, so the layer loads in older runtimes too */
__asm__(".symver pthread_create, pthread_create@GLIBC_2.2.5\n.symver pthread_join, pthread_join@GLIBC_2.2.5");
extern int ftruncate(int, long);
extern int close(int);
extern long syscall(long, ...);

/* ---- libwayland-client, its stable C interface (the oldest calls, so that any 1.1x library will do) ---- */
struct wl_proxy;
struct wl_event_queue;
struct wl_message { const char *name, *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version; int method_count; const struct wl_message *methods; int event_count; const struct wl_message *events; };
extern const struct wl_interface wl_registry_interface, wl_shm_interface, wl_shm_pool_interface, wl_buffer_interface,
    wl_callback_interface, wl_compositor_interface, wl_region_interface;
extern struct wl_proxy *wl_proxy_marshal_constructor(struct wl_proxy *, uint32_t, const struct wl_interface *, ...);
extern struct wl_proxy *wl_proxy_marshal_constructor_versioned(struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, ...);
extern void wl_proxy_marshal(struct wl_proxy *, uint32_t, ...);
extern int wl_proxy_add_listener(struct wl_proxy *, void (**)(void), void *);
extern void wl_proxy_destroy(struct wl_proxy *);
extern uint32_t wl_proxy_get_version(struct wl_proxy *);
extern void *wl_proxy_create_wrapper(void *);
extern void wl_proxy_wrapper_destroy(void *);
extern void wl_proxy_set_queue(struct wl_proxy *, struct wl_event_queue *);
extern struct wl_event_queue *wl_display_create_queue(struct wl_display *);
extern void wl_event_queue_destroy(struct wl_event_queue *);
extern int wl_display_roundtrip_queue(struct wl_display *, struct wl_event_queue *);
extern int wl_display_dispatch_queue_pending(struct wl_display *, struct wl_event_queue *);
extern int wl_display_prepare_read_queue(struct wl_display *, struct wl_event_queue *);
extern int wl_display_read_events(struct wl_display *);
extern void wl_display_cancel_read(struct wl_display *);
extern int wl_display_get_fd(struct wl_display *);
extern int wl_display_flush(struct wl_display *);
enum { WL_SHM_FORMAT_ARGB8888 = 0, WL_SHM_FORMAT_XRGB8888 = 1 };

#define EXPORT __attribute__((visibility("default")))
#define MAXI 8                          /* images of a swapchain at most */
#define NEXT(o, name) PFN_##name name
static int dbg = -1;
static void say(const char *f, ...)
{
    if (dbg < 0) dbg = getenv("DVWSI_LOG") && *getenv("DVWSI_LOG") == '1';
    if (!dbg) return;
    char b[512];
    va_list a;
    va_start(a, f);
    int n = vsnprintf(b, sizeof b - 1, f, a);
    va_end(a);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    fwrite(b, 1, (size_t)n, stderr);
}
static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* ---- the next layer's functions ---- */
typedef void (*PFN_any)(void);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void *);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
typedef void (*PFN_vkDestroySurfaceKHR)(VkInstance, VkSurfaceKHR, const void *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceSupportKHR)(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32 *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR *, VkSurfaceCapabilities2KHR *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t *, VkSurfaceFormatKHR *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceFormats2KHR)(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR *, uint32_t *, VkSurfaceFormat2KHR *);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t *, int32_t *);
typedef VkResult (*PFN_vkGetPhysicalDevicePresentRectanglesKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t *, VkRect2D *);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void *);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef void (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const VkMemoryBarrier *, uint32_t,
                                         const VkBufferMemoryBarrier *, uint32_t, const VkImageMemoryBarrier *);
typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, int32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void *);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);
typedef VkResult (*PFN_vkCreateSwapchainKHR)(VkDevice, const VkSwapchainCreateInfoKHR *, const void *, VkSwapchainKHR *);
typedef void (*PFN_vkDestroySwapchainKHR)(VkDevice, VkSwapchainKHR, const void *);
typedef VkResult (*PFN_vkGetSwapchainImagesKHR)(VkDevice, VkSwapchainKHR, uint32_t *, VkImage *);
typedef VkResult (*PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
typedef VkResult (*PFN_vkAcquireNextImage2KHR)(VkDevice, const VkAcquireNextImageInfoKHR *, uint32_t *);
typedef VkResult (*PFN_vkQueuePresentKHR)(VkQueue, const VkPresentInfoKHR *);
typedef VkResult (*PFN_vkGetSwapchainStatusKHR)(VkDevice, VkSwapchainKHR);

static void *key(const void *h) { return *(void *const *)h; }

struct inst {
    void *key;
    VkInstance h;
    PFN_vkGetInstanceProcAddr gipa;
    NEXT(i, vkDestroyInstance); NEXT(i, vkCreateDevice); NEXT(i, vkEnumerateDeviceExtensionProperties);
    NEXT(i, vkGetPhysicalDeviceQueueFamilyProperties); NEXT(i, vkGetPhysicalDeviceMemoryProperties);
    NEXT(i, vkDestroySurfaceKHR); NEXT(i, vkGetPhysicalDeviceSurfaceSupportKHR); NEXT(i, vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    NEXT(i, vkGetPhysicalDeviceSurfaceCapabilities2KHR); NEXT(i, vkGetPhysicalDeviceSurfaceFormatsKHR);
    NEXT(i, vkGetPhysicalDeviceSurfaceFormats2KHR); NEXT(i, vkGetPhysicalDeviceSurfacePresentModesKHR);
    NEXT(i, vkGetPhysicalDevicePresentRectanglesKHR);
    struct inst *next;
};
struct dev {
    void *key;
    VkDevice h;
    VkPhysicalDevice pd;
    struct inst *in;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkSetDeviceLoaderData setdata;
    VkQueue q;                          /* the layer's own queue (or the program's first, shared, when the family had none left) */
    uint32_t qfam;
    dv_mutex qlock;
    VkPhysicalDeviceMemoryProperties mp;
    NEXT(d, vkDestroyDevice); NEXT(d, vkGetDeviceQueue); NEXT(d, vkQueueSubmit); NEXT(d, vkQueueWaitIdle);
    NEXT(d, vkCreateImage); NEXT(d, vkDestroyImage); NEXT(d, vkGetImageMemoryRequirements); NEXT(d, vkBindImageMemory);
    NEXT(d, vkCreateBuffer); NEXT(d, vkDestroyBuffer); NEXT(d, vkGetBufferMemoryRequirements); NEXT(d, vkBindBufferMemory);
    NEXT(d, vkAllocateMemory); NEXT(d, vkFreeMemory); NEXT(d, vkMapMemory);
    NEXT(d, vkCreateCommandPool); NEXT(d, vkDestroyCommandPool); NEXT(d, vkAllocateCommandBuffers);
    NEXT(d, vkBeginCommandBuffer); NEXT(d, vkEndCommandBuffer); NEXT(d, vkCmdPipelineBarrier); NEXT(d, vkCmdCopyImageToBuffer);
    NEXT(d, vkCreateFence); NEXT(d, vkDestroyFence); NEXT(d, vkWaitForFences); NEXT(d, vkResetFences);
    NEXT(d, vkCreateSwapchainKHR); NEXT(d, vkDestroySwapchainKHR); NEXT(d, vkGetSwapchainImagesKHR);
    NEXT(d, vkAcquireNextImageKHR); NEXT(d, vkAcquireNextImage2KHR); NEXT(d, vkQueuePresentKHR); NEXT(d, vkGetSwapchainStatusKHR);
    struct dev *next;
};
struct surf { uint32_t magic; struct wl_display *dpy; struct wl_surface *ws; struct surf *next; };
enum { IMG_FREE, IMG_APP, IMG_COPY };
struct sc {
    uint32_t magic;
    struct dev *d;
    struct surf *s;
    uint32_t w, h, n, fmt, mode, wlfmt;
    VkImage img[MAXI];
    VkDeviceMemory imem[MAXI], rbm[MAXI];
    VkBuffer rb[MAXI];
    void *rbmap[MAXI];
    VkCommandPool pool;
    VkCommandBuffer cb[MAXI];
    VkFence fence[MAXI];
    int state[MAXI];
    uint32_t ring[MAXI + 1], head, tail, next_acq;
    dv_mutex m;
    dv_cond c;
    unsigned long th;
    int stop, thread_up;
    /* Wayland, all on the layer's own event queue */
    struct wl_event_queue *q;
    struct wl_proxy *dwrap, *swrap, *reg, *shm, *pool_wl, *buf[MAXI], *frame;
    int busy[MAXI], frame_done, memfd;
    uint8_t *shm_map;
    size_t slot;
    /* how it goes */
    uint64_t frames, skipped, no_frame_cb;
    double t_log, copy_ms, wait_ms;
    struct sc *next;
};
#define SURF_MAGIC 0x44565346u          /* "DVSF" */
#define SC_MAGIC 0x44565343u            /* "DVSC" */

static dv_mutex glock;
static int glock_up;
static struct inst *insts;
static struct dev *devs;
static struct surf *surfs;
static struct sc *scs;
static void G(void) { if (!glock_up) { pthread_mutex_init(&glock, 0); glock_up = 1; } pthread_mutex_lock(&glock); }
static void U(void) { pthread_mutex_unlock(&glock); }
__attribute__((constructor)) static void init_lock(void) { pthread_mutex_init(&glock, 0); glock_up = 1; }

static struct inst *find_inst(const void *h) { void *k = key(h); G(); struct inst *i = insts; while (i && i->key != k) i = i->next; U(); return i; }
static struct dev *find_dev(const void *h) { void *k = key(h); G(); struct dev *d = devs; while (d && d->key != k) d = d->next; U(); return d; }
static struct surf *our_surf(VkSurfaceKHR h) { G(); struct surf *s = surfs; while (s && (VkSurfaceKHR)(uintptr_t)s != h) s = s->next; U(); return s; }
static struct sc *our_sc(VkSwapchainKHR h) { G(); struct sc *s = scs; while (s && (VkSwapchainKHR)(uintptr_t)s != h) s = s->next; U(); return s; }

/* ---------------- instance ---------------- */
EXPORT PFN_vkVoidFunction dvwsi_GetInstanceProcAddr(VkInstance, const char *);
EXPORT PFN_vkVoidFunction dvwsi_GetDeviceProcAddr(VkDevice, const char *);

static VkResult CreateInstance(const VkInstanceCreateInfo *ci, const void *al, VkInstance *out)
{
    VkLayerInstanceCreateInfo *li = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerInstanceCreateInfo *)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(0, "vkCreateInstance");
    VkResult r = create(ci, al, out);
    if (r != VK_SUCCESS) return r;
    struct inst *i = calloc(1, sizeof *i);
    if (!i) return VK_ERROR_OUT_OF_HOST_MEMORY;
    i->key = key(*out);
    i->h = *out;
    i->gipa = gipa;
#define GI(n) i->n = (PFN_##n)gipa(*out, #n)
    GI(vkDestroyInstance); GI(vkCreateDevice); GI(vkEnumerateDeviceExtensionProperties);
    GI(vkGetPhysicalDeviceQueueFamilyProperties); GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkDestroySurfaceKHR); GI(vkGetPhysicalDeviceSurfaceSupportKHR); GI(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    GI(vkGetPhysicalDeviceSurfaceCapabilities2KHR); GI(vkGetPhysicalDeviceSurfaceFormatsKHR); GI(vkGetPhysicalDeviceSurfaceFormats2KHR);
    GI(vkGetPhysicalDeviceSurfacePresentModesKHR); GI(vkGetPhysicalDevicePresentRectanglesKHR);
#undef GI
    G(); i->next = insts; insts = i; U();
    say("dvwsi: instance %p: Wayland windows are presented through wl_shm by this layer", (void *)*out);
    return VK_SUCCESS;
}

static void DestroyInstance(VkInstance h, const void *al)
{
    struct inst *i = find_inst(h);
    if (!i) return;
    i->vkDestroyInstance(h, al);
    G();
    for (struct inst **p = &insts; *p; p = &(*p)->next) if (*p == i) { *p = i->next; break; }
    U();
    free(i);
}

/* calls whose arguments include a swapchain and that the layer does not answer: their extensions are hidden */
static const char *const hidden_ext[] = {
    "VK_KHR_present_id", "VK_KHR_present_wait", "VK_KHR_present_id2", "VK_KHR_present_wait2", "VK_EXT_swapchain_maintenance1",
    "VK_KHR_swapchain_maintenance1", "VK_EXT_full_screen_exclusive", "VK_GOOGLE_display_timing", "VK_EXT_hdr_metadata",
    "VK_NV_low_latency2", "VK_KHR_shared_presentable_image", "VK_EXT_present_timing", "VK_NV_present_barrier",
    "VK_AMD_display_native_hdr", "VK_EXT_display_control", 0 };
static int hidden(const char *n) { for (int i = 0; hidden_ext[i]; i++) if (!strcmp(n, hidden_ext[i])) return 1; return 0; }

static VkResult EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer, uint32_t *n, VkExtensionProperties *p)
{
    if (layer && !strcmp(layer, "VK_LAYER_DEVIOS_present")) { *n = 0; return VK_SUCCESS; }
    struct inst *i = find_inst(pd);
    if (!i) return VK_ERROR_INITIALIZATION_FAILED;
    if (layer) return i->vkEnumerateDeviceExtensionProperties(pd, layer, n, p);
    uint32_t all = 0;
    VkResult r = i->vkEnumerateDeviceExtensionProperties(pd, 0, &all, 0);
    if (r != VK_SUCCESS) return r;
    VkExtensionProperties *v = calloc(all ? all : 1, sizeof *v);
    if (!v) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = i->vkEnumerateDeviceExtensionProperties(pd, 0, &all, v);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) { free(v); return r; }
    uint32_t k = 0;
    for (uint32_t j = 0; j < all; j++) if (!hidden(v[j].extensionName)) v[k++] = v[j];
    if (!p) { *n = k; free(v); return VK_SUCCESS; }
    uint32_t c = *n < k ? *n : k;
    memcpy(p, v, c * sizeof *v);
    *n = c;
    free(v);
    return c < k ? VK_INCOMPLETE : VK_SUCCESS;
}

/* ---------------- device ---------------- */
static VkResult CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const void *al, VkDevice *out)
{
    struct inst *in = find_inst(pd);
    VkLayerDeviceCreateInfo *li = (VkLayerDeviceCreateInfo *)ci->pNext, *cb = 0;
    for (VkLayerDeviceCreateInfo *x = li; x; x = (VkLayerDeviceCreateInfo *)x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && x->function == VK_LOADER_DATA_CALLBACK) cb = x;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerDeviceCreateInfo *)li->pNext;
    if (!li || !in) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(in->h, "vkCreateDevice");

    /* one more queue in a family that draws, for the copies and the acquire signals of the layer */
    VkQueueFamilyProperties qf[32];
    uint32_t nq = 32;
    in->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t fam = ~0u;
    for (uint32_t f = 0; f < nq && fam == ~0u; f++) if (qf[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) fam = f;
    VkDeviceCreateInfo c = *ci;
    VkDeviceQueueCreateInfo *qi = calloc(ci->queueCreateInfoCount + 1, sizeof *qi);
    float *prio = calloc(64, sizeof *prio);
    if (!qi || !prio) { free(qi); free(prio); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(qi, ci->pQueueCreateInfos, ci->queueCreateInfoCount * sizeof *qi);
    uint32_t own_index = 0;
    int shared = 0, found = 0;
    for (uint32_t k = 0; k < ci->queueCreateInfoCount; k++) {
        if (qi[k].queueFamilyIndex != fam || qi[k].flags) continue;
        found = 1;
        if (qi[k].queueCount < qf[fam].queueCount && qi[k].queueCount < 63) {
            memcpy(prio, qi[k].pQueuePriorities, qi[k].queueCount * sizeof *prio);
            prio[qi[k].queueCount] = 1.0f;
            own_index = qi[k].queueCount++;
            qi[k].pQueuePriorities = prio;
        } else shared = 1;
        break;
    }
    if (!found && fam != ~0u) {
        prio[0] = 1.0f;
        qi[c.queueCreateInfoCount] = (VkDeviceQueueCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, fam, 1, prio };
        c.queueCreateInfoCount++;
    }
    c.pQueueCreateInfos = qi;
    VkResult r = create(pd, &c, al, out);
    free(qi);
    free(prio);
    if (r != VK_SUCCESS) return r;

    struct dev *d = calloc(1, sizeof *d);
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;
    d->key = key(*out);
    d->h = *out;
    d->pd = pd;
    d->in = in;
    d->gdpa = gdpa;
    d->setdata = cb ? cb->u.pfnSetDeviceLoaderData : 0;
    d->qfam = fam;
    pthread_mutex_init(&d->qlock, 0);
    in->vkGetPhysicalDeviceMemoryProperties(pd, &d->mp);
#define GD(n) d->n = (PFN_##n)gdpa(*out, #n)
    GD(vkDestroyDevice); GD(vkGetDeviceQueue); GD(vkQueueSubmit); GD(vkQueueWaitIdle);
    GD(vkCreateImage); GD(vkDestroyImage); GD(vkGetImageMemoryRequirements); GD(vkBindImageMemory);
    GD(vkCreateBuffer); GD(vkDestroyBuffer); GD(vkGetBufferMemoryRequirements); GD(vkBindBufferMemory);
    GD(vkAllocateMemory); GD(vkFreeMemory); GD(vkMapMemory);
    GD(vkCreateCommandPool); GD(vkDestroyCommandPool); GD(vkAllocateCommandBuffers);
    GD(vkBeginCommandBuffer); GD(vkEndCommandBuffer); GD(vkCmdPipelineBarrier); GD(vkCmdCopyImageToBuffer);
    GD(vkCreateFence); GD(vkDestroyFence); GD(vkWaitForFences); GD(vkResetFences);
    GD(vkCreateSwapchainKHR); GD(vkDestroySwapchainKHR); GD(vkGetSwapchainImagesKHR);
    GD(vkAcquireNextImageKHR); GD(vkAcquireNextImage2KHR); GD(vkQueuePresentKHR); GD(vkGetSwapchainStatusKHR);
#undef GD
    if (fam != ~0u) {
        d->vkGetDeviceQueue(*out, fam, shared ? 0 : own_index, &d->q);
        if (d->q && d->setdata) d->setdata(*out, d->q);
    }
    G(); d->next = devs; devs = d; U();
    say("dvwsi: device %p: queue family %u, %s queue %u", (void *)*out, fam, shared ? "the program's" : "own", shared ? 0 : own_index);
    return VK_SUCCESS;
}

static void DestroyDevice(VkDevice h, const void *al)
{
    struct dev *d = find_dev(h);
    if (!d) return;
    d->vkDestroyDevice(h, al);
    G();
    for (struct dev **p = &devs; *p; p = &(*p)->next) if (*p == d) { *p = d->next; break; }
    U();
    free(d);
}

/* ---------------- surfaces ---------------- */
static VkResult CreateWaylandSurfaceKHR(VkInstance inst, const VkWaylandSurfaceCreateInfoKHR *ci, const void *al, VkSurfaceKHR *out)
{
    (void)inst; (void)al;
    struct surf *s = calloc(1, sizeof *s);
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SURF_MAGIC;
    s->dpy = ci->display;
    s->ws = ci->surface;
    G(); s->next = surfs; surfs = s; U();
    *out = (VkSurfaceKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static void DestroySurfaceKHR(VkInstance inst, VkSurfaceKHR h, const void *al)
{
    struct surf *s = our_surf(h);
    if (!s) { struct inst *i = find_inst(inst); if (i && i->vkDestroySurfaceKHR && h) i->vkDestroySurfaceKHR(inst, h, al); return; }
    G();
    for (struct surf **p = &surfs; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
    U();
    s->magic = 0;
    free(s);
}

static VkBool32 WaylandPresentationSupport(VkPhysicalDevice pd, uint32_t fam, struct wl_display *dpy)
{
    (void)dpy;
    struct inst *i = find_inst(pd);
    if (!i) return VK_FALSE;
    VkQueueFamilyProperties qf[32];
    uint32_t nq = 32;
    i->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    return fam < nq && (qf[fam].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT));
}

static VkResult SurfaceSupport(VkPhysicalDevice pd, uint32_t fam, VkSurfaceKHR h, VkBool32 *out)
{
    if (!our_surf(h)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfaceSupportKHR(pd, fam, h, out); }
    *out = WaylandPresentationSupport(pd, fam, 0);
    return VK_SUCCESS;
}

static const VkFlags usage_ok = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
static void caps(VkSurfaceCapabilitiesKHR *c)
{
    memset(c, 0, sizeof *c);
    c->minImageCount = 2;
    c->maxImageCount = MAXI;
    c->currentExtent = (VkExtent2D){ 0xffffffffu, 0xffffffffu };      /* Wayland: the swapchain says the size */
    c->minImageExtent = (VkExtent2D){ 1, 1 };
    c->maxImageExtent = (VkExtent2D){ 16384, 16384 };
    c->maxImageArrayLayers = 1;
    c->supportedTransforms = c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    c->supportedUsageFlags = usage_ok;
}

static VkResult SurfaceCapabilities(VkPhysicalDevice pd, VkSurfaceKHR h, VkSurfaceCapabilitiesKHR *c)
{
    if (!our_surf(h)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, h, c); }
    caps(c);
    return VK_SUCCESS;
}

static VkResult SurfaceCapabilities2(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *si, VkSurfaceCapabilities2KHR *c)
{
    if (!our_surf(si->surface)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfaceCapabilities2KHR(pd, si, c); }
    caps(&c->surfaceCapabilities);
    int32_t mode = VK_PRESENT_MODE_FIFO_KHR;
    for (const VkBaseInStructure *x = si->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT) mode = ((const VkSurfacePresentModeEXT *)x)->presentMode;
    for (VkBaseOutStructure *x = c->pNext; x; x = x->pNext) {
        if (x->sType == VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR) ((VkSurfaceProtectedCapabilitiesKHR *)x)->supportsProtected = VK_FALSE;
        else if (x->sType == VK_STRUCTURE_TYPE_SHARED_PRESENT_SURFACE_CAPABILITIES_KHR)
            ((VkSharedPresentSurfaceCapabilitiesKHR *)x)->sharedPresentSupportedUsageFlags = 0;
        else if (x->sType == VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT) {
            VkSurfacePresentModeCompatibilityEXT *m = (VkSurfacePresentModeCompatibilityEXT *)x;
            if (m->pPresentModes && m->presentModeCount) m->pPresentModes[0] = mode;
            m->presentModeCount = 1;
        } else if (x->sType == VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT) {
            VkSurfacePresentScalingCapabilitiesEXT *s = (VkSurfacePresentScalingCapabilitiesEXT *)x;
            s->supportedPresentScaling = s->supportedPresentGravityX = s->supportedPresentGravityY = 0;
            s->minScaledImageExtent = c->surfaceCapabilities.minImageExtent;
            s->maxScaledImageExtent = c->surfaceCapabilities.maxImageExtent;
        }
    }
    return VK_SUCCESS;
}

static const VkSurfaceFormatKHR formats[] = { { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
                                              { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
#define NFORMATS 2u
static VkResult SurfaceFormats(VkPhysicalDevice pd, VkSurfaceKHR h, uint32_t *n, VkSurfaceFormatKHR *f)
{
    if (!our_surf(h)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfaceFormatsKHR(pd, h, n, f); }
    if (!f) { *n = NFORMATS; return VK_SUCCESS; }
    uint32_t c = *n < NFORMATS ? *n : NFORMATS;
    memcpy(f, formats, c * sizeof *f);
    *n = c;
    return c < NFORMATS ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult SurfaceFormats2(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *si, uint32_t *n, VkSurfaceFormat2KHR *f)
{
    if (!our_surf(si->surface)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfaceFormats2KHR(pd, si, n, f); }
    if (!f) { *n = NFORMATS; return VK_SUCCESS; }
    uint32_t c = *n < NFORMATS ? *n : NFORMATS;
    for (uint32_t k = 0; k < c; k++) f[k].surfaceFormat = formats[k];
    *n = c;
    return c < NFORMATS ? VK_INCOMPLETE : VK_SUCCESS;
}

static const int32_t modes[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
static VkResult SurfacePresentModes(VkPhysicalDevice pd, VkSurfaceKHR h, uint32_t *n, int32_t *m)
{
    if (!our_surf(h)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDeviceSurfacePresentModesKHR(pd, h, n, m); }
    if (!m) { *n = 3; return VK_SUCCESS; }
    uint32_t c = *n < 3 ? *n : 3;
    memcpy(m, modes, c * sizeof *m);
    *n = c;
    return c < 3 ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult PresentRectangles(VkPhysicalDevice pd, VkSurfaceKHR h, uint32_t *n, VkRect2D *r)
{
    if (!our_surf(h)) { struct inst *i = find_inst(pd); return i->vkGetPhysicalDevicePresentRectanglesKHR(pd, h, n, r); }
    if (!r) { *n = 1; return VK_SUCCESS; }
    if (*n < 1) return VK_INCOMPLETE;
    r[0] = (VkRect2D){ { 0, 0 }, { 16384, 16384 } };
    *n = 1;
    return VK_SUCCESS;
}

static VkResult DeviceGroupPresentCapabilities(VkDevice dv, VkDeviceGroupPresentCapabilitiesKHR *c)
{
    (void)dv;
    memset(c->presentMask, 0, sizeof c->presentMask);
    c->presentMask[0] = 1;
    c->modes = 1;                       /* VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR */
    return VK_SUCCESS;
}

static VkResult DeviceGroupSurfacePresentModes(VkDevice dv, VkSurfaceKHR h, VkFlags *m)
{
    (void)dv; (void)h;
    *m = 1;
    return VK_SUCCESS;
}

/* ---------------- Wayland, on the swapchain's own queue ---------------- */
static void reg_global(void *data, struct wl_proxy *reg, uint32_t name, const char *iface, uint32_t ver)
{
    struct sc *s = data;
    if (!strcmp(iface, "wl_shm") && !s->shm)
        s->shm = wl_proxy_marshal_constructor_versioned(reg, 0, &wl_shm_interface, 1, name, wl_shm_interface.name, 1, (void *)0);
    (void)ver;
}
static void reg_remove(void *data, struct wl_proxy *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static void (*reg_listener[2])(void) = { (void (*)(void))reg_global, (void (*)(void))reg_remove };

static void buf_release(void *data, struct wl_proxy *b)
{
    struct sc *s = data;
    for (uint32_t k = 0; k < s->n; k++) if (s->buf[k] == b) s->busy[k] = 0;
}
static void (*buf_listener[1])(void) = { (void (*)(void))buf_release };

static void frame_done(void *data, struct wl_proxy *cb, uint32_t t)
{
    struct sc *s = data;
    (void)t;
    if (cb == s->frame) { s->frame_done = 1; s->frame = 0; }
    wl_proxy_destroy(cb);
}
static void (*frame_listener[1])(void) = { (void (*)(void))frame_done };

/* read and handle the swapchain queue's events, waiting at most ms (0: only what is there) */
static int pump(struct sc *s, int ms)
{
    struct wl_display *dpy = s->s->dpy;
    if (wl_display_dispatch_queue_pending(dpy, s->q) < 0) return -1;
    if (!ms) return 0;
    while (wl_display_prepare_read_queue(dpy, s->q) != 0)
        if (wl_display_dispatch_queue_pending(dpy, s->q) < 0) return -1;
    wl_display_flush(dpy);
    struct pollfd p = { wl_display_get_fd(dpy), POLLIN, 0 };
    if (poll(&p, 1, ms) > 0) {
        if (wl_display_read_events(dpy) < 0) return -1;
    } else wl_display_cancel_read(dpy);
    return wl_display_dispatch_queue_pending(dpy, s->q) < 0 ? -1 : 0;
}

static int wl_setup(struct sc *s)
{
    s->q = wl_display_create_queue(s->s->dpy);
    s->dwrap = wl_proxy_create_wrapper(s->s->dpy);
    s->swrap = wl_proxy_create_wrapper(s->s->ws);
    if (!s->q || !s->dwrap || !s->swrap) return -1;
    wl_proxy_set_queue(s->dwrap, s->q);
    wl_proxy_set_queue(s->swrap, s->q);
    s->reg = wl_proxy_marshal_constructor(s->dwrap, 1, &wl_registry_interface, (void *)0);     /* wl_display.get_registry */
    if (!s->reg) return -1;
    wl_proxy_add_listener(s->reg, reg_listener, s);
    wl_display_roundtrip_queue(s->s->dpy, s->q);
    if (!s->shm) { say("dvwsi: the compositor has no wl_shm"); return -1; }
    s->slot = (size_t)s->w * s->h * 4;
    s->memfd = (int)syscall(319, "dvwsi", 1u);           /* memfd_create(name, MFD_CLOEXEC) */
    if (s->memfd < 0 || ftruncate(s->memfd, (long)(s->slot * s->n)) < 0) return -1;
    s->shm_map = mmap(0, s->slot * s->n, PROT_READ | PROT_WRITE, MAP_SHARED, s->memfd, 0);
    if (s->shm_map == MAP_FAILED) { s->shm_map = 0; return -1; }
    s->pool_wl = wl_proxy_marshal_constructor(s->shm, 0, &wl_shm_pool_interface, (void *)0, s->memfd, (int32_t)(s->slot * s->n));
    if (!s->pool_wl) return -1;
    for (uint32_t k = 0; k < s->n; k++) {
        s->buf[k] = wl_proxy_marshal_constructor(s->pool_wl, 0, &wl_buffer_interface, (void *)0, (int32_t)(k * s->slot),
                                                 (int32_t)s->w, (int32_t)s->h, (int32_t)(s->w * 4), s->wlfmt);
        if (!s->buf[k]) return -1;
        wl_proxy_add_listener(s->buf[k], buf_listener, s);
    }
    s->frame_done = 1;
    wl_display_flush(s->s->dpy);
    return 0;
}

static void wl_teardown(struct sc *s)
{
    for (uint32_t k = 0; k < s->n; k++)
        if (s->buf[k]) { wl_proxy_marshal(s->buf[k], 0); wl_proxy_destroy(s->buf[k]); s->buf[k] = 0; }    /* wl_buffer.destroy */
    if (s->frame) { wl_proxy_destroy(s->frame); s->frame = 0; }
    if (s->pool_wl) { wl_proxy_marshal(s->pool_wl, 1); wl_proxy_destroy(s->pool_wl); }                    /* wl_shm_pool.destroy */
    if (s->shm) wl_proxy_destroy(s->shm);
    if (s->reg) wl_proxy_destroy(s->reg);
    if (s->swrap) wl_proxy_wrapper_destroy(s->swrap);
    if (s->dwrap) wl_proxy_wrapper_destroy(s->dwrap);
    if (s->s && s->s->dpy) wl_display_flush(s->s->dpy);
    if (s->q) wl_event_queue_destroy(s->q);
    if (s->shm_map) munmap(s->shm_map, s->slot * s->n);
    if (s->memfd >= 0) close(s->memfd);
}

/* the swapchain's thread: each presented image, once the card has copied it, into a free wl_shm buffer and onto the surface */
static void *presenter(void *arg)
{
    struct sc *s = arg;
    struct dev *d = s->d;
    for (;;) {
        pthread_mutex_lock(&s->m);
        while (!s->stop && s->head == s->tail) pthread_cond_wait(&s->c, &s->m);
        if (s->head == s->tail) { pthread_mutex_unlock(&s->m); break; }
        uint32_t idx = s->ring[s->tail % (MAXI + 1)];
        s->tail++;
        int more = s->head != s->tail;
        pthread_mutex_unlock(&s->m);

        double t0 = now_ms();
        VkResult r;
        while ((r = d->vkWaitForFences(d->h, 1, &s->fence[idx], VK_TRUE, 2000000000ull)) == VK_TIMEOUT)
            say("dvwsi: the copy of image %u is not done after 2 s", idx);
        double t1 = now_ms();
        s->wait_ms += t1 - t0;
        if (more && s->mode != VK_PRESENT_MODE_FIFO_KHR && s->mode != VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
            s->skipped++;                       /* MAILBOX / IMMEDIATE: a newer picture is waiting, show that one */
        } else if (r == VK_SUCCESS) {
            int slot = -1;
            for (int tries = 0; slot < 0 && tries < 50; tries++) {
                pump(s, 0);
                for (uint32_t k = 0; k < s->n; k++) if (!s->busy[k]) { slot = (int)k; break; }
                if (slot < 0) pump(s, 20);
            }
            if (slot < 0) slot = 0;             /* the compositor kept every buffer for a second: write over one */
            memcpy(s->shm_map + (size_t)slot * s->slot, s->rbmap[idx], s->slot);
            s->copy_ms += now_ms() - t1;
            if (s->mode == VK_PRESENT_MODE_FIFO_KHR || s->mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
                double until = now_ms() + 100;
                while (!s->frame_done && now_ms() < until) if (pump(s, 10) < 0) break;
                if (!s->frame_done) s->no_frame_cb++;
            }
            struct wl_proxy *ws = s->swrap;
            wl_proxy_marshal(ws, 1, s->buf[slot], 0, 0);                         /* attach */
            if (wl_proxy_get_version(ws) >= 4) wl_proxy_marshal(ws, 9, 0, 0, (int32_t)s->w, (int32_t)s->h);   /* damage_buffer */
            else wl_proxy_marshal(ws, 2, 0, 0, (int32_t)s->w, (int32_t)s->h);                               /* damage */
            if (s->frame) wl_proxy_destroy(s->frame);
            s->frame = wl_proxy_marshal_constructor(ws, 3, &wl_callback_interface, (void *)0);              /* frame */
            if (s->frame) { wl_proxy_add_listener(s->frame, frame_listener, s); s->frame_done = 0; }
            wl_proxy_marshal(ws, 6);                                              /* commit */
            wl_display_flush(s->s->dpy);
            s->busy[slot] = 1;
            s->frames++;
        }
        pthread_mutex_lock(&s->m);
        s->state[idx] = IMG_FREE;
        pthread_cond_broadcast(&s->c);
        pthread_mutex_unlock(&s->m);
        double t = now_ms();
        if (dbg > 0 && t - s->t_log > 5000) {
            if (s->t_log > 0)
                say("dvwsi: %ux%u: %llu frames shown, %llu skipped, %llu without a frame callback; per frame %.2f ms waiting for the card, %.2f ms copying",
                    s->w, s->h, (unsigned long long)s->frames, (unsigned long long)s->skipped, (unsigned long long)s->no_frame_cb,
                    s->frames ? s->wait_ms / (double)(s->frames + s->skipped) : 0, s->frames ? s->copy_ms / (double)s->frames : 0);
            s->t_log = t;
        }
    }
    return 0;
}

/* ---------------- swapchains ---------------- */
static uint32_t memtype(struct dev *d, uint32_t bits, VkFlags want, VkFlags nice)
{
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < d->mp.memoryTypeCount; i++) {
            VkFlags f = d->mp.memoryTypes[i].propertyFlags;
            if ((bits >> i & 1) && (f & want) == want && (pass || (f & nice) == nice)) return i;
        }
    return ~0u;
}

static void sc_free(struct sc *s)
{
    struct dev *d = s->d;
    if (s->thread_up) {
        pthread_mutex_lock(&s->m);
        s->stop = 1;
        pthread_cond_broadcast(&s->c);
        pthread_mutex_unlock(&s->m);
        pthread_join(s->th, 0);
    }
    for (uint32_t k = 0; k < MAXI; k++) {
        if (s->fence[k]) { d->vkWaitForFences(d->h, 1, &s->fence[k], VK_TRUE, 5000000000ull); d->vkDestroyFence(d->h, s->fence[k], 0); }
        if (s->img[k]) d->vkDestroyImage(d->h, s->img[k], 0);
        if (s->imem[k]) d->vkFreeMemory(d->h, s->imem[k], 0);
        if (s->rb[k]) d->vkDestroyBuffer(d->h, s->rb[k], 0);
        if (s->rbm[k]) d->vkFreeMemory(d->h, s->rbm[k], 0);
    }
    if (s->pool) d->vkDestroyCommandPool(d->h, s->pool, 0);
    wl_teardown(s);
    pthread_cond_destroy(&s->c);
    pthread_mutex_destroy(&s->m);
    s->magic = 0;
    free(s);
}

static VkResult CreateSwapchainKHR(VkDevice dv, const VkSwapchainCreateInfoKHR *ci, const void *al, VkSwapchainKHR *out)
{
    struct dev *d = find_dev(dv);
    struct surf *sf = our_surf(ci->surface);
    if (!sf) return d->vkCreateSwapchainKHR(dv, ci, al, out);
    if (!d->q) return VK_ERROR_INITIALIZATION_FAILED;
    if (ci->oldSwapchain) {             /* the old one's pictures are not shown any more: let its thread go now */
        struct sc *o = our_sc(ci->oldSwapchain);
        if (o) { pthread_mutex_lock(&o->m); o->stop = 1; pthread_cond_broadcast(&o->c); pthread_mutex_unlock(&o->m); }
    }
    struct sc *s = calloc(1, sizeof *s);
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SC_MAGIC;
    s->d = d;
    s->s = sf;
    s->memfd = -1;
    s->w = ci->imageExtent.width;
    s->h = ci->imageExtent.height;
    s->n = ci->minImageCount < 2 ? 2 : ci->minImageCount > MAXI ? MAXI : ci->minImageCount;
    if (s->n < 3 && ci->presentMode != VK_PRESENT_MODE_FIFO_KHR) s->n = 3;
    s->fmt = (uint32_t)ci->imageFormat;
    s->mode = (uint32_t)ci->presentMode;
    s->wlfmt = ci->compositeAlpha == VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
    pthread_mutex_init(&s->m, 0);
    pthread_cond_init(&s->c, 0);
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;

    const VkImageFormatListCreateInfo *fl = 0;
    for (const VkBaseInStructure *x = ci->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) fl = (const VkImageFormatListCreateInfo *)x;
    VkImageFormatListCreateInfo flc;
    if (fl) { flc = *fl; flc.pNext = 0; }
    uint32_t fams[34];
    uint32_t nfam = 0;
    if (ci->imageSharingMode == VK_SHARING_MODE_CONCURRENT) {
        for (uint32_t k = 0; k < ci->queueFamilyIndexCount && nfam < 33; k++) fams[nfam++] = ci->pQueueFamilyIndices[k];
        int has = 0;
        for (uint32_t k = 0; k < nfam; k++) has |= fams[k] == d->qfam;
        if (!has) fams[nfam++] = d->qfam;
    }
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, d->qfam };
    if (d->vkCreateCommandPool(dv, &pi, 0, &s->pool) != VK_SUCCESS) goto fail;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, s->n };
    if (d->vkAllocateCommandBuffers(dv, &ai, s->cb) != VK_SUCCESS) goto fail;
    for (uint32_t k = 0; k < s->n; k++) {
        if (d->setdata) d->setdata(dv, s->cb[k]);
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, fl ? &flc : 0,
                                 (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0,
                                 VK_IMAGE_TYPE_2D, ci->imageFormat, { s->w, s->h, 1 }, 1, ci->imageArrayLayers ? ci->imageArrayLayers : 1,
                                 VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                 nfam ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE, nfam, nfam ? fams : 0, VK_IMAGE_LAYOUT_UNDEFINED };
        if ((r = d->vkCreateImage(dv, &ii, 0, &s->img[k])) != VK_SUCCESS) goto fail;
        VkMemoryRequirements mr;
        d->vkGetImageMemoryRequirements(dv, s->img[k], &mr);
        VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size,
                                    memtype(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0) };
        if (ma.memoryTypeIndex == ~0u || (r = d->vkAllocateMemory(dv, &ma, 0, &s->imem[k])) != VK_SUCCESS) goto fail;
        if ((r = d->vkBindImageMemory(dv, s->img[k], s->imem[k], 0)) != VK_SUCCESS) goto fail;

        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, (VkDeviceSize)s->w * s->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE, 0, 0 };
        if ((r = d->vkCreateBuffer(dv, &bi, 0, &s->rb[k])) != VK_SUCCESS) goto fail;
        d->vkGetBufferMemoryRequirements(dv, s->rb[k], &mr);
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = memtype(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (ma.memoryTypeIndex == ~0u || (r = d->vkAllocateMemory(dv, &ma, 0, &s->rbm[k])) != VK_SUCCESS) goto fail;
        if ((r = d->vkBindBufferMemory(dv, s->rb[k], s->rbm[k], 0)) != VK_SUCCESS) goto fail;
        if ((r = d->vkMapMemory(dv, s->rbm[k], 0, VK_WHOLE_SIZE, 0, &s->rbmap[k])) != VK_SUCCESS) goto fail;
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, 1 /* signaled */ };
        if ((r = d->vkCreateFence(dv, &fi, 0, &s->fence[k])) != VK_SUCCESS) goto fail;

        /* the copy of image k: from the layout it was presented in into the host buffer, and back */
        VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, 0, 0 };
        if ((r = d->vkBeginCommandBuffer(s->cb[k], &cbi)) != VK_SUCCESS) goto fail;
        VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s->img[k],
                                    { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        d->vkCmdPipelineBarrier(s->cb[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b1);
        VkBufferImageCopy rg = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { s->w, s->h, 1 } };
        d->vkCmdCopyImageToBuffer(s->cb[k], s->img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->rb[k], 1, &rg);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b2.dstAccessMask = 0;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkBufferMemoryBarrier bb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                     VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s->rb[k], 0, VK_WHOLE_SIZE };
        d->vkCmdPipelineBarrier(s->cb[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                0, 0, 0, 1, &bb, 1, &b2);
        if ((r = d->vkEndCommandBuffer(s->cb[k])) != VK_SUCCESS) goto fail;
        s->state[k] = IMG_FREE;
    }
    r = VK_ERROR_SURFACE_LOST_KHR;
    if (wl_setup(s) < 0) { say("dvwsi: the wl_shm buffers could not be made"); goto fail; }
    if (pthread_create(&s->th, 0, presenter, s)) goto fail;
    s->thread_up = 1;
    G(); s->next = scs; scs = s; U();
    *out = (VkSwapchainKHR)(uintptr_t)s;
    say("dvwsi: swapchain %ux%u, %u images, format %d, mode %d, %s", s->w, s->h, s->n, ci->imageFormat, ci->presentMode,
        s->wlfmt == WL_SHM_FORMAT_XRGB8888 ? "opaque (XRGB8888)" : "with alpha (ARGB8888)");
    return VK_SUCCESS;
fail:
    say("dvwsi: no swapchain (%d)", r);
    sc_free(s);
    return r;
}

static void DestroySwapchainKHR(VkDevice dv, VkSwapchainKHR h, const void *al)
{
    struct sc *s = our_sc(h);
    if (!s) { if (h) { struct dev *d = find_dev(dv); d->vkDestroySwapchainKHR(dv, h, al); } return; }
    G();
    for (struct sc **p = &scs; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
    U();
    sc_free(s);
}

static VkResult GetSwapchainImagesKHR(VkDevice dv, VkSwapchainKHR h, uint32_t *n, VkImage *img)
{
    struct sc *s = our_sc(h);
    if (!s) { struct dev *d = find_dev(dv); return d->vkGetSwapchainImagesKHR(dv, h, n, img); }
    if (!img) { *n = s->n; return VK_SUCCESS; }
    uint32_t c = *n < s->n ? *n : s->n;
    memcpy(img, s->img, c * sizeof *img);
    *n = c;
    return c < s->n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult acquire(struct sc *s, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx)
{
    struct dev *d = s->d;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    uint64_t t = timeout > 60000000000ull ? 60000000000ull : timeout;
    until.tv_sec += (time_t)(t / 1000000000ull);
    until.tv_nsec += (long)(t % 1000000000ull);
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&s->m);
    int got = -1;
    for (;;) {
        for (uint32_t k = 0; k < s->n && got < 0; k++) {
            uint32_t i = (s->next_acq + k) % s->n;
            if (s->state[i] == IMG_FREE) got = (int)i;
        }
        if (got >= 0 || s->stop) break;
        if (!timeout) { pthread_mutex_unlock(&s->m); return VK_NOT_READY; }
        if (pthread_cond_timedwait(&s->c, &s->m, &until)) {
            if (timeout <= 60000000000ull) { pthread_mutex_unlock(&s->m); return VK_TIMEOUT; }
            clock_gettime(CLOCK_REALTIME, &until);          /* "no limit": wait on, a minute at a time */
            until.tv_sec += 60;
        }
    }
    if (got < 0) { pthread_mutex_unlock(&s->m); return VK_ERROR_OUT_OF_DATE_KHR; }
    s->state[got] = IMG_APP;
    s->next_acq = (uint32_t)got + 1;
    pthread_mutex_unlock(&s->m);
    if (sem || fence) {
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 0, 0, sem ? 1 : 0, sem ? &sem : 0 };
        pthread_mutex_lock(&d->qlock);
        VkResult r = d->vkQueueSubmit(d->q, 1, &si, fence);
        pthread_mutex_unlock(&d->qlock);
        if (r != VK_SUCCESS) return r;
    }
    *idx = (uint32_t)got;
    return VK_SUCCESS;
}

static VkResult AcquireNextImageKHR(VkDevice dv, VkSwapchainKHR h, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx)
{
    struct sc *s = our_sc(h);
    if (!s) { struct dev *d = find_dev(dv); return d->vkAcquireNextImageKHR(dv, h, timeout, sem, fence, idx); }
    return acquire(s, timeout, sem, fence, idx);
}

static VkResult AcquireNextImage2KHR(VkDevice dv, const VkAcquireNextImageInfoKHR *ai, uint32_t *idx)
{
    struct sc *s = our_sc(ai->swapchain);
    if (!s) { struct dev *d = find_dev(dv); return d->vkAcquireNextImage2KHR(dv, ai, idx); }
    return acquire(s, ai->timeout, ai->semaphore, ai->fence, idx);
}

static VkResult QueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi)
{
    struct dev *d = find_dev(q);
    int ours = 0;
    for (uint32_t k = 0; k < pi->swapchainCount; k++) ours += our_sc(pi->pSwapchains[k]) != 0;
    if (!ours) return d->vkQueuePresentKHR(q, pi);
    VkFlags stages[64];
    uint32_t nw = pi->waitSemaphoreCount > 64 ? 64 : pi->waitSemaphoreCount;
    for (uint32_t k = 0; k < nw; k++) stages[k] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkCommandBuffer cbs[16];
    struct sc *list[16];
    uint32_t ix[16], n = 0;
    VkResult res = VK_SUCCESS;
    for (uint32_t k = 0; k < pi->swapchainCount && n < 16; k++) {
        struct sc *s = our_sc(pi->pSwapchains[k]);
        if (pi->pResults) pi->pResults[k] = s ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
        if (!s) { res = VK_ERROR_SURFACE_LOST_KHR; continue; }
        uint32_t i = pi->pImageIndices[k];
        if (i >= s->n) continue;
        d->vkResetFences(d->h, 1, &s->fence[i]);
        list[n] = s;
        ix[n] = i;
        cbs[n++] = s->cb[i];
    }
    if (!n) return res;
    /* one batch: after the program's semaphores, every copy; the first swapchain's fence on it, the others' in empty batches
     * behind it (a fence covers everything submitted before it on the queue) */
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, nw, pi->pWaitSemaphores, stages, n, cbs, 0, 0 };
    pthread_mutex_lock(&d->qlock);
    VkResult r = d->vkQueueSubmit(d->q, 1, &si, list[0]->fence[ix[0]]);
    for (uint32_t k = 1; k < n && r == VK_SUCCESS; k++) {
        VkSubmitInfo e = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 0, 0, 0, 0 };
        r = d->vkQueueSubmit(d->q, 1, &e, list[k]->fence[ix[k]]);
    }
    pthread_mutex_unlock(&d->qlock);
    if (r != VK_SUCCESS) return r;
    for (uint32_t k = 0; k < n; k++) {
        struct sc *s = list[k];
        pthread_mutex_lock(&s->m);
        s->state[ix[k]] = IMG_COPY;
        s->ring[s->head % (MAXI + 1)] = ix[k];
        s->head++;
        pthread_cond_broadcast(&s->c);
        pthread_mutex_unlock(&s->m);
    }
    return res;
}

static VkResult GetSwapchainStatusKHR(VkDevice dv, VkSwapchainKHR h)
{
    if (!our_sc(h)) { struct dev *d = find_dev(dv); return d->vkGetSwapchainStatusKHR(dv, h); }
    return VK_SUCCESS;
}

/* ---------------- the entry points ---------------- */
#define F(name, fn) if (!strcmp(n, name)) return (PFN_vkVoidFunction)fn
static PFN_vkVoidFunction device_fn(const char *n)
{
    F("vkGetDeviceProcAddr", dvwsi_GetDeviceProcAddr);
    F("vkDestroyDevice", DestroyDevice);
    F("vkCreateSwapchainKHR", CreateSwapchainKHR);
    F("vkDestroySwapchainKHR", DestroySwapchainKHR);
    F("vkGetSwapchainImagesKHR", GetSwapchainImagesKHR);
    F("vkAcquireNextImageKHR", AcquireNextImageKHR);
    F("vkAcquireNextImage2KHR", AcquireNextImage2KHR);
    F("vkQueuePresentKHR", QueuePresentKHR);
    F("vkGetSwapchainStatusKHR", GetSwapchainStatusKHR);
    F("vkGetDeviceGroupPresentCapabilitiesKHR", DeviceGroupPresentCapabilities);
    F("vkGetDeviceGroupSurfacePresentModesKHR", DeviceGroupSurfacePresentModes);
    return 0;
}

EXPORT PFN_vkVoidFunction dvwsi_GetDeviceProcAddr(VkDevice dv, const char *n)
{
    PFN_vkVoidFunction f = device_fn(n);
    if (f) return f;
    struct dev *d = find_dev(dv);
    return d ? d->gdpa(dv, n) : 0;
}

EXPORT PFN_vkVoidFunction dvwsi_GetInstanceProcAddr(VkInstance inst, const char *n)
{
    F("vkGetInstanceProcAddr", dvwsi_GetInstanceProcAddr);
    F("vkCreateInstance", CreateInstance);
    F("vkDestroyInstance", DestroyInstance);
    F("vkCreateDevice", CreateDevice);
    F("vkEnumerateDeviceExtensionProperties", EnumerateDeviceExtensionProperties);
    F("vkCreateWaylandSurfaceKHR", CreateWaylandSurfaceKHR);
    F("vkGetPhysicalDeviceWaylandPresentationSupportKHR", WaylandPresentationSupport);
    F("vkDestroySurfaceKHR", DestroySurfaceKHR);
    F("vkGetPhysicalDeviceSurfaceSupportKHR", SurfaceSupport);
    F("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", SurfaceCapabilities);
    F("vkGetPhysicalDeviceSurfaceCapabilities2KHR", SurfaceCapabilities2);
    F("vkGetPhysicalDeviceSurfaceFormatsKHR", SurfaceFormats);
    F("vkGetPhysicalDeviceSurfaceFormats2KHR", SurfaceFormats2);
    F("vkGetPhysicalDeviceSurfacePresentModesKHR", SurfacePresentModes);
    F("vkGetPhysicalDevicePresentRectanglesKHR", PresentRectangles);
    PFN_vkVoidFunction f = device_fn(n);
    if (f) return f;
    if (!inst) return 0;
    struct inst *i = find_inst(inst);
    return i ? i->gipa(inst, n) : 0;
}
#undef F

EXPORT VkResult vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = dvwsi_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = dvwsi_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = 0;
    return VK_SUCCESS;
}
