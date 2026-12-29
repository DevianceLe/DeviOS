/* nvme_own.c -- part of nvme.c: DeviOS started from an NVMe drive (docs/nvme-root.md).
 *
 * THE ONE WAY A DRIVE BECOMES OURS.  devios.efi found DeviOS on an NVMe drive and said so (bootarea.h: AREA_BUS_NVME).  Only then,
 * only once, while this add-on is loaded with the kernel and before the root is looked for, every NVMe drive of the computer is
 * brought up and READ: the GPT's header (its checksum, its disk GUID), the entry of DeviOS's type that begins where devios.efi said,
 * and that partition's identity, which has to be whole, finished, made for this GUID and this sector, and have the UUID and the
 * signature that were handed over; and the root beside it with the ext4 UUID that the identity names.  Exactly one drive passes: it gets BLK_BOOT, the flag
 * that lets blk.c's gate open for "root".  None or two: no drive gets it, the kernel finds no root, and nothing is written anywhere.
 *
 * In every other start (a SATA drive, a network, memory) this file does nothing: every NVMe drive is somebody else's, as ever.
 * A start from an image file (nvme_img.c) asks the same of the file instead, and never of a drive.
 *
 * A crash report goes to our drive only, through a queue pair of its own (number 2, polled): the panic path has the other CPUs halted, and one of
 * them may hold the first queue's lock. */
#include "bootarea.h"
#include "bootextra.h"

static const struct area_info *from_nvme(void)
{
    const struct area_info *a = area_info();
    return a && a->bus == AREA_BUS_NVME ? a : 0;
}

/* is this disk the one devios.efi started from?  A drive, or the image file (nvme_img.c) as one.  Reads only */
static int dev_rd(blk_dev *d, uint64_t lba, uint32_t n, uint8_t *b) { return d->ops->read(d, lba, n, b); }
static int is_ours_dev(blk_dev *d, int shift, const struct area_info *a)
{
    static const uint8_t type[16] = AREA_TYPE_GUID;
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    uint8_t *b = kmalloc(33 * 512), guid[16], root[16];
    int yes = 0, roots = 0;
    if (!b || shift || a->area_lba >= d->sectors || a->root_lba >= d->sectors || dev_rd(d, 1, 1, b)) goto out;
    uint32_t hl = get_le32(b + 12), hc = get_le32(b + 16), n = get_le32(b + 80), ec = get_le32(b + 88);
    uint64_t at = get_le64(b + 72), len = 0;
    memcpy(guid, b + 56, 16);
    put_le32(b + 16, 0);
    if (memcmp(b, "EFI PART", 8) || hl < 92 || hl > 512 || bootx_crc(0, b, hl) != hc || get_le64(b + 24) != 1 || get_le32(b + 84) != 128 ||
        !n || n > 128 || at < 2 || at + 32 > d->sectors || dev_rd(d, at, 32, b) || bootx_crc(0, b, n * 128) != ec) goto out;
    for (uint32_t i = 0; i < n; i++) {
        if (!memcmp(b + 128 * i, type, 16) && get_le64(b + 128 * i + 32) == a->area_lba) len = get_le64(b + 128 * i + 40) + 1 - a->area_lba;
        roots += get_le64(b + 128 * i + 32) == a->root_lba && memcmp(b + 128 * i, type, 16);
    }
    if (!len || roots != 1 || dev_rd(d, a->root_lba + 2, 1, b) || get_le16(b + 56) != 0xEF53) goto out;      /* the root's ext4 */
    memcpy(root, b + 104, 16);
    if (dev_rd(d, a->area_lba, 1, b) || area_id_bad(b, AREA_DRIVE_GPT, guid, a->area_lba, len)) goto out;
    const struct area_id *id = (const struct area_id *)b;
    yes = !memcmp(id->uuid, a->uuid, 16) && id->sig == bi->disk_sig && !memcmp(id->root_uuid, root, 16);
out:
    kmfree(b);
    return yes;
}
static int is_ours(struct nvns *s, const struct area_info *a) { return is_ours_dev(&s->dev, s->shift, a); }

/* the queue pair for a crash report (c->rmx held, or nobody else is there) */
static void own_queue(struct nvc *c)
{
    struct sqe e;
    struct ownq *q = &c->own;
    q->ok = 0;
    if (!q->sq) return;
    memset((void *)(uintptr_t)q->sq, 0, PG);
    memset((void *)(uintptr_t)q->cq, 0, PG);
    q->tail = q->head = 0;
    q->phase = 1;
    memset(&e, 0, sizeof e);
    e.op = ADM_CREATE_CQ; e.prp1 = (uintptr_t)q->cq; e.d10 = 2u | (OWNQ - 1) << 16; e.d11 = 1;       /* no interrupts */
    if (admin(c, &e, 0, 0, ADMIN_MS)) goto no;
    memset(&e, 0, sizeof e);
    e.op = ADM_CREATE_SQ; e.prp1 = (uintptr_t)q->sq; e.d10 = 2u | (OWNQ - 1) << 16; e.d11 = 1u | 2u << 16;
    if (admin(c, &e, 0, 0, ADMIN_MS)) goto no;
    q->ok = 1;
    return;
no:
    klog(KLOG_WARN, "nvme%d: no second queue: a crash report goes to memory only", c->no);
}

/* one command through it, looked at until it ends; no lock, no interrupt, no other CPU */
static int own_cmd(struct nvc *c, struct sqe *e)
{
    struct ownq *q = &c->own;
    volatile uint32_t *sqdb = (volatile uint32_t *)(c->r + R_DB + 4 * c->stride), *cqdb = (volatile uint32_t *)(c->r + R_DB + 5 * c->stride);
    e->cid = q->tail;
    memcpy((void *)(uintptr_t)&q->sq[q->tail], e, sizeof *e);
    if (++q->tail == OWNQ) q->tail = 0;
    __asm__ volatile ("mfence" ::: "memory");
    *sqdb = q->tail;
    for (int i = 0; i < 100000; i++) {                    /* 5 s */
        uint16_t st = q->cq[q->head].st;
        if ((st & 1) == q->phase) {
            if (++q->head == OWNQ) { q->head = 0; q->phase ^= 1; }
            *cqdb = q->head;
            return st >> 1 & 0x7FF ? -EIO : 0;
        }
        delay_us(50);
    }
    q->ok = 0;
    return -ETIMEDOUT;
}

/* count sectors from lba of the drive through the crash report's queue pair, then (flush) its cache.  The caller asked whether it may */
static int own_write(struct nvns *ns, uint64_t lba, uint32_t count, const void *buf, int flush)
{
    struct nvc *c = ns->c;
    if (!c->own.ok || c->state != ST_LIVE || ns->shift) return -ENODEV;
    if (!count || count > 128 || ((uintptr_t)buf & 3) || lba >= ns->dev.sectors || count > ns->dev.sectors - lba) return -EINVAL;
    uint32_t per = c->maxb / 512;
    uint64_t a = (uintptr_t)buf;
    int rc = 0;
    while (count && !rc) {
        uint32_t k = count < per ? count : per, len = k * 512, first = PG - (uint32_t)(a & (PG - 1));
        struct sqe e;
        memset(&e, 0, sizeof e);
        e.op = IO_WRITE; e.nsid = ns->nsid; e.d10 = (uint32_t)lba; e.d11 = (uint32_t)(lba >> 32); e.d12 = k - 1;
        e.prp1 = a;
        if (len > first) {
            int i = 0;
            for (uint64_t p = a + first, end = a + len; p < end; p += PG) c->own.prp[i++] = p;
            e.prp2 = i == 1 ? c->own.prp[0] : (uintptr_t)c->own.prp;
        }
        rc = own_cmd(c, &e);
        a += len; lba += k; count -= k;
    }
    if (!rc && flush && c->vwc) {
        struct sqe e;
        memset(&e, 0, sizeof e);
        e.op = IO_FLUSH; e.nsid = ns->nsid;
        rc = own_cmd(c, &e);
    }
    return rc;
}

/* blk.h: panic_write.  buf: the kernel image's bss (4-byte aligned, one piece) */
static int n_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    if (!(d->flags & BLK_BOOT) || !(d->flags & BLK_WRITABLE)) return -ENODEV;
    return own_write(d->drv, lba, count, buf, 1);
}

/* every NVMe drive is up or given up: which one is ours; then all get their names */
static int show_due;
static void own_decide(const struct area_info *a)
{
    struct nvns *it = 0;
    int n = 0;
    if (img_start()) {                                    /* devios.efi started the image file (nvme_img.c): only that, never a drive */
        for (int i = 0; i < MAXC; i++) if (ctrl[i] && ctrl[i]->state == ST_LIVE) img_attach(ctrl[i]);
        if (img && is_ours_dev(&img->dev, 0, a)) { it = img->ns; n = 1; }
        else if (img) klog(KLOG_ERR, "nvme: DeviOS started from its image file, and the DeviOS in it is not the one devios.efi started");
        else klog(KLOG_ERR, "nvme: DeviOS started from its image file, and it is not usable: nothing is written");
    } else
    for (int i = 0; i < MAXC; i++)
        for (int k = 0; ctrl[i] && ctrl[i]->state == ST_LIVE && k < ctrl[i]->nns; k++)
            if (is_ours(&ctrl[i]->ns[k], a)) { it = &ctrl[i]->ns[k]; n++; }
    if (n == 1) {
        struct nvc *c = it->c;
        if (img_start()) img->dev.flags |= BLK_BOOT;
        else it->dev.flags |= BLK_BOOT;
        if (img_start()) host_decide(a);
        c->own.sq = mod_dma_alloc(c->self, PG, PG);
        c->own.cq = mod_dma_alloc(c->self, PG, PG);
        c->own.prp = mod_dma_alloc(c->self, PG, PG);
        if (!c->own.cq || !c->own.prp) c->own.sq = 0;
        kmutex_lock(&c->rmx);
        own_queue(c);
        kmutex_unlock(&c->rmx);
        if (img_start()) klog(KLOG_NOTICE, "nvme: %s " KNOWS_IMG ", on %s", img->dev.name, it->dev.name);
        else klog(KLOG_NOTICE, "nvme: %s is the drive DeviOS started from", it->dev.name);
    } else if (n) klog(KLOG_ERR, "nvme: %d drives are the one DeviOS started from (a copy is in the computer): none is used", n);
    else if (!img_start()) klog(KLOG_ERR, "nvme: DeviOS started from an NVMe drive, and none of these is it");
    for (int i = 0; i < MAXC; i++)
        for (int k = 0; ctrl[i] && ctrl[i]->state == ST_LIVE && k < ctrl[i]->nns; k++)
            if (!blk_register(&ctrl[i]->ns[k].dev)) ctrl[i]->ns[k].reg = 1;
    if (img) img_register(img->ns->c);
    if (n == 1 && img_start()) host_register();
    show_due = 1;                                         /* the file systems are not there yet: n_poll */
}

/* the drives this add-on will be asked about */
static int nvme_count(void)
{
    int n = 0;
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *p = pci_get(i);
        n += p->class_code == 1 && p->subclass == 8 && p->prog_if == 2;
    }
    return n < MAXC ? n : MAXC;
}

/* install.ko asks (mod_symbol): the bytes in a sector of the drive itself */
int nvme_sector_bytes(blk_dev *d);
int nvme_sector_bytes(blk_dev *d) { return d && d->bus == BLK_BUS_NVME && d->drv && d->ops == &nops ? 512 << ((struct nvns *)d->drv)->shift : 512; }
MOD_EXPORT(nvme_sector_bytes)
