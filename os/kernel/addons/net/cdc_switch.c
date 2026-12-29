/* cdc_switch.c -- a USB network adapter out of its vendor's own protocol into CDC-NCM (else CDC-ECM): every
 * configuration read, the best one set (SET_CONFIGURATION), then the device's interfaces as usbcore would have made
 * them for it.  Shared by the cdc-ncm add-on (Realtek adapters it switches itself) and the r8152 add-on (when its RTL8157
 * vendor mode fails, or r8152.vendor=0).  Include after usb.h, klib.h, debug.h and cdc_ncm_fmt.c; CN_WHO is the log's
 * prefix. */
#ifndef CN_WHO
#define CN_WHO "cdc-ncm"
#endif
static const char *cn_sw_kind(int k) { return k == CN_NCM ? "NCM" : k == CN_ECM ? "ECM" : "none"; }

/* d->intf for the configuration now in d->config, as usb.c's parse_interfaces makes it (settings other than 0 are
 * left out), with the control interface first */
static void cn_reparse(struct usb_dev *d, int ctrl_if)
{
    const uint8_t *p = d->config, *end = d->config + d->config_len;
    struct usb_intf *cur = 0;
    memset(d->intf, 0, sizeof d->intf);
    d->nintf = 0;
    for (; p + 2 <= end && p[0] >= 2; p += p[0]) {
        if (p[1] != USB_DT_INTERFACE || p[0] < 9) continue;
        if (cur) cur->desc_len = (uint16_t)(p - cur->desc);
        cur = 0;
        if (p[3] != 0 || d->nintf >= USB_MAX_INTF) continue;
        cur = &d->intf[d->nintf++];
        cur->num = p[2]; cur->alt = p[3]; cur->nep = p[4];
        cur->cls = p[5]; cur->sub = p[6]; cur->proto = p[7];
        cur->desc = p;
    }
    if (cur) cur->desc_len = (uint16_t)(end - cur->desc);
    for (int i = 1; i < d->nintf; i++)
        if (d->intf[i].num == ctrl_if) {
            struct usb_intf t = d->intf[0];
            d->intf[0] = d->intf[i];
            d->intf[i] = t;
            break;
        }
}

/* Read every configuration, take NCM (else ECM), SET_CONFIGURATION, then d->config and d->intf anew.  0, or -errno
 * with d as it was. */
static int cn_switch(struct usb_dev *d)
{
    uint16_t vid = get_le16(d->dd + 8), pid = get_le16(d->dd + 10);
    int ncfg = d->dd[17], best_kind = CN_NONE;
    uint8_t *best = 0;
    uint16_t best_len = 0;
    struct cn_desc ds, bds;
    char seen[120];
    int sl = 0;
    seen[0] = 0;
    memset(&bds, 0, sizeof bds);
    for (int i = 0; i < d->nintf; i++) if (d->intf[i].drv) return -EBUSY;
    for (int i = 0; i < ncfg && i < 8; i++) {
        uint8_t h[9];
        int r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DT_CONFIG << 8 | i), 0, h, 9, 1000);
        if (r < 9 || h[1] != USB_DT_CONFIG) continue;
        uint16_t total = get_le16(h + 2);
        if (total < 9) continue;
        if (total > 4096) total = 4096;
        uint8_t *b = kmalloc(total);
        if (!b) { kmfree(best); return -ENOMEM; }
        r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DT_CONFIG << 8 | i), 0, b, total, 1000);
        int kind = r >= 9 ? cn_parse_config(b, (uint32_t)r, -1, &ds) : CN_NONE;
        int fc = r >= 9 ? cn_first_class(b, (uint32_t)r) : -1;
        if (sl < (int)sizeof seen - 1)
            sl += ksnprintf(seen + sl, sizeof seen - (size_t)sl, "%s%u %s", sl ? ", " : "", r >= 9 ? (unsigned)b[5] : 0u,
                            kind ? cn_sw_kind(kind) : fc == 0xFF ? "vendor" : "other");
        if (kind > best_kind) { kmfree(best); best = b; best_len = (uint16_t)r; best_kind = kind; bds = ds; }
        else kmfree(b);
    }
    klog(KLOG_INFO, CN_WHO ": %s %04x:%04x has %d configuration%s: %s", d->name, vid, pid, ncfg, ncfg == 1 ? "" : "s",
         seen[0] ? seen : "none readable");
    if (!best) {
        klog(KLOG_WARN, CN_WHO ": %s: no NCM or ECM configuration, only Realtek's own protocol, which this driver does not "
             "speak: the adapter stays unused", d->name);
        return -ENODEV;
    }
    int r = usb_control(d, 0x00, USB_REQ_SET_CONFIGURATION, bds.cfg_value, 0, 0, 0, 1000);
    if (r < 0) {
        klog(KLOG_WARN, CN_WHO ": %s: SET_CONFIGURATION %u: %s", d->name, (unsigned)bds.cfg_value, kstrerror(r));
        kmfree(best);
        return r;
    }
    kmfree(d->config);
    d->config = best;
    d->config_len = best_len;
    d->config_value = bds.cfg_value;
    cn_reparse(d, bds.ctrl_if);
    klog(KLOG_INFO, CN_WHO ": %s: SET_CONFIGURATION %u done: now %s, %d interface%s", d->name, (unsigned)bds.cfg_value,
         cn_sw_kind(best_kind), d->nintf, d->nintf == 1 ? "" : "s");
    usb_sleep(20);
    return 0;
}

