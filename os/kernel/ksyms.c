/* ksyms.c -- the kernel's own symbol table (v2): address -> "name+0xoff/0xsize"
 * for backtraces and the panic report, and key -> address, size and kind for
 * live patches (debug.h: ksym_find), the `ksym` command and tests.
 *
 * Provider: v2.
 *
 * The table is kernel/ksyms.bin, generated from kernel.elf after the first
 * link by tools/mksyms.py on the PC, or by dvmake's `ksyms` built-in in the OS
 * (the same bytes), and put into the boot image by a second link.  At most 1 MiB
 * (mksyms.py LIMIT).
 * WHERE IT IS: not in the core but in the archive behind it, the
 * entry "ksyms" (bootmods.h), read where stage 2 put it: that memory belongs to
 * no arena.  Without it, or with a damaged one, every lookup finds nothing:
 * addresses print as digits, live patches and the self-test modules are refused.
 *
 * WHAT IS IN IT: every named symbol of kernel.elf in an allocated section.
 *   - Functions: every symbol in .text, assembly labels included.  A size of
 *     0 (a label), or one reaching more than 64 bytes past the next function,
 *     runs to the next function's address; at least 1.  Aliases (several
 *     names at one address) all get that size.
 *   - Objects: every symbol in .rodata, .data and
 *     .bss: STT_OBJECT, and the NOTYPE data labels of pm.asm and the linker
 *     script (__image_end, __bss_start, __stack_top, ...: included).  Size:
 *     the ELF size; none: up to the next object of the section or its end
 *     (0 at or past the end).
 *   - Constants (SHN_ABS, nasm `equ`), undefined, STT_FILE/SECTION/TLS
 *     symbols are not in it.
 * KEYS: a global (or weak) symbol's key is its name; a local's is
 *   "<file>:<name>", the file being the basename in the STT_FILE symbol that
 *   comes before it in the ELF symbol table ("net_ip.c:arp_age", a
 *   function-local static as the compiler names it: "wm.c:counter.0").  A
 *   local with no file before it (or after an empty one) keeps its bare name.
 *   Keys longer than 255 bytes are cut to 255.  A key that occurs more than
 *   once is AMBIGUOUS: all its entries stay (backtraces still name them) but
 *   ksym_find refuses it (-EEXIST); the generators print a warning listing
 *   them.  Backtraces print the bare name (after "file:").
 * THE ADDRESS INDEX: one entry per address, the global, dot-free, sized
 *   name winning (the first by name among equals): first the functions (the
 *   function view: ksym_count/ksym_entry, ksym_lookup, ksym_format), then the
 *   objects (ksym_lookup_any).
 *
 * LAYOUT (little-endian, 16-byte aligned, offsets from the table's start):
 *    0 u32 magic 0x3259534B "KSY2"      4 u32 header bytes (64)
 *    8 u32 total bytes (a multiple of 16)
 *   12 u32 base 0x100000: every address is stored as address - base
 *   16 u32 nsym     entries, sorted by key (bytes), then address
 *   20 u32 naddr    entries of the address index
 *   24 u32 nfunc    the address index's first nfunc entries are functions
 *   28 u32 offs     -> u32 [nsym] address - base
 *   32 u32 sizes    -> u32 [nsym] size in bytes
 *   36 u32 kinds    -> u8  [nsym] KSYM_FUNC 1 | KSYM_OBJECT 2 | KSYM_LOCAL 4 |
 *                                 KSYM_AMBIG 8
 *   40 u32 byaddr   -> u32 [naddr] key indices sorted by address
 *   44 u32 restarts -> u32 [(nsym + 15) / 16] offset in names of every 16th key
 *   48 u32 names    -> per key {u8 shared, u8 suffix length, suffix}: the key
 *                      shares `shared` bytes with the one before (0 at a
 *                      restart)
 *   52 u32 objects, 56 u32 locals, 60 u32 ambiguous entries (statistics)
 *   Order in the file: header, offs, sizes, byaddr, restarts, kinds, names,
 *   zero padding.  The placeholder (first link) is a header with no entries.
 * Name lookup: binary search over the restarts, then at most 16 keys.
 * Address lookup: binary search over byaddr, then one key (at most 16 steps).
 *
 * No heap, no locks: safe in the panic path on any CPU. */
#include "debug.h"
#include "debug_int.h"
#include "klib.h"
#include "smp.h"
#include "task.h"
#include "bootmods.h"
#include "livepatch.h"

#define KS_MAGIC 0x3259534Bu    /* "KSY2" */
#define KS_HDR   64u

static uint32_t rd32(const uint8_t *p) { return get_le32(p); }

/* the table, or 0.  Looked for once; every part of it lies inside the entry then, and the
 * two places that follow a number read from it (ks_byaddr, ks_key) check that number */
static const uint8_t *tab(void)
{
    static const uint8_t *t;
    static volatile uint8_t known;
    if (!known) {
        char name[BOOTMODS_NAME];
        uint32_t len = 0;
        int i = bundle_find(BOOTMODS_KSYMS);
        const uint8_t *p = i < 0 ? 0 : bundle_entry((uint32_t)i, name, &len);
        if (p && len >= KS_HDR && rd32(p) == KS_MAGIC && rd32(p + 4) == KS_HDR && rd32(p + 8) == len &&
            rd32(p + 24) <= rd32(p + 20)) {
            uint64_t n = rd32(p + 16), na = rd32(p + 20);
            if (rd32(p + 28) + 4 * n <= len && rd32(p + 32) + 4 * n <= len && rd32(p + 36) + n <= len &&
                rd32(p + 40) + 4 * na <= len && rd32(p + 44) + 4 * ((n + 15) / 16) <= len && rd32(p + 48) <= len)
                t = p;
        }
        known = 1;
    }
    return t;
}
static uint32_t hd(uint32_t off) { return rd32(tab() + off); }

static uint32_t ks_nsym(void) { return tab() ? hd(16) : 0; }
static uint32_t ks_naddr(void) { return tab() ? hd(20) : 0; }
uint32_t ksym_count(void) { return tab() ? hd(24) : 0; }
uint32_t ksym_nsyms(void) { return ks_nsym(); }
uint32_t ksym_table_bytes(void) { return tab() ? hd(8) : 0; }
static uint64_t ks_base(void) { return tab() ? hd(12) : 0; }
static uint32_t ks_off(uint32_t k) { return rd32(tab() + hd(28) + 4 * k); }
static uint32_t ks_size(uint32_t k) { return rd32(tab() + hd(32) + 4 * k); }
static int ks_kind(uint32_t k) { return tab()[hd(36) + k]; }
static uint32_t ks_byaddr(uint32_t i)
{
    uint32_t k = rd32(tab() + hd(40) + 4 * i);
    return k < hd(16) ? k : 0;
}

/* key k into buf (cap >= 1); bare: without the "file:" of a local */
static void ks_key(uint32_t k, char *buf, size_t cap, int bare)
{
    const uint8_t *end = tab() + hd(8);
    uint32_t r = k / 16, o = hd(48) + rd32(tab() + hd(44) + 4 * r);
    const uint8_t *p = o < hd(8) ? tab() + o : end;
    char tmp[256];
    size_t len = 0;
    for (uint32_t j = r * 16; j <= k && p + 2 <= end && p + 2 + p[1] <= end; j++) {
        uint32_t shared = p[0], sl = p[1];
        if (shared > len) shared = (uint32_t)len;
        len = shared;
        for (uint32_t i = 0; i < sl && len < sizeof tmp - 1; i++) tmp[len++] = (char)p[2 + i];
        p += 2 + sl;
    }
    tmp[len] = 0;
    const char *s = tmp;
    if (bare && (ks_kind(k) & KSYM_LOCAL)) {
        const char *c = strchr(tmp, ':');
        if (c) s = c + 1;
    }
    strlcpy(buf, s, cap);
}

/* the address-index entry in [lo, hi) holding addr, or -1 */
static int ks_find_addr(uint64_t addr, uint32_t lo, uint32_t hi)
{
    uint64_t base = ks_base();
    if (lo >= hi || addr < base || addr - base > 0xFFFFFFFFull) return -1;
    uint32_t a = (uint32_t)(addr - base);
    if (a < ks_off(ks_byaddr(lo))) return -1;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ks_off(ks_byaddr(mid)) <= a) lo = mid; else hi = mid;
    }
    uint32_t k = ks_byaddr(lo);
    if (a - ks_off(k) >= ks_size(k)) return -1;
    return (int)lo;
}

/* the index of the function holding addr, or -1 */
static int ks_find(uint64_t addr) { return ks_find_addr(addr, 0, ksym_count()); }

const char *ksym_lookup(uint64_t addr, uint64_t *off)
{
    static char names[SMP_MAX_CPUS][4][128];
    static uint8_t turn[SMP_MAX_CPUS];
    int i = ks_find(addr);
    if (i < 0) return livepatch_code_name(addr, off, 0);
    uint32_t k = ks_byaddr((uint32_t)i);
    int cpu = smp_cpu_index();
    char *b = names[cpu][turn[cpu]++ & 3];
    ks_key(k, b, 128, 1);
    if (off) *off = addr - (ks_base() + ks_off(k));
    return b;
}

int ksym_format(uint64_t addr, char *buf, size_t cap)
{
    int i = ks_find(addr), n = i < 0 ? livepatch_format(addr, buf, cap) : 0;
    if (i < 0) return n ? n : ksnprintf(buf, cap, "0x%016llx", (unsigned long long)addr);
    uint32_t k = ks_byaddr((uint32_t)i);
    char name[128];
    ks_key(k, name, sizeof name, 1);
    uint64_t start = ks_base() + ks_off(k);
    return ksnprintf(buf, cap, "%s+0x%llx/0x%x", name, (unsigned long long)(addr - start), ks_size(k));
}

/* compare key k with s: <0, 0, >0 (bytes, as the generators sort) */
static int ks_keycmp(uint32_t k, const char *s)
{
    char b[256];
    ks_key(k, b, sizeof b, 0);
    const uint8_t *x = (const uint8_t *)b, *y = (const uint8_t *)s;
    while (*x && *x == *y) { x++; y++; }
    return (int)*x - (int)*y;
}

/* the first entry whose key is key, or -1 */
static int ks_find_key(const char *key)
{
    uint32_t n = ks_nsym();
    if (!n || !key || !*key) return -1;
    /* the last restart whose key is <= key */
    uint32_t lo = 0, hi = (n + 15) / 16;
    if (ks_keycmp(0, key) > 0) return -1;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ks_keycmp(mid * 16, key) <= 0) lo = mid; else hi = mid;
    }
    /* equal keys may start in the block before */
    uint32_t k = lo * 16;
    if (k && !ks_keycmp(k, key)) {
        while (k && !ks_keycmp(k - 1, key)) k--;
        return (int)k;
    }
    for (uint32_t end = k + 16 < n ? k + 16 : n; k < end; k++) {
        int c = ks_keycmp(k, key);
        if (!c) return (int)k;
        if (c > 0) break;
    }
    return -1;
}

int ksym_find(const char *key, uint64_t *addr, uint32_t *size, int *kind)
{
    int k = ks_find_key(key);
    if (k < 0) return -ENOENT;
    int kd = ks_kind((uint32_t)k);
    if (kd & KSYM_AMBIG) return -EEXIST;
    if (addr) *addr = ks_base() + ks_off((uint32_t)k);
    if (size) *size = ks_size((uint32_t)k);
    if (kind) *kind = kd;
    return 0;
}

uint64_t ksym_addr(const char *name)
{
    uint64_t a;
    if (!ksym_find(name, &a, 0, 0)) return a;
    /* as before v2: a function by its bare name (a static's too), the first
     * by address */
    uint32_t n = ksym_count();
    char b[128];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = ks_byaddr(i);
        ks_key(k, b, sizeof b, 1);
        if (!strcmp(b, name)) return ks_base() + ks_off(k);
    }
    return 0;
}

int ksym_entry(uint32_t i, uint64_t *addr, uint64_t *size, char *name, size_t cap)
{
    if (i >= ksym_count()) return -ENOENT;
    uint32_t k = ks_byaddr(i);
    *addr = ks_base() + ks_off(k);
    *size = ks_size(k);
    ks_key(k, name, cap, 1);
    return 0;
}

int ksym_sym(uint32_t k, uint64_t *addr, uint32_t *size, int *kind, char *key, size_t cap)
{
    if (k >= ks_nsym()) return -ENOENT;
    if (addr) *addr = ks_base() + ks_off(k);
    if (size) *size = ks_size(k);
    if (kind) *kind = ks_kind(k);
    if (key && cap) ks_key(k, key, cap, 0);
    return 0;
}

int ksym_key_index(const char *key) { return ks_find_key(key); }

int ksym_lookup_any(uint64_t addr, uint64_t *off)
{
    int i = ks_find(addr);
    if (i < 0) i = ks_find_addr(addr, ksym_count(), ks_naddr());
    if (i < 0) return -1;
    uint32_t k = ks_byaddr((uint32_t)i);
    if (off) *off = addr - (ks_base() + ks_off(k));
    return (int)k;
}
