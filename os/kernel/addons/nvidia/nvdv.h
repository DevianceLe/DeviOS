/* nvdv.h -- NVIDIA's open kernel driver (620.85.02) as the DeviOS add-on nvidia.ko: our side of it.
 *
 * TWO HALVES.  NVIDIA's core (src/nvidia of its source: knows no operating system) is built outside this tree by
 * tools/nvidia/build.sh and asks for about 300 functions os_* and nv_*.  This folder is what answers them, written for
 * DeviOS with NVIDIA's Linux layer as the guide.  No line of NVIDIA's is in this tree.  docs/nvidia.md has the whole.
 *
 *   nvdv_mod.c    the add-on: settings, the numbered steps, /proc/driver/nvidia/devios
 *   nvdv_look.c   steps 1 to 4: only looks (found, BARs, memory types, the chip's identity)
 *   nvdv_cards.c  the cards we know (no kernel in it: tested on the PC), and what each may have
 *   nvdv_ctx.c    every call into the core: guard, limit, giving the CPU away; queues, timers, the interrupt's task
 *   nvdv_os.c     locks, memory, time, text, PCI, files
 *   nvdv_mem.c    pages, mappings, pinned pages of programs
 *   nvdv_start.c  steps 5 to 11, and back
 *   nvdv_dev.c    /dev/nvidiactl, /dev/nvidia0, /proc/driver/nvidia
 *   nvdv_link.c   the few things its NVLink part wants at every start
 *   nvdv_acpi.c   the machine's ACPI for the core: notebook, power source, the firmware's _DSM (a laptop's power budget)
 *   nvdv_test.c   tests of the layer without a card (QEMU's edu device)
 *
 * What this card and this use never call is made by tools/nvidia/stubs.py: it answers "not supported" and says its name in
 * the log once.
 * A build with -DNVDV_LOOK has the first two files only: the first look at a computer. */
#ifndef NVDV_H
#define NVDV_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "task.h"
#include "module.h"
#include "nvdv_cards.h"

#define NVLOG(lvl, ...) klog(lvl, "nvidia: " __VA_ARGS__)

enum {                              /* the steps; nvidia.steps=N stops after N */
    ST_FOUND = 1, ST_BARS, ST_TYPES, ST_CHIP,                       /* read only */
    ST_FIRMWARE, ST_LAYER, ST_CORE, ST_CARD, ST_IRQ, ST_START, ST_READY
};
#define ST_LOOK ST_CHIP             /* the last step that changes nothing: where it stops by itself */

struct nx {
    struct module *self;
    const struct pci_dev *d;        /* the card, 0: none */
    const struct nvcard *card;      /* its row in nvdv_cards.c, 0: not a card we know (it is only looked at) */
    int pic_here;                   /* the firmware's picture lies in one of the card's windows (else another chip shows it) */
    int iommu_on;                   /* the firmware left a remapping unit on: the card could not reach memory as we tell it */
    int steps;                      /* go on to this step */
    int at;                         /* the last step that was done */
    int failed;                     /* the step that failed, 0 none */
    char why[160];
    uint32_t limit_s;               /* a step ends after this long */
    char fw[128];                   /* the firmware's folder */
    uint16_t id_vendor, id_device;  /* nvidia.id=: another PCI device in its place (guests) */
    int bar_regs, bar_fb, bar_imem; /* which BARs they are, -1 */
    uint32_t boot0, boot42;
    uint16_t rebar;                 /* where the config space can resize the windows, 0: nowhere */
    volatile int down;              /* the driver ended by a fault or a limit: nothing goes in any more */
    int touched;                    /* the card was written to */
    int spoiled;                    /* the start of its firmware failed: only a restart of the computer helps for sure */
    int running;                    /* a step is being done */
};
extern struct nx nx;

int  nx_step_fail(int step, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* nvdv_look.c */
int  look_found(void);
int  look_bars(void);
int  look_types(void);
int  look_chip(void);
int  look_may_start(void);          /* before step 5: a card we know, no IOMMU in the way; else it says why, step 5 stops */
#define MT_UC 0
#define MT_WC 1
#define MT_WT 4
#define MT_WP 5
#define MT_WB 6
#define MT_UCM 7                    /* PAT only: uncached, but write-combining MTRRs win */
int  look_mtrr(uint64_t pa);        /* the MTRRs' type for this address, -1: no MTRRs */
int  look_type(uint64_t pa);        /* what the kernel's own accesses to it are (page tables and MTRRs), -1: not mapped */
const char *look_name(int type);

#endif
