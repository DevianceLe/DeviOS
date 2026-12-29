/* ath10k.c -- THE MODULE ath10k, Wi-Fi for the
 * test laptop's Qualcomm Atheros QCA9377 (PCI 168c:0042).
 *
 * One reloadable module (one .ko) built from these files, which it includes:
 *   ath10k_hw.h      the chip's and the firmware's numbers
 *   ath10k_fwfile.c  firmware-6.bin and board-2.bin (pure, tested on the PC)
 *   wlan_scan.c      generic 802.11: beacons in, the network list out
 *   ath10k_pci.c     registers, resets, copy engines, the diag window, BMI
 *   ath10k_wmi.c     HTC, WMI-TLV, HTT, scanning
 * and this file: the firmware boot, the poller, the `wifi` command, the
 * module's entry points.
 *
 * BOOT (a task, so the desktop keeps running): wake the SoC, cold + warm
 * reset, program the copy engines, tell the target our pipe map, BMI: board
 * data, OTP, firmware; BMI_DONE; HTC ready; connect HTT and WMI; service
 * ready -> WMI_INIT -> ready (the MAC address); a station vdev; the channel
 * list; then one scan, whose list goes to the log.
 *
 * SAFETY.  Every wait is bounded; a failure resets the chip and leaves it
 * off ("ath10k: FAILED at <step>").  Unload resets the chip (its DMA stops)
 * and takes bus mastering away.  `ath10k=0` on the command line keeps the
 * driver off the card.  A firmware crash (FW_INDICATOR) is logged with the
 * target's register dump and the firmware is started again, at most 3 times
 * in 10 minutes.
 *
 * LOG MARKERS
 *   ath10k: QCA9377 at <bdf> chip <id>
 *   ath10k: firmware <version> booted in <ms> ms, MAC <mac>
 *   ath10k: scan done in <ms> ms: <n> networks (<b> beacons)
 *   wifi: <ssid> ch <n> <band> <rssi> dBm <security> <bssid>
 *   ath10k: FAILED at <step>: <errno>
 *   ath10k: firmware crashed
 *
 * joining networks.  ath10k_data.c (the HTT data
 * path, the station's WMI commands) and wlan_sta.c (joining, keys into the
 * card, wlan0, /proc/wifi, /dev/wifi) are included too.  the
 * sign-in (saved networks, the 4-way handshake, wlan_sec.c's cryptography,
 * staying on) is the ring-3 program dv-wifi (user/wifi), over /dev/wifi
 * (wifictl.h).  The module's task boots the firmware, then
 * stays to run the station (ws_main) until `wifi stop`; Settings > Network
 * drives it through /proc/wifi.  Still never started at boot by itself.
 *
 * Firmware: /firmware/ath10k/QCA9377/hw1.0/ (package firmware-ath10k), from
 * linux-firmware, redistributable under LICENSE.QualcommAtheros-ath10k. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "pci.h"
#include "vfs.h"
#include "proc.h"
#include "modcmd.h"
#include "module.h"
#include "ath10k_hw.h"
#include "crypto.h"           /* SHA-1, HMAC */
#include "net_priv.h"         /* wlan0 */
#include "net.h"              /* net_if_info, power_request (staying on) */
#include "ui.h"               /* ui_notify */
#include "input.h"            /* idle time for the rescue restart */

#define FW_DIR "/firmware/ath10k/QCA9377/hw1.0/"

static struct module *a_self;
static const struct pci_dev *a_pdev;
/* the bring-up watchdog.  a_step() names each step and logs it; a_poll gives up on a
 * step that runs past its limit (a_give_up), and every wait loop then returns -ETIMEDOUT. */
static volatile int a_give_up;
static const char *volatile a_step_name = "";
static volatile uint64_t a_step_t0;
static volatile uint32_t a_step_lim;
static void ws_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* wlan_sta.c */
static void a_step(const char *name, uint32_t lim_ms)
{
    a_step_name = name;
    a_step_lim = lim_ms;
    a_step_t0 = clock_ms();
    klog(KLOG_INFO, "ath10k: step %s", name);
    ws_say("Starting the Wi-Fi card (%s)...", name);
}

#include "ath10k_fwfile.c"
#include "wlan_scan.c"
#include "ath10k_pci.c"
#include "ath10k_wmi.c"

/* ------------------------------------------------------------------ state */
enum { A_OFF, A_BOOTING, A_UP, A_FAILED, A_CRASHED };
static const char *const a_state_name[] = { "off", "starting", "up", "failed", "firmware crashed" };
static int a_state;
static int a_task_running;
static uint32_t a_chip_id, a_target_ver, a_target_type, a_boot_ms;
static char a_fw_version[48], a_fail_step[32];
static int a_fail_rc;
static uint64_t a_crash_ms[3];
static int a_restarts;
static uint64_t a_next_check_ms, a_restart_at_ms;

static void a_mark_user_off(void);             /* staying on (below) */
static void a_rescue_done(void);

#include "ath10k_data.c"
#include "wlan_sta.c"

/* the target's own register dump, after a firmware crash */
static void a_crash_dump(void)
{
    uint32_t fs = 0, regs[60];
    if (!a_diag_rd32(HI_BASE + HI_FAILURE_STATE, &fs) && fs && !a_diag_read(fs, regs, sizeof regs)) {
        for (int i = 0; i < 60; i += 6)
            klog(KLOG_ERR, "ath10k: crash regs %2d: %08x %08x %08x %08x %08x %08x", i, regs[i], regs[i + 1],
                 regs[i + 2], regs[i + 3], regs[i + 4], regs[i + 5]);
    }
}

static void a_fail(const char *step, int rc)
{
    strlcpy(a_fail_step, step, sizeof a_fail_step);
    a_fail_rc = rc;
    klog(KLOG_ERR, "ath10k: FAILED at %s: %s (%d)", step, kstrerror(rc), rc);
    if (a_bar && !a_dead && !a_stopped_hard) {  /* what the chip looked like: for the next version */
        uint32_t ind = a_rd(A_FW_INDICATOR);
        klog(KLOG_ERR, "ath10k: fw indicator %08x rtc %08x, ce0 %u/%u/%u ce1 %u/%u/%u ce2 %u/%u/%u ce3 %u/%u/%u "
             "(sw/wr/hw), credits %d", ind, a_pcie_rd(A_RTC_STATE),
             a_ces[0].src.sw, a_ces[0].src.wr, a_rd(a_ces[0].base + CE_CURRENT_SRRI),
             a_ces[1].dst.sw, a_ces[1].dst.wr, a_rd(a_ces[1].base + CE_CURRENT_DRRI),
             a_ces[2].dst.sw, a_ces[2].dst.wr, a_rd(a_ces[2].base + CE_CURRENT_DRRI),
             a_ces[3].src.sw, a_ces[3].src.wr, a_rd(a_ces[3].base + CE_CURRENT_SRRI),
             a_wmi_ep >= 0 ? a_eps[a_wmi_ep].credits : -1);
        if (ind != 0xffffffffu && (ind & A_FW_IND_EVENT_PENDING)) a_crash_dump();
    }
    a_chip_stop();
    a_state = A_FAILED;
}

/* --------------------------------------------------------------- PCI side */
static int a_pci_up(const struct pci_dev *d)
{
    int pm = pci_find_cap(d, PCI_CAP_PM);
    if (pm) {
        uint16_t pmcsr = pci_read16(d, (uint8_t)(pm + 4));
        if (pmcsr & 3) {                        /* D3 -> D0 */
            pci_write16(d, (uint8_t)(pm + 4), (uint16_t)(pmcsr & ~3u));
            task_sleep_ms(10);
        }
        klog(KLOG_INFO, "ath10k: power state D%u -> D%u", pmcsr & 3u, pci_read16(d, (uint8_t)(pm + 4)) & 3u);
    }
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
    pci_write16(d, 4, (uint16_t)(pci_read16(d, 4) | 0x400));     /* no INTx: we poll */
    int pe = pci_find_cap(d, PCI_CAP_PCIE);
    if (pe) {                                   /* ASPM off (the QCA6174 family is unreliable with it) */
        uint16_t lc = pci_read16(d, (uint8_t)(pe + 0x10));
        pci_write16(d, (uint8_t)(pe + 0x10), (uint16_t)(lc & ~3u));
    }
    a_bar = pci_map_bar(d, 0);
    klog(KLOG_INFO, "ath10k: register window %s at %p, command %04x", a_bar ? "mapped" : "NOT mapped", a_bar,
         pci_read16(d, 4));
    return a_bar ? 0 : -ENXIO;
}

static void a_pci_down(const struct pci_dev *d)
{
    pci_write16(d, 4, (uint16_t)(pci_read16(d, 4) & ~4u));       /* bus mastering off */
}

/* ------------------------------------------------------------- the files */
static int a_load_files(void **fwfile, size_t *fwlen, void **bdfile, size_t *bdlen,
                        struct fw_parts *fw, const uint8_t **bd, uint32_t *bdl)
{
    const char *why = 0;
    int rc = vfs_read_all(FW_DIR "firmware-6.bin", fwfile, fwlen, 4u << 20);
    if (rc) { klog(KLOG_ERR, "ath10k: %sfirmware-6.bin: %s", FW_DIR, kstrerror(rc)); return rc; }
    if (fw_parse(*fwfile, *fwlen, fw, &why)) { klog(KLOG_ERR, "ath10k: firmware-6.bin: %s", why); return -EINVAL; }
    if (fw->wmi_op != 4 || fw->htt_op != 3)
        klog(KLOG_WARN, "ath10k: firmware speaks WMI op %d, HTT op %d (this driver: 4 and 3)", fw->wmi_op, fw->htt_op);
    char name[96];
    ksnprintf(name, sizeof name, "bus=pci,vendor=%04x,device=%04x,subsystem-vendor=%04x,subsystem-device=%04x",
              a_pdev->vendor, a_pdev->device, pci_read16(a_pdev, 0x2c), pci_read16(a_pdev, 0x2e));
    rc = vfs_read_all(FW_DIR "board-2.bin", bdfile, bdlen, 4u << 20);
    if (!rc && bd_find(*bdfile, *bdlen, name, bd, bdl) == 0) {
        klog(KLOG_INFO, "ath10k: board data for %s (%u bytes)", name, *bdl);
        return 0;
    }
    if (!rc) kmfree(*bdfile);
    *bdfile = 0;
    klog(KLOG_WARN, "ath10k: no board data for %s in board-2.bin: using board.bin", name);
    rc = vfs_read_all(FW_DIR "board.bin", bdfile, bdlen, 1u << 20);
    if (rc) { klog(KLOG_ERR, "ath10k: %sboard.bin: %s", FW_DIR, kstrerror(rc)); return rc; }
    *bd = *bdfile;
    *bdl = (uint32_t)*bdlen;
    return 0;
}

/* ------------------------------------------------------------------- boot */
static int a_boot(void)
{
    uint64_t t0 = clock_ms(), t1;
    int rc;
    void *fwfile = 0, *bdfile = 0;
    size_t fwlen = 0, bdlen = 0;
    struct fw_parts fw;
    const uint8_t *bd = 0;
    uint32_t bdl = 0, opt = 0, addr = 0, result = 0, done = BMI_DONE;
    const char *step;
    a_dead = 0;
    a_state = A_BOOTING;
    memset(&a_fw, 0, sizeof a_fw);
    memset(&a_scan, 0, sizeof a_scan);
    a_step("pci", 5000);
    if ((rc = a_pci_up(a_pdev))) { a_fail("pci", rc); return rc; }
    a_step("ring memory", 5000);
    if ((rc = a_ce_alloc())) { a_fail("dma", rc); return rc; }
    klog(KLOG_INFO, "ath10k: copy engine rings allocated");
    if (!a_diag_buf && !(a_diag_buf = mod_dma_alloc(a_self, DIAG_TRANSFER_LIMIT, 4096))) { a_fail("dma", -ENOMEM); return -ENOMEM; }
    klog(KLOG_INFO, "ath10k: diag buffer at %p", a_diag_buf);
    a_step("reset", 9000);                      /* the warm reset waits twice for up to 3 s */
    klog(KLOG_INFO, "ath10k: QCA9377 at %02x:%02x.%x (subsystem %04x:%04x): resetting it", a_pdev->bus, a_pdev->dev,
         a_pdev->fn, pci_read16(a_pdev, 0x2c), pci_read16(a_pdev, 0x2e));
    if ((rc = a_chip_reset())) { a_fail("reset", rc); return rc; }
    a_step("wake", 5000);
    if ((rc = a_wake())) { a_fail("wake", rc); return rc; }
    a_chip_id = a_soc_rd(A_SOC_CHIP_ID);
    klog(KLOG_INFO, "ath10k: chip %08x awake, rtc %08x", a_chip_id, a_pcie_rd(A_RTC_STATE));
    if (a_chip_id == 0xffffffffu) { a_fail("chip id", -ENODEV); return -ENODEV; }
    a_step("pipe config", 5000);
    a_ce_init();
    if ((rc = a_init_config())) { a_fail("pipe config", rc); return rc; }
    a_core_wr(A_CORE_CTRL, a_core_rd(A_CORE_CTRL) | A_CORE_CTRL_CPU_INTR);   /* wake the target CPU */

    a_step("bmi target info", 5000);
    uint32_t ti[3] = { 0, 0, 0 }, tn = sizeof ti, cmd = BMI_GET_TARGET_INFO;
    rc = a_bmi_xchg(&cmd, 4, ti, &tn, 3000);
    if (rc && a_reset_skipped && !a_give_up) { /* the ROM did not answer after all: reset it warm and ask again */
        klog(KLOG_WARN, "ath10k: no BMI answer without a reset (%d): warm reset", rc);
        a_step("reset", 9000);
        if ((rc = a_warm_reset())) { a_fail("reset", rc); return rc; }
        a_step("pipe config", 5000);
        a_ce_init();
        if ((rc = a_init_config())) { a_fail("pipe config", rc); return rc; }
        a_core_wr(A_CORE_CTRL, a_core_rd(A_CORE_CTRL) | A_CORE_CTRL_CPU_INTR);
        a_step("bmi target info", 5000);
        tn = sizeof ti;
        rc = a_bmi_xchg(&cmd, 4, ti, &tn, 3000);
    }
    if (rc) { a_fail("bmi target info", rc); return rc; }
    a_target_ver = ti[1];
    a_target_type = ti[2];
    klog(KLOG_INFO, "ath10k: bmi: target version %08x type %u", a_target_ver, a_target_type);
    if (task_stop_requested()) { a_fail("stopped", -EINTR); return -EINTR; }

    step = "firmware files";
    a_step(step, 20000);
    rc = a_load_files(&fwfile, &fwlen, &bdfile, &bdlen, &fw, &bd, &bdl);
    if (rc) goto out;
    strlcpy(a_fw_version, fw.version, sizeof a_fw_version);

    step = "bmi configure";
    a_step(step, 5000);
    if ((rc = a_bmi_wr32(HI_APP_HOST_INTEREST, HTC_PROTOCOL_VERSION))) goto out;
    if ((rc = a_bmi_rd32(HI_OPTION_FLAG, &opt))) goto out;
    opt |= 1u << HI_OPTION_NUM_DEV_SHIFT;
    opt |= (uint32_t)HI_OPTION_FW_MODE_AP << HI_OPTION_FW_MODE_SHIFT;
    opt |= 1u << HI_OPTION_MAC_ADDR_METHOD_SHIFT;
    if ((rc = a_bmi_wr32(HI_OPTION_FLAG, opt))) goto out;
    if ((rc = a_bmi_wr32(HI_BE, 0))) goto out;
    if ((rc = a_bmi_wr32(HI_FW_SWAP, 0))) goto out;
    if ((rc = a_bmi_wr32(HI_PWR_MGMT_PARAMS_EXT, a_pdev->device))) goto out;

    step = "board data";
    a_step(step, 5000);
    if ((rc = a_bmi_rd32(HI_BOARD_DATA, &addr))) goto out;
    if (!addr) { rc = -EIO; goto out; }
    if ((rc = a_bmi_write(addr, bd, bdl < QCA9377_BOARD_SIZE ? bdl : QCA9377_BOARD_SIZE))) goto out;
    if ((rc = a_bmi_wr32(HI_BOARD_DATA_INIT, 1))) goto out;

    step = "otp";
    a_step(step, 10000);
    /* Linux's ath10k_download_and_run_otp: board data first (above), then the OTP image from
     * firmware-6.bin at the hw's patch_load_addr (0x1234) run with its otp_exe_param (0 for QCA9377
     * 0x05020001, both read from the host's ath10k_core.ko), and a non-zero result is an error only
     * without the firmware's IGNORE_OTP_RESULT feature (bit 7; this firmware has it: QCA9377's OTP
     * answers 3).  Linux's earlier board-id OTP run (param 0x10) only picks a "bmi-board-id" entry
     * in board-2.bin, and QCA9377's board-2.bin has none, so it is left out. */
    if (fw.otp && fw.otp_len) {
        klog(KLOG_INFO, "ath10k: otp: %u bytes to %08x, param %u, firmware features %08x", fw.otp_len,
             QCA9377_PATCH_LOAD_ADDR, 0u, fw.features);
        if ((rc = a_bmi_download(QCA9377_PATCH_LOAD_ADDR, fw.otp, fw.otp_len))) goto out;
        if ((rc = a_bmi_execute(QCA9377_PATCH_LOAD_ADDR, 0, &result))) goto out;
        int ignore = (fw.features >> 7) & 1;    /* ATH10K_FW_FEATURE_IGNORE_OTP_RESULT */
        klog(KLOG_INFO, "ath10k: otp ran: result %u%s", result, result && ignore ? " (ignored: the firmware says so)" : "");
        if (result && !ignore) { rc = -EINVAL; goto out; }
    } else {
        klog(KLOG_WARN, "ath10k: no OTP image in firmware-6.bin: calibration may be off");
    }
    if (task_stop_requested()) { rc = -EINTR; goto out; }

    step = "firmware download";
    a_step(step, 30000);
    t1 = clock_ms();
    if ((rc = a_bmi_download(QCA9377_PATCH_LOAD_ADDR, fw.fw, fw.fw_len))) goto out;
    klog(KLOG_INFO, "ath10k: firmware %s: %u bytes in %u ms", fw.version, fw.fw_len, (unsigned)(clock_ms() - t1));
    step = "uart";
    a_step(step, 5000);
    if ((rc = a_bmi_wr32(HI_SERIAL_ENABLE, 0))) goto out;
    if ((rc = a_bmi_wr32(HI_DBG_UART_TXPIN, QCA9377_UART_PIN))) goto out;

    step = "bmi done";
    a_step(step, 5000);
    a_htc_reset();
    if ((rc = a_bmi_xchg(&done, 4, 0, 0, 3000))) goto out;
    a_ce_post_all(1);
    a_ce_post_all(2);

    step = "htc ready";
    a_step(step, 5000);
    if ((rc = a_htc_wait_ready())) goto out;
    step = "htc connect htt";
    a_step(step, 5000);
    if ((rc = a_htc_connect(SVC_HTT_DATA, 4, 1))) goto out;
    step = "htc connect wmi";
    a_step(step, 5000);
    if ((rc = a_htc_connect(SVC_WMI_CONTROL, 3, 2))) goto out;
    step = "htc setup";
    a_step(step, 5000);
    if ((rc = a_htc_setup_complete())) goto out;
    step = "wmi service ready";
    a_step(step, 8000);
    if ((rc = a_wait(a_svc_ready_cond, 5000))) goto out;
    klog(KLOG_INFO, "ath10k: wmi service ready: build %08x phy %x chains %u ht %08x vht %08x rd %04x "
         "2g %u-%u 5g %u-%u, %d memory requests", a_fw.fw_build, a_fw.phy_cap, a_fw.rf_chains, a_fw.ht_cap,
         a_fw.vht_cap, a_fw.eeprom_rd, a_fw.low2, a_fw.high2, a_fw.low5, a_fw.high5, a_fw.nmem);
    klog(KLOG_INFO, "ath10k: services %08x %08x %08x %08x", a_fw.svc_map[0], a_fw.svc_map[1], a_fw.svc_map[2],
         a_fw.svc_map[3]);
    step = "wmi init";
    a_step(step, 5000);
    if ((rc = a_wmi_init())) goto out;
    step = "wmi ready";
    a_step(step, 8000);
    if ((rc = a_wait(a_ready_cond, 5000))) goto out;
    step = "htt version";
    a_step(step, 5000);
    if (!a_htt_version() && !a_wait(a_htt_cond, 2000))
        klog(KLOG_INFO, "ath10k: htt %d.%d", a_fw.htt_major, a_fw.htt_minor);
    else
        klog(KLOG_WARN, "ath10k: no htt version answer");
    step = "htt rx ring";
    a_step(step, 5000);
    if ((rc = a_rx_ring_cfg())) goto out;
    step = "vdev";
    a_step(step, 5000);
    if ((rc = a_vdev_create(0, a_fw.mac))) goto out;
    step = "channel list";
    a_step(step, 5000);
    if ((rc = a_chan_list())) goto out;
    a_boot_ms = (uint32_t)(clock_ms() - t0);
    klog(KLOG_INFO, "ath10k: firmware %s booted in %u ms, MAC %02x:%02x:%02x:%02x:%02x:%02x, %d channels",
         a_fw_version, a_boot_ms, a_fw.mac[0], a_fw.mac[1], a_fw.mac[2], a_fw.mac[3], a_fw.mac[4], a_fw.mac[5],
         a_nfreqs);
    a_state = A_UP;
    a_step_t0 = 0;
    rc = 0;
out:
    if (fwfile) kmfree(fwfile);
    if (bdfile) kmfree(bdfile);
    if (rc && a_give_up) rc = -ETIMEDOUT;
    if (rc) a_fail(step, rc);
    a_step_t0 = 0;
    return rc;
}

static int a_scan_done_cond(void) { return a_scan.done; }

/* scan and wait; 0 and the table filled, or -errno */
static int a_scan_run(void)
{
    if (a_state != A_UP) return -ENETDOWN;
    int rc = a_scan_start();
    if (rc) return rc;
    rc = a_wait(a_scan_done_cond, 30000);
    if (rc == -ETIMEDOUT) {
        klog(KLOG_WARN, "ath10k: scan did not finish in 30 s: stopping it");
        a_scan_stop();
        a_wait(a_scan_done_cond, 2000);
        a_scan.running = 0;
    }
    return a_scan.failed ? -EIO : rc;
}

static void a_log_list(void)
{
    struct wlan_bss *v[WLAN_MAX_BSS];
    int n = wlan_sorted(v, WLAN_MAX_BSS);
    klog(KLOG_INFO, "ath10k: scan done in %u ms: %d networks (%u beacons)",
         a_scan.done_ms - a_scan.started_ms, n, wlan_beacons);
    for (int i = 0; i < n; i++)            /* the log goes to the PC and the telemetry: never a network's name or address (`wifi scan` shows them) */
        klog(KLOG_INFO, "wifi: a network on ch %d %s %d dBm %s%s", v[i]->chan, v[i]->freq >= 5000 ? "5 GHz" : "2.4 GHz", v[i]->rssi,
             wlan_sec_name[v[i]->sec], v[i]->ssid_len ? "" : " (hidden)");
}

/* the module's one task: boot the firmware, then run the station until `wifi stop` */
static void a_boot_task(void *arg)
{
    (void)arg;
    ws.req_stop = 0;
    a_give_up = 0;
    klog(KLOG_INFO, "ath10k: task started for %02x:%02x.%x", a_pdev->bus, a_pdev->dev, a_pdev->fn);
    if (a_boot() == 0) {
        ws_main();
        if (a_state == A_UP) {                  /* stopped on request: the chip off, its DMA stopped */
            a_chip_stop();
            a_state = A_OFF;
            klog(KLOG_INFO, "wifi: Wi-Fi turned off");
        }
    } else if (a_give_up) {
        ws_say("The Wi-Fi card did not answer (at %s). Turn Wi-Fi off and on to try again.", a_fail_step);
    } else {
        ws_say("The Wi-Fi card did not start (at %s).", a_fail_step);
    }
    a_step_t0 = 0;
    a_task_running = 0;
}

static int a_start_task(void)
{
    if (a_task_running) return -EBUSY;
    if (a_was_stopped()) {                      /* one start per boot once the card was stopped */
        klog(KLOG_WARN, "ath10k: the card was stopped earlier in this boot: not touching it again");
        ws_say("Wi-Fi could not start. Restart the computer to try again.");
        return -EIO;
    }
    a_task_running = 1;
    a_state = A_BOOTING;                        /* "starting" at once: the panel shows it */
    a_step_name = "task start";
    a_step_lim = 5000;
    a_step_t0 = clock_ms();                     /* the watchdog also covers a task that never runs */
    ws_say("Starting the Wi-Fi card...");
    int rc = mod_task_spawn(a_self, "ath10k", a_boot_task, 0, 64 * 1024);
    klog(KLOG_INFO, "ath10k: start: task %d", rc);
    if (rc < 0) { a_task_running = 0; a_state = A_FAILED; a_step_t0 = 0; ws_say("The Wi-Fi driver could not start its task."); }
    return rc < 0 ? rc : 0;
}

/* ---------------------------------------------------------------- crashes */
static void a_crash(uint32_t ind)
{
    klog(KLOG_ERR, "ath10k: firmware crashed (indicator %08x)", ind);
    a_crash_dump();
    a_chip_stop();
    a_state = A_CRASHED;
    uint64_t now = clock_ms();
    int recent = 0;
    for (int i = 0; i < 3; i++) if (a_crash_ms[i] && now - a_crash_ms[i] < 600000) recent++;
    a_crash_ms[a_restarts % 3] = now;
    a_restarts++;
    if (recent >= 3) {
        klog(KLOG_ERR, "ath10k: 3 crashes in 10 minutes: Wi-Fi stays off (wifi restart starts it)");
        return;
    }
    a_restart_at_ms = now + 3000;
}

/* ------------------------------------------- staying on the network
 * The test laptop runs on Wi-Fi only.  Two things here:
 *  - after a module reload (an update) the new copy turns Wi-Fi on by itself, 30 s after it
 *    loaded, when wifi.conf asks for it at start-up (netpanel does it only once per boot);
 *  - a card that was stopped in this boot (a failure, a firmware crash, a module reload) is never
 *    touched again (ath10k_pci.c: At most
 *    once until Wi-Fi works again (/etc/devios/wifi-rescue), never after the user turned Wi-Fi
 *    off, never with wifi.rescue=0.
 * Markers: "wifi: turning Wi-Fi on again", "wifi: rescue: ...". */
#define A_OFF_NODE    "/proc/ath10k.off"        /* the user turned Wi-Fi off in this boot (a core node) */
#define A_RESCUE_FILE "/etc/devios/wifi-rescue"
static int a_user_off, a_autostart_done, a_rescue_state, a_rescue_checked;  /* 0 -, 1 armed, 2 restarting, 3 off */
static uint64_t a_init_ms, a_rescue_t0;
static volatile uint64_t a_last_input_ms;

static void a_mark_user_off(void)
{
    struct vfs_stat st;
    a_user_off = 1;
    if (vfs_stat(A_OFF_NODE, &st)) vfs_synth_node(A_OFF_NODE, S_IFDIR | 0500, 0, 0, 0);
}
static int a_was_user_off(void)
{
    struct vfs_stat st;
    if (!a_user_off && !vfs_stat(A_OFF_NODE, &st)) a_user_off = 1;
    return a_user_off;
}
static int a_input_seen(const struct input_event *ev, void *arg)
{
    (void)ev; (void)arg;
    a_last_input_ms = clock_ms();
    return 0;
}
static int a_wifi_wanted(void)
{
    if (a_was_user_off()) return 0;
    if (!ws.conf_loaded) return 0;              /* dv-wifi has not said yet (WQ_STATE) */
    return ws.want || (ws.autoconnect && ws.nsaved);
}
static int a_other_net_up(void)
{
    struct net_ifinfo ni;
    for (int i = 0; i < NET_IF_MAX && !net_if_info(i, &ni); i++)
        if (strcmp(ni.name, "wlan0") && ni.link_up && ni.configured) return 1;
    return 0;
}
/* Wi-Fi works: a later failure may restart the computer again (wlan_sta.c, on connect) */
static void a_rescue_done(void)
{
    struct vfs_stat st;
    if (a_rescue_checked) return;
    a_rescue_checked = 1;
    if (!vfs_stat(A_RESCUE_FILE, &st)) {
        vfs_unlink(A_RESCUE_FILE);
        klog(KLOG_INFO, "wifi: rescue: Wi-Fi works again after the restart");
    }
}
static void a_rescue_task(void *arg)
{
    (void)arg;
    vfs_mkdir_p("/etc/devios", 0755);
    vfs_write_all(A_RESCUE_FILE, "restarted to bring Wi-Fi back\n", 30);
    vfs_sync();
    power_request(1);
}
static void a_rescue_poll(uint64_t now)
{
    if (a_rescue_state >= 2) return;
    int need = (a_was_stopped() || a_dead) && !a_task_running && a_state != A_UP && a_state != A_BOOTING &&
               a_wifi_wanted() && !a_other_net_up();
    if (!need) {
        if (a_rescue_state == 1) klog(KLOG_INFO, "wifi: rescue: not needed any more (another network is up, or Wi-Fi was turned off)");
        a_rescue_state = 0;
        return;
    }
    const char *k = kcmdline_get("wifi.rescue_idle_s");
    uint64_t idle = (k && *k ? (uint64_t)kstrtol(k, 0, 10) : 120) * 1000;
    if (a_rescue_state == 0) {
        struct vfs_stat st;
        k = kcmdline_get("wifi.rescue");
        if (k && !strcmp(k, "0")) {
            klog(KLOG_WARN, "wifi: rescue: the card cannot start again in this boot; wifi.rescue=0, so no restart");
            a_rescue_state = 3;
            return;
        }
        if (!vfs_stat(A_RESCUE_FILE, &st)) {
            klog(KLOG_WARN, "wifi: rescue: the card cannot start again in this boot, and the last restart for it did not "
                            "bring Wi-Fi back: not restarting again");
            ws_say("Wi-Fi is not working. Restart the computer to try again.");
            a_rescue_state = 3;
            return;
        }
        a_rescue_state = 1;
        a_rescue_t0 = now;
        klog(KLOG_WARN, "wifi: rescue: the card can only start again after a restart and there is no other network: "
                        "restarting once nobody has used the computer for %llu s", (unsigned long long)(idle / 1000));
        ws_say("Wi-Fi stopped. The computer restarts by itself to bring it back when it is not in use.");
        ui_notify("Wi-Fi", "Wi-Fi stopped and needs a restart to come back. DeviOS restarts by itself when the computer is "
                           "not in use.", UI_ICON_WARNING);
        return;
    }
    if (now - a_rescue_t0 >= 20000 && now - a_last_input_ms >= idle) {
        a_rescue_state = 2;
        klog(KLOG_NOTICE, "wifi: rescue: restarting the computer to bring Wi-Fi back (no input for %llu s)",
             (unsigned long long)((now - a_last_input_ms) / 1000));
        if (mod_task_spawn(a_self, "wifi-rescue", a_rescue_task, 0, 32 * 1024) < 0) a_rescue_state = 3;
    }
}

static int a_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (!a_autostart_done && now - a_init_ms >= 30000) {
        a_autostart_done = 1;
        if (!a_pdev && !a_task_running && a_wifi_wanted() && !a_was_stopped()) {
            klog(KLOG_INFO, "wifi: turning Wi-Fi on again (saved networks, on at start-up)");
            ws_request("on", 2);
        }
    }
    if (a_autostart_done) a_rescue_poll(now);
    if (a_task_running && a_step_t0 && !a_give_up && now - a_step_t0 > a_step_lim) {   /* the watchdog */
        a_give_up = 1;
        klog(KLOG_ERR, "ath10k: step %s took over %u s: giving up", a_step_name, (unsigned)(a_step_lim / 1000));
        ws_say("The Wi-Fi card did not answer (at %s).", a_step_name);
    }
    if (!a_bar || !a_pdev) return 0;
    if (a_state == A_CRASHED && a_restart_at_ms && now >= a_restart_at_ms && !a_task_running) {
        a_restart_at_ms = 0;
        klog(KLOG_INFO, "ath10k: starting the firmware again");
        a_start_task();
        return 1;
    }
    if (a_state != A_UP) return 0;
    if (!a_task_running) a_service();           /* the task services the rings itself while it runs */
    if (now >= a_next_check_ms) {
        a_next_check_ms = now + 500;
        uint32_t ind = a_rd(A_FW_INDICATOR);
        if (ind == 0xffffffffu) { a_dead = 1; a_fail("device gone", -ENODEV); }
        else if (ind & A_FW_IND_EVENT_PENDING) a_crash(ind);
    }
    return 0;
}

/* ----------------------------------------------------------- the command */
static void a_print_list(void)
{
    struct wlan_bss *v[WLAN_MAX_BSS];
    int n = wlan_sorted(v, WLAN_MAX_BSS);
    char line[128];
    if (!n) p_printf("no networks found\n");
    for (int i = 0; i < n; i++) {
        wlan_bss_line(v[i], line, sizeof line);
        p_printf("%s%s\n", line, v[i]->ssid_len && ws_saved_find(v[i]->ssid, v[i]->ssid_len) ? "  (saved)" : "");
    }
}

/* wait (the command's task) until the station leaves `connecting`, printing its messages; max ms */
static int a_cmd_follow(uint32_t ms)
{
    char last[128] = "";
    uint64_t t0 = clock_ms();
    while (clock_ms() - t0 < ms) {
        if (strcmp(last, ws.msg)) { strlcpy(last, ws.msg, sizeof last); p_printf("wifi: %s\n", last); }
        if (!ws.req_connect && a_state == A_UP && (ws.state == WS_CONNECTED || ws.state == WS_FAILED ||
                                                   (ws.state == WS_IDLE && (!ws.retry_at || ws.fails)))) break;
        if (a_state == A_FAILED || a_state == A_CRASHED) break;
        if (p_signal_pending()) return 130;
        task_sleep_ms(50);
    }
    return ws.state == WS_CONNECTED ? 0 : 1;
}

static int a_probe(struct module *self, const struct pci_dev *d);
static void a_remove(struct module *self, const struct pci_dev *d, int handover);
static int a_cmd_main(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "selftest")) {             /* the WPA2 cryptography is dv-wifi's now */
        p_printf("wifi: the WPA2 self-test is dv-wifi's: run dv-wifi --selftest\n");
        return 2;
    }
    if (!strcmp(sub, "forget")) {
        if (argc < 3) { p_printf("usage: wifi forget <network name>\n"); return 2; }
        char b[48];
        int n = ksnprintf(b, sizeof b, "forget %s", argv[2]);
        return ws_request(b, n) ? 1 : 0;
    }
    if (!strcmp(sub, "autoconnect")) {
        if (argc < 3) { p_printf("autoconnect %s\n", ws.autoconnect ? "on" : "off"); return 0; }
        ws_request(!strcmp(argv[2], "on") || !strcmp(argv[2], "1") ? "autoconnect 1" : "autoconnect 0", 13);
        p_printf("wifi: Wi-Fi %s at start-up\n", ws.autoconnect ? "turns on and joins a saved network" : "stays off");
        return 0;
    }
    if (!strcmp(sub, "start") || !strcmp(sub, "on")) {
        int rc = ws_request("on", 2);
        if (rc) { p_printf("wifi: %s\n", rc == -ENODEV ? "no QCA9377 Wi-Fi card" : kstrerror(rc)); return 1; }
        p_printf("wifi: starting the card\n");
        uint64_t t0 = clock_ms();
        while ((a_state == A_BOOTING || a_state == A_OFF) && a_task_running && clock_ms() - t0 < 20000) task_sleep_ms(50);
        p_printf("wifi: the card is %s\n", a_state_name[a_state]);
        return a_state == A_UP ? 0 : 1;
    }
    if (!a_pdev) { p_printf("wifi: Wi-Fi is off (wifi start turns it on)\n"); return 1; }
    if (!strcmp(sub, "status")) {
        p_printf("card:     Qualcomm Atheros QCA9377 at %02x:%02x.%x, chip %08x\n", a_pdev->bus, a_pdev->dev,
                 a_pdev->fn, a_chip_id);
        p_printf("state:    %s", a_state_name[a_state]);
        if (a_state == A_FAILED) p_printf(" (at %s: %s)", a_fail_step, kstrerror(a_fail_rc));
        p_printf("\nfirmware: %s\n", a_fw_version[0] ? a_fw_version : "-");
        if (a_fw.ready)
            p_printf("address:  %02x:%02x:%02x:%02x:%02x:%02x\n", a_fw.mac[0], a_fw.mac[1], a_fw.mac[2],
                     a_fw.mac[3], a_fw.mac[4], a_fw.mac[5]);
        p_printf("network:  %s%s%s\n", ws_state_name[ws.state], ws.state != WS_IDLE ? " " : "", ws.state != WS_IDLE ? ws.ssid : "");
        p_printf("message:  %s\n", ws.msg);
        if (ws.nif && ws.nif->i.configured) {
            char ip[20];
            net_format_ip(ws.nif->i.addr, ip, sizeof ip);
            p_printf("wlan0:    %s\n", ip);
        }
        p_printf("events:   %u wmi, %u htt, %u commands sent, %d restarts\n", a_ev_count, a_htt_count, a_wmi_tx,
                 a_restarts);
        p_printf("frames:   rx %u (%u dropped, %u eapol, %u to IP), tx %u (%u not acked, %u failed)\n", a_rx_frames,
                 a_rx_drops, ws.rx_eapol, ws.rx_ip, a_tx_frames, a_tx_noack, a_tx_fail);
        char sl[600];
        ws_stats(sl, sizeof sl);
        p_printf("data:     %s\n", sl);
        p_printf("staying:  %s%s\n", ws.want ? "on (reconnects by itself)" : "off", a_rescue_state == 1 ? "; a restart is planned to bring the card back" : "");
        return 0;
    }
    if (!strcmp(sub, "list")) { a_print_list(); return 0; }
    if (!strcmp(sub, "stop") || !strcmp(sub, "off")) {
        a_mark_user_off();
        if (!a_task_running) { a_chip_stop(); a_state = A_OFF; p_printf("wifi: off\n"); return 0; }
        ws.req_stop = 1;
        uint64_t t0 = clock_ms();
        while (a_task_running && clock_ms() - t0 < 5000) task_sleep_ms(20);
        p_printf("wifi: %s\n", a_task_running ? "still stopping" : "off");
        return 0;
    }
    if (!strcmp(sub, "scan")) {
        if (a_state != A_UP) { p_printf("wifi: Wi-Fi is %s\n", a_state_name[a_state]); return 1; }
        uint64_t before = ws.last_scan_ms, t0 = clock_ms();
        ws.req_scan = 1;
        while (ws.last_scan_ms == before && a_state == A_UP && clock_ms() - t0 < 35000) task_sleep_ms(50);
        a_print_list();
        return 0;
    }
    if (!strcmp(sub, "connect")) {
        if (argc < 3) { p_printf("usage: wifi connect <network name> [password]\n"); return 2; }
        char b[160];
        int n = ksnprintf(b, sizeof b, "connect %s\n%s", argv[2], argc > 3 ? argv[3] : "");
        int rc = ws_request(b, n);
        crypto_wipe(b, sizeof b);
        if (rc) { p_printf("wifi: %s\n", kstrerror(rc)); return 1; }
        return a_cmd_follow(60000);
    }
    if (!strcmp(sub, "disconnect")) { ws_request("disconnect", 10); task_sleep_ms(200); p_printf("wifi: %s\n", ws.msg); return 0; }
    if (!strcmp(sub, "restart")) {
        if (a_task_running) {
            ws.req_stop = 1;
            uint64_t t0 = clock_ms();
            while (a_task_running && clock_ms() - t0 < 5000) task_sleep_ms(20);
        }
        a_chip_stop();
        a_state = A_OFF;
        a_restarts = 0;
        memset(a_crash_ms, 0, sizeof a_crash_ms);
        int rc = a_start_task();
        p_printf(rc ? "wifi: %s\n" : "wifi: starting the card\n", kstrerror(rc));
        return rc ? 1 : 0;
    }
    p_printf("usage: wifi [status|start|stop|scan|list|connect <name> [password]|disconnect|forget <name>|"
             "autoconnect on|off|restart|selftest]\n");
    return 2;
}

MODCMD(wifi, a_cmd_main)               /* the program is ring 3: user/sys/addon.c */

/* ------------------------------------------------------- entry points */
static int a_init(struct module *self)
{
    a_self = self;
    a_init_ms = a_last_input_ms = clock_ms();
    input_add_filter_mod(a_input_seen, 0, self);  /* the rescue restart waits for an idle computer */
    ptext_add(&wifi_file, self);
    mod_poller_add(self, a_poll, 0);
    ws_nodes_init(self);                        /* /proc/wifi (Settings > Network), /dev/wifi (dv-wifi) */
    return 0;
}

static int a_probe(struct module *self, const struct pci_dev *d)
{
    (void)self;
    if (d->vendor != 0x168c || d->device != 0x0042) return -ENODEV;
    if (a_pdev) return -EBUSY;
    const char *off = kcmdline_get("ath10k");
    if (off && !strcmp(off, "0")) {
        klog(KLOG_INFO, "ath10k: ath10k=0 on the command line: leaving the card alone");
        return -ENODEV;
    }
    a_pdev = d;
    a_state = A_OFF;
    int rc = a_start_task();
    if (rc) { a_pdev = 0; return rc; }
    return 0;
}

static void a_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)handover;
    if (d != a_pdev) return;
    a_chip_stop();
    a_pci_down(d);
    a_state = A_OFF;
    a_pdev = 0;
    a_bar = 0;
}

/* not PCI-bound (wifi start binds it): stop the chip ourselves on unload */
static void a_exit(struct module *self, int handover)
{
    ws.link = 0;
    if (ws.nif) { netp_detach(ws.nif); ws.nif = 0; }
    if (a_pdev) a_remove(self, a_pdev, handover);
    if (ws.rxq) { kmfree(ws.rxq); ws.rxq = 0; }
    if (ws.txq) { kmfree(ws.txq); ws.txq = 0; }
    ws_nodes_exit();
}

MOD_INFO_BEGIN("ath10k", "0.1", "Qualcomm Atheros QCA9377 Wi-Fi")
    .state_version = 1,
    .npci = 0,                                  /* never autoloaded: modload ath10k, then wifi start */
    .init = a_init,
    .probe = a_probe,
    .remove = a_remove,
    .exit = a_exit,
MOD_INFO_END
