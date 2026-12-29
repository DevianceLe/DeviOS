/* mem.c -- physical memory for the long-mode kernel.
 *
 * 1. The E820 map: stage 2 (anim.asm) leaves the BIOS's map at E820_BLOCK;
 *    it is copied here before anything can overwrite it.  Without one, the
 *    CMOS sizes stand in.
 * 2. Paging: everything is identity-mapped.  [0, max(top of RAM, 4 GiB)) gets
 *    2 MiB pages (1 GiB pages above 4 GiB when CPUID says the CPU has them),
 *    U/S=1 below 4 GiB so ring-3 programs can run anywhere there (no
 *    isolation yet), write-back RAM, the framebuffer write-combining (PAT
 *    index 1) and 0xFEC00000-4 GiB (IOAPIC, HPET, LAPIC, BIOS) uncached.
 *    The tables live in pm.asm's .bss (pt_start-pt_end), below 4 GiB because
 *    the APs load CR3 from 32-bit code.  No SMEP, SMAP or NX.
 * 3. Arenas: the low arena (kalloc) runs from __free_ram_start to the end of
 *    the E820 usable region holding it, below 4 GiB; the high arena
 *    (kalloc_big) is the RAM above 4 GiB.  Nothing here scans, zeroes or
 *    touches RAM beyond the few words of the high-RAM test, so a 16 GB guest
 *    stays small on the host. */
#include "mem.h"
#include "io.h"
#include "bootinfo.h"
#include "handover.h"     /* the handover record stays out of the arenas */
#include "crashrec.h"     /* the crash record's RAM stays out of them too */
#include "fbinfo.h"       /* image-root: a picture above 4 GiB */

#define PT_MAX_PD   64                  /* = PT_MAX_PD in pm.asm */
#define MIB2        0x200000u
#define GIB         0x40000000u
#define FOUR_GIB    ((uint64_t)1 << 32)
#define LOW_CAP     0xFFFFF000u         /* the low arena ends below 4 GiB */
#define LFB_SPAN    0x1000000u          /* 16 MiB of framebuffer mapped write-combining */
#define UC_START    0xFEC00000u         /* IOAPIC .. 4 GiB: uncached */

/* page-table entry bits */
#define PTE_P       0x001u
#define PTE_RW      0x002u
#define PTE_US      0x004u
#define PTE_PWT     0x008u
#define PTE_PCD     0x010u
#define PTE_PS      0x080u

/* The PAT, reprogrammed so index 1 is write-combining:
 *   0 WB, 1 WC, 2 UC-, 3 UC, 4 WB, 5 WT, 6 UC-, 7 UC.
 * A page picks its index with PAT:PCD:PWT, so WC = PWT and UC = PCD|PWT. */
#define MSR_PAT     0x277
#define PAT_LO      0x00070106u
#define PAT_HI      0x00070406u
#define PTE_WC      PTE_PWT
#define PTE_UC      (PTE_PWT | PTE_PCD)

struct e820_entry {
    uint64_t base;
    uint64_t len;
    uint32_t type;
    uint32_t attr;
};

extern char __free_ram_start[];         /* linker.ld */
extern uint64_t pt_pml4[];              /* pm.asm, page-aligned */
extern uint64_t pt_pdpt[];
extern uint64_t pt_pd[];                /* PT_MAX_PD directories of 512 entries */

static struct e820_entry e820[E820_MAX];
static int e820_n;
static uint32_t usable_mb;
static uint64_t ram_top;                /* end of the highest RAM entry */
static uint64_t mapped_top;             /* the identity map covers [0, mapped_top) */
static uint64_t lfb_base;

static uint64_t low_start, low_cur, low_end;
static uint64_t high_start, high_cur, high_end;

/* ------------------------------------------------------------ CPU helpers */
static void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    uint32_t ra, rb, rc, rd;
    __asm__ volatile ("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd) : "a"(leaf), "c"(0));
    *a = ra;
    *b = rb;
    *c = rc;
    *d = rd;
}

static void wrmsr(uint32_t msr, uint32_t lo, uint32_t hi)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static void write_cr3(uint64_t v)
{
    __asm__ volatile ("mov %0, %%cr3" : : "r"(v) : "memory");
}

static uint32_t cmos(uint32_t reg)
{
    outb(0x70, (uint8_t)reg);
    return inb(0x71);
}

void mem_cpu_init(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    if (d & (1u << 16)) {               /* the CPU has a PAT */
        wrmsr(MSR_PAT, PAT_LO, PAT_HI);
        write_cr3(read_cr3());          /* drop TLB entries cached with the old types */
    }
}

/* ------------------------------------------------------------ E820 */
static void e820_add(uint64_t base, uint64_t len, uint32_t type)
{
    if (e820_n >= E820_MAX || len == 0)
        return;
    e820[e820_n].base = base;
    e820[e820_n].len = len;
    e820[e820_n].type = type;
    e820[e820_n].attr = 1;
    e820_n++;
}

/* [b, b+l) is no longer usable (a core swap's handover record) */
static void e820_punch(uint64_t b, uint64_t l)
{
    uint64_t e = b + l;
    int n = e820_n;
    for (int i = 0; i < n; i++) {
        if (e820[i].type != E820_USABLE) continue;
        uint64_t s = e820[i].base, t = s + e820[i].len;
        if (t <= b || s >= e) continue;
        uint64_t lo = b > s ? b : s, hi = e < t ? e : t;
        if (lo > s) {
            e820[i].len = lo - s;
            e820_add(lo, hi - lo, 2);
        } else {
            e820[i].base = lo;
            e820[i].len = hi - lo;
            e820[i].type = 2;
        }
        if (hi < t) e820_add(hi, t - hi, E820_USABLE);
    }
}

static const char *e820_name(uint32_t type)
{
    switch (type) {
    case E820_USABLE: return "usable";
    case 2:           return "reserved";
    case E820_ACPI:   return "ACPI data";
    case E820_NVS:    return "ACPI NVS";
    case 5:           return "bad";
    default:          return "other";
    }
}

static void e820_load(void)
{
    const volatile uint32_t *hdr = (const volatile uint32_t *)(uintptr_t)E820_BLOCK;
    uint32_t n = hdr[0];
    if (hdr[1] == E820_MAGIC && n > 0 && n <= E820_MAX) {
        const volatile struct e820_entry *src =
            (const volatile struct e820_entry *)(uintptr_t)(E820_BLOCK + 8);
        for (uint32_t i = 0; i < n; i++)
            e820_add(src[i].base, src[i].len, src[i].type);
    } else {
        /* No E820 from the BIOS: the CMOS sizes (0x30/31 KB above 1 MB,
         * 0x34/35 64 KB above 16 MB, QEMU's 0x5B-5D 64 KB above 4 GB). */
        uint64_t ext = (uint64_t)(cmos(0x34) | cmos(0x35) << 8) << 16;
        uint64_t high = (uint64_t)(cmos(0x5B) | cmos(0x5C) << 8 | cmos(0x5D) << 16) << 16;
        dbg_print("mem: no E820 map from stage 2, using the CMOS sizes\n");
        e820_add(0, 0x9F000, E820_USABLE);
        if (ext)
            e820_add(0x100000, 0xF00000 + ext, E820_USABLE);
        else
            e820_add(0x100000, (uint64_t)(cmos(0x30) | cmos(0x31) << 8) << 10, E820_USABLE);
        if (high)
            e820_add(FOUR_GIB, high, E820_USABLE);
    }
    {
        uint64_t hb = 0, hl = 0;
        if (handover_reserved(&hb, &hl)) {
            e820_punch(hb, hl);
            dbg_print("mem: a core swap's handover record at ");
            dbg_hexn(hb);
            dbg_print(" is kept out of the arenas\n");
        }
    }
    for (int i = 0; i < e820_n; i++) {     /* the crash record's RAM, when RAM is there */
        if (e820[i].type == E820_USABLE && e820[i].base <= CR_RAM_BASE &&
            e820[i].base + e820[i].len >= CR_RAM_BASE + CR_RAM_LEN) {
            e820_punch(CR_RAM_BASE, CR_RAM_LEN);
            crashrec_ram_reserve(CR_RAM_BASE);
            dbg_print("mem: the crash record's RAM at 4 GiB is kept out of the arenas\n");
            break;
        }
    }

    uint64_t usable = 0;
    for (int i = 0; i < e820_n; i++) {
        uint32_t t = e820[i].type;
        uint64_t end = e820[i].base + e820[i].len;
        if (t == E820_USABLE)
            usable += e820[i].len;
        if ((t == E820_USABLE || t == E820_ACPI || t == E820_NVS) && end > ram_top)
            ram_top = end;
    }
    usable_mb = (uint32_t)(usable >> 20);

    dbg_print("mem: e820 ");
    dbg_dec((uint32_t)e820_n);
    dbg_print(" entries, usable ");
    dbg_dec(usable_mb);
    dbg_print(" MB, top ");
    dbg_hexn(ram_top);
    dbg_print("\n");
    for (int i = 0; i < e820_n; i++) {
        dbg_print("mem:   ");
        dbg_hexn(e820[i].base);
        dbg_print("-");
        dbg_hexn(e820[i].base + e820[i].len);
        dbg_print(" ");
        dbg_print(e820_name(e820[i].type));
        dbg_print("\n");
    }
}

/* ------------------------------------------------------------ paging */

/* The framebuffer: the VBE mode's PhysBasePtr when stage 2 set one (real
 * hardware: see bootinfo.h), else BAR0 of the first PCI display controller
 * on bus 0 (class 0x03), as vga.c finds it, or QEMU's usual address. */
static uint64_t find_lfb(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_VBE))
        return bi->lfb;
    for (uint32_t dev = 0; dev < 32; dev++) {
        uint32_t a = 0x80000000u | dev << 11;
        outl(0xCF8, a);
        if (inl(0xCFC) == 0xFFFFFFFFu) continue;
        outl(0xCF8, a | 0x08);
        if ((inl(0xCFC) >> 24) != 0x03) continue;
        outl(0xCF8, a | 0x10);
        uint32_t bar = inl(0xCFC);
        if (!(bar & 1) && (bar & ~0xFu)) return bar & ~0xFu;
    }
    return 0xFD000000u;
}

static int has_1g_pages(void)
{
    uint32_t a, b, c, d;
    cpuid(0x80000000u, &a, &b, &c, &d);
    if (a < 0x80000001u) return 0;
    cpuid(0x80000001u, &a, &b, &c, &d);
    return (d >> 26) & 1;
}

/* the attribute bits of the 2 MiB page at a (below 4 GiB) */
static uint64_t page_bits(uint64_t a)
{
    uint64_t f = PTE_P | PTE_RW | PTE_PS | PTE_US;
    if (a >= UC_START)
        f |= PTE_UC;
    else if (a >= lfb_base && a < lfb_base + LFB_SPAN)
        f |= PTE_WC;
    return f;
}

/* image-root (fbinfo.h):  Identity-mapped like the rest, write-combining, for the kernel only: vga.c draws there, /dev/fb hands
 * its pages to the compositor.  The tables are this file's own; a 1 GiB page or a directory that is there already keeps what it
 * maps and only the picture's 2 MiB pages change.  Not mappable (it crosses a 512 GiB line, lies where the entry area is): the
 * kernel stays on devios.efi's stand-in below 4 GiB, without a picture. */
static uint64_t pt_fb_pdpt[512] __attribute__((aligned(4096)));
static uint64_t pt_fb_pd[2][512] __attribute__((aligned(4096)));
static uint64_t fb_high;

uint64_t mem_fb_high(void) { return fb_high; }

static void fb_map(void)
{
    const struct fb_info *f = fb_info();
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (!f) return;
    uint64_t start = f->base & ~(uint64_t)(MIB2 - 1), end = (f->base + (uint64_t)f->pitch * bi->height + MIB2 - 1) & ~(uint64_t)(MIB2 - 1);
    uint32_t p4 = (uint32_t)(start >> 39);
    if (p4 != (uint32_t)((end - 1) >> 39) || p4 >= 511 || ((end - 1) >> 30) - (start >> 30) > 1 || (p4 && pt_pml4[p4])) {
        dbg_print("paging: the picture above 4 GiB cannot be mapped: the kernel draws on the stand-in\n");
        return;
    }
    uint64_t *pdpt = p4 ? pt_fb_pdpt : pt_pdpt;
    int k = 0;
    for (uint64_t g = start >> 30; g <= (end - 1) >> 30; g++, k++) {
        uint64_t was = pdpt[g & 511], *pd = pt_fb_pd[k];
        if (was && !(was & PTE_PS)) pd = (uint64_t *)(uintptr_t)(was & ~0xFFFull);      /* a directory already: its entries change */
        else
            for (uint32_t i = 0; i < 512; i++)                                          /* a 1 GiB page before: the same in 2 MiB pages */
                pd[i] = was ? ((g << 30) + ((uint64_t)i << 21)) | PTE_P | PTE_RW | PTE_PS : 0;
        for (uint32_t i = 0; i < 512; i++) {
            uint64_t a = (g << 30) + ((uint64_t)i << 21);
            if (a >= start && a < end) pd[i] = a | PTE_P | PTE_RW | PTE_PS | PTE_WC;
        }
        if (!was || (was & PTE_PS)) pdpt[g & 511] = (uint64_t)(uintptr_t)pd | PTE_P | PTE_RW;
    }
    if (p4) pt_pml4[p4] = (uint64_t)(uintptr_t)pt_fb_pdpt | PTE_P | PTE_RW;
    fb_high = f->base;
    dbg_print("paging: the picture at ");
    dbg_hexn(f->base);
    dbg_print(" (above 4 GiB) write-combining\n");
}

static void paging_init(void)
{
    mem_cpu_init();                     /* PAT first: the WC pages use index 1 */
    lfb_base = find_lfb() & ~(uint64_t)(MIB2 - 1);

    int big = has_1g_pages();
    uint64_t top = ram_top < FOUR_GIB ? FOUR_GIB : ram_top;
    top = (top + MIB2 - 1) & ~(uint64_t)(MIB2 - 1);
    uint64_t limit = (uint64_t)(big ? 512 : PT_MAX_PD) << 30;
    if (top > limit) {
        dbg_print("paging: RAM above ");
        dbg_hexn(limit);
        dbg_print(" is not mapped\n");
        top = limit;
    }

    uint32_t ngib = (uint32_t)((top + GIB - 1) >> 30);
    for (uint32_t g = 0; g < ngib; g++) {
        uint64_t gbase = (uint64_t)g << 30;
        if (g >= 4 && big) {            /* above 4 GiB: one 1 GiB page */
            pt_pdpt[g] = gbase | PTE_P | PTE_RW | PTE_PS;
            continue;
        }
        uint64_t *pd = pt_pd + (uint64_t)g * 512;
        for (uint32_t i = 0; i < 512; i++) {
            uint64_t a = gbase + ((uint64_t)i << 21);
            if (a >= top) break;
            if (g < 4)
                pd[i] = a | page_bits(a);
            else                        /* above 4 GiB: kernel only */
                pd[i] = a | PTE_P | PTE_RW | PTE_PS;
        }
        pt_pdpt[g] = (uint64_t)(uintptr_t)pd | PTE_P | PTE_RW | (g < 4 ? PTE_US : 0);
    }
    pt_pml4[0] = (uint64_t)(uintptr_t)pt_pdpt | PTE_P | PTE_RW | PTE_US;
    mapped_top = big && top > FOUR_GIB ? (uint64_t)ngib << 30 : top;
    fb_map();
    write_cr3((uint64_t)(uintptr_t)pt_pml4);

    dbg_print("paging: identity-mapped 0x0-");
    dbg_hexn(top);
    dbg_print(big && top > FOUR_GIB ? " with 1 GiB pages (2 MiB pages below 4 GiB)\n"
                                    : " with 2 MiB pages\n");
    dbg_print("paging: framebuffer ");
    dbg_hexn(lfb_base);
    dbg_print("-");
    dbg_hexn(lfb_base + LFB_SPAN);
    dbg_print(" write-combining, ");
    dbg_hexn(UC_START);
    dbg_print("-0x100000000 uncached, page tables at ");
    dbg_hexn((uint64_t)(uintptr_t)pt_pml4);
    dbg_print("\n");
}

/* ------------------------------------------------------------ arenas */

/* A pattern at 4 GiB and in the last 2 MiB of RAM, written and read back.
 * The values depend on the address, so a wrap-around (aliasing) shows. */
static void high_ram_test(void)
{
    uint64_t at[3];
    at[0] = high_start;
    at[1] = high_end - MIB2;
    at[2] = high_end - 8;
    uint64_t salt = (uint64_t)0xA5C3F00Du << 32 | 0x5A3C0FF1u;
    for (int i = 0; i < 3; i++)
        *(volatile uint64_t *)(uintptr_t)at[i] = at[i] ^ salt;
    for (int i = 0; i < 3; i++) {
        uint64_t got = *(volatile uint64_t *)(uintptr_t)at[i];
        if (got != (at[i] ^ salt)) {
            dbg_print("mem: high ram test FAILED at ");
            dbg_hexn(at[i]);
            dbg_print(": read ");
            dbg_hexn(got);
            dbg_print("\n");
            return;
        }
    }
    dbg_print("mem: high ram test ok\n");
}

static void arenas_init(void)
{
    /* low arena: from __free_ram_start to the end of its usable region */
    uint64_t fs = (uint64_t)(uintptr_t)__free_ram_start;
    low_start = low_cur = low_end = fs;
    for (int i = 0; i < e820_n; i++) {
        uint64_t b = e820[i].base, e = b + e820[i].len;
        if (e820[i].type == E820_USABLE && fs >= b && fs < e)
            low_end = e;
    }
    for (int i = 0; i < e820_n; i++) {  /* never run into a reserved hole */
        uint64_t b = e820[i].base;
        if (e820[i].type != E820_USABLE && b > fs && b < low_end)
            low_end = b;
    }
    if (low_end > LOW_CAP)
        low_end = LOW_CAP;
    low_end &= ~(uint64_t)0xFFF;
    if (low_end <= low_start) {
        low_end = low_start;
        dbg_print("mem: no usable RAM above the kernel: kalloc has nothing\n");
    }
    dbg_print("mem: low arena ");
    dbg_hexn(low_start);
    dbg_print("-");
    dbg_hexn(low_end);
    dbg_print(" (");
    dbg_dec((uint32_t)((low_end - low_start) >> 20));
    dbg_print(" MB)\n");

    /* high arena: the biggest usable stretch above 4 GiB that is mapped */
    for (int i = 0; i < e820_n; i++) {
        if (e820[i].type != E820_USABLE) continue;
        uint64_t b = e820[i].base, e = b + e820[i].len;
        if (b < FOUR_GIB) b = FOUR_GIB;
        if (e > mapped_top) e = mapped_top;
        b = (b + 0xFFF) & ~(uint64_t)0xFFF;
        e &= ~(uint64_t)0xFFF;
        if (e > b && e - b > high_end - high_start) {
            high_start = b;
            high_end = e;
        }
    }
    high_cur = high_start;
    if (high_end > high_start) {
        dbg_print("mem: high arena ");
        dbg_hexn(high_start);
        dbg_print("-");
        dbg_hexn(high_end);
        dbg_print(" (");
        dbg_dec((uint32_t)((high_end - high_start) >> 20));
        dbg_print(" MB)\n");
        if (high_end - high_start >= MIB2)
            high_ram_test();
    }
}

void mem_init(void)
{
    e820_load();
    paging_init();
    arenas_init();
}

/* ------------------------------------------------------------ allocators */
static volatile uint32_t big_lock;      /* the arenas, from any CPU */

void *kalloc(uint32_t size)
{
    uint64_t sz = ((uint64_t)size + 15) & ~(uint64_t)15;
    void *p = (void *)0;
    while (__atomic_exchange_n(&big_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    if (low_cur + sz <= low_end) {
        p = (void *)(uintptr_t)low_cur;
        low_cur += sz;
    }
    __atomic_store_n(&big_lock, 0, __ATOMIC_RELEASE);
    return p;
}


/* kalloc_big runs on any CPU (the heap grows from APs too, and
 * vm.c's frame pool from wherever a program faults): big_lock */

/* sweep3: RAM that came back.  Both arenas only ever shrink, and vm.c's frame pool took them down to its reserve
 * (vm.reserve_mb) once programs had used most of the RAM: from then on the heap had that reserve and nothing else,
 * while the pool held gigabytes of free frames (the test PC: fork and the heap out of memory with 26 GB free).  Now
 * the pool hands whole free chunks back (vm.c, pm_give_back) and they are kept here, in address order, neighbours
 * merged; kalloc_big takes from them before the arenas.  big_lock covers them. */
#define BACK_MAX 64
static struct { uint64_t base, end; } back[BACK_MAX];
static int nback;
static uint64_t back_bytes;

/* big_lock held: [base, base + sz) from a range that came back, aligned; 0 when none fits */
static uint64_t back_take(uint64_t sz, uint64_t align)
{
    int best = -1;
    for (int i = 0; i < nback; i++) {                       /* the smallest that fits: the big ones stay whole */
        uint64_t a = (back[i].base + align - 1) & ~(align - 1);
        if (a < back[i].base || a + sz > back[i].end || a + sz < a) continue;
        if (a != back[i].base && nback == BACK_MAX) continue;  /* no room for the piece in front */
        if (best < 0 || back[i].end - back[i].base < back[best].end - back[best].base) best = i;
    }
    if (best < 0) return 0;
    uint64_t a = (back[best].base + align - 1) & ~(align - 1);
    if (a != back[best].base) {                             /* the piece in front stays a range of its own */
        for (int j = nback; j > best; j--) back[j] = back[j - 1];
        nback++;
        back[best].end = a;
        best++;
        back[best].base = a;
    }
    back[best].base = a + sz;
    if (back[best].base == back[best].end) {
        for (int j = best; j + 1 < nback; j++) back[j] = back[j + 1];
        nback--;
    }
    back_bytes -= sz;
    return a;
}

/* RAM the frame pool no longer holds: [base, base + len), page aligned, kernel memory from now on.  0: kept here;
 * -1: the table is full and it touches no range (the caller keeps it) */
int mem_give_back(uint64_t base, uint64_t len)
{
    if (!len || (base | len) & 0xFFF || base + len < base) return -1;
    int r = 0;
    while (__atomic_exchange_n(&big_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    int i = 0;
    while (i < nback && back[i].base < base) i++;
    int prev = i > 0 && back[i - 1].end == base, next = i < nback && back[i].base == base + len;
    if (prev && next) {
        back[i - 1].end = back[i].end;
        for (int j = i; j + 1 < nback; j++) back[j] = back[j + 1];
        nback--;
    } else if (prev) {
        back[i - 1].end = base + len;
    } else if (next) {
        back[i].base = base;
    } else if (nback < BACK_MAX) {
        for (int j = nback; j > i; j--) back[j] = back[j - 1];
        back[i].base = base;
        back[i].end = base + len;
        nback++;
    } else {
        r = -1;
    }
    if (!r) back_bytes += len;
    __atomic_store_n(&big_lock, 0, __ATOMIC_RELEASE);
    return r;
}

void *kalloc_big_aligned(uint64_t size, uint64_t align)
{
    uint64_t sz = (size + 0xFFF) & ~(uint64_t)0xFFF;
    if (align < 0x1000) align = 0x1000;
    if (sz == 0 && size)
        return (void *)0;               /* wrapped */
    void *p = (void *)0;
    while (__atomic_exchange_n(&big_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    uint64_t a = (high_cur + align - 1) & ~(align - 1);
    uint64_t g = back_bytes >= sz ? back_take(sz, align) : 0;    /* sweep3: what came back first */
    if (g) {
        p = (void *)(uintptr_t)g;
    } else if (a >= high_cur && a + sz <= high_end && a + sz >= a) {
        p = (void *)(uintptr_t)a;
        high_cur = a + sz;
    } else if (low_end >= low_cur + sz) {
        /* no RAM above 4 GiB (or not enough): carve from the top of the low
         * arena, where kalloc_release never reaches */
        uint64_t b = (low_end - sz) & ~(align - 1);
        if (b >= low_cur) {
            low_end = b;
            p = (void *)(uintptr_t)b;
        }
    }
    __atomic_store_n(&big_lock, 0, __ATOMIC_RELEASE);
    return p;
}

void *kalloc_big(uint64_t size)
{
    return kalloc_big_aligned(size, 0x1000);
}

uint64_t mem_arena_free(void)
{
    return (high_end - high_cur) + (low_end > low_cur ? low_end - low_cur : 0) + back_bytes;
}

uint64_t mem_top(void)
{
    return mapped_top;
}

uint32_t mem_total_mb(void)
{
    return usable_mb;
}

/* ------------------------------------------------------------ MMIO
 * mem_map_mmio (pci.h): make [phys, phys+len) an uncached identity mapping.
 * Below 4 GiB the 2 MiB pages exist already and get PCD|PWT.  Above 4 GiB
 * a 1 GiB RAM page is split into 2 MiB pages (pt_pd has room for the first
 * 64 GiB) or a fresh directory comes from a small pool, up to 512 GiB (the
 * one PDPT).  Device registers are only touched from CPU 0, so only its TLB
 * is flushed. */
#define MMIO_EXTRA_PD 4
static uint64_t mmio_pd[MMIO_EXTRA_PD][512] __attribute__((aligned(4096)));
static int mmio_pd_used;

int mem_map_mmio(uint64_t phys, uint64_t len)
{
    if (!len || phys + len < phys)
        return -22;                     /* -EINVAL */
    uint64_t a = phys & ~(uint64_t)(MIB2 - 1);
    uint64_t end = (phys + len + MIB2 - 1) & ~(uint64_t)(MIB2 - 1);
    if (end > ((uint64_t)512 << 30))
        return -22;
    for (; a < end; a += MIB2) {
        uint32_t g = (uint32_t)(a >> 30);
        uint64_t *pd;
        if (g < 4) {
            pd = pt_pd + (uint64_t)g * 512;
        } else if ((pt_pdpt[g] & PTE_P) && !(pt_pdpt[g] & PTE_PS)) {
            pd = (uint64_t *)(uintptr_t)(pt_pdpt[g] & ~(uint64_t)0xFFF);
        } else {
            if (g < PT_MAX_PD)
                pd = pt_pd + (uint64_t)g * 512;
            else if (mmio_pd_used < MMIO_EXTRA_PD)
                pd = mmio_pd[mmio_pd_used++];
            else
                return -22;
            int ram = (pt_pdpt[g] & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS);
            for (uint32_t i = 0; i < 512; i++)
                pd[i] = ram ? (((uint64_t)g << 30) + ((uint64_t)i << 21)) | PTE_P | PTE_RW | PTE_PS : 0;
            pt_pdpt[g] = (uint64_t)(uintptr_t)pd | PTE_P | PTE_RW;
        }
        uint32_t i = (uint32_t)(a >> 21) & 511;
        pd[i] = a | PTE_P | PTE_RW | PTE_PS | PTE_UC | (g < 4 ? PTE_US : 0);
        __asm__ volatile ("invlpg (%0)" : : "r"((uintptr_t)a) : "memory");
    }
    write_cr3(read_cr3());
    return 0;
}
