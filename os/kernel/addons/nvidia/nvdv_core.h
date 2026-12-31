/* nvdv_core.h -- inside the layer below NVIDIA's core: what its files share.  NVIDIA's own headers come from the copy of
 * its source (tools/nvidia/build.sh gives the path); only their types and names are used. */
#ifndef NVDV_CORE_H
#define NVDV_CORE_H
#include "nvdv.h"
#include "ptext.h"
#include "vfs.h"
#include "uproc.h"
#include "mem.h"
#include "nv.h"
#include "os-interface.h"
#include "nvCpuUuid.h"
#include "nvdv_lock.h"

/* ------------------------------------------------------------ nvdv_ctx.c: calls into the core
 *
 * EVERY WAY INTO THE CORE goes through nv_enter: it runs inside module.c's guard (a CPU fault ends the call, not the
 * computer) and has a limit in seconds.  The context says what the core may do there: a spinlock held or the
 * interrupt's half means "do not sleep".
 *
 * GIVING THE CPU AWAY.  Linux may take the CPU from the core at any place without a spinlock, so the core stands it
 * everywhere: os_dv_breathe is called wherever it waits or reads the time, and yields after 2 ms.
 *
 * GIVING UP.  Past its limit, or when the driver is down, a waiting call does not come back to the core: it jumps to
 * nv_enter's end (-ETIMEDOUT).  The core's locks and state are then as they were left, so the driver is down for good:
 * nothing goes in any more, the card may no longer reach memory, and what it could reach is never freed. */
long nv_enter(const char *what, int kind, uint32_t limit_s, nv_fn fn, void *a, void *b);
nvidia_stack_t *nv_stack(void);

/* tasks of ours: the interrupt's, the timers', the work queues'.  They start when there is something to do and end after
 * a while without (an add-on with a task of its own cannot be unloaded); while the card runs they stay. */
struct os_work_queue { const char *name; void *head, *tail; int running, busy, flushing, stop; uint64_t done; };
extern struct os_work_queue nv_q_all, nv_q_card;
int  nv_queue_fn(struct os_work_queue *q, void (*fn)(void *), void *arg);
void nv_tasks_stop(void);               /* waits until they have ended */
int  nv_irq_start(void);
void nv_irq_stop(void);
void nv_ctx_text(struct ptext *t);
int  nv_ctx_leaks(void);                /* contexts in use: 0 at rest */
void nv_stack_text(struct ptext *t);

/* ------------------------------------------------------------ nvdv_os.c */
struct nv_dma_device { const struct pci_dev *d; };
extern char nv_msg[64];                 /* NVIDIA's rule for its messages (RmMsg), "" its own choice */
extern int nv_loud;                     /* the lowest level of NVIDIA's messages that goes to the log */
void nv_os_text(struct ptext *t);
long nv_big_bytes(void);

/* ------------------------------------------------------------ nvdv_mem.c */
/* nvdv_pages.c: frames that we hold, counted; windows for scattered ones; failing on purpose */
int  nv_frame_get(uint64_t pa);         /* one more reference; 0: not possible */
int  nv_frame_put(uint64_t pa);         /* 0: it was not ours, logged, nothing done */
uint64_t nv_row(uint64_t n, uint64_t align);
void nv_ctx_line(void);
void nv_for(uint32_t pid);              /* what follows is done for this program (0: for nobody) */
int nv_for_program(void);
void nv_names(int on);                  /* nvdv_names.c: what the libraries look for in /proc and /sys */
void nv_hold(void);                      /* from now on a frame that is given back is only noted */
void nv_hold_end(int free);
int  nv_card_quiet(void);                /* no more bus mastering, and all that was under way has arrived: 1 */
void nv_row_put(uint64_t pa, uint64_t n);
uint64_t nv_frames_held(void);
void *nv_window(const uint64_t *pa, uint64_t n);
int  nv_window_close(uint64_t va);
int  nv_map_high(uint64_t pa, uint64_t size);           /* a window of the card above 512 GiB, at its physical address, uncached: new 2 MiB pages, -errno */
int  nv_in_window(uint64_t va);
uint64_t nv_window_pa(uint64_t va);
void nv_pages_end(void);
void nv_pages_text(struct ptext *t);
void nv_fail_set(long n, int on);       /* the n-th allocation from now on fails; on: and all after it; 0: none */
long nv_fail_fired(void);
const char *nv_fail_what(void);
int  nv_fails(const char *what);
void *nv_kzalloc(size_t n, const char *what);
int  nv_spawn(const char *name, void (*fn)(void *), void *arg, uint32_t stack);
long nv_small_blocks(void);
uint64_t nv_small_nr(void);
void nv_small_list(uint64_t nr, int most);       /* blocks taken after that one and still there: into the log */

struct nalloc {
    struct nalloc *next, *prev;
    int  users, kind, cache;            /* NA_*, NV_MEMORY_* */
    int  contig;
    uint64_t n;                         /* pages */
    uint64_t *pa;                       /* one address per page */
    void *user;                         /* NA_USER: os_lock_user_pages' array */
};
enum { NA_OWN, NA_USER, NA_PHYS };
uint64_t nalloc_pa(const struct nalloc *a, uint64_t i);
void nv_mem_text(struct ptext *t);
uint64_t nv_mem_pages(void);            /* pages of ours in use */

/* ------------------------------------------------------------ nvdv_dev.c */
extern nv_state_t nv_card, nv_ctl;
int  nv_dev_add(void);
void nv_dev_remove(void);
int  nv_dev_open_files(void);

/* ------------------------------------------------------------ nvdv_start.c: steps 5 to 11 */
int  core_step(int s);
int  core_stop(void);
void core_text(struct ptext *t);
int nvdv_ready(void);                   /* nvdv_kapi.c: 1 while the card is at step 11 */
int nvdv_rmapi(void *ops);              /* a request from the kernel's own side */
int nv_power(const char *v);            /* nvdv_power.c: the power limit, watts or "max" */
/* nvdv_acpi.c: notebook, power source, the firmware's _DSM for the card (NVIDIA's nv_acpi_* hooks) */
extern int nv_acpi_on;                  /* nvidia.acpi=0: the hooks answer as the stubs did */
void nv_acpi_end(void);                 /* the namespace goes (unload) */
void nv_acpi_text(struct ptext *t);
extern int nv_dnotify_on;               /* nvidia.dnotify=0: no D-notifier given at the start */
void nv_dnotify_start(nvidia_stack_t *sp);  /* inside the start's call into the core: D1 on a notebook on mains (the firmware's own) */
int nv_dnotify(const char *v);          /* `dnotify N` in /proc/driver/nvidia/devios: Dn (1-5) by hand */
extern int nv_ctgp_on;                  /* nvidia.ctgp=0: a notebook's configurable TGP (its NVPCF) not offered in GPS */
void nv_heat_end(void);                 /* nvdv_heat.c: the card's temperatures and fans; before the core stops */
void nv_heat_text(struct ptext *t);
/* nvdv_fake.c: a card made of memory, in guests; the config space of either */
int  nv_fake_on(void);
void nv_fake_reset(void);
uint64_t nv_fake_ns(void);
int  nv_is_fake(const struct pci_dev *d);
uint32_t nv_cfg_read(const struct pci_dev *d, uint32_t o, int n);
void nv_cfg_write(const struct pci_dev *d, uint32_t o, uint32_t v, int n);
/* nvdv_uvm.c: what UVM (nvidia-uvm.ko) gets, with NVIDIA's own nv_uvm_interface.c */
int  nv_uvm_start(void);
int  nv_uvm_users(void);                /* UVM is loaded, or holds the card */
int  nv_uvm_isr(void);                  /* its half of the interrupt: 1 it was for UVM */
/* nvdv_test.c */
int  core_test(struct ptext *t, const char *what);
#endif
