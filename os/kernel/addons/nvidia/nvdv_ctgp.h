// SPDX-License-Identifier: MIT
/* nvdv_ctgp.h -- a notebook's configurable TGP (cTGP): from the firmware's NVPCF numbers into the GPS answers that NVIDIA's core
 * takes it from.  nvdv_acpi.c ("the configurable TGP") uses it;  No
 * state and no kernel: the includer gives memcpy, memset and the fixed-size integer types.
 *
 * NVPCF function 2 (GET_DYNAMIC_PARAMS, revision 0x200), as client_resource.c reads it for nvidia-powerd: a header of 5 bytes
 * (version, header size 5, common size 0x10, entry size 0x1C, entries), the common part, then the entries.  The common part's
 * first word, bits 15:0, is the cTGP's offset on mains, signed, in 1/8 W (NVPCF_DYNAMIC_PARAMS_COMMON_2X_OUTPUT_PARAM0_CMD0_
 * CTGP_AC_OFFSET, NVPCF_DYNAMIC_PARAMS_2X_POWER_UNIT_MW 125).
 *
 * GPS, NVIDIA's "platform request handler" (platform_request_handler_ctrl.c, platform_request_handler_utils.h):
 *   0x20 PSHARESTATUS  bit 20: the platform offers a user-configurable TGP (_PSHARESTATUS_PLAT_USER_CONFIG_TGP_MODE_SUPPORT);
 *                      bit 22: the platform asks for that mode to be on (_PSHARESTATUS_USER_CONFIG_TGP_MODE, _ENABLE)
 *   0x2A PSHAREPARAMS  asked with bit 15 (_STATUS_CTGP) and query type 2 (_CURRENT_LIMITS): the answer's bit 15 says the offset
 *                      is there, and the offset in milliwatts is the word at byte 36 (PFM_REQ_HNDLR_PSHAREDATA.ctgp)
 * When the start's PSHARESTATUS has bit 20, the core asks PSHAREPARAMS so, and with bit 15 in the answer it sends
 * NV2080_CTRL_CMD_INTERNAL_PMGR_PFM_REQ_HNDLR_CONFIGURE_TURBO_V2 { ctgpOffsetmW } to the card's firmware: once, at its start
 * (_pfmreqhndlrHandleUserConfigurableTgpModePlatformCustomization).  That only stores the offset.  The mode itself goes on with
 * NV2080_CTRL_CMD_INTERNAL_PMGR_PFM_REQ_HNDLR_CONFIGURE_TGP_MODE { bEnable }, which the core sends after the card's power unit
 * has loaded (platform_request_handler.c, _pfmreqhndlrPmgrPmuPostLoadWorkItem) when the start's PSHARESTATUS had bit 22, and
 * later whenever that bit changes.  305.70 offered bit 20 alone: the core sent the offset, never the mode, and nvidia-smi kept
 * its 50 W limit (laptop-cap).  So the offer is bits 20 and 22 together. */
#define CTGP_UNIT_MW        125u
#define CTGP_MAX_MW         100000u     /* an offset above 100 W is not believed */
#define CTGP_PSHARESTATUS   0x20u
#define CTGP_PSHAREPARAMS   0x2Au
#define CTGP_STATUS_OFFERED (1u << 20)
#define CTGP_STATUS_MODE    (1u << 22)
#define CTGP_PARAMS_CTGP    (1u << 15)
#define CTGP_PARAMS_LIMITS  2u          /* query type, bits 3:0 */
#define CTGP_PARAMS_AT      36          /* PFM_REQ_HNDLR_PSHAREDATA.ctgp */
#define CTGP_NPCF_ASK       0x31        /* the question's size: header, common part and one entry, as nvidia-powerd sends it */

/* the question for NVPCF function 2: "get" (the common part's command 0), the header nvidia-powerd sends */
static inline void ctgp_npcf_ask(uint8_t *q, uint8_t version)
{
    memset(q, 0, CTGP_NPCF_ASK);
    q[0] = version;
    q[1] = 5;
    q[2] = 0x10;
    q[3] = 0x1C;
}

/* the cTGP's offset on mains in milliwatts, from NVPCF function 2's answer of n bytes; 0: none, or not believed */
static inline uint32_t ctgp_npcf_mw(const uint8_t *b, uint32_t n)
{
    if (n < 5 + 0x10 || b[1] != 5 || b[2] != 0x10) return 0;
    int16_t v = (int16_t)(uint16_t)(b[5] | b[6] << 8);
    if (v <= 0) return 0;
    uint32_t mw = (uint32_t)v * CTGP_UNIT_MW;
    return mw <= CTGP_MAX_MW ? mw : 0;
}

/* the firmware's answer *out (*size bytes, room for cap) to GPS function sub, asked with in0 (the question's first word):
 * the offer of mw milliwatts added.  1 when it was changed */
static inline int ctgp_offer(uint32_t sub, uint32_t in0, uint8_t *out, uint16_t *size, uint16_t cap, uint32_t mw)
{
    uint32_t v;
    if (!mw || mw > CTGP_MAX_MW || *size < 4) return 0;
    memcpy(&v, out, 4);
    if (sub == CTGP_PSHARESTATUS) {
        if (*size != 4 || (v & 0x80000000u)) return 0;      /* an integer, not one of the error codes 0x8000000x */
        v |= CTGP_STATUS_OFFERED | CTGP_STATUS_MODE;
        memcpy(out, &v, 4);
        return 1;
    }
    if (sub != CTGP_PSHAREPARAMS || !(in0 & CTGP_PARAMS_CTGP) || (in0 & 0xF) != CTGP_PARAMS_LIMITS) return 0;
    if (*size < 8 || cap < CTGP_PARAMS_AT + 4 || (v & 0xF) != CTGP_PARAMS_LIMITS) return 0;    /* a PSHAREDATA with the limits */
    if (*size < CTGP_PARAMS_AT + 4) {
        memset(out + *size, 0, (size_t)(CTGP_PARAMS_AT + 4 - *size));
        *size = CTGP_PARAMS_AT + 4;
    }
    v |= CTGP_PARAMS_CTGP;
    memcpy(out, &v, 4);
    memcpy(out + CTGP_PARAMS_AT, &mw, 4);
    return 1;
}
