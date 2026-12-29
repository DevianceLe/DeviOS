/* vkwindow: a Vulkan window on the desktop, through the present layer (dvwsi): the check of Vulkan's way to the screen.
 *   vkwindow [FRAMES [MODE]]     FRAMES (300) pictures, MODE 2 FIFO (default), 1 MAILBOX, 0 IMMEDIATE
 * An xdg_toplevel "vkwindow" of 640x400 with DeviOS's frame (xdg-decoration); each frame the card clears its swapchain image to the next colour of a slow
 * rainbow (vkCmdClearColorImage) and presents it. Prints the frames, the time and the rate; exit 0 when every acquire
 * and present succeeded and the window was not closed early. A glibc program, like vkcheck. */
#include "dvvk_wsi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

__asm__(".globl _start\n_start:\n xor %ebp,%ebp\n mov %rdx,%r9\n pop %rsi\n mov %rsp,%rdx\n and $-16,%rsp\n push %rax\n push %rsp\n"
        " xor %r8d,%r8d\n xor %ecx,%ecx\n lea main(%rip),%rdi\n call *__libc_start_main@GOTPCREL(%rip)\n hlt\n");

/* ---- libwayland-client and the xdg-shell protocol (stable, version 1), declared here ---- */
struct wl_proxy;
struct wl_message { const char *name, *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version; int method_count; const struct wl_message *methods; int event_count; const struct wl_message *events; };
extern const struct wl_interface wl_registry_interface, wl_compositor_interface, wl_surface_interface, wl_output_interface, wl_seat_interface;
extern struct wl_display *wl_display_connect(const char *);
extern void wl_display_disconnect(struct wl_display *);
extern int wl_display_roundtrip(struct wl_display *);
extern int wl_display_dispatch_pending(struct wl_display *);
extern int wl_display_flush(struct wl_display *);
extern struct wl_proxy *wl_proxy_marshal_constructor(struct wl_proxy *, uint32_t, const struct wl_interface *, ...);
extern struct wl_proxy *wl_proxy_marshal_constructor_versioned(struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, ...);
extern void wl_proxy_marshal(struct wl_proxy *, uint32_t, ...);
extern int wl_proxy_add_listener(struct wl_proxy *, void (**)(void), void *);

extern const struct wl_interface xdg_wm_base_interface, xdg_positioner_interface, xdg_surface_interface, xdg_toplevel_interface, xdg_popup_interface,
    zxdg_decoration_manager_v1_interface, zxdg_toplevel_decoration_v1_interface;
static const struct wl_interface *T[] = {
    0, 0, 0, 0,                                            /* 0: plain arguments */
    &xdg_positioner_interface,                             /* 4: create_positioner */
    &xdg_surface_interface, &wl_surface_interface,         /* 5: get_xdg_surface */
    &xdg_toplevel_interface,                               /* 7: get_toplevel */
    &xdg_popup_interface, &xdg_surface_interface, &xdg_positioner_interface,   /* 8: get_popup */
    &xdg_toplevel_interface,                               /* 11: set_parent */
    &wl_seat_interface, 0, 0, 0,                           /* 12: show_window_menu */
    &wl_seat_interface, 0,                                 /* 16: move */
    &wl_seat_interface, 0, 0,                              /* 18: resize */
    &wl_output_interface,                                  /* 21: set_fullscreen */
    &zxdg_toplevel_decoration_v1_interface, &xdg_toplevel_interface,   /* 22: get_toplevel_decoration */
};
static const struct wl_message wm_req[] = { { "destroy", "", T }, { "create_positioner", "n", T + 4 }, { "get_xdg_surface", "no", T + 5 }, { "pong", "u", T } };
static const struct wl_message wm_ev[] = { { "ping", "u", T } };
static const struct wl_message xs_req[] = { { "destroy", "", T }, { "get_toplevel", "n", T + 7 }, { "get_popup", "n?oo", T + 8 },
                                            { "set_window_geometry", "iiii", T }, { "ack_configure", "u", T } };
static const struct wl_message xs_ev[] = { { "configure", "u", T } };
static const struct wl_message tl_req[] = { { "destroy", "", T }, { "set_parent", "?o", T + 11 }, { "set_title", "s", T }, { "set_app_id", "s", T },
    { "show_window_menu", "ouii", T + 12 }, { "move", "ou", T + 16 }, { "resize", "ouu", T + 18 }, { "set_max_size", "ii", T },
    { "set_min_size", "ii", T }, { "set_maximized", "", T }, { "unset_maximized", "", T }, { "set_fullscreen", "?o", T + 21 },
    { "unset_fullscreen", "", T }, { "set_minimized", "", T } };
static const struct wl_message tl_ev[] = { { "configure", "iia", T }, { "close", "", T } };
const struct wl_interface xdg_wm_base_interface = { "xdg_wm_base", 1, 4, wm_req, 1, wm_ev };
const struct wl_interface xdg_positioner_interface = { "xdg_positioner", 1, 0, 0, 0, 0 };
const struct wl_interface xdg_surface_interface = { "xdg_surface", 1, 5, xs_req, 1, xs_ev };
const struct wl_interface xdg_toplevel_interface = { "xdg_toplevel", 1, 14, tl_req, 2, tl_ev };
const struct wl_interface xdg_popup_interface = { "xdg_popup", 1, 0, 0, 0, 0 };
/* xdg-decoration (unstable v1): without it a window draws its own title bar, so DeviOS's frame is asked for (server_side) */
static const struct wl_message dm_req[] = { { "destroy", "", T }, { "get_toplevel_decoration", "no", T + 22 } };
static const struct wl_message dc_req[] = { { "destroy", "", T }, { "set_mode", "u", T }, { "unset_mode", "", T } };
static const struct wl_message dc_ev[] = { { "configure", "u", T } };
const struct wl_interface zxdg_decoration_manager_v1_interface = { "zxdg_decoration_manager_v1", 1, 2, dm_req, 0, 0 };
const struct wl_interface zxdg_toplevel_decoration_v1_interface = { "zxdg_toplevel_decoration_v1", 1, 3, dc_req, 1, dc_ev };

static struct wl_proxy *compositor, *wm, *decomgr;
static int configured, closed;
static void reg_global(void *d, struct wl_proxy *r, uint32_t name, const char *iface, uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, "wl_compositor"))
        compositor = wl_proxy_marshal_constructor_versioned(r, 0, &wl_compositor_interface, ver < 4 ? ver : 4, name, "wl_compositor", ver < 4 ? ver : 4, (void *)0);
    else if (!strcmp(iface, "xdg_wm_base"))
        wm = wl_proxy_marshal_constructor_versioned(r, 0, &xdg_wm_base_interface, 1, name, "xdg_wm_base", 1, (void *)0);
    else if (!strcmp(iface, "zxdg_decoration_manager_v1"))
        decomgr = wl_proxy_marshal_constructor_versioned(r, 0, &zxdg_decoration_manager_v1_interface, 1, name, "zxdg_decoration_manager_v1", 1, (void *)0);
}
static void reg_remove(void *d, struct wl_proxy *r, uint32_t name) { (void)d; (void)r; (void)name; }
static void (*reg_l[])(void) = { (void (*)(void))reg_global, (void (*)(void))reg_remove };
static void wm_ping(void *d, struct wl_proxy *w, uint32_t serial) { (void)d; wl_proxy_marshal(w, 3, serial); }
static void (*wm_l[])(void) = { (void (*)(void))wm_ping };
static void xs_configure(void *d, struct wl_proxy *x, uint32_t serial) { (void)d; wl_proxy_marshal(x, 4, serial); configured = 1; }
static void (*xs_l[])(void) = { (void (*)(void))xs_configure };
static void tl_configure(void *d, struct wl_proxy *t, int32_t w, int32_t h, void *states) { (void)d; (void)t; (void)w; (void)h; (void)states; }
static void tl_close(void *d, struct wl_proxy *t) { (void)d; (void)t; closed = 1; }
static void (*tl_l[])(void) = { (void (*)(void))tl_configure, (void (*)(void))tl_close };

/* ---- Vulkan's window-system calls (exported by the loader) ---- */
VkResult vkCreateWaylandSurfaceKHR(VkInstance, const VkWaylandSurfaceCreateInfoKHR *, const void *, VkSurfaceKHR *);
void vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR, const void *);
VkResult vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32 *);
VkResult vkCreateSwapchainKHR(VkDevice, const VkSwapchainCreateInfoKHR *, const void *, VkSwapchainKHR *);
void vkDestroySwapchainKHR(VkDevice, VkSwapchainKHR, const void *);
VkResult vkGetSwapchainImagesKHR(VkDevice, VkSwapchainKHR, uint32_t *, VkImage *);
VkResult vkAcquireNextImageKHR(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
VkResult vkQueuePresentKHR(VkQueue, const VkPresentInfoKHR *);
void vkCmdClearColorImage(VkCommandBuffer, VkImage, int32_t, const VkClearColorValue *, uint32_t, const VkImageSubresourceRange *);
VkResult vkResetCommandBuffer(VkCommandBuffer, VkFlags);
void vkDestroySemaphore(VkDevice, VkSemaphore, const void *);
void vkDestroyFence(VkDevice, VkFence, const void *);
void vkDestroyCommandPool(VkDevice, VkCommandPool, const void *);

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { printf("vkwindow: FAIL %s = %d (line %d)\n", #call, r_, __LINE__); exit(1); } } while (0)
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(int argc, char **argv)
{
    setvbuf(stdout, 0, 1, 0);
    int frames = argc > 1 ? atoi(argv[1]) : 300, mode = argc > 2 ? atoi(argv[2]) : VK_PRESENT_MODE_FIFO_KHR;
    enum { W = 640, H = 400 };
    struct wl_display *dpy = wl_display_connect(0);
    if (!dpy) { printf("vkwindow: FAIL no Wayland display (WAYLAND_DISPLAY, XDG_RUNTIME_DIR)\n"); return 1; }
    struct wl_proxy *reg = wl_proxy_marshal_constructor((struct wl_proxy *)dpy, 1, &wl_registry_interface, (void *)0);
    wl_proxy_add_listener(reg, reg_l, 0);
    wl_display_roundtrip(dpy);
    if (!compositor || !wm) { printf("vkwindow: FAIL the compositor has no wl_compositor or xdg_wm_base\n"); return 1; }
    wl_proxy_add_listener(wm, wm_l, 0);
    struct wl_proxy *surf = wl_proxy_marshal_constructor(compositor, 0, &wl_surface_interface, (void *)0);
    struct wl_proxy *xs = wl_proxy_marshal_constructor(wm, 2, &xdg_surface_interface, (void *)0, surf);
    wl_proxy_add_listener(xs, xs_l, 0);
    struct wl_proxy *tl = wl_proxy_marshal_constructor(xs, 1, &xdg_toplevel_interface, (void *)0);
    wl_proxy_add_listener(tl, tl_l, 0);
    if (decomgr) {
        struct wl_proxy *deco = wl_proxy_marshal_constructor(decomgr, 1, &zxdg_toplevel_decoration_v1_interface, (void *)0, tl);
        wl_proxy_marshal(deco, 1, 2u);                            /* set_mode(server_side) */
    }
    wl_proxy_marshal(tl, 2, "vkwindow");
    wl_proxy_marshal(tl, 3, "vkwindow");
    wl_proxy_marshal(surf, 6);                                    /* commit: the first configure comes back */
    for (int i = 0; i < 50 && !configured; i++) wl_display_roundtrip(dpy);
    if (!configured) { printf("vkwindow: FAIL the window was never configured\n"); return 1; }

    const char *iext[] = { "VK_KHR_surface", "VK_KHR_wayland_surface" };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkwindow", 1, "DeviOS", 1, VK_MAKE_API_VERSION(0, 1, 3, 0) };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 2, iext };
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, 0, &inst));
    VkWaylandSurfaceCreateInfoKHR wsi = { VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, 0, 0, dpy, (struct wl_surface *)surf };
    VkSurfaceKHR vs;
    CHECK(vkCreateWaylandSurfaceKHR(inst, &wsi, 0, &vs));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { printf("vkwindow: FAIL no Vulkan device\n"); return 1; }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pd, &pp);
    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16, fam = ~0u;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    for (uint32_t i = 0; i < nq && fam == ~0u; i++) {
        VkBool32 ok = 0;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, vs, &ok);
        if (ok && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) fam = i;
    }
    if (fam == ~0u) { printf("vkwindow: FAIL no queue can present to the window (is the present layer there?)\n"); return 1; }
    float prio = 1;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, fam, 1, &prio };
    const char *dext[] = { "VK_KHR_swapchain" };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qi, 0, 0, 1, dext, 0 };
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, 0, &dev));
    VkQueue q;
    vkGetDeviceQueue(dev, fam, 0, &q);
    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, 0, 0, vs, 3, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                     { W, H }, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, 0,
                                     VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, mode, VK_TRUE, 0 };
    VkSwapchainKHR sc;
    CHECK(vkCreateSwapchainKHR(dev, &sci, 0, &sc));
    VkImage img[8];
    uint32_t ni = 8;
    CHECK(vkGetSwapchainImagesKHR(dev, sc, &ni, img));
    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, 0, &pool));
    enum { INFLIGHT = 2 };
    VkCommandBuffer cb[INFLIGHT];
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, INFLIGHT };
    CHECK(vkAllocateCommandBuffers(dev, &cai, cb));
    VkSemaphore got[INFLIGHT], done[INFLIGHT];
    VkFence fence[INFLIGHT];
    VkSemaphoreCreateInfo sei = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, 0, 0 };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, 1 };
    for (int i = 0; i < INFLIGHT; i++) {
        CHECK(vkCreateSemaphore(dev, &sei, 0, &got[i]));
        CHECK(vkCreateSemaphore(dev, &sei, 0, &done[i]));
        CHECK(vkCreateFence(dev, &fci, 0, &fence[i]));
    }
    printf("vkwindow: %s, %dx%d, %u swapchain images, present mode %d, %d frames\n", pp.deviceName, W, H, ni, mode, frames);
    double t0 = now_ms();
    int shown = 0;
    for (int f = 0; f < frames && !closed; f++) {
        int k = f % INFLIGHT;
        CHECK(vkWaitForFences(dev, 1, &fence[k], VK_TRUE, 5000000000ull));
        CHECK(vkResetFences(dev, 1, &fence[k]));
        uint32_t idx;
        r = vkAcquireNextImageKHR(dev, sc, 5000000000ull, got[k], 0, &idx);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { printf("vkwindow: FAIL acquire = %d at frame %d\n", r, f); return 1; }
        CHECK(vkResetCommandBuffer(cb[k], 0));
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 0 };
        CHECK(vkBeginCommandBuffer(cb[k], &bi));
        VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img[idx], rr };
        vkCmdPipelineBarrier(cb[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b);
        float h = (float)(f % 360) / 60.0f, m = h - 2.0f * (float)(int)(h / 2.0f) - 1.0f;     /* hue in sixths; m in -1..1 */
        float x = 1.0f - (m < 0 ? -m : m);
        float rgb[6][3] = { { 1, x, 0 }, { x, 1, 0 }, { 0, 1, x }, { 0, x, 1 }, { x, 0, 1 }, { 1, 0, x } };
        int seg = (int)h % 6;
        VkClearColorValue c = { .float32 = { rgb[seg][2] * 0.8f, rgb[seg][1] * 0.8f, rgb[seg][0] * 0.8f, 1 } };
        vkCmdClearColorImage(cb[k], img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &rr);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cb[k], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0, 1, &b);
        CHECK(vkEndCommandBuffer(cb[k]));
        VkFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 1, &got[k], &stage, 1, &cb[k], 1, &done[k] };
        CHECK(vkQueueSubmit(q, 1, &si, fence[k]));
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, 0, 1, &done[k], 1, &sc, &idx, 0 };
        r = vkQueuePresentKHR(q, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { printf("vkwindow: FAIL present = %d at frame %d\n", r, f); return 1; }
        shown++;
        wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
    }
    double ms = now_ms() - t0;
    vkDeviceWaitIdle(dev);
    int ok = shown == frames;
    printf("vkwindow: %s: %d frames presented in %.0f ms, %.1f a second%s\n", ok ? "ok" : "FAIL", shown, ms, shown / (ms / 1e3),
           closed ? " (the window was closed)" : "");
    vkDestroySwapchainKHR(dev, sc, 0);
    for (int i = 0; i < INFLIGHT; i++) { vkDestroySemaphore(dev, got[i], 0); vkDestroySemaphore(dev, done[i], 0); vkDestroyFence(dev, fence[i], 0); }
    vkDestroyCommandPool(dev, pool, 0);
    vkDestroyDevice(dev, 0);
    vkDestroySurfaceKHR(inst, vs, 0);
    vkDestroyInstance(inst, 0);
    wl_display_disconnect(dpy);
    return ok ? 0 : 1;
}
