/* gpuheat.h -- a graphics chip's temperatures and fans, for the sensors add-on (docs/fans.md, "The graphics cards").
 *
 * The card's own driver knows them; it exports a function of type gpu_heat_fn under one of the names in GPU_HEAT_SYMS
 * (nvidia.ko: nv_heat, from the page of figures NVIDIA's core shares, class 0xde; amdgpu.ko: amdgpu_heat, the Raven's
 * THM register).  sensors.ko looks each name up with mod_symbol at every reading, so neither needs the other.
 *
 * The function never sleeps, never waits and never calls into a card's firmware: it copies figures the driver already has,
 * so the sensors poller may call it on CPU 0.  `ask` 1 (a reading from a task) lets the driver start whatever it needs for
 * the next reading in a task of its own; 0 (the poller) never does. */
#ifndef GPUHEAT_H
#define GPUHEAT_H
#include <stdint.h>

#define GPU_HEAT_FANS 4
#define GPU_HEAT_NONE (-1000000)            /* a temperature that did not read */

struct gpu_heat {
    char name[48];                          /* "NVIDIA GeForce RTX 5060 Ti" */
    char src[12];                           /* as Linux names the hwmon chip: "nvidia", "amdgpu" */
    int temp_mc;                            /* the chip, milli-degrees C; GPU_HEAT_NONE */
    int mem_mc;                             /* its memory; GPU_HEAT_NONE */
    int nfan;                               /* fans the card reports itself (0: none, e.g. a laptop's chip, whose fans are the EC's) */
    int fan_rpm[GPU_HEAT_FANS];             /* -1: no reading */
    int fan_pct[GPU_HEAT_FANS];             /* the duty the card runs it at, -1: not known */
    int fans_stopped;                       /* every fan at 0 rpm: the card stops them while cool ("zero rpm"), not a fault */
    char ctl[64];                           /* who runs its fans: "the card's own curve (NVIDIA's firmware)" */
    char note[64];                          /* one more word for the reader, "" none */
};

/* cards filled into h[0..max-1]; 0: none ready (no card, the driver is starting, the figures are stale) */
typedef int (*gpu_heat_fn)(struct gpu_heat *h, int max, int ask);
#define GPU_HEAT_SYMS { "nv_heat", "amdgpu_heat" }
#endif
