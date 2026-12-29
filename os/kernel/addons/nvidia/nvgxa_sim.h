/* nvgxa_sim.h -- a stand-in for an NVIDIA card's host and copy engine, for the methods nvgxa_eng.c writes:
 * the GPFIFO after each doorbell, the push buffer's methods checked one by one (only those the engine is meant to send, with the
 * values it is meant to send), the fills and copies done by the CPU on the physical addresses (inside the memory it was given
 * only), the semaphore released.  It also checks the order: a PIPELINED op that touches what an op since the last
 * NON_PIPELINED one wrote (or writes what it read) is an error.  Faults on purpose: a host that stops after N kicks, multi-line
 * fills that write only their first line, copies that ignore the pitch.
 * Used by the tests on the PC and by nvgxa.c's stand-in mode in guests (nvgxa.fake=1).  No kernel, no libc. */
#ifndef NVGXA_SIM_H
#define NVGXA_SIM_H
#include <stdint.h>
#include "nvgxa_eng.h"

struct gxs_region { uint64_t va; volatile uint32_t *cpu; uint32_t bytes; };   /* GPU virtual addresses the host and engine read */
struct gxs_range { uint64_t a, b; };                                         /* physical memory the engine may touch */

struct gxs {
    /* given before the first tick */
    volatile uint32_t *gpfifo;
    uint32_t gp_entries;
    volatile uint32_t *userd;
    volatile uint32_t *doorbell;
    uint32_t token, set_obj;
    struct gxs_region va[4];
    int nva;
    struct gxs_range ok[6];
    int nok;
    /* faults on purpose */
    uint32_t hang_after;                /* from this kick on the host does nothing (0: never) */
    int fill_multiline_broken;          /* a multi-line fill writes its first line only */
    int copy_ignores_pitch;             /* copies take the line's length as both pitches */
    /* state */
    uint32_t get, obj;
    uint64_t ext;
    uint32_t reg[0x800 / 4];
    struct gxn_span pr[GXN_OPS_MAX * 2], pw[GXN_OPS_MAX * 2];
    int npr, npw;
    /* what it saw */
    uint32_t errors;
    char first_error[128];
    uint64_t kicks, entries, launches, fills, copies, releases, pixels;
};

void gxs_tick(struct gxs *s);           /* carry out what the doorbell asked for, if it was rung */
int  gxs_ok_add(struct gxs *s, uint64_t a, uint64_t bytes);
#endif
