/* nvgxa_eng.h -- the copy engine as gfxaccel's engine, without RM (docs/gfxaccel.md, "NVIDIA").
 *
 * nvgxa.c makes the channel through NVIDIA's core and hands this part its pieces (push buffer, GPFIFO, USERD, doorbell,
 * semaphore); nvgxa_eng.c writes the batches and waits for them.  It needs nothing of the kernel or of NVIDIA's headers, so the
 * tests on the PC run it as it is against the stand-in nvgxa_sim.c.
 *
 * A batch: fills and copies between physical addresses in the computer's memory (the composed scene, the pool), each one
 * rectangle; a semaphore release with a flush behind them (kick); wait polls the semaphore.  One batch at a time: gfxaccel.c
 * waits for a batch before it starts the next, so every batch writes its methods from the start of the push buffer.
 * An op that reads or writes what an earlier op of the same batch writes, or writes what an earlier op reads, is launched
 * NON_PIPELINED (the engine finishes everything before it first); the others PIPELINED. */
#ifndef NVGXA_ENG_H
#define NVGXA_ENG_H
#include <stdint.h>
#include <stddef.h>

#define GXN_OPS_MAX     128             /* GXA_OPS_MAX */
#define GXN_WAIT_US     100000u         /* gfxaccel's contract: a batch that does not finish in 100 ms fails */

struct gxn_span { uint64_t a, b; };     /* [a, b): the bytes a rectangle spans */

struct gxn {
    /* the channel: given by nvgxa.c (or the stand-in) before gxn_start */
    volatile uint32_t *pb;              /* the push buffer, for the CPU */
    uint64_t pb_va;                     /* and for the card */
    uint32_t pb_bytes;
    volatile uint32_t *gpfifo;          /* GPFIFO entries (2 dwords each) */
    uint32_t gp_entries;
    volatile uint32_t *userd;           /* GPPut, GPGet (GXN_USERD_*) */
    volatile uint32_t *doorbell;        /* the usermode page + NOTIFY_CHANNEL_PENDING */
    uint32_t token;                     /* the work submit token */
    volatile uint32_t *sem;             /* the semaphore, for the CPU */
    uint64_t sem_va;                    /* and for the card */
    uint32_t set_obj;                   /* SET_OBJECT's value: the copy object's class and engine (NV906F_CTRL_GET_CLASS_ENGINEID) */
    int ext_base;                       /* Hopper and later: a SET_PB_SEGMENT_EXTENDED_BASE entry first (the push buffer above 1 TiB) */
    uint32_t plc;                       /* GXN_L_DISABLE_PLC on launches that move data (copy classes from Turing's c5b5 on), else 0 */
    void (*poll)(void);                 /* while waiting: pause (the stand-in does the engine's work here) */
    uint64_t (*now_us)(void);
    void (*wmb)(void);                  /* the CPU's writes out before the next (sfence) */

    /* state */
    int fill_lines;                     /* 1: a fill is one LAUNCH_DMA a line (the self-test found multi-line fills wrong) */
    int down;                           /* failed: nothing more is queued or started */
    int ext_sent;
    uint32_t at, gp, payload, n;
    int nr, nw;
    struct gxn_span rd[GXN_OPS_MAX], wr[GXN_OPS_MAX];
    char why[120];

    /* counters */
    uint64_t kicks, ops, fills, copies, bytes, nonpipe, refused, wait_max_us, wait_sum_us;
    uint64_t rerung;                    /* doorbells rung a second time because nothing had moved after GXN_REKICK_US */
    uint32_t put_read;                  /* GP_PUT read back from USERD before the last doorbell (the flush of the card-memory writes) */
};
#define GXN_REKICK_US   5000u           /* a batch with nothing done after this long: the doorbell once more (it only says "look at GP_PUT") */

/* queue one op (physical addresses; pitches and the line in bytes for a copy, pixels for a fill): 0, or -1 (no room in the push
 * buffer, a rectangle the engine does not take, or the engine is down: the caller draws this one and every later one) */
int gxn_copy(struct gxn *g, uint64_t dst, uint32_t dpitch, uint64_t src, uint32_t spitch, uint32_t wbytes, uint32_t h);
int gxn_fill(struct gxn *g, uint64_t dst, uint32_t dpitch, uint32_t w, uint32_t h, uint32_t color);
/* start what was queued (0 when nothing was); < 0 failed */
int gxn_kick(struct gxn *g);
/* a batch with no op: SET_OBJECT, the physical modes and the semaphore release alone (the self-test's first step); < 0 failed */
int gxn_ping(struct gxn *g);
/* wait for what was started, up to us microseconds: 0 done, < 0 failed (g->down, g->why say why) */
int gxn_wait(struct gxn *g, uint32_t us);
/* the self-test before the engine is offered: fills and copies inside scratch (bytes long, at least GXN_TEST_BYTES; its
 * physical address phys), read back by the CPU against what the CPU draws.  0 passed; < 0 with why written.  Steps, each its
 * own batch, so the first thing the engine refuses is named: 1 a semaphore release alone, 2 one copy, 3 one fill, 4 the test. */
#define GXN_TEST_BYTES  (256u * 1024u)
int gxn_selftest(struct gxn *g, uint32_t *scratch, uint64_t phys, size_t bytes, char *why, size_t whylen);
#endif
