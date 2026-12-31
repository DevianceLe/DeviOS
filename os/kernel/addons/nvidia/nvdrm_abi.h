/* nvdrm_abi.h -- nvdrm: Linux's nouveau uAPI as nvidia-drm.ko reads it (include/uapi/drm/nouveau_drm.h of Linux 6.6
 * and later, and nvif/ioctl.h for the NVIF requests NVK sends on a channel).  Byte offsets in the program's structures, all
 * little-endian, natural alignment. */
#ifndef NVDRM_ABI_H
#define NVDRM_ABI_H

/* request numbers (DRM_COMMAND_BASE 0x40 + nouveau's index) */
#define NV_GETPARAM        0x40
#define NV_SETPARAM        0x41
#define NV_CHANNEL_ALLOC   0x42
#define NV_CHANNEL_FREE    0x43
#define NV_NVIF            0x47
#define NV_SVM_INIT        0x48
#define NV_VM_INIT         0x50
#define NV_VM_BIND         0x51
#define NV_EXEC            0x52
#define NV_GET_ZCULL_INFO  0x53
#define NV_GEM_NEW         0x80
#define NV_GEM_PUSHBUF     0x81
#define NV_GEM_CPU_PREP    0x82
#define NV_GEM_CPU_FINI    0x83
#define NV_GEM_INFO        0x84

/* GETPARAM { u64 param, value } */
#define NVP_PCI_VENDOR       3
#define NVP_PCI_DEVICE       4
#define NVP_BUS_TYPE         5
#define NVP_FB_SIZE          8
#define NVP_AGP_SIZE         9
#define NVP_CHIPSET_ID       11
#define NVP_VM_VRAM_BASE     12
#define NVP_GRAPH_UNITS      13
#define NVP_PTIMER_TIME      14
#define NVP_HAS_BO_USAGE     15
#define NVP_HAS_PAGEFLIP     16
#define NVP_EXEC_PUSH_MAX    17
#define NVP_VRAM_BAR_SIZE    18
#define NVP_VRAM_USED        19
#define NVP_HAS_VMA_TILEMODE 20

/* CHANNEL_ALLOC: fb_ctxdma_handle 0, tt_ctxdma_handle 4, channel 8, pushbuf_domains 12, notifier_handle 16,
 * subchan[8] { handle, grclass } 20, nr_subchan 84; 88 bytes.  fb_ctxdma_handle ~0 picks the engine in tt_ctxdma_handle */
#define NVCA_SIZE          88
#define NVCA_FB            0
#define NVCA_TT            4
#define NVCA_CHANNEL       8
#define NVCA_DOMAINS       12
#define NVCA_NOTIFIER      16
#define NVCA_NR_SUBCHAN    84
#define NOUVEAU_FIFO_ENGINE_GR  0x01
#define NOUVEAU_FIFO_ENGINE_CE  0x30

/* GEM: drm_nouveau_gem_info { handle 0, domain 4, size 8, offset 16, map_handle 24, tile_mode 32, tile_flags 36 } 40 bytes;
 * gem_new = info, channel_hint 40, align 44; 48 bytes */
#define NVGI_HANDLE        0
#define NVGI_DOMAIN        4
#define NVGI_SIZE          8
#define NVGI_OFFSET        16
#define NVGI_MAP           24
#define NVGI_TILE_MODE     32
#define NVGI_TILE_FLAGS    36
#define NVGI_BYTES         40
#define NVGN_ALIGN         44
#define NOUVEAU_GEM_DOMAIN_CPU       (1u << 0)
#define NOUVEAU_GEM_DOMAIN_VRAM      (1u << 1)
#define NOUVEAU_GEM_DOMAIN_GART      (1u << 2)
#define NOUVEAU_GEM_DOMAIN_MAPPABLE  (1u << 3)
#define NOUVEAU_GEM_DOMAIN_COHERENT  (1u << 4)
#define NOUVEAU_GEM_DOMAIN_NO_SHARE  (1u << 5)
#define NOUVEAU_GEM_TILE_LAYOUT_MASK 0x0000ff00u
#define NOUVEAU_GEM_CPU_PREP_NOWAIT  0x1u

/* VM_INIT { u64 kernel_managed_addr, kernel_managed_size } */
/* VM_BIND { op_count 0, flags 4, wait_count 8, sig_count 12, wait_ptr 16, sig_ptr 24, op_ptr 32 } 40 bytes;
 * op { op 0, flags 4, handle 8, pad 12, addr 16, bo_offset 24, range 32 } 40 bytes */
#define NVVB_RUN_ASYNC     0x1u
#define NVVB_OP_MAP        0u
#define NVVB_OP_UNMAP      1u
#define NVVB_SPARSE        (1u << 8)
#define NVVB_KIND_MASK     0xffu                /* the low byte of an op's flags: the PTE kind of the mapping (NVK's images) */
#define NVVB_OP_BYTES      40
/* EXEC { channel 0, push_count 4, wait_count 8, sig_count 12, wait_ptr 16, sig_ptr 24, push_ptr 32 } 40 bytes;
 * push { u64 va, u32 va_len, u32 flags } 16 bytes; sync { flags 0, handle 4, u64 timeline_value 8 } 16 bytes */
#define NVEX_PUSH_NO_PREFETCH 0x1u
#define NVSY_TYPE_MASK     0xfu
#define NVSY_SYNCOBJ       0u
#define NVSY_TIMELINE      1u

/* NVIF: nvif_ioctl_v0 { version 0, type 1, pad 2..5, owner 6, route 7, token 8, object 16 } 24 bytes, then the request:
 * sclass_v0 { version 0, count 1, pad 2..7, oclass[] { s32 oclass, s16 minver, s16 maxver } }
 * new_v0 { version 0, pad 1..6, route 7, token 8, object 16, handle 24, oclass 28 } */
#define NVIF_HDR           24
#define NVIF_SCLASS        0x01
#define NVIF_NEW           0x02
#define NVIF_DEL           0x03
#define NVIF_MTHD          0x04
/* route 0 (nvif's own objects): NEW of NV_DEVICE (0x0080, data nv_device_v0 { version, priv, pad[6], u64 device }), then MTHD
 * { version 0, method 1, pad 2..7 } NV_DEVICE_V0_INFO (0x00) with nv_device_info_v0 { version 0, platform 1, u16 chipset 2,
 * revision 4, family 5, pad 6..7, u64 ram_size 8, u64 ram_user 16, char chip[16] 24, char name[64] 40 } 104 bytes */
#define NVIF_CLASS_DEVICE  0x0080
#define NV_DEVICE_V0_INFO  0x00
#define NVDI_BYTES         104
#define NV_DEVICE_INFO_V0_PCIE 0x03
#endif
