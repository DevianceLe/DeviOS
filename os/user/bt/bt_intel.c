/* bt_intel.c -- Intel's Bluetooth controllers on USB (AX200, AX201, AX210, AX211, BE200 ...): the
 * firmware download, in ring 3 over /dev/hciN.
 *
 * Written after Linux's drivers/bluetooth/btintel.c and btusb.c (GPL-2.0; Marcel Holtmann, Intel
 * Corporation and others): its "TLV" path for hardware variants 0x17 and later --
 * btintel_setup_combined, btintel_bootloader_setup_tlv, btintel_prepare_fw_download_tlv,
 * btintel_download_fw_tlv, btintel_sfi_{rsa,ecdsa}_header_secure_send,
 * btintel_download_firmware_payload, btintel_secure_send, btintel_boot, btintel_load_ddc_config and
 * btintel_set_event_mask.  The steps:
 *
 *  1. Intel Read Version (FC05, parameter FF) answers with type-length-value fields: the CNVi/CNVr
 *     ids (they name the firmware file), the image type (01 bootloader, 03 firmware running), the
 *     secure boot engine (00 RSA, 01 ECDSA).
 *  2. Image 03: the firmware is running already (a warm restart): nothing to load.
 *  3. Image 01: the firmware file intel/ibt-<cnvi>-<cnvr>.sfi (from linux-firmware) goes in with
 *     Secure Send (FC09; in the bootloader it travels on the bulk endpoint and the answers come there
 *     too, btctl.h BTCTL_MODE): the CSS header, the public key and the signature (RSA at offset 0,
 *     ECDSA at 644), then the commands after the headers (offset 964) in fragments that end on a
 *     4-byte boundary.  The command Write Boot Params (FC0E) inside them gives the boot address.  The
 *     bootloader says when it has checked the image (vendor event FF 06).
 *  4. Intel Reset (FC01: soft, patches on, boot from that address); the firmware says it is up
 *     (vendor event FF 02), on the same USB device: no re-enumeration.
 *  5. The device configuration (intel/ibt-<cnvi>-<cnvr>.ddc, command FC8B for each entry) and Intel's
 *     event mask (FC52).  Then dvbt's usual set-up (Reset and the rest, bt_hci.c).
 *
 * The files are looked for in /firmware/intel/ (DeviOS's package firmware-intel-bt),
 * /lib/firmware/intel/ and /usr/lib/firmware/intel/. */
#include "bt.h"
#include "klib.h"
#include "debug.h"
#include "dvsys.h"
#include "btctl.h"

#define IMG_BOOTLOADER 0x01
#define IMG_IML        0x02
#define IMG_OP         0x03
#define RSA_HEADER_LEN   644
#define ECDSA_HEADER_LEN 320
#define ECDSA_OFFSET     644
#define CSS_HEADER_OFFSET 8

struct iver {
    uint32_t cnvi_top, cnvr_top, cnvi_bt, cnvr_bt;
    uint16_t dev_rev, timestamp;
    uint8_t  img_type, build_type, secure_boot, otp_lock, api_lock, debug_lock, limited_cce, sbe_type;
    uint32_t build_num;
    uint8_t  min_fw[3];
    uint8_t  otp_bdaddr[6];
    char     fw_id[32];
};

static volatile int boot_done, dl_done, dl_fail;

static void intel_event(const uint8_t *p, int n)
{
    if (n < 1) return;
    if (p[0] == 0x02) boot_done = 1;                    /* the operational firmware is up */
    else if (p[0] == 0x06 && n >= 5) {                  /* the bootloader checked the image: result, opcode, status */
        dl_done = 1;
        if (p[1]) dl_fail = p[1];
    }
}

static int read_version(struct iver *v)
{
    uint8_t r[260];
    static const uint8_t prm[1] = { 0xFF };
    int n = hci_sync(0xFC05, prm, 1, r, sizeof r, 3000);
    if (n < 0) return n;
    if (n < 1 || r[0]) return -EIO;
    memset(v, 0, sizeof *v);
    if (n == 10 && r[1] == 0x37) return -EOPNOTSUPP;       /* the legacy answer (before TyP): not handled here */
    for (int o = 1; o + 2 <= n; ) {
        uint8_t t = r[o], l = r[o + 1];
        const uint8_t *x = r + o + 2;
        if (o + 2 + l > n) break;
        switch (t) {
        case 0x10: if (l >= 4) v->cnvi_top = get_le32(x); break;
        case 0x11: if (l >= 4) v->cnvr_top = get_le32(x); break;
        case 0x12: if (l >= 4) v->cnvi_bt = get_le32(x); break;
        case 0x13: if (l >= 4) v->cnvr_bt = get_le32(x); break;
        case 0x16: if (l >= 2) v->dev_rev = get_le16(x); break;
        case 0x1C: if (l >= 1) v->img_type = x[0]; break;
        case 0x1D: if (l >= 2) v->timestamp = get_le16(x); break;
        case 0x1E: if (l >= 1) v->build_type = x[0]; break;
        case 0x1F: if (l >= 4) v->build_num = get_le32(x); break;
        case 0x28: if (l >= 1) v->secure_boot = x[0]; break;
        case 0x2A: if (l >= 1) v->otp_lock = x[0]; break;
        case 0x2B: if (l >= 1) v->api_lock = x[0]; break;
        case 0x2C: if (l >= 1) v->debug_lock = x[0]; break;
        case 0x2D: if (l >= 3) memcpy(v->min_fw, x, 3); break;
        case 0x2E: if (l >= 1) v->limited_cce = x[0]; break;
        case 0x2F: if (l >= 1) v->sbe_type = x[0]; break;
        case 0x30: if (l >= 6) memcpy(v->otp_bdaddr, x, 6); break;
        case 0x50: { int k = l < (int)sizeof v->fw_id - 1 ? l : (int)sizeof v->fw_id - 1; memcpy(v->fw_id, x, (size_t)k); v->fw_id[k] = 0; break; }
        default: break;
        }
        o += 2 + l;
    }
    return 0;
}

static uint8_t hw_variant(const struct iver *v) { return (uint8_t)((v->cnvi_bt & 0x003F0000) >> 16); }

static uint16_t pack_swab(uint32_t top)               /* INTEL_CNVX_TOP_PACK_SWAB(TYPE, STEP) */
{
    uint16_t x = (uint16_t)(((top & 0x0FFF) << 4) | ((top & 0x0F000000) >> 24));
    return (uint16_t)(x >> 8 | x << 8);
}

static void fw_name(const struct iver *v, char *out, int cap, const char *suffix)
{
    uint16_t cnvi = pack_swab(v->cnvi_top), cnvr = pack_swab(v->cnvr_top);
    if (hw_variant(v) >= 0x1E) {                        /* Blazar and later: an intermediate loader first, names with an id */
        if (v->img_type == IMG_BOOTLOADER) { ksnprintf(out, (size_t)cap, "intel/ibt-%04x-%04x-iml.%s", cnvi, cnvr, suffix); return; }
        if (v->fw_id[0]) { ksnprintf(out, (size_t)cap, "intel/ibt-%04x-%04x-%s.%s", cnvi, cnvr, v->fw_id, suffix); return; }
    }
    ksnprintf(out, (size_t)cap, "intel/ibt-%04x-%04x.%s", cnvi, cnvr, suffix);
}

static int load_file(const char *name, uint8_t **data, int *size)
{
    const char *dirs[] = { dv_getenv("DVBT_FIRMWARE_DIR"), "/firmware/", "/lib/firmware/", "/usr/lib/firmware/" };   /* the first: tests */
    for (int d = 0; d < 4; d++) {
        char p[160];
        if (!dirs[d] || !*dirs[d]) continue;
        ksnprintf(p, sizeof p, "%s%s%s", dirs[d], dirs[d][strlen(dirs[d]) - 1] == '/' ? "" : "/", name);
        int fd = dv_open(p, DV_O_CLOEXEC, 0);
        if (fd < 0) continue;
        int cap = 1 << 20, n = 0;
        uint8_t *b = kmalloc((size_t)cap);
        while (b) {
            if (n == cap) {
                if (cap >= (8 << 20)) { kmfree(b); b = 0; break; }
                uint8_t *nb = krealloc(b, (size_t)cap * 2);
                if (!nb) { kmfree(b); b = 0; break; }
                b = nb;
                cap *= 2;
            }
            long r = dv_read(fd, b + n, (size_t)(cap - n));
            if (r < 0) { kmfree(b); b = 0; break; }
            if (!r) break;
            n += (int)r;
        }
        dv_close(fd);
        if (!b) return -ENOMEM;
        *data = b;
        *size = n;
        return 0;
    }
    return -ENOENT;
}

static int secure_send(uint8_t type, const uint8_t *p, int n)
{
    while (n > 0) {
        uint8_t b[253], r[16];
        int k = n > 252 ? 252 : n;
        b[0] = type;
        memcpy(b + 1, p, (size_t)k);
        int x = hci_sync(0xFC09, b, k + 1, r, sizeof r, 3000);
        if (x < 0) return x;
        if (x > 0 && r[0]) return -EIO;
        p += k; n -= k;
    }
    return 0;
}

/* the commands after the headers, in fragments that end on a 4-byte boundary (the file pads with NOPs) */
static int payload(const uint8_t *fw, int size, int off, uint32_t *boot)
{
    const uint8_t *p = fw + off, *end = fw + size;
    int frag = 0, sent = 0;
    while (p + frag < end) {
        if (p + frag + 3 > end) return -EINVAL;
        uint16_t op = get_le16(p + frag);
        int plen = p[frag + 2];
        if (p + frag + 3 + plen > end) return -EINVAL;
        if (op == 0xFC0E && plen >= 4) *boot = get_le32(p + frag + 3);   /* Write Boot Params: boot address, build */
        frag += 3 + plen;
        if (!(frag % 4)) {
            int r = secure_send(0x01, p, frag);
            if (r) return r;
            p += frag;
            sent += frag;
            frag = 0;
        }
    }
    return sent ? 0 : -EINVAL;
}

static int download(const struct iver *v, const uint8_t *fw, int size, uint32_t *boot)
{
    uint8_t var = hw_variant(v);
    if (size < RSA_HEADER_LEN) return -EINVAL;
    if (get_le32(fw + CSS_HEADER_OFFSET) != 0x00010000) return -EINVAL;       /* the RSA CSS header */
    if (var <= 0x14) {
        if (v->sbe_type != 0x00) return -EINVAL;
        int r = secure_send(0x00, fw, 128);             /* CSS header */
        if (!r) r = secure_send(0x03, fw + 128, 256);   /* public key */
        if (!r) r = secure_send(0x02, fw + 388, 256);   /* signature */
        return r ? r : payload(fw, size, RSA_HEADER_LEN, boot);
    }
    if (size < RSA_HEADER_LEN + ECDSA_HEADER_LEN || fw[ECDSA_OFFSET] != 0x06 ||
        get_le32(fw + ECDSA_OFFSET + CSS_HEADER_OFFSET) != 0x00020000) return -EINVAL;
    int r;
    if (v->sbe_type == 0x00) {
        r = secure_send(0x00, fw, 128);
        if (!r) r = secure_send(0x03, fw + 128, 256);
        if (!r) r = secure_send(0x02, fw + 388, 256);
    } else if (v->sbe_type == 0x01) {
        r = secure_send(0x00, fw + ECDSA_OFFSET, 128);
        if (!r) r = secure_send(0x03, fw + ECDSA_OFFSET + 128, 96);
        if (!r) r = secure_send(0x02, fw + ECDSA_OFFSET + 224, 96);
    } else return -EINVAL;
    return r ? r : payload(fw, size, RSA_HEADER_LEN + ECDSA_HEADER_LEN, boot);
}

static int wait_flag(volatile int *flag, int ms)
{
    uint64_t end = bt_now() + (uint64_t)ms;
    while (!*flag) {
        uint64_t now = bt_now();
        if (now >= end) return -ETIMEDOUT;
        int r = hci_pump((int)(end - now));
        if (r < 0) return r;
    }
    return 0;
}

/* one image: the file in, its check, the reset into it */
static int load_and_boot(struct iver *v, char *name, int cap)
{
    uint8_t *fw = 0;
    int size = 0;
    uint32_t boot = 0;
    fw_name(v, name, cap, "sfi");
    int r = load_file(name, &fw, &size);
    if (r) {
        ksnprintf(bta.why, sizeof bta.why, "the Intel firmware %s is missing (package firmware-intel-bt)", name);
        return r;
    }
    klog(KLOG_INFO, "dvbt: loading %s (%d bytes)", name, size);
    uint64_t t0 = bt_now();
    hci_set_mode(BTCTL_M_BULKEVT | BTCTL_M_BULKCMD);
    dl_done = dl_fail = 0;
    boot_done = 0;
    r = download(v, fw, size, &boot);
    kmfree(fw);
    if (r) {
        hci_set_mode(0);
        ksnprintf(bta.why, sizeof bta.why, "the Intel firmware download failed (%s)", kstrerror(r));
        return r;
    }
    r = wait_flag(&dl_done, 5000);
    if (r || dl_fail) {
        hci_set_mode(0);
        ksnprintf(bta.why, sizeof bta.why, "the controller did not take the firmware (%s)", r ? kstrerror(r) : "refused");
        return r ? r : -EIO;
    }
    klog(KLOG_INFO, "dvbt: firmware in after %u ms, booting it (address 0x%x)", (unsigned)(bt_now() - t0), boot);
    uint8_t rst[8] = { 0x00, 0x01, 0x00, 0x01, 0, 0, 0, 0 };   /* soft reset, patches on, no DDC reload, from this address */
    put_le32(rst + 4, boot);
    hci_send(0xFC01, rst, 8);                           /* its answer may not come (the controller restarts): the boot event counts */
    r = wait_flag(&boot_done, 5000);
    hci_set_mode(0);
    if (r) {
        ksnprintf(bta.why, sizeof bta.why, "the Intel firmware did not start (%s)", kstrerror(r));
        return r;
    }
    klog(KLOG_INFO, "dvbt: firmware up after %u ms", (unsigned)(bt_now() - t0));
    return 0;
}

static void load_ddc(const struct iver *v)
{
    char name[80];
    uint8_t *d = 0;
    int n = 0, sent = 0;
    fw_name(v, name, sizeof name, "ddc");
    if (load_file(name, &d, &n)) return;                /* the device works without it */
    for (int o = 0; o < n; ) {
        int l = d[o] + 1;
        if (o + l > n || l < 3) break;
        uint8_t r[8];
        int x = hci_sync(0xFC8B, d + o, l, r, sizeof r, 2000);
        if (x < 0 || (x > 0 && r[0])) { klog(KLOG_WARN, "dvbt: the controller refused its configuration (%s)", name); break; }
        sent++;
        o += l;
    }
    kmfree(d);
    if (sent) klog(KLOG_INFO, "dvbt: %s: %d settings", name, sent);
}

int intel_setup(void)
{
    struct iver v;
    char name[80];
    hci_vendor_event = intel_event;
    int r = read_version(&v);
    if (r == -EOPNOTSUPP) { klog(KLOG_INFO, "dvbt: an older Intel controller (no TLV version): no firmware loaded"); return 0; }
    if (r) { ksnprintf(bta.why, sizeof bta.why, "the Intel controller does not answer (%s)", kstrerror(r)); return r; }
    fw_name(&v, name, sizeof name, "sfi");
    klog(KLOG_INFO, "dvbt: Intel controller: variant 0x%02x, revision %u, image %s, secure boot %s, %s, build %u", hw_variant(&v),
         v.dev_rev, v.img_type == IMG_OP ? "firmware" : v.img_type == IMG_BOOTLOADER ? "bootloader" : v.img_type == IMG_IML ? "loader" : "?",
         v.secure_boot ? "on" : "off", v.sbe_type ? "ECDSA" : "RSA", v.build_num);
    if (hw_variant(&v) < 0x17) {
        klog(KLOG_INFO, "dvbt: variant 0x%02x uses Intel's older loader (not written): trying as it is", hw_variant(&v));
        return 0;
    }
    if (v.img_type == IMG_OP) {
        klog(KLOG_INFO, "dvbt: the firmware is running already (it would be %s)", name);
        strlcpy(bta.fw, "running", sizeof bta.fw);
    } else {
        r = load_and_boot(&v, name, sizeof name);
        if (r) return r;
        if (read_version(&v)) { strlcpy(bta.why, "the controller does not answer after its firmware started", sizeof bta.why); return -EIO; }
        if (v.img_type == IMG_IML) {                    /* Blazar: the loader is in, now the firmware itself */
            r = load_and_boot(&v, name, sizeof name);
            if (r) return r;
            if (read_version(&v)) { strlcpy(bta.why, "the controller does not answer after its firmware started", sizeof bta.why); return -EIO; }
        }
        if (v.img_type != IMG_OP) {
            ksnprintf(bta.why, sizeof bta.why, "the controller is still not running its firmware (image %u)", v.img_type);
            return -EIO;
        }
        strlcpy(bta.fw, name, sizeof bta.fw);
        load_ddc(&v);
    }
    static const uint8_t mask[8] = { 0x87, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t rr[8];
    hci_sync(0xFC52, mask, 8, rr, sizeof rr, 2000);    /* Intel's own events: not needed to work */
    return 0;
}
