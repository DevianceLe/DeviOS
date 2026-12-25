/* main.c -- devios.efi: starts an installed DeviOS on a computer with UEFI firmware.
 *
 * On a BIOS computer stage 1 (boot.asm) and stage 2 (anim.asm -DDISKBOOT) of DeviOS's drive do this.  UEFI firmware
 * runs neither, so this program, started from a boot menu (systemd-boot), does stage 2's work and leaves the kernel
 * what stage 2 leaves it.  Nothing of the kernel knows the difference.  In order:
 *   1. the screen: 1920x1080 with 32 bits through GOP (else the biggest mode below), told as BI_VBE;
 *   2. what must hold before anything is written: a drive of DeviOS's, free memory where the kernel goes, the ACPI
 *      tables, the local APIC in the mode the kernel drives, the 8254 timer (Intel's 300 series leaves it without a
 *      clock: efi_go switches that on);
 *   3. the kernel slot, by stage 2's rules (kernel/bootslot.h), and the kernel itself;
 *   4. ExitBootServices with the memory map turned into the E820 block of kernel/mem.h;
 *   5. efi_go (start.asm): the kernel to 0x100000, the low-memory blocks to their places, and in.
 *
 * DeviOS's drive is known by its boot area: stage 2's marks at the end of LBA 16, a disk signature, and every
 * partition at LBA 65536 or later.  Never by its place in the firmware's list.  With two such drives the menu entry
 * has to name one: "options disk=1a2b3c4d" (its MBR signature).  The only sector this program ever writes is the
 * boot-control sector (LBA 65535) of that drive, and only for a slot's one try.
 *
 * With "options ram=FILE" it takes everything from one file into memory instead, and no drive is touched (ram.c).
 *
 * Each reason it cannot start is one line on the screen; then the firmware's menu comes back. */
#include "efi.h"
#include "../../kernel/bootinfo.h"
#include "../../kernel/bootslot.h"

#define KERNEL_ADDR     0x100000u
#define KERNEL_MAGIC    0x4C4B5644u             /* "DVKL" (kernel/pm.asm) */
#define KERNEL_MAX      (BOOTSLOT_MAX_SECTORS * 512u)
#define KERNEL_BSS      0x2000000u              /* kernel/linker.ld: .bss, the stacks, then the low arena */
#define KERNEL_BSS_ROOM 0x4000000u              /* what must be free there: .bss (10 MiB) and some arena */
#define HIGH_MIN        0x10000000u             /* our own memory: far from everything the kernel writes first */
#define E820_AT         0xA000u                 /* kernel/mem.h */
#define E820_MAGIC      0x30323845u
#define E820_KEEP       120                     /* the kernel holds 128 and splits a few itself */
#define LAPIC           0xFEE00000u
#define ITSSPRC         0xFDC43300u             /* 300-series PCH, ITSS power reduction control: bit 2 = 8254 clock off */
#define TEAL            0x0E4F52u

#pragma GCC visibility push(hidden)
extern void efi_go(void *), efi_drain(void), efi_eoi(void);
extern char efi_go_end[];
#pragma GCC visibility pop

struct e820 { uint64_t base, len; uint32_t type, attr; };
struct copy { uint64_t to, from, bytes; };
struct go {
    uint64_t cr3, stack;
    uint16_t gdt_limit; uint8_t gdt_base[8], pad[6];
    uint64_t ungate, hpet;
    struct copy copy[8];
};
_Static_assert(offsetof(struct go, ungate) == 32 && offsetof(struct go, copy) == 48, "start.asm's offsets");

/* our memory, below 4 GiB: what is still needed once the firmware is gone */
struct block {
    uint64_t pml4[512], pdpt[512], pd[4][512];
    uint8_t  code[4096];
    uint8_t  stack[8192];
    uint8_t  ebda[4096];                        /* the RSDP's copy, and an RSDT when there is none */
    uint8_t  e820[4096];
    uint64_t idt[256][2];
    uint64_t gdt[4];
    struct go go;
    struct bootinfo bi;
    uint8_t  one;
    uint16_t ebda_seg;
    struct e820 work[2048];
    uint8_t  map[128 * 1024] __attribute__((aligned(16)));
    uint8_t  sect[17 * 512] __attribute__((aligned(4096)));
};

static struct efi_system_table *st;
static struct efi_boot_services *bs;
static struct block *b;
static uint8_t *kbuf;
static uint32_t ksize;

/* ---------------------------------------------------------------- small things */
void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile ("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void *memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile ("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
static int same(const void *a, const void *c, size_t n)
{
    const uint8_t *x = a, *y = c;
    while (n--) if (*x++ != *y++) return 0;
    return 1;
}
static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static void outb(uint16_t p, uint8_t v) { __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(p)); }
static uint8_t inb(uint16_t p) { uint8_t v; __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static void outl(uint16_t p, uint32_t v) { __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"(p)); }
static uint32_t inl(uint16_t p) { uint32_t v; __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static uint64_t rdtsc(void) { uint32_t l, h; __asm__ volatile ("rdtsc" : "=a"(l), "=d"(h)); return (uint64_t)h << 32 | l; }
static uint64_t rdmsr(uint32_t m) { uint32_t l, h; __asm__ volatile ("rdmsr" : "=a"(l), "=d"(h) : "c"(m)); return (uint64_t)h << 32 | l; }

/* text on the firmware's console: %s, %u, %x (8 digits), %c */
static void put(char c)
{
    char16 w[3] = { (char16)c, 0, 0 };
    if (c == '\n') { w[0] = '\r'; w[1] = '\n'; }
    if (st->con_out) st->con_out->output_string(st->con_out, w);
}
static void vsay(const char *f, __builtin_va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') { put(*f); continue; }
        f++;
        if (*f == 's') { for (const char *s = __builtin_va_arg(ap, const char *); *s; s++) put(*s); }
        else if (*f == 'c') put((char)__builtin_va_arg(ap, int));
        else {
            uint32_t v = __builtin_va_arg(ap, uint32_t), base = *f == 'x' ? 16 : 10;
            char t[12];
            int n = 0;
            do { t[n++] = "0123456789abcdef"[v % base]; v /= base; } while (v || (base == 16 && n < 8));
            while (n) put(t[--n]);
        }
    }
}
static void say(const char *f, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, f); vsay(f, ap); __builtin_va_end(ap);
}
/* the reason it cannot, long enough to be read; the caller returns to the menu */
static efi_status stop(const char *f, ...)
{
    __builtin_va_list ap;
    say("\nDeviOS cannot start: ");
    __builtin_va_start(ap, f); vsay(f, ap); __builtin_va_end(ap);
    say("\nBack to the start menu in 30 seconds.\n");
    bs->stall(30 * 1000000ull);
    return EFI_LOAD_ERROR;
}

static uint8_t *pages_low(uint64_t bytes)       /* between 256 MiB and 4 GiB, zeroed, or 0 */
{
    uint64_t a = 0xFFFFFFFFu;
    if (bs->allocate_pages(EFI_ALLOC_MAX_ADDRESS, EFI_MT_LOADER_CODE, (bytes + 4095) / 4096, &a) || a < HIGH_MIN) return 0;
    memset((void *)a, 0, (bytes + 4095) & ~4095ull);
    return (uint8_t *)a;
}

/* ---------------------------------------------------------------- the screen */
static const char *screen(void)
{
    static const struct efi_guid gg = GUID_GOP;
    struct efi_gop *g = 0;
    if (bs->locate_protocol(&gg, 0, (void **)&g) || !g || !g->mode) return "the firmware offers no picture (no GOP)";
    uint32_t best = 0xFFFFFFFFu, area = 0;
    for (uint32_t m = 0; m < g->mode->max; m++) {
        struct efi_gop_info *i;
        uint64_t n;
        if (g->query(g, m, &n, &i) || i->format != 1 || i->width > 1920 || i->height > 1080) continue;
        uint32_t a = i->width * i->height;
        if (a > area || (a == area && m == g->mode->mode)) { area = a; best = m; }
    }
    if (best == 0xFFFFFFFFu) return "the firmware has no 32-bit picture up to 1920x1080";
    if (best != g->mode->mode && g->set(g, best)) return "the firmware cannot switch the screen's mode";
    struct efi_gop_info *i = g->mode->info;
    if (g->mode->fb_base >= 0x100000000ull || i->scan_line * 4 > 0xFFFF) return "the picture's memory is above 4 GB";
    b->bi.lfb = (uint32_t)g->mode->fb_base;
    b->bi.width = (uint16_t)i->width;
    b->bi.height = (uint16_t)i->height;
    b->bi.pitch = (uint16_t)(i->scan_line * 4);
    b->bi.mode = (uint16_t)best;
    b->bi.flags |= BI_VBE;
    return 0;
}
static void teal(void)
{
    for (uint32_t y = 0; y < b->bi.height; y++) {
        volatile uint32_t *p = (volatile uint32_t *)((uint64_t)b->bi.lfb + (uint64_t)y * b->bi.pitch);
        for (uint32_t x = 0; x < b->bi.width; x++) p[x] = TEAL;
    }
}

/* ---------------------------------------------------------------- the drive */
static struct efi_block_io *disk;

static int disk_read(struct efi_block_io *d, uint32_t lba, uint32_t n, void *to)
{
    return d->read(d, d->media->id, lba, (uint64_t)n * 512, to) ? -1 : 0;
}
/* DeviOS's boot area on this drive?  Its signature, or 0.  Leaves LBA 0-16 in b->sect. */
static uint32_t boot_area(struct efi_block_io *d)
{
    struct efi_block_media *m = d->media;
    const uint8_t *s = b->sect;
    if (m->logical_partition || !m->present || m->block_size != 512 || m->last_block < BOOTSLOT_PART_MIN) return 0;
    if (disk_read(d, 0, 17, b->sect)) return 0;
    if (s[510] != 0x55 || s[511] != 0xAA || !s[446 + 4]) return 0;
    if (!same(s + 17 * 512 - 24, "DVSLOTS1NETONCE1KMAX", 20)) return 0;
    for (int i = 0; i < 4; i++)
        if (s[446 + 16 * i + 4] && rd32(s + 446 + 16 * i + 8) < BOOTSLOT_PART_MIN) return 0;
    return rd32(s + 440);
}
/* "disk=1a2b3c4d" in the menu entry's options, or 0 */
static uint32_t wanted_disk(const struct efi_loaded_image *li)
{
    const char16 *o = li->options;
    uint32_t n = li->options_size / 2, v = 0;
    for (uint32_t i = 0; o && i + 5 < n; i++) {
        if (o[i] != 'd' || o[i + 1] != 'i' || o[i + 2] != 's' || o[i + 3] != 'k' || o[i + 4] != '=') continue;
        for (i += 5; i < n; i++) {
            uint32_t c = o[i] | 0x20;
            if (c >= '0' && c <= '9') v = v << 4 | (c - '0');
            else if (c >= 'a' && c <= 'f') v = v << 4 | (c - 'a' + 10);
            else break;
        }
        return v;
    }
    return 0;
}
/* a firmware that starts quickly brings up only the drive it starts from: the other SATA controllers now, too */
static void wake_drives(void)
{
    static const struct efi_guid pg = GUID_PCI_IO;
    efi_handle *h = (efi_handle *)b->map;
    uint64_t size = sizeof b->map;
    if (bs->locate_handle(EFI_LOCATE_BY_PROTOCOL, &pg, 0, &size, h)) return;
    for (uint64_t i = 0; i < size / sizeof *h; i++) {
        struct efi_pci_io *p;
        uint32_t cls = 0;
        if (bs->handle_protocol(h[i], &pg, (void **)&p) || !p || p->cfg_read(p, 2, 8, 1, &cls)) continue;
        if (cls >> 24 == 0x01 && (cls >> 16 & 0xFF) != 0x08) bs->connect_controller(h[i], 0, 0, 1);      /* storage, not NVMe */
    }
}
static uint32_t look(uint32_t want, uint32_t *drives)
{
    static const struct efi_guid bg = GUID_BLOCK_IO;
    efi_handle *h = (efi_handle *)b->map;
    uint64_t size = sizeof b->map;
    uint32_t found = 0;
    *drives = 0;
    if (bs->locate_handle(EFI_LOCATE_BY_PROTOCOL, &bg, 0, &size, h)) return 0;
    for (uint64_t i = 0; i < size / sizeof *h; i++) {
        struct efi_block_io *d;
        if (bs->handle_protocol(h[i], &bg, (void **)&d) || !d || !d->media) continue;
        if (!d->media->logical_partition && d->media->present) ++*drives;
        uint32_t sig = boot_area(d);
        if (!sig || (want && sig != want)) continue;
        say("DeviOS's drive: %x, %u GB\n", sig, (uint32_t)((d->media->last_block + 1) / 1953125));
        disk = d;
        b->bi.disk_sig = sig;
        found++;
    }
    return found;
}
static efi_status find_disk(uint32_t want)
{
    uint32_t drives, found;
    wake_drives();
    found = look(want, &drives);
    if (found == 1) { b->bi.flags |= BI_DISKBOOT; return 0; }
    if (found) return stop("there are %u DeviOS drives. Name one in the menu entry: options disk=<number>", found);
    if (want) return stop("the menu entry asks for the DeviOS drive %x, and none of the %u drives is it", want, drives);
    return stop("none of the %u drives the firmware shows holds an installed DeviOS", drives);
}

/* ---------------------------------------------------------------- the kernel slot (anim.asm: slots, sl_put, sl_loaderr) */
static uint32_t slots_sum(void)
{
    uint32_t s = 0;
    for (int i = 0; i < BOOTSLOT_BLOCK_LEN; i += 4) s += rd32(b->sect + BOOTSLOT_BLOCK_OFF + i);
    return s;
}
/* the boot-control sector into b->sect; 1 when it holds a valid slots block of this drive */
static int slots_read(void)
{
    return !disk_read(disk, BOOTSLOT_CTL_LBA, 1, b->sect) && same(b->sect + 32, "DVSLOTS1", 8) &&
           rd32(b->sect + 40) == b->bi.disk_sig && !slots_sum();
}
/* a new state, written and read back */
static int slots_put(uint32_t state)
{
    wr32(b->sect + 52, state);
    wr32(b->sect + 96, rd32(b->sect + 96) + 1);
    wr32(b->sect + 124, 0);
    wr32(b->sect + 124, 0u - slots_sum());
    if (disk->write(disk, disk->media->id, BOOTSLOT_CTL_LBA, 512, b->sect) || disk->flush(disk)) return 0;
    wr32(b->sect + 52, 0xFFFFFFFFu);
    return slots_read() && rd32(b->sect + 52) == state;
}
static int load(uint32_t slot)
{
    uint32_t lba = slot ? BOOTSLOT_LBA_B : BOOTSLOT_LBA_A;
    if (disk_read(disk, lba, 1, kbuf)) return -1;
    uint32_t end = rd32(kbuf + 8);
    if (rd32(kbuf + 4) != KERNEL_MAGIC || end <= KERNEL_ADDR || end - KERNEL_ADDR > KERNEL_MAX) return -2;
    ksize = end - KERNEL_ADDR;
    for (uint32_t at = 0, n = (ksize + 511) / 512; at < n; at += 1024)
        if (disk_read(disk, lba + at, n - at < 1024 ? n - at : 1024, kbuf + at * 512)) return -1;
    return 0;
}
static efi_status kernel(void)
{
    uint32_t slot = 0, how = BOOTSLOT_BOOT_PLAIN, active = 0;
    if (slots_read()) {
        uint32_t state = rd32(b->sect + 52), try_slot = rd32(b->sect + 48);
        active = rd32(b->sect + 44);
        if (active > 1) goto plain;
        if (!rd32(b->sect + 56 + 4 * active)) active = 0;
        slot = active;
        how = BOOTSLOT_BOOT_ACTIVE;
        if (state == BOOTSLOT_ST_TRYING) {
            how = BOOTSLOT_BOOT_FAILED;
            slots_put(BOOTSLOT_ST_FAILED);
        } else if (state == BOOTSLOT_ST_ARMED && try_slot <= 1 && rd32(b->sect + 56 + 4 * try_slot)) {
            how = BOOTSLOT_BOOT_NOWRITE;
            if (slots_put(BOOTSLOT_ST_TRYING)) { how = BOOTSLOT_BOOT_TRY; slot = try_slot; }
        }
    }
plain:;
    int e = load(slot);
    if (e && how == BOOTSLOT_BOOT_TRY) {
        if (slots_read()) slots_put(BOOTSLOT_ST_FAILED);
        how = BOOTSLOT_BOOT_LOADERR;
        slot = active;
        e = load(slot);
    }
    if (e) return stop(e == -1 ? "slot %c of its drive cannot be read" : "there is no kernel in slot %c of its drive", 'A' + slot);
    say("Kernel slot %c%s, %u KB\n", 'A' + slot, how == BOOTSLOT_BOOT_TRY ? ", tried once" :
        how == BOOTSLOT_BOOT_FAILED ? " (the last try failed)" : how == BOOTSLOT_BOOT_NOWRITE ? " (a try could not be noted)" :
        how == BOOTSLOT_BOOT_LOADERR ? " (the try cannot be loaded)" : "", ksize / 1024);
    b->bi.flags |= BI_SLOT;
    b->bi.slot = slot;
    b->bi.slot_boot = how;
    return 0;
}

#include "ram.c"

/* ---------------------------------------------------------------- memory */
static uint32_t e820_type(const struct efi_mem_desc *d)
{
    switch (d->type) {
    case EFI_MT_LOADER_CODE: case EFI_MT_LOADER_DATA: case EFI_MT_BS_CODE: case EFI_MT_BS_DATA: case EFI_MT_CONVENTIONAL:
        return d->attr & 8 ? 1 : 2;             /* usable when it can be cached (write-back) */
    case EFI_MT_ACPI_RECLAIM: return 3;
    case EFI_MT_ACPI_NVS: return 4;
    }
    return 2;
}
static int merge(struct e820 *w, int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!w[i].len) continue;
        if (k && w[k - 1].type == w[i].type && w[k - 1].base + w[k - 1].len == w[i].base) w[k - 1].len += w[i].len;
        else w[k++] = w[i];
    }
    return k;
}
static int is_free(const struct e820 *w, int n, uint64_t from, uint64_t to)
{
    for (int i = 0; i < n; i++)
        if (w[i].type == 1 && w[i].base <= from && w[i].base + w[i].len >= to) return 1;
    return 0;
}
/* the firmware's map (size bytes in b->map) as the kernel's E820 block, with a page below 640 KB kept for the RSDP
 * (where the kernel looks for it: the "EBDA" that the word at 0x40E names) */
static const char *memory(uint64_t size, uint64_t dsize)
{
    struct e820 *w = b->work;
    int n = 0;
    for (uint64_t o = 0; o + dsize <= size; o += dsize) {
        const struct efi_mem_desc *d = (const struct efi_mem_desc *)(b->map + o);
        if (n >= 2000) return "the firmware's memory map has too many parts";
        struct e820 e = { d->phys, d->pages << 12, e820_type(d), 1 };
        int i = n++;
        for (; i && w[i - 1].base > e.base; i--) w[i] = w[i - 1];
        w[i] = e;
    }
    n = merge(w, n);
    if (!is_free(w, n, 0x1000, 0xB000)) return "the memory below 44 KB is not free";
    if (!is_free(w, n, KERNEL_ADDR, KERNEL_ADDR + (ksize ? ksize : 0x100000)) ||
        !is_free(w, n, KERNEL_BSS, KERNEL_BSS + KERNEL_BSS_ROOM)) return "the memory the kernel needs (1 MB, 32 to 96 MB) is not free";
    int at = -1;
    for (int i = 0; i < n && w[i].base < 0xA0000; i++) {
        uint64_t end = w[i].base + w[i].len;
        if (w[i].type == 1 && end <= 0xA0000 && end >= 0x81000 && w[i].len >= 0x1000) at = i;
    }
    if (at < 0) return "there is no free memory between 512 and 640 KB";
    uint64_t page = w[at].base + w[at].len - 0x1000;
    b->ebda_seg = (uint16_t)(page >> 4);
    for (int i = n++; i > at + 1; i--) w[i] = w[i - 1];
    w[at].len -= 0x1000;
    w[at + 1] = (struct e820){ page, 0x1000, 2, 1 };
    n = merge(w, n);
    while (n > E820_KEEP) {                     /* too many parts: the smallest free one is given up */
        int s = -1;
        for (int i = 0; i < n; i++) if (w[i].type == 1 && (s < 0 || w[i].len < w[s].len)) s = i;
        if (s < 0) return "the firmware's memory map has too many parts";
        w[s].type = 2;
        n = merge(w, n);
    }
    wr32(b->e820, (uint32_t)n);
    wr32(b->e820 + 4, E820_MAGIC);
    memcpy(b->e820 + 8, w, (size_t)n * sizeof *w);
    return 0;
}
static efi_status memory_map(uint64_t *size, uint64_t *key, uint64_t *dsize)
{
    uint32_t ver;
    *size = sizeof b->map;
    return bs->get_memory_map(size, b->map, key, dsize, &ver);
}

/* ---------------------------------------------------------------- ACPI */
static uint8_t sum(const uint8_t *p, uint32_t n) { uint8_t s = 0; while (n--) s = (uint8_t)(s + *p++); return s; }
static int table_ok(uint64_t a, const char *sig)
{
    const uint8_t *p = (const uint8_t *)a;
    return a && a < 0x100000000ull && same(p, sig, 4) && rd32(p + 4) >= 36 && rd32(p + 4) < 0x100000 && !sum(p, rd32(p + 4));
}
/* the RSDP's copy for the page the kernel looks into.  smp.c reads only the RSDT: made from the XSDT when the
 * firmware has none (at +0x100 of the page, set for that page in acpi_place). */
static const char *acpi(void)
{
    static const struct efi_guid g2 = GUID_ACPI20, g1 = GUID_ACPI10;
    const uint8_t *r = 0;
    for (uint64_t i = 0; i < st->ntables; i++) if (same(&st->tables[i].guid, &g2, 16)) r = st->tables[i].table;
    for (uint64_t i = 0; !r && i < st->ntables; i++) if (same(&st->tables[i].guid, &g1, 16)) r = st->tables[i].table;
    if (!r || !same(r, "RSD PTR ", 8) || sum(r, 20)) return "the firmware has no ACPI tables";
    memcpy(b->ebda, r, r[15] >= 2 ? 36 : 20);
    if (table_ok(rd32(r + 16), "RSDT")) return 0;
    uint64_t x = r[15] >= 2 ? rd64(r + 24) : 0;
    if (!table_ok(x, "XSDT")) return "the firmware's ACPI tables are damaged";
    uint8_t *t = b->ebda + 0x100;
    uint32_t n = 36;
    memcpy(t, (const void *)x, 36);
    t[0] = 'R'; t[8] = 1;
    for (uint32_t o = 36; o + 8 <= rd32((const uint8_t *)x + 4) && n < 0xE00; o += 8) {
        uint64_t a = rd64((const uint8_t *)x + o);
        if (a && a < 0x100000000ull) { wr32(t + n, (uint32_t)a); n += 4; }
    }
    wr32(t + 4, n);
    t[9] = 0;
    t[9] = (uint8_t)-sum(t, n);
    return 0;
}
static uint64_t dmar, facp;                              /* the DMAR table, see vtd_off; the FADT, see ocwdt */
/* the HPET's registers, or 0 */
static uint64_t hpet(void)                               /* finds the DMAR table on its way */
{
    uint64_t found = 0;
    const uint8_t *t = b->ebda[0x100] ? b->ebda + 0x100 : (const uint8_t *)(uint64_t)rd32(b->ebda + 16);
    for (uint32_t o = 36; o + 4 <= rd32(t + 4); o += 4) {
        uint64_t a = rd32(t + o);
        if (table_ok(a, "DMAR")) dmar = a;
        if (table_ok(a, "FACP")) facp = a;
        if (!table_ok(a, "HPET")) continue;
        a = rd64((const uint8_t *)a + 44);
        if (a < 0x100000000ull && !((const uint8_t *)(uint64_t)rd32(t + o))[40]) found = a;
    }
    return found;
}
static void acpi_place(void)
{
    uint8_t *r = b->ebda;
    if (r[0x100]) wr32(r + 16, ((uint32_t)b->ebda_seg << 4) + 0x100);
    r[8] = 0;
    r[8] = (uint8_t)-sum(r, 20);
    if (r[15] >= 2) { r[32] = 0; r[32] = (uint8_t)-sum(r, 36); }
}

/* ---------------------------------------------------------------- VT-d
 * The firmware may leave Intel's DMA protection on (translation with its own tables, or the protected memory regions):
 * then no device reaches memory any more, the kernel's drives, USB and network stay silent.  The kernel has no driver
 * for it and wants devices to use physical addresses, so (as a precaution: the test PC's had both off) every unit in the DMAR table is switched off,
 * interrupt remapping and queued invalidation too (Linux without intel_iommu=on does the same).  Called when the firmware is gone. */
enum { GCMD = 0x18, GSTS = 0x1C, PMEN = 0x64, TE = 1 << 31, IRE = 1 << 25, QIE = 1 << 26, ONCE = 0x96FFFFFF };
static uint64_t tsc_ms;                                  /* TSC ticks in a millisecond, by the firmware's clock */
static uint32_t mm(uint64_t a) { return *(volatile uint32_t *)a; }
static void mw(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static uint64_t dmar_unit(uint32_t *o)                   /* the next unit's registers, 0: no more */
{
    const uint8_t *t = (const uint8_t *)dmar;
    while (t && *o + 16 <= rd32(t + 4)) {
        const uint8_t *e = t + *o;
        uint32_t n = e[2] | e[3] << 8, type = e[0] | e[1] << 8;
        if (n < 4) return 0;
        *o += n;
        if (!type && rd64(e + 8) < 0x100000000ull) return rd64(e + 8);
    }
    return 0;
}
static void gone(uint64_t reg, uint32_t bit)
{
    for (uint64_t t = rdtsc(); (mm(reg) & bit) && rdtsc() - t < 100 * tsc_ms; ) { }
}
static void vtd_off(void)
{
    static const uint32_t bits[3] = { (uint32_t)TE, IRE, QIE };
    uint32_t o = 48;
    for (uint64_t u; (u = dmar_unit(&o)); ) {
        if (mm(u + GSTS) == 0xFFFFFFFF) continue;
        for (int i = 0; i < 3; i++) {
            if (!(mm(u + GSTS) & bits[i])) continue;
            mw(u + GCMD, mm(u + GSTS) & ONCE & ~bits[i]);
            gone(u + GSTS, bits[i]);
        }
        if (mm(u + 8) & 0x60 && mm(u + PMEN) & (uint32_t)TE) { mw(u + PMEN, 0); gone(u + PMEN, 1); }
    }
}
#ifdef TEST_DMAR                                         /* a firmware that leaves it on, with tables that allow nothing */
static uint64_t none;
static void vtd_on(void)
{
    uint32_t o = 48;
    for (uint64_t u; (u = dmar_unit(&o)); ) {
        *(volatile uint64_t *)(u + 0x20) = none;
        mw(u + GCMD, 1 << 30);
        for (uint64_t t = rdtsc(); !(mm(u + GSTS) & 1 << 30) && rdtsc() - t < 100 * tsc_ms; ) { }
        mw(u + GCMD, (uint32_t)TE);
        for (uint64_t t = rdtsc(); !(mm(u + GSTS) & (uint32_t)TE) && rdtsc() - t < 100 * tsc_ms; ) { }
    }
}
#endif
/* ---------------------------------------------------------------- the timer Linux leaves running
 * systemd arms the computer's watchdog when it restarts (RebootWatchdogSec, 10 minutes).  Intel's is a register beside
 * the power management's: bit 14 on, bit 12 locked (Linux, drivers/watchdog/intel_oc_wdt.c).  On the test PC the
 * restart itself stops it (seen 600 s set, bit 14 clear); only a firmware that leaves it running needs this. */
enum { OCWDT = 0x54, OCWDT_EN = 1 << 14, OCWDT_LCK = 1 << 12 };
static uint32_t pci_id(uint32_t dev, uint32_t fn);
static uint16_t ocwdt(void)                              /* its I/O port, 0: not a chipset it is known of */
{
    uint32_t lpc = pci_id(31, 0), pm = facp ? rd32((const uint8_t *)facp + 56) : 0;
    return (lpc & 0xFFFF) == 0x8086 && lpc >> 20 == 0xA30 && pm && pm < 0xFF00 && !(pm & 0x7F) ? (uint16_t)(pm + OCWDT) : 0;
}
static void ocwdt_off(void)
{
    uint16_t p = ocwdt();
    if (p && inl(p) != 0xFFFFFFFF && (inl(p) & (OCWDT_EN | OCWDT_LCK)) == OCWDT_EN) outl(p, inl(p) & ~(uint32_t)OCWDT_EN);
}
/* what the first real starts need to be understood: one line of text on DeviOS's own drive, LBA 65500 (inside the boot
 * area, used by nothing), read from Linux with dd */
static void note(void)
{
    char *p = (char *)b->sect;
    static const char hex[] = "0123456789abcdef";
    uint32_t o = 48, v[24];
    int n = 0;
    for (int i = 0; i < 512; i++) p[i] = 0;
    v[n++] = (uint32_t)tsc_ms;
    v[n++] = (uint32_t)b->go.ungate;
    for (uint64_t u; n < 20 && (u = dmar_unit(&o)); ) { v[n++] = (uint32_t)u; v[n++] = mm(u + GSTS); v[n++] = mm(u + PMEN); }
    v[n++] = ocwdt() ? inl(ocwdt()) : 0;
    static const char head[] = "DVLOADER tsc/ms, 8254 gate, for each VT-d unit base status protected, the shutdown timer: ";
    memcpy(p, head, sizeof head - 1);
    p += sizeof head - 1;
    for (int i = 0; i < n; i++) { for (int k = 28; k >= 0; k -= 4) *p++ = hex[v[i] >> k & 15]; *p++ = ' '; }
    *p = '\n';
    if (!disk->media->read_only) { disk->write(disk, disk->media->id, 65500, 512, b->sect); disk->flush(disk); }
}

/* ---------------------------------------------------------------- the processor and its timer */
static const char *cpu(void)
{
    uint64_t base = rdmsr(0x1B), cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & (1u << 12)) return "the firmware uses 5-level page tables";
    if ((base & 0xFFFFFF000ull) != LAPIC || !(base & 0x800)) return "the local APIC is not where it belongs";
    if (base & 0x400) return "the firmware left the processor in x2APIC mode (switch x2APIC off in its setup)";
    return 0;
}
/* channel 2 of the 8254, 5 ms, as kernel/clock.c measures with it */
static int pit_counts(void)
{
    uint8_t was = inb(0x61);
    outb(0x61, (uint8_t)((was & ~2) | 1));
    outb(0x43, 0xB0);
    outb(0x42, 5966 & 0xFF);
    outb(0x42, 5966 >> 8);
    uint64_t t = rdtsc();
    int ok;
    while (!(ok = (inb(0x61) & 0x20) != 0) && rdtsc() - t < (1ull << 28)) { }
    outb(0x61, was);
    return ok;
}
static uint32_t pci_id(uint32_t dev, uint32_t fn)
{
    outl(0xCF8, 0x80000000u | dev << 11 | fn << 8);
    return inl(0xCFC);
}
static void timer(void)
{
    uint64_t t = rdtsc();
    bs->stall(20000);
    tsc_ms = (rdtsc() - t) / 20;
    if (pit_counts()) return;
    uint32_t lpc = pci_id(31, 0);
    if ((lpc & 0xFFFF) == 0x8086 && lpc >> 20 == 0xA30) {
        say("The 8254 timer stands still: switching its clock on\n");
        b->go.ungate = ITSSPRC;
    } else say("The 8254 timer stands still (bridge %x): the clock will be wrong\n", lpc);
}
/* 1000 wake-ups a second from the processor's own timer.  The kernel sleeps in hlt and counts on the 8254's interrupt 0
 * to wake it, but Intel's 300 series can gate that timer: "the 8254 registers can still be programmed as normal, but
 * there are no IRQ0 timer interrupts" (Linux, arch/x86/kernel/apic/apic.c, apic_needs_pit).  Whether the test PC's does
 * was never seen: its first starts failed for another reason (ahci.c, PxSERR).  Vector 0x40 is the kernel's wake-up (smp.c IPI_WAKE,
 * pm.asm ipi_stub: nothing but the APIC's EOI), and the kernel leaves CPU 0's timer as it finds it. */
static void tick(volatile uint32_t *l)
{
    uint32_t n;
    if (!tsc_ms) return;
    l[0x3E0 / 4] = 3;                                    /* divide by 16 */
    l[0x320 / 4] = 0x10040;                              /* masked: measure */
    l[0x380 / 4] = 0xFFFFFFFF;
    for (uint64_t t = rdtsc(); rdtsc() - t < 5 * tsc_ms; ) { }
    n = (0xFFFFFFFF - l[0x390 / 4]) / 5;
    l[0x380 / 4] = 0;
    if (n < 50) return;                                  /* no timer that counts */
    l[0x320 / 4] = 0x20040;                              /* periodic */
    l[0x380 / 4] = n;
}
/* the local APIC as a BIOS leaves it: the firmware's timer off, the 8259 through LINT0, NMI on LINT1 */
static void lapic(void)
{
    volatile uint32_t *l = (volatile uint32_t *)(uint64_t)LAPIC;
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) idtr = { sizeof b->idt - 1, (uint64_t)b->idt };
    uint64_t h = (uint64_t)efi_eoi;
    uint16_t cs;
    __asm__ volatile ("cli; mov %%cs, %0" : "=r"(cs));
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
    for (int i = 0; i < 256; i++) {
        b->idt[i][0] = (h & 0xFFFF) | (uint64_t)cs << 16 | 0x8E0000000000ull | (h >> 16 & 0xFFFF) << 48;
        b->idt[i][1] = h >> 32;
    }
    __asm__ volatile ("lidt %0" : : "m"(idtr));
    l[0x320 / 4] = 0x10000;
    l[0x380 / 4] = 0;
    l[0x340 / 4] = 0x10000;
    l[0x370 / 4] = 0x10000;
    l[0x350 / 4] = 0x10000;
    l[0x0F0 / 4] = 0x1FF;
    l[0x080 / 4] = 0;
    efi_drain();
    l[0x350 / 4] = 0x700;
    l[0x360 / 4] = 0x400;
    tick(l);
}

/* ---------------------------------------------------------------- the hand-over */
static void prepare(void)
{
    b->pml4[0] = (uint64_t)b->pdpt | 3;
    for (int i = 0; i < 4; i++) b->pdpt[i] = (uint64_t)b->pd[i] | 3;
    for (uint64_t i = 0; i < 2048; i++) b->pd[i >> 9][i & 511] = i << 21 | 0x83;
    b->gdt[1] = 0x00AF9A000000FFFFull;
    b->gdt[2] = 0x00CF92000000FFFFull;
    b->gdt[3] = 0x00CF9A000000FFFFull;
    b->go.cr3 = (uint64_t)b->pml4;
    b->go.hpet = hpet();
    b->go.stack = (uint64_t)b->stack + sizeof b->stack - 16;
    b->go.gdt_limit = sizeof b->gdt - 1;
    uint64_t g = (uint64_t)b->gdt;
    memcpy(b->go.gdt_base, &g, 8);
    memcpy(b->code, (const void *)efi_go, (size_t)((char *)efi_go_end - (char *)efi_go));
    b->bi.magic = BOOTINFO_MAGIC;
    b->one = 1;
}
static void copies(void)
{
    struct copy *c = b->go.copy;
    *c++ = (struct copy){ KERNEL_ADDR, (uint64_t)kbuf, ksize };
    *c++ = (struct copy){ 0x40E, (uint64_t)&b->ebda_seg, 2 };
    *c++ = (struct copy){ 0x510, (uint64_t)&b->one, 1 };
    *c++ = (struct copy){ BOOTINFO_ADDR, (uint64_t)&b->bi, sizeof b->bi };
    *c++ = (struct copy){ E820_AT, (uint64_t)b->e820, sizeof b->e820 };
    *c++ = (struct copy){ (uint64_t)b->ebda_seg << 4, (uint64_t)b->ebda, sizeof b->ebda };
    c->to = ~0ull;
}

efi_status EFIAPI efi_main(efi_handle image, struct efi_system_table *table);
efi_status EFIAPI efi_main(efi_handle image, struct efi_system_table *table)
{
    static const struct efi_guid lg = GUID_LOADED_IMAGE;
    struct efi_loaded_image *li = 0;
    char16 path[128] = { 0 };
    int ram = 0;                                          /* all from one file, no drive (ram.c) */
    uint64_t size, key, dsize;
    const char *why;
    efi_status e;

    st = table;
    bs = table->bs;
    bs->set_watchdog_timer(0, 0, 0, 0);
    b = (struct block *)pages_low(sizeof *b);
    kbuf = pages_low(KERNEL_MAX);
    if (!b || !kbuf) return stop("no free memory between 256 MB and 4 GB");
    if ((why = screen())) return stop("%s", why);
    say("\nDeviOS\n%ux%u\n", (uint32_t)b->bi.width, (uint32_t)b->bi.height);
    if ((why = cpu()) || (why = acpi())) return stop("%s", why);
    if (bs->handle_protocol(image, &lg, (void **)&li)) li = 0;
    ram = li && ram_path(li, path, 128);
    if ((e = ram ? ram_start(li, path) : find_disk(li ? wanted_disk(li) : 0))) return e;
    if (memory_map(&size, &key, &dsize)) return stop("the firmware gives no memory map");
    if ((why = memory(size, dsize))) return stop("%s", why);
    timer();
    prepare();
    if (!ram) note();
#ifdef TEST_DMAR
    none = (uint64_t)pages_low(4096);
    for (int i = 0; i < 512; i++) ((uint64_t *)none)[i] = 0;
#endif
    /* from here on only the drive can fail: a slot's one try is not lost to anything above */
    if (!ram && (e = kernel())) return e;
    teal();
    for (int i = 0; ; i++) {
        if (memory_map(&size, &key, &dsize)) return stop("the firmware gives no memory map");
        if ((why = memory(size, dsize))) return stop("%s", why);
        if (!bs->exit_boot_services(image, key)) break;
        if (i == 3) return stop("the firmware does not hand over the computer (ExitBootServices)");
    }
#ifdef TEST_DMAR
    vtd_on();
#endif
#if !defined TEST_DMAR || TEST_DMAR > 1
    vtd_off();
#endif
    ocwdt_off();
    acpi_place();
    copies();
    lapic();
    ((void (*)(void *))(uint64_t)b->code)(&b->go);
    for (;;) { }
}
