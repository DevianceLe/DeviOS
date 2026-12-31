/* nvgxa_ce.h -- the methods of an NVIDIA copy engine and its host that nvidia-gxa.ko writes, in our own
 * names, so that the engine (nvgxa_eng.c), the stand-in that carries them out (nvgxa_sim.c) and the tests on the PC share one
 * set of numbers without NVIDIA's headers.  nvgxa.c checks every one of them against NVIDIA's own headers at compile time
 * (clc7b5.h, clc46f.h, clc86f.h: AMPERE_DMA_COPY_B; the same fields in every copy class from A0B5 to CAB5).
 *
 * The copy engine's address space: both sides of every copy are physical addresses in the computer's memory
 * (SET_SRC_PHYS_MODE / SET_DST_PHYS_MODE = COHERENT_SYSMEM, LAUNCH_DMA SRC_TYPE / DST_TYPE = PHYSICAL), as UVM's physical
 * copies and nvidia-desk.ko's stage 5 do; the push buffer and the semaphore lie in the card's memory at GPU virtual addresses. */
#ifndef NVGXA_CE_H
#define NVGXA_CE_H
#include <stdint.h>

#define GXN_SUBCH              4u            /* NVA06F_SUBCHANNEL_COPY_ENGINE */

/* the host's method on every subchannel */
#define GXN_SET_OBJECT         0x0000u

/* the copy engine's methods */
#define GXN_SET_SEMAPHORE_A    0x0240u       /* upper bits of the semaphore's GPU address */
#define GXN_SET_SEMAPHORE_B    0x0244u
#define GXN_SET_SEMAPHORE_PAYLOAD 0x0248u
#define GXN_SET_SRC_PHYS_MODE  0x0260u
#define GXN_SET_DST_PHYS_MODE  0x0264u
#define GXN_LAUNCH_DMA         0x0300u
#define GXN_OFFSET_IN_UPPER    0x0400u       /* then OFFSET_IN_LOWER, OFFSET_OUT_UPPER, OFFSET_OUT_LOWER, */
#define GXN_OFFSET_IN_LOWER    0x0404u
#define GXN_OFFSET_OUT_UPPER   0x0408u
#define GXN_OFFSET_OUT_LOWER   0x040cu
#define GXN_PITCH_IN           0x0410u       /* PITCH_IN, PITCH_OUT, LINE_LENGTH_IN, LINE_COUNT */
#define GXN_PITCH_OUT          0x0414u
#define GXN_LINE_LENGTH_IN     0x0418u
#define GXN_LINE_COUNT         0x041cu
#define GXN_SET_REMAP_CONST_A  0x0700u
#define GXN_SET_REMAP_CONST_B  0x0704u
#define GXN_SET_REMAP_COMPONENTS 0x0708u

#define GXN_PHYS_LOCAL_FB      0u
#define GXN_PHYS_COHERENT_SYSMEM 1u

/* LAUNCH_DMA */
#define GXN_L_NONE             0u            /* DATA_TRANSFER_TYPE 1:0 */
#define GXN_L_PIPELINED        1u
#define GXN_L_NON_PIPELINED    2u
#define GXN_L_TYPE_MASK        3u
#define GXN_L_FLUSH            (1u << 2)     /* FLUSH_ENABLE (FLUSH_TYPE 25:25 stays SYS) */
#define GXN_L_SEM_RELEASE      (1u << 3)     /* SEMAPHORE_TYPE 4:3 = RELEASE_ONE_WORD_SEMAPHORE (RELEASE_SEMAPHORE_NO_TIMESTAMP) */
#define GXN_L_SEM_MASK         (3u << 3)
#define GXN_L_INTR_MASK        (3u << 5)     /* INTERRUPT_TYPE 6:5, always NONE */
#define GXN_L_SRC_PITCH        (1u << 7)     /* SRC_MEMORY_LAYOUT PITCH */
#define GXN_L_DST_PITCH        (1u << 8)
#define GXN_L_MULTI_LINE       (1u << 9)
#define GXN_L_REMAP            (1u << 10)
#define GXN_L_SRC_PHYS         (1u << 12)    /* SRC_TYPE PHYSICAL */
#define GXN_L_DST_PHYS         (1u << 13)
#define GXN_L_DISABLE_PLC      (1u << 26)    /* Turing and later (c5b5 on): no post-L2 compression, as UVM (plc_mode) and RM's memset launch */

/* SET_REMAP_COMPONENTS: DST_X 2:0 = CONST_B, COMPONENT_SIZE 17:16 = FOUR, NUM_DST_COMPONENTS 25:24 = ONE */
#define GXN_REMAP_DST_X_CONST_B 5u
#define GXN_REMAP_SIZE_FOUR    (3u << 16)
#define GXN_REMAP_NUM_DST_ONE  (0u << 24)
#define GXN_REMAP_FILL32       (GXN_REMAP_DST_X_CONST_B | GXN_REMAP_SIZE_FOUR | GXN_REMAP_NUM_DST_ONE)

/* a method header in the push buffer (C46F): SEC_OP 31:29 = INC_METHOD, METHOD_COUNT 28:16, SUBCHANNEL 15:13, ADDRESS 11:0 (dwords) */
#define GXN_HDR(sub, mth, n)   ((1u << 29) | ((uint32_t)(n) << 16) | ((uint32_t)(sub) << 13) | (((uint32_t)(mth) >> 2) & 0xfffu))
#define GXN_HDR_OP(h)          ((h) >> 29)
#define GXN_HDR_COUNT(h)       (((h) >> 16) & 0x1fffu)
#define GXN_HDR_SUB(h)         (((h) >> 13) & 7u)
#define GXN_HDR_MTH(h)         (((h) & 0xfffu) << 2)

/* a GPFIFO entry: ENTRY0 GET 31:2 (the push buffer's address, low bits), ENTRY1 GET_HI 7:0 (bits 39:32), LENGTH 30:10 (dwords);
 * a control entry (LENGTH 0) has its OPCODE in ENTRY1 7:0: SET_PB_SEGMENT_EXTENDED_BASE (Hopper and later) puts bits 56:40 of every
 * later entry's address in ENTRY0 24:8 */
#define GXN_GP0(va)            ((uint32_t)(va) & ~3u)
#define GXN_GP1(va, dwords)    (((uint32_t)((va) >> 32) & 0xffu) | (((uint32_t)(dwords) & 0x1fffffu) << 10))
#define GXN_GP1_LENGTH(e1)     (((e1) >> 10) & 0x1fffffu)
#define GXN_GP0_EXT_BASE(b)    (((uint32_t)(b) & 0x1ffffu) << 8)
#define GXN_GP1_OP_EXT_BASE    4u

/* USERD (Nvc36fControl and later): GPGet at 0x88, GPPut at 0x8c; the doorbell: the usermode page + NOTIFY_CHANNEL_PENDING */
#define GXN_USERD_GPGET        (0x88u / 4u)
#define GXN_USERD_GPPUT        (0x8cu / 4u)
#define GXN_DOORBELL_OFF       0x90u
#endif
