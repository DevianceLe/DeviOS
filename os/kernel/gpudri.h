/* gpudri.h -- gpu-unified: one way to the graphics card for every program, on every card.
 *
 * The owner: "get the whole system using the gpu for drawing.  This needs to be a unified thing."  On every card programs
 * see Linux's own DRM interface for that card at /dev/dri (amdgpu for the Radeon, nouveau's for NVK on NVIDIA, i915's for
 * iris/anv on Intel), Mesa draws inside the program, and its frames reach dv-compositor as dma-bufs.  What is the same for
 * every card is here and in kernel/addons/gpu/gpudri.c; each card's add-on only plugs in.  docs/gpu-unified.md has the
 * whole picture.  The core does not include this file.
 *
 * WHAT A CARD'S ADD-ON DOES
 *  1. #include "gpudri.c" in its unit (one copy in each add-on, as gfxaccel.c), and fill a struct dri_card (below).
 *  2. dri_register(&card, self) once the card works: /proc/gpu/N appears (N = 0..7, the first free), with the card's
 *     facts and its own status lines for `gpu` and Settings, and the commands `apply` and `asked` (gl.conf changed).
 *  3. When the switch allows it (dri_mode() != DRI_SOFTWARE, and the card's own reasons), dri_nodes_on(&card): the
 *     device nodes /dev/dri/cardM and /dev/dri/renderD(128+M) (M = the first free minor; the first card gets 0), with
 *     the /sys files libdrm and Mesa read (DRIVER= in uevent picks Mesa's driver).  dri_nodes_off() takes them away;
 *     files that are open keep working.
 *  4. Its DRM file (ops->open_priv; ctx is ctx_primary or ctx_render): the first thing open_priv does is
 *     dri_may_open(&card, the program's name): -EACCES for a program that gl.conf keeps on the CPU.  Then the card's
 *     own: a context, its GPU VM.  ioctl: VFS_IOC_LINUX with Linux's DRM numbers of that driver, VFS_IOC_MMAP.
 *  5. dma-bufs, syncobjs and sync_files are opens of a hidden node of the card's whose name begins with
 *     DRI_SHARE ("/dev/dri/.share": the Radeon's is that name, the next card's "/dev/dri/.share1" ...).  A dma-buf:
 *       mmap(PROT_READ, MAP_SHARED) of the whole buffer gives its pixels, linear, in memory the CPU reads at RAM speed
 *       (copy it out of VRAM before export, as gpu_drm.c's drm_move does);
 *       poll() says readable (POLLIN) once no job of the card writes it any more;
 *       its size (fstat) is the buffer's.
 *     That is all dv-compositor needs of any card (user/comp/wl_dmabuf.c), and all the fence lets a fenced program do
 *     with one besides passing it to the desktop: DMA_BUF ('b') and sync_file ('>') ioctls.
 *  6. dri_unregister() and dri_nodes_off() when it stops (the module's own files also go by themselves).
 *
 * THE SWITCH is the system's, not one card's: /etc/devios/gl.conf (the name it always had)
 *     driver = auto        every card offers /dev/dri unless its own start went wrong (also: no file)
 *     driver = software    no card offers it: Mesa draws with the CPU (llvmpipe)
 *     driver = gpu         every card, also after a start that went wrong
 *     driver = radeon      (nvidia, intel: a card's word) that card also after a start that went wrong, the others not
 *     software = NAME ...  programs that stay on the CPU (their names as ps shows them, or the beginning)
 * `gpu use auto|software|gpu|WORD`, `gpu cpu NAME ...|none` (user/sys/gpu.c) and Settings > Display write it and
 * tell every card through its /proc/gpu/N ("asked").  `gpuinfo gl` (the Radeon's own) still works as before.
 *
 * THE FENCE (linux.ko, docs/fence.md "The graphics card"): a large program that walked in with DVFP_GPU may open the
 * render nodes /dev/dri/renderD128..135 (never cardM), list /dev/dri, read /sys/dev/char/226:*, call the render-safe
 * DRM ioctls (not GEM_FLINK/GEM_OPEN, no mode setting, not DeviOS's DEVIOS_SHOW 0x60) and the driver's own range
 * 0x40..0x9F (the driver judges those: every file has its own GPU VM), and pass its dma-bufs to the desktop.
 * A card's driver range must therefore be safe for any program, as on Linux, and must not need cardM. */
#ifndef GPUDRI_H
#define GPUDRI_H
#include <stdint.h>

#define DRI_CONF        "/etc/devios/gl.conf"
#define DRI_PROC        "/proc/gpu/"            /* /proc/gpu/0 .. /proc/gpu/7: one per card that registered */
#define DRI_SHARE       "/dev/dri/.share"       /* the beginning of a card's hidden node for dma-bufs and syncobjs */
#define DRI_MAJOR       226
#define DRI_MAX         8                       /* cards, minors 0..7, render nodes 128..135 */

/* what gl.conf means for one card */
enum { DRI_SOFTWARE = 0, DRI_AUTO = 1, DRI_FORCE = 2 };

/* /proc/gpu/N, one fact a line ("key value", the value may hold blanks):
 *   driver amdgpu          Linux's DRM driver name
 *   word radeon            gl.conf's word for this card
 *   name AMD Radeon Vega 8
 *   pci 0000:03:00.0 1002:15dd
 *   mode auto|software|gpu  what gl.conf means for it now
 *   nodes /dev/dri/card0 /dev/dri/renderD128   or   nodes none
 *   say TEXT               the card's own lines: whether the engine runs, why not, ...
 * A write of one line: "apply" (gl.conf changed: offer or take away the nodes), "asked" (the same, and the owner set
 * it just now: what went wrong before is forgotten, as `gpuinfo gl auto` always did).  dri_card.apply does it. */

#ifndef DRI_NO_CARD
struct pci_dev;
struct vfs_node_ops;
struct module;
struct dri_card {
    /* the card's add-on fills these */
    const char *driver;                         /* "amdgpu", "nouveau", "i915" */
    const char *word;                           /* gl.conf's word for it: "radeon", "nvidia", "intel" */
    const char *name;                           /* for people */
    const struct pci_dev *pd;                   /* its PCI function: the /sys files */
    const struct vfs_node_ops *ops;             /* the DRM file */
    void *ctx_primary, *ctx_render;             /* what ops->open_priv gets for cardM, for renderD(128+M) */
    void (*status)(void (*out)(const char *line));      /* its own lines (may be 0) */
    int  (*apply)(int asked);                   /* gl.conf changed: dri_nodes_on/off as it allows; 0 or -errno (may be 0: nothing) */
    /* gpudri.c's: start them as .minor = -1, .slot = -1 */
    int minor;                                  /* M while the nodes are there, else -1 */
    int slot;                                   /* N of /proc/gpu/N, -1 none */
    struct module *owner;
    char proc[24], sys[6][192], dev[2][16];
};
/* /proc/gpu/N: 0 or -errno */
int  dri_register(struct dri_card *c, struct module *owner);
void dri_unregister(struct dri_card *c);
/* the device nodes and their /sys files: 0 (also when they are there), -errno */
int  dri_nodes_on(struct dri_card *c);
void dri_nodes_off(struct dri_card *c);
/* what gl.conf says for this card now (read again at each call: it is small) */
int  dri_mode(const struct dri_card *c);
/* 0, or -EACCES when gl.conf keeps the program (its name) on the CPU (as read at the last dri_mode()); says so in the log the first few times */
int  dri_may_open(const struct dri_card *c, const char *prog);
/* gl.conf's software list, as the card's status shows it ("" none) */
const char *dri_cpu_list(void);
/* the render node's path while the nodes are there ("" else) */
const char *dri_render_path(const struct dri_card *c, char *buf, int cap);
#endif
#endif
