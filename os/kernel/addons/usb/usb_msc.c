/* usb_msc.c -- USB mass storage, Bulk-Only Transport with the SCSI
 * commands a flash drive needs: INQUIRY, TEST UNIT READY, REQUEST SENSE,
 * READ CAPACITY(10)/(16), MODE SENSE(6) (write protect), READ/WRITE(10)
 * (and (16) past 2 TiB), SYNCHRONIZE CACHE.  Stalls are cleared, a broken
 * CSW or a phase error gets the BOT reset recovery, and each LUN-0 disk is
 * registered with blk.h as BLK_BUS_USB | BLK_REMOVABLE (| BLK_READONLY when
 * the medium is write-protected).  Data goes straight to the caller's
 * buffer by DMA (or through a bounce buffer on a 32-bit controller).
 *
 * Log markers: "usb-storage: <dev> <model> <bytes> bytes ..." and blk.h's
 * "blk: <name> <bytes> bytes usb ...".
 *
 * the module `usb-storage`
 * (kernel/mod/usb-storage.ko, package mod-usb-storage), loaded by the USB
 * autoload for an interface of class 8.  `modreload usb-storage` is cold:
 * the sticks leave (their mounts with them) and come back at once in the
 * new version, mounted again at /media/<name> by the automount.  It is
 * refused while a file on a stick is open (the busy hook), so nothing in
 * use breaks. */
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "blk.h"
#include "clock.h"

#define MSC_CHUNK 512u          /* sectors per READ/WRITE command (256 KiB) */

struct msc {
    blk_dev bd;
    struct usb_dev *d;
    struct usb_intf *in;
    struct usb_ep *bin, *bout;
    uint8_t *cmd;               /* DMA: CBW at 0, CSW at 32, sense at 64 */
    uint32_t tag;
    uint8_t registered, lock, sk, asc;
};

static void bot_reset(struct msc *m)
{
    if (m->d->gone) return;
    usb_control(m->d, 0x21, 0xFF, 0, m->in->num, 0, 0, 2000);       /* Bulk-Only Mass Storage Reset */
    usb_clear_halt(m->d, m->bin);
    usb_clear_halt(m->d, m->bout);
}

/* One BOT command.  0 good, 1 failed (CHECK CONDITION), -errno. */
static int bot(struct msc *m, const uint8_t *cdb, int cl, int in, void *data, uint32_t len, uint32_t *got, uint32_t ms)
{
    uint8_t *cbw = m->cmd, *csw = m->cmd + 32;
    memset(cbw, 0, 31);
    put_le32(cbw, 0x43425355);
    put_le32(cbw + 4, ++m->tag);
    put_le32(cbw + 8, len);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (uint8_t)cl;
    memcpy(cbw + 15, cdb, (size_t)cl);
    if (got) *got = 0;
    int r = usb_bulk(m->bout, cbw, 31, 0, 2000);
    if (r) goto reset;
    if (len) {
        struct usb_ep *ep = in ? m->bin : m->bout;
        r = usb_bulk(ep, data, len, got, ms);
        if (r == -EPIPE) usb_clear_halt(m->d, ep);
        else if (r) goto reset;
    }
    uint32_t cl2 = 0;
    r = usb_bulk(m->bin, csw, 13, &cl2, 2000);
    if (r == -EPIPE) {
        usb_clear_halt(m->d, m->bin);
        r = usb_bulk(m->bin, csw, 13, &cl2, 2000);
    }
    if (r) goto reset;
    if (cl2 != 13 || get_le32(csw) != 0x53425355 || get_le32(csw + 4) != m->tag || csw[12] > 1) {
        r = -EIO;
        goto reset;
    }
    return csw[12];
reset:
    if (r != -ENODEV) bot_reset(m);
    return r == -ENODEV ? r : -EIO;
}

/* A SCSI command with REQUEST SENSE after a CHECK CONDITION.
 * 0, or -EROFS (data protect), -EAGAIN (not ready / unit attention), -EIO. */
static int scsi(struct msc *m, const uint8_t *cdb, int cl, int in, void *data, uint32_t len, uint32_t *got, uint32_t ms)
{
    if (m->d->gone) return -ENODEV;
    uint64_t t0 = clock_ms();
    while (m->lock) {                       /* one command at a time per stick */
        if (clock_ms() - t0 > 30000) return -EBUSY;
        usb_sleep(1);
    }
    m->lock = 1;
    m->d->busy++;
    int r = bot(m, cdb, cl, in, data, len, got, ms);
    if (r == 1) {
        uint8_t rs[6] = { 0x03, 0, 0, 0, 18, 0 };
        uint8_t *s = m->cmd + 64;
        memset(s, 0, 18);
        int r2 = bot(m, rs, 6, 1, s, 18, 0, 2000);
        m->sk = r2 == 0 ? s[2] & 15 : 0xFF;
        m->asc = s[12];
        r = m->sk == 7 ? -EROFS : (m->sk == 2 || m->sk == 6) ? -EAGAIN : -EIO;
    }
    m->d->busy--;
    m->lock = 0;
    return r;
}

static int msc_rw(blk_dev *bd, uint64_t lba, uint32_t count, void *buf, int wr)
{
    struct msc *m = bd->drv;
    uint8_t *p = buf;
    int r = 0;
    if (m->d->gone) return -EIO;
    m->d->busy++;
    while (count && !r) {
        uint32_t n = count > MSC_CHUNK ? MSC_CHUNK : count;
        uint8_t cdb[16] = { 0 };
        int cl = 10;
        if (lba + n > 0xFFFFFFFFull) {
            cl = 16;
            cdb[0] = wr ? 0x8A : 0x88;
            put_be64(cdb + 2, lba);
            put_be32(cdb + 10, n);
        } else {
            cdb[0] = wr ? 0x2A : 0x28;
            put_be32(cdb + 2, (uint32_t)lba);
            put_be16(cdb + 7, (uint16_t)n);
        }
        for (int tries = 0; tries < 3; tries++) {
            uint32_t got = 0;
            r = scsi(m, cdb, cl, !wr, p, n * 512, &got, 20000);
            if (!r && got != n * 512) r = -EIO;
            if (!r || r == -ENODEV || r == -EROFS) break;
        }
        lba += n;
        count -= n;
        p += (size_t)n * 512;
    }
    m->d->busy--;
    if (r && r != -EROFS) {
        klog(KLOG_WARN, "usb-storage: %s %s failed at sector %llu: %s (sense %x/%02x)", bd->name, wr ? "write" : "read",
             (unsigned long long)lba, kstrerror(r), m->sk, m->asc);
        r = -EIO;
    }
    return r;
}

static int msc_read(blk_dev *bd, uint64_t lba, uint32_t count, void *buf) { return msc_rw(bd, lba, count, buf, 0); }
static int msc_write(blk_dev *bd, uint64_t lba, uint32_t count, const void *buf)
{
    return msc_rw(bd, lba, count, (void *)buf, 1);
}
static int msc_flush(blk_dev *bd)
{
    struct msc *m = bd->drv;
    uint8_t cdb[10] = { 0x35 };
    int r = scsi(m, cdb, 10, 0, 0, 0, 0, 20000);
    if (r == -EIO && m->sk == 5) r = 0;     /* ILLEGAL REQUEST: nothing to flush */
    return r;
}
static const struct blk_ops msc_ops = { msc_read, msc_write, msc_flush };

static void trim_copy(char *dst, const uint8_t *src, int n)
{
    while (n && src[n - 1] == ' ') n--;
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

static int msc_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 8 || in->proto != 0x50 || (in->sub != 6 && in->sub != 5 && in->sub != 2)) return -ENODEV;
    struct usb_ep *bi = usb_find_ep(d, in, 2, 1), *bo = usb_find_ep(d, in, 2, 0);
    if (!bi || !bo) return -ENODEV;
    struct msc *m = kzalloc(sizeof *m);
    if (!m) return -ENOMEM;
    in->priv = m;
    m->d = d; m->in = in; m->bin = bi; m->bout = bo;
    m->cmd = usb_dma(128);
    if (!m->cmd || usb_ep_open(d, in, bi) || usb_ep_open(d, in, bo) ||
        xhci_configure(d, 1u << bi->dci | 1u << bo->dci)) return -EIO;
    uint8_t b[192];
    usb_control(d, 0xA1, 0xFE, 0, in->num, b, 1, 1000);            /* GET_MAX_LUN: LUN 0 only */
    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
    memset(b, 0, 36);
    int r = -EIO;
    for (int t = 0; t < 3 && r; t++) r = scsi(m, inq, 6, 1, b, 36, 0, 5000);
    if (r) return r;
    if ((b[0] & 0x1F) != 0) {
        klog(KLOG_INFO, "usb-storage: %s LUN 0 is SCSI type %u, not a disk: ignored", d->name, b[0] & 0x1F);
        return 0;
    }
    char vend[9], prod[17];
    trim_copy(vend, b + 8, 8);
    trim_copy(prod, b + 16, 16);
    ksnprintf(m->bd.model, sizeof m->bd.model, "%s%s%s", vend, vend[0] ? " " : "", prod);
    uint8_t tur[6] = { 0 };
    for (int t = 0; t < 30; t++) {
        r = scsi(m, tur, 6, 0, 0, 0, 0, 5000);
        if (r != -EAGAIN) break;
        usb_sleep(100);
    }
    if (r) {
        klog(KLOG_INFO, "usb-storage: %s %s: no medium (%s)", d->name, m->bd.model, kstrerror(r));
        return 0;
    }
    uint8_t rc10[10] = { 0x25 };
    r = scsi(m, rc10, 10, 1, b, 8, 0, 5000);
    if (r) return r;
    uint64_t last = get_be32(b);
    uint32_t bs = get_be32(b + 4);
    if (last == 0xFFFFFFFFu) {
        uint8_t rc16[16] = { 0x9E, 0x10 };
        put_be32(rc16 + 10, 32);
        r = scsi(m, rc16, 16, 1, b, 32, 0, 5000);
        if (r) return r;
        last = get_be64(b);
        bs = get_be32(b + 8);
    }
    if (bs != 512) {
        klog(KLOG_INFO, "usb-storage: %s %s has %u-byte sectors: not supported", d->name, m->bd.model, bs);
        return 0;
    }
    uint8_t ms6[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
    int ro = 0;
    memset(b, 0, 4);
    if (scsi(m, ms6, 6, 1, b, 192, 0, 5000) == 0 && (b[2] & 0x80)) ro = 1;
    m->bd.bus = BLK_BUS_USB;
    m->bd.flags = BLK_REMOVABLE | (ro ? BLK_READONLY : 0);
    m->bd.sector_size = 512;
    m->bd.sectors = last + 1;
    strlcpy(m->bd.serial, d->serial, sizeof m->bd.serial);
    m->bd.ops = &msc_ops;
    m->bd.drv = m;
    klog(KLOG_INFO, "usb-storage: %s \"%s\" %llu bytes%s", d->name, m->bd.model,
         (unsigned long long)m->bd.sectors * 512, ro ? ", write-protected" : "");
    r = blk_register(&m->bd);
    if (r) {
        klog(KLOG_WARN, "usb-storage: %s: blk_register: %s", d->name, kstrerror(r));
        return 0;
    }
    m->registered = 1;
    return 0;
}

static void msc_detach(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct msc *m = in->priv;
    if (m && m->registered) { blk_unregister(&m->bd); m->registered = 0; }
}

static void msc_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct msc *m = in->priv;
    if (!m) return;
    if (m->registered) blk_unregister(&m->bd);
    usb_dmafree(m->cmd, 128);
    kmfree(m);
    in->priv = 0;
}

const struct usb_driver usb_msc_driver = { "usb-storage", msc_probe, msc_detach, msc_release, 0 };

#ifdef MODULE
#include "module.h"
#include "drvmod.h"
static int msc_init(struct module *self) { usb_add_driver_mod(&usb_msc_driver, self); return 0; }
static void msc_exit(struct module *self, int handover) { (void)self; (void)handover; usb_del_driver(&usb_msc_driver); }
/* not while a file on one of its sticks is open: the stick leaves on an unload or a reload */
static int msc_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    for (struct usb_dev *d = usb_devs; d; d = d->next)
        for (int i = 0; i < d->nintf; i++) {
            struct msc *m = d->intf[i].drv == &usb_msc_driver ? d->intf[i].priv : 0;
            int n = m && m->registered ? vfs_dev_open_files(&m->bd) : 0;
            if (n) {
                ksnprintf(msg, (size_t)cap, "%d file%s open on %s (%s); close %s first", n, n == 1 ? "" : "s",
                          m->bd.name, m->bd.model, n == 1 ? "it" : "them");
                return -EBUSY;
            }
        }
    return 0;
}
static const struct mod_hook msc_hooks[] = { { "busy", (const void *)msc_busy }, { 0, 0 } };
MOD_INFO_BEGIN("usb-storage", "1.0", "USB sticks and card readers (mass storage, bulk-only)")
    .depends = "usbcore",                /* the USB core is a module */
    .nusb = 1, .usb = { { MOD_ANY_ID, MOD_ANY_ID, 8, MOD_ANY_CLASS, 0 } },
    .init = msc_init,
    .exit = msc_exit,
    .hooks = msc_hooks,
MOD_INFO_END
#endif
