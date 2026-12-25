/* ath10k_hw.h -- the Qualcomm Atheros QCA9377 (PCI
 * 168c:0042) as the ath10k module drives it.  Register offsets, the copy
 * engine layout, BMI, HTC, WMI-TLV and HTT numbers.  The values are the
 * hardware's and the firmware's interface (the same ones Linux's ath10k
 * uses for the QCA6174 family, which QCA9377 belongs to); the code that
 * uses them is DeviOS's own.  Only the module includes this file. */
#ifndef ATH10K_HW_H
#define ATH10K_HW_H
#include <stdint.h>

/* ---------------------------------------------------------------- BAR0 map */
#define A_RTC_SOC_BASE          0x00000800u
#define A_SOC_CORE_BASE         0x0003a000u
#define A_CE_WRAPPER_BASE       0x00034000u
#define A_CE0_BASE              0x00034400u     /* CE n at A_CE0_BASE + 0x400 * n */
#define A_PCIE_LOCAL_BASE       0x00080000u
#define A_FW_INDICATOR          0x0003a028u

/* in the RTC SOC block */
#define A_SOC_RESET_CONTROL     0x0000u
#define A_SOC_RST_CE            0x00000001u
#define A_SOC_RST_CPU_WARM      0x00000040u
#define A_SOC_LF_TIMER_CONTROL0 0x0050u
#define A_SOC_LF_TIMER_ENABLE   0x00000004u
#define A_SOC_CHIP_ID           0x00f0u

/* in the PCIe local block */
#define A_RTC_STATE             0x0000u         /* low 3 bits: 3 = on */
#define A_PCIE_SOC_WAKE         0x0004u
#define A_SOC_GLOBAL_RESET      0x0008u

/* in the SOC core block */
#define A_CORE_CTRL             0x0000u
#define A_CORE_CTRL_CPU_INTR    0x00002000u
#define A_CORE_CTRL_PCIE_REG31  0x00000800u
#define A_PCIE_INTR_ENABLE      0x0008u
#define A_PCIE_INTR_CLR         0x0014u
#define A_PCIE_INTR_FW          0x00000400u
#define A_PCIE_INTR_CE_ALL      0x0007f800u

#define A_FW_IND_EVENT_PENDING  1u              /* the firmware crashed */
#define A_FW_IND_INITIALIZED    2u

/* ---------------------------------------------------------- copy engines */
#define CE_COUNT                8
#define CE_SR_BA                0x0000u
#define CE_SR_SIZE              0x0004u
#define CE_DR_BA                0x0008u
#define CE_DR_SIZE              0x000cu
#define CE_CTRL1                0x0010u         /* 15:0 dmax, 16 src swap, 17 dst swap */
#define CE_HOST_IE              0x002cu
#define CE_HOST_IS              0x0030u
#define CE_MISC_IE              0x0034u
#define CE_SR_WR_INDEX          0x003cu
#define CE_DST_WR_INDEX         0x0040u
#define CE_CURRENT_SRRI         0x0044u
#define CE_CURRENT_DRRI         0x0048u
#define CE_SRC_WATERMARK        0x004cu         /* 31:16 low, 15:0 high */
#define CE_DST_WATERMARK        0x0050u
#define CE_IE_COPY_COMPLETE     0x00000001u
#define CE_IE_WATERMARKS        0x0000001eu
#define CE_MISC_ERRORS          0x000007e0u

struct ce_desc {                                /* the ring entry the engine reads and writes */
    uint32_t addr;
    uint16_t nbytes;
    uint16_t flags;                             /* 15:2 transfer id ("meta data"), 0 gather */
};
#define CE_DESC_META_SHIFT      2
#define CE_DESC_META_MASK       0xfffcu

/* the target's side of each pipe (written into its memory through the diag window) */
#define PIPEDIR_NONE            0
#define PIPEDIR_IN              1               /* target -> host */
#define PIPEDIR_OUT             2               /* host -> target */
#define PIPEDIR_INOUT           3
#define PIPEDIR_INOUT_H2H       4
struct ce_pipe_config { uint32_t pipenum, pipedir, nentries, nbytes_max, flags, reserved; };
struct ce_svc_pipe { uint32_t service_id, pipedir, pipenum; };

#define DIAG_TRANSFER_LIMIT     2048

/* ---------------------------------------------------------- host interest */
#define HI_BASE                 0x00400800u
#define HI_APP_HOST_INTEREST    0x00u
#define HI_OPTION_FLAG          0x10u
#define HI_SERIAL_ENABLE        0x14u
#define HI_BE                   0x44u
#define HI_BOARD_DATA           0x54u
#define HI_BOARD_DATA_INIT      0x58u
#define HI_DBG_UART_TXPIN       0x80u
/* these five were wrong (0xac, 0xb0, 0xd8, 0xe0, 0xe4); the right ones are the constants
 * in the host Linux ath10k_core.ko (ath10k_core_start: hi_be 0x844, hi_fw_swap 0x904, the device id at
 * 0x8bc) and ath10k_pci.ko (ath10k_pci_init_config: 0x8f8, 0x900, 0x8cc) */
#define HI_PWR_MGMT_PARAMS_EXT  0xbcu           /* hi_hci_uart_pwr_mgmt_params_ext: the PCI device id */
#define HI_OPTION_FLAG2         0xccu
#define HI_INTERCONNECT_STATE   0xf8u
#define HI_EARLY_ALLOC          0x100u
#define HI_FW_SWAP              0x104u
#define HI_FAILURE_STATE        0x04u

#define HI_OPTION_NUM_DEV_SHIFT          9
#define HI_OPTION_FW_MODE_SHIFT          12
#define HI_OPTION_FW_MODE_AP             2
#define HI_OPTION_MAC_ADDR_METHOD_SHIFT  3
#define HI_OPTION_EARLY_CFG_DONE         0x10u
#define HI_EARLY_ALLOC_MAGIC             0x6d8au
#define PCIE_CONFIG_FLAG_ENABLE_L1       0x1u
/* pcie_state (at *hi_interconnect_state): pipe_cfg_addr, svc_to_pipe_map, ..., config_flags at +32 */
#define PCIE_STATE_PIPE_CFG     0
#define PCIE_STATE_SVC_MAP      4
#define PCIE_STATE_CONFIG_FLAGS 32

/* -------------------------------------------------------------------- BMI */
#define BMI_DONE                1
#define BMI_READ_MEMORY         2
#define BMI_WRITE_MEMORY        3
#define BMI_EXECUTE             4
#define BMI_GET_TARGET_INFO     8
#define BMI_LZ_STREAM_START     13
#define BMI_LZ_DATA             14
#define BMI_MAX_DATA            256
#define BMI_CE_TO_TARGET        0
#define BMI_CE_TO_HOST          1

/* QCA9377 hw1.x */
#define QCA9377_PATCH_LOAD_ADDR 0x1234u
#define QCA9377_BOARD_SIZE      8124
#define QCA9377_UART_PIN        6
#define QCA9377_IRAM_BANKS      9

/* firmware-N.bin and board-2.bin containers */
#define FW_MAGIC                "QCA-ATH10K"
#define BD_MAGIC                "QCA-ATH10K-BOARD"
#define FW_IE_FW_VERSION        0
#define FW_IE_TIMESTAMP         1
#define FW_IE_FEATURES          2
#define FW_IE_FW_IMAGE          3
#define FW_IE_OTP_IMAGE         4
#define FW_IE_WMI_OP_VERSION    5
#define FW_IE_HTT_OP_VERSION    6
#define FW_IE_CODE_SWAP         7
#define BD_IE_BOARD             0
#define BD_IE_BOARD_NAME        0
#define BD_IE_BOARD_DATA        1

/* -------------------------------------------------------------------- HTC */
struct htc_hdr {
    uint8_t  eid;
    uint8_t  flags;
    uint16_t len;                               /* payload bytes after this header */
    uint8_t  ctl0;                              /* rx: trailer length */
    uint8_t  ctl1;                              /* tx: sequence number */
    uint16_t pad;
};
#define HTC_FLAG_NEED_CREDIT_UPDATE 0x01
#define HTC_FLAG_TRAILER_PRESENT    0x02
#define HTC_MSG_READY               1
#define HTC_MSG_CONNECT_SERVICE     2
#define HTC_MSG_CONNECT_SERVICE_RESP 3
#define HTC_MSG_SETUP_COMPLETE_EX   5
#define HTC_CONN_FLAGS_DISABLE_CREDIT_FLOW 0x0008
#define HTC_CONN_RECV_ALLOC_SHIFT   8
#define HTC_RECORD_CREDITS          1
#define HTC_EP_COUNT                8
#define HTC_PROTOCOL_VERSION        2

#define SVC_RSVD_CTRL           0x0001
#define SVC_WMI_CONTROL         0x0100
#define SVC_WMI_DATA_BE         0x0101
#define SVC_WMI_DATA_BK         0x0102
#define SVC_WMI_DATA_VI         0x0103
#define SVC_WMI_DATA_VO         0x0104
#define SVC_HTT_DATA            0x0300
#define SVC_TEST_RAW            0xfe00

/* --------------------------------------------------------------- WMI-TLV */
#define WMI_CMD_INIT                0x0001
#define WMI_CMD_START_SCAN          0x3001
#define WMI_CMD_STOP_SCAN           0x3002
#define WMI_CMD_SCAN_CHAN_LIST      0x3003
#define WMI_CMD_PDEV_SET_REGDOMAIN  0x4001
#define WMI_CMD_PDEV_SET_PARAM      0x4003
#define WMI_CMD_VDEV_CREATE         0x5001
#define WMI_CMD_VDEV_DELETE         0x5002
#define WMI_CMD_VDEV_START          0x5003
#define WMI_CMD_VDEV_UP             0x5005
#define WMI_CMD_VDEV_STOP           0x5006
#define WMI_CMD_VDEV_DOWN           0x5007
#define WMI_CMD_VDEV_SET_PARAM      0x5008
#define WMI_CMD_VDEV_INSTALL_KEY    0x5009
#define WMI_CMD_PEER_CREATE         0x6001
#define WMI_CMD_PEER_DELETE         0x6002
#define WMI_CMD_PEER_FLUSH_TIDS     0x6003
#define WMI_CMD_PEER_SET_PARAM      0x6004
#define WMI_CMD_PEER_ASSOC          0x6005
#define WMI_CMD_STA_PS_MODE         0x9001
#define WMI_CMD_STA_PS_PARAM        0x9002
#define WMI_CMD_MGMT_TX             0x7006

#define WMI_EV_SERVICE_READY        0x0001
#define WMI_EV_READY                0x0002
#define WMI_EV_SCAN                 0x3001
#define WMI_EV_CHAN_INFO            0x4002
#define WMI_EV_VDEV_START_RESP      0x5001
#define WMI_EV_VDEV_STOPPED         0x5002
#define WMI_EV_INSTALL_KEY_DONE     0x5003
#define WMI_EV_PEER_STA_KICKOUT     0x6001
#define WMI_EV_MGMT_RX              0x7001
#define WMI_EV_ROAM                 0xb001

#define TAG_ARRAY_UINT32            16
#define TAG_ARRAY_BYTE              17
#define TAG_ARRAY_STRUCT            18
#define TAG_ARRAY_FIXED_STRUCT      19
#define TAG_SERVICE_READY_EVENT     32
#define TAG_HAL_REG_CAPABILITIES    33
#define TAG_WLAN_HOST_MEM_REQ       34
#define TAG_READY_EVENT             35
#define TAG_SCAN_EVENT              36
#define TAG_VDEV_START_RESP_EVENT   40
#define TAG_VDEV_STOPPED_EVENT      41
#define TAG_INSTALL_KEY_DONE_EVENT  42
#define TAG_PEER_STA_KICKOUT_EVENT  43
#define TAG_MGMT_RX_HDR             44
#define TAG_ROAM_EVENT              48
#define TAG_INIT_CMD                74
#define TAG_RESOURCE_CONFIG         75
#define TAG_WLAN_HOST_MEMORY_CHUNK  76
#define TAG_START_SCAN_CMD          77
#define TAG_STOP_SCAN_CMD           78
#define TAG_SCAN_CHAN_LIST_CMD      79
#define TAG_CHANNEL                 80
#define TAG_PDEV_SET_REGDOMAIN_CMD  81
#define TAG_PDEV_SET_PARAM_CMD      82
#define TAG_VDEV_CREATE_CMD         86
#define TAG_VDEV_DELETE_CMD         87
#define TAG_VDEV_START_REQUEST_CMD  88
#define TAG_VDEV_UP_CMD             92
#define TAG_VDEV_STOP_CMD           93
#define TAG_VDEV_DOWN_CMD           94
#define TAG_VDEV_SET_PARAM_CMD      95
#define TAG_VDEV_INSTALL_KEY_CMD    96
#define TAG_PEER_CREATE_CMD         97
#define TAG_PEER_DELETE_CMD         98
#define TAG_PEER_FLUSH_TIDS_CMD     99
#define TAG_PEER_SET_PARAM_CMD      100
#define TAG_PEER_ASSOC_COMPLETE_CMD 101
#define TAG_VHT_RATE_SET            102
#define TAG_STA_PS_MODE_CMD         108
#define TAG_STA_PS_PARAM_CMD        109

#define WMI_ABI_VER0                0x01000000u
#define WMI_ABI_VER1                53
#define WMI_ABI_NS0                 0x5f414351u
#define WMI_ABI_NS1                 0x00004c4du

#define WMI_VDEV_TYPE_STA           2

#define WMI_CHAN_FLAG_HT40_PLUS     (1u << 6)
#define WMI_CHAN_FLAG_PASSIVE       (1u << 7)
#define WMI_CHAN_FLAG_ADHOC_ALLOWED (1u << 8)
#define WMI_CHAN_FLAG_DFS           (1u << 10)
#define WMI_CHAN_FLAG_ALLOW_HT      (1u << 11)
#define WMI_CHAN_FLAG_ALLOW_VHT     (1u << 12)
#define WMI_MODE_11A                0
#define WMI_MODE_11G                1

#define WMI_SCAN_FILTER_PROBE_REQ   0x20u
#define WMI_SCAN_CHAN_STAT_EVENT    0x10u
#define WMI_SCAN_EV_STARTED         0x001u
#define WMI_SCAN_EV_COMPLETED       0x002u
#define WMI_SCAN_EV_BSS_CHANNEL     0x004u
#define WMI_SCAN_EV_FOREIGN_CHANNEL 0x008u
#define WMI_SCAN_EV_DEQUEUED        0x010u
#define WMI_SCAN_EV_PREEMPTED       0x020u
#define WMI_SCAN_EV_START_FAILED    0x040u
#define WMI_SCAN_EV_RESTARTED       0x080u
#define WMI_SCAN_EV_FOREIGN_EXIT    0x100u
#define WMI_SCAN_ID_PREFIX          0xa000u

/* the service bitmap (WMI-TLV numbering) */
#define WMI_SVC_RX_FULL_REORDER     65
#define WMI_SVC_MGMT_TX_WMI         76          /* management frames through WMI */

/* -------------------------------------------------------------------- HTT */
#define HTT_H2T_VERSION_REQ         0
#define HTT_H2T_TX_FRM              1
#define HTT_H2T_RX_RING_CFG         2
#define HTT_T2H_VERSION_CONF        0x0
#define HTT_T2H_RX_IND              0x1
#define HTT_T2H_PEER_MAP            0x3
#define HTT_T2H_PEER_UNMAP          0x4
#define HTT_T2H_TX_COMPL_IND        0x7
#define HTT_T2H_SEC_IND             0xb
#define HTT_T2H_MGMT_TX_COMPL_IND   0xe
#define HTT_T2H_TX_CREDIT_UPDATE    0xf
#define HTT_T2H_RX_IN_ORD_PADDR_IND 0x12

#endif /* ATH10K_HW_H */
