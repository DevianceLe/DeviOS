/* elf.c -- loading ELF64 programs into an address space, and the
 * System V start stack (argc, argv, envp, auxv).  See uproc.h
 *
 * ET_EXEC (static, linked at its addresses: 0x400000 from ld -static and
 * gcc -static) and ET_DYN (PIE, loaded at 0x555555554000).  A program with
 * PT_INTERP also gets its interpreter (an ET_DYN: glibc's ld.so) mapped where
 * mmap would put it, and starts there (firefox-binary.md).  Each PT_LOAD becomes a VMA with its R/W/X flags; its
 * file bytes are copied in page by page (from the file offset rounded down,
 * so a page two segments share gets both), the rest is zero.
 * p1-exec-vfs: or, for a program that is not fenced, mapped from the page cache (linux.c's exc_cache):
 * no byte is copied, a page is copied on its first write. The copied bytes go into frames of the program's own (linux.c's
 * struct ximg), mapped private as from the cache: madvise(DONTNEED) on a segment gives the file's bytes again, as on Linux,
 * not zeros. */
#include "uproc.h"
#include "vfs.h"
#include "tls.h"
#include "debug.h"
#include "task.h"

#define PT_LOAD    1
#define PT_INTERP  3
#define PT_PHDR    6
#define PF_X       1
#define PF_W       2
#define PF_R       4
#define DYN_BASE   0x555555554000ull
#define MAX_PHDR   64
#define ELIBBAD    80                           /* Linux: a bad shared library or interpreter */

struct ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

int ux_is_elf(const char *head, int n)
{
    return n >= 4 && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F';
}

static int read_at(vfs_file *f, void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r = vfs_pread(f, (char *)buf + done, n - done, off + done);
        if (r < 0) return (int)r;
        if (r == 0) return -ENOEXEC;
        done += (size_t)r;
    }
    return 0;
}

/* the file's bytes [off, end) (off at a page) read into the frames of a new struct ximg (linux.c),
 * 16 KiB at a time; the rest of its last page stays zero.  *out has one reference; 0 or -errno */
static int xi_read(vfs_file *f, uint64_t off, uint64_t end, const char *path, uint8_t *buf, uint64_t *t, struct ximg **out)
{
    uint64_t np = (end - off + PAGE_SIZE - 1) / PAGE_SIZE;
    struct ximg *x = kzalloc(sizeof *x + np * sizeof x->pages[0]);
    if (!x) return -ENOMEM;
    x->vf.ops = &xi_vops;
    x->refs = 1;
    x->first = off / PAGE_SIZE;
    x->npages = np;
    size_t pl = strlen(path);
    strlcpy(x->name, pl < sizeof x->name ? path : path + pl - (sizeof x->name - 1), sizeof x->name);
    int r = 0;
    for (uint64_t at = off; at < end && !r; ) {
        size_t n = end - at > 16384 ? 16384 : (size_t)(end - at);
        r = read_at(f, buf, n, at);
        for (size_t k = 0; !r && k < n; k += PAGE_SIZE) {
            uint64_t pa = pm_alloc(0, 1);                   /* zeroed */
            if (!pa) { r = -ENOMEM; break; }
            x->pages[(at + k) / PAGE_SIZE - x->first] = pa;
            memcpy((void *)(uintptr_t)pa, buf + k, n - k < PAGE_SIZE ? n - k : PAGE_SIZE);
        }
        at += n;
        exp_add(EXP_COPY, t);
        task_yield();                                       /* a slow disk must not stop the desktop */
        *t = task_cpu_self_us();
    }
    if (r) { xi_put(&x->vf); return r; }
    *out = x;
    return 0;
}

/* map every PT_LOAD of one ELF at base: a VMA per segment with its R/W/X
 * flags, its file bytes copied in from the page start (a page shared with
 * the previous segment gets that segment's bytes from the file too), the rest
 * zero.  *top gets the end of the highest segment, *phdr_va the program
 * headers' address (PT_PHDR, else the segment holding file offset 0). */
static int elf_map_segs(struct mm *mm, vfs_file *f, const struct ehdr *h, const struct phdr *ph,
                        uint64_t base, uint8_t *buf, uint64_t *top, uint64_t *phdr_va, struct fcache *c, const char *path)
{
    int r;
    uint64_t t = task_cpu_self_us();
    for (int i = 0; i < h->phnum; i++) {
        const struct phdr *p = &ph[i];
        if (p->type == PT_PHDR) *phdr_va = base + p->vaddr;
        if (p->type != PT_LOAD || !p->memsz) continue;
        if (p->filesz > p->memsz || (p->vaddr & 0xFFF) != (p->offset & 0xFFF)) return -ENOEXEC;
        uint64_t va = base + p->vaddr, end = va + p->memsz;
        if (va < USER_MIN || end > MMAP_TOP || end < va) return -ENOEXEC;
        uint64_t s = va & ~0xFFFull, en = (end + 0xFFF) & ~0xFFFull;
        uint32_t prot = (p->flags & PF_R ? PROT_READ : 0) | (p->flags & PF_W ? PROT_WRITE : 0) |
                        (p->flags & PF_X ? PROT_EXEC : 0);
        uint64_t fe = (va + p->filesz + 0xFFF) & ~0xFFFull;     /* p1-exec-vfs: the end of the pages with file bytes */
        if (c && p->filesz && (p->memsz == p->filesz || (prot & PROT_WRITE) || !((va + p->filesz) & 0xFFF))) {
            /* from the page cache: the file's pages private, the rest of the last one zeroed (a write: that page is
             * copied), the pages after it anonymous.  A segment that is not writable and has zeros in its last file
             * page is copied below */
            if (p->filesz > c->size || p->offset > c->size - p->filesz) return -ENOEXEC;    /* the file is shorter */
            r = exc_fill(c, p->offset >> 12, (p->offset + p->filesz - 1) >> 12);
            exp_add(EXP_FILL, &t);
            if (r) return r;
            r = mm_map_file(mm, s, fe - s, prot, 0, &c->vf, p->offset >> 12);     /* takes its own reference */
            if (!r && p->memsz > p->filesz && ((va + p->filesz) & 0xFFF)) r = uzero(mm, va + p->filesz, fe - (va + p->filesz), 1);
            if (!r && en > fe) r = mm_map(mm, fe, en - fe, prot, 0);
            exp_add(EXP_MAP, &t);
            if (r) return r;
            if (!*phdr_va && p->offset == 0) *phdr_va = va + h->phoff;
            if (en > *top) *top = en;
            continue;
        }
        /* copied: the pages after them anonymous */
        uint64_t as = s;
        if (p->filesz) {
            struct ximg *x = 0;
            r = xi_read(f, p->offset & ~0xFFFull, p->offset + p->filesz, path, buf, &t, &x);
            if (r) return r;
            r = mm_map_file(mm, s, fe - s, prot, 0, &x->vf, p->offset >> 12);     /* takes its own reference */
            xi_put(&x->vf);
            if (r) return r;
            as = fe;
        }
        if (en > as && (r = mm_map(mm, as, en - as, prot, 0))) return r;
        exp_add(EXP_MAP, &t);
        if (!*phdr_va && p->offset == 0) *phdr_va = va + h->phoff;
        if (en > *top) *top = en;
    }
    return *top ? 0 : -ENOEXEC;
}

/* p1-exec-vfs: a file elf_open opened: as an open file of the process's kind (pf, which the page cache keeps), or not */
static void elf_close(vfs_file *f, struct pfile *pf)
{
    if (pf) proc_pfile_put(pf);
    else if (f) vfs_close(f);
}

/* open path and read its ELF header and program headers (x86-64, ELF64 LE).  p1-exec-vfs: with pf, opened as the
 * process's own open file (p_open, the fd closed at once: nothing sleeps in between) for the page cache; *pf stays 0
 * when there was no fd free, and then it is opened as before */
static vfs_file *elf_open(const char *path, struct ehdr *h, struct phdr **ph, int *err, struct pfile **pf)
{
    vfs_file *f = 0;
    if (pf) {
        *pf = 0;
        int fd = p_open(path, O_RDONLY, 0);
        if (fd >= 0) {
            *pf = proc_fd_get(fd);
            p_close(fd);
            f = *pf ? proc_pfile_vfs(*pf) : 0;
            if (!f && *pf) { proc_pfile_put(*pf); *pf = 0; }
        } else if (fd != -EMFILE && fd != -ENFILE && fd != -ENOMEM && fd != -ENOSYS) {
            *err = fd;
            return 0;
        }
    }
    if (!f && !(f = vfs_open(path, O_RDONLY, 0, err))) return 0;
    int r = read_at(f, h, sizeof *h, 0);
    if (!r && (!ux_is_elf((const char *)h->ident, 4) || h->ident[4] != 2 || h->ident[5] != 1 ||
               h->machine != 62 || (h->type != 2 && h->type != 3) || h->phentsize != sizeof(struct phdr) ||
               !h->phnum || h->phnum > MAX_PHDR))
        r = -ENOEXEC;
    if (!r) {
        *ph = kmalloc(sizeof **ph * h->phnum);
        r = *ph ? read_at(f, *ph, sizeof **ph * h->phnum, h->phoff) : -ENOMEM;
        if (r) { kmfree(*ph); *ph = 0; }
    }
    if (r) {
        elf_close(f, pf ? *pf : 0);
        if (pf) *pf = 0;
        *err = r;
        return 0;
    }
    return f;
}

/* programs built for another C library name a loader that is not theirs here (/lib64/ld-linux-x86-64.so.2
 * is Alpine's gcompat).  /etc/devios/loaders has lines "FOLDER/ LOADER": a program under FOLDER/ gets LOADER as its
 * interpreter.  Starting it that way, and not as "ld.so PROGRAM", keeps /proc/self/exe the program's own. */
#define LOADERS "/etc/devios/loaders"
static void interp_rule(const char *path, char *interp, size_t cap)
{
    int e = 0;
    if (!strncmp(interp, "/lib/ld-musl", 12)) return;           /* Alpine's own programs: nothing to look up */
    vfs_file *f = vfs_open(LOADERS, O_RDONLY, 0, &e);
    if (!f) return;
    char *b = kmalloc(4096);
    ssize_t n = b ? vfs_pread(f, b, 4095, 0) : 0;
    vfs_close(f);
    if (n > 0) {
        b[n] = 0;
        for (char *l = b; *l; ) {
            char *end = l, *sp = 0;
            for (; *end && *end != '\n'; end++) if (*end == ' ' && !sp) sp = end;
            char *next = *end ? end + 1 : end;
            *end = 0;
            if (*l == '/' && sp && sp[-1] == '/' && !strncmp(path, l, (size_t)(sp - l)) && sp[1] == '/' && (size_t)(end - sp) <= cap)
                strlcpy(interp, sp + 1, cap);
            l = next;
        }
    }
    kmfree(b);
}

/* a program with PT_INTERP (glibc's ld.so, musl's libc.so)
 * gets its interpreter mapped too, high in the mmap area like Linux does.
 * img->entry stays the program's entry (AT_ENTRY) and img->base is the
 * interpreter's base (AT_BASE); elf_stack then starts the thread at the
 * interpreter's entry, read back from its mapped ELF header. */
int elf_load(struct mm *mm, const char *path, struct elf_image *img)
{
    int e = 0;
    struct ehdr h, ih;
    struct phdr *ph = 0, *iph = 0;
    vfs_file *fi = 0;
    uint8_t *buf = 0;
    char interp[256];
    interp[0] = 0;
    uint64_t t = task_cpu_self_us();
    int lazy = exc_wanted();                    /* p1-exec-vfs: from the page cache */
    struct pfile *pf = 0, *ipf = 0;
    struct fcache *c = 0, *ic = 0;
    vfs_file *f = elf_open(path, &h, &ph, &e, lazy ? &pf : 0);
    exp_add(EXP_OPEN, &t);
    if (!f) return e;
    if (pf) c = exc_cache(pf, f, path);
    exp_add(EXP_CACHE, &t);
    int r = -ENOMEM;
    buf = kmalloc(16384);
    if (!buf) goto out;
    for (int i = 0; i < h.phnum; i++)
        if (ph[i].type == PT_INTERP) {
            r = -ENOEXEC;
            if (ph[i].filesz < 2 || ph[i].filesz > sizeof interp) goto out;
            r = read_at(f, interp, (size_t)ph[i].filesz, ph[i].offset);
            if (r) goto out;
            interp[ph[i].filesz - 1] = 0;
            interp_rule(path, interp, sizeof interp);
        }
    if ((r = fence_elf(mm, ph, h.phnum, interp))) goto out;
    exp_add(EXP_OPEN, &t);                      /* the interpreter's name, /etc/devios/loaders */
    uint64_t base = h.type == 3 ? DYN_BASE : 0;
    uint64_t top = 0, phdr_va = 0;
    r = elf_map_segs(mm, f, &h, ph, base, buf, &top, &phdr_va, c, path);
    t = task_cpu_self_us();
    if (r) goto out;
    img->entry = base + h.entry;
    img->phdr = phdr_va;
    img->phent = h.phentsize;
    img->phnum = h.phnum;
    img->brk = top;
    img->base = 0;
    mm->brk_start = mm->brk = top;
    if (interp[0]) {
        fi = elf_open(interp, &ih, &iph, &e, lazy ? &ipf : 0);
        exp_add(EXP_OPEN, &t);
        if (fi && ipf) ic = exc_cache(ipf, fi, interp);
        exp_add(EXP_CACHE, &t);
        if (!fi) {
            r = e == -ENOENT ? -ENOENT : -ELIBBAD;
            if (!fence_hides()) klog(KLOG_WARN, "elf: %s: interpreter %s: error %d", path, interp, e);
            goto out;
        }
        r = -ELIBBAD;
        uint64_t lo = ~0ull, hi = 0;
        for (int i = 0; i < ih.phnum; i++)
            if (iph[i].type == PT_LOAD && iph[i].memsz) {
                if ((iph[i].vaddr & ~0xFFFull) < lo) lo = iph[i].vaddr & ~0xFFFull;
                if (iph[i].vaddr + iph[i].memsz > hi) hi = iph[i].vaddr + iph[i].memsz;
            }
        if (ih.type != 3 || lo != 0 || !hi || hi > (1ull << 32)) goto out;
        if ((r = fence_elf(mm, iph, ih.phnum, ""))) goto out;
        uint64_t ibase = mm_find_free(mm, (hi + 0xFFF) & ~0xFFFull, 0);
        if (!ibase) { r = -ENOMEM; goto out; }
        uint64_t itop = 0, iphdr = 0;
        r = elf_map_segs(mm, fi, &ih, iph, ibase, buf, &itop, &iphdr, ic, interp);
        t = task_cpu_self_us();
        if (r) goto out;
        img->base = ibase;
    }
    r = fence_hides() && !fence_loaded(f, path) ? -ENOEXEC : 0;     /* behind the fence: not half another file */
out:
    if (ic) fc_put(&ic->vf);                    /* the mappings hold their own */
    if (c) fc_put(&c->vf);
    if (fi) elf_close(fi, ipf);
    kmfree(iph);
    kmfree(ph);
    kmfree(buf);
    elf_close(f, pf);
    exp_add(EXP_OPEN, &t);
    return r;
}

/* auxv keys */
#define AT_NULL         0
#define AT_PHDR         3
#define AT_PHENT        4
#define AT_PHNUM        5
#define AT_PAGESZ       6
#define AT_BASE         7
#define AT_FLAGS        8
#define AT_ENTRY        9
#define AT_UID          11
#define AT_EUID         12
#define AT_GID          13
#define AT_EGID         14
#define AT_PLATFORM     15
#define AT_HWCAP        16
#define AT_CLKTCK       17
#define AT_SECURE       23
#define AT_RANDOM       25
#define AT_HWCAP2       26
#define AT_EXECFN       31
#define AT_MINSIGSTKSZ  51
#define AT_IGNORE       1
#define AT_SYSINFO_EHDR 33
#define NAUX            21
#define ARGS_MAX        (512 * 1024)

int elf_stack(struct mm *mm, struct elf_image *img, char *const argv[], char *const envp[],
              const char *execfn, uint64_t *rsp_out)
{
    int r = mm_map(mm, STACK_TOP - STACK_SIZE, STACK_SIZE, PROT_READ | PROT_WRITE, VM_STACK);
    if (r) return r;
    int argc = 0, envc = 0;
    size_t strbytes = 0;
    while (argv && argv[argc]) strbytes += strlen(argv[argc++]) + 1;
    while (envp && envp[envc]) strbytes += strlen(envp[envc++]) + 1;
    strbytes += strlen(execfn) + 1 + 7 + 16;            /* execfn, "x86_64", AT_RANDOM */
    if (strbytes > ARGS_MAX) return -E2BIG;
    size_t ptrs = 8 * (1 + (size_t)argc + 1 + (size_t)envc + 1 + 2 * NAUX);
    uint64_t strlo = (STACK_TOP - 16 - strbytes) & ~15ull;
    uint64_t sp = (strlo - ptrs) & ~15ull;
    size_t total = STACK_TOP - sp;
    uint8_t *blk = kzalloc(total);
    if (!blk) return -ENOMEM;
    uint64_t *w = (uint64_t *)blk;
    uint64_t cur = strlo;
    int k = 0;
    w[k++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(argv[i]) + 1;
        memcpy(blk + (cur - sp), argv[i], l);
        w[k++] = cur;
        cur += l;
    }
    w[k++] = 0;
    for (int i = 0; i < envc; i++) {
        size_t l = strlen(envp[i]) + 1;
        memcpy(blk + (cur - sp), envp[i], l);
        w[k++] = cur;
        cur += l;
    }
    w[k++] = 0;
    uint64_t fn = cur;
    memcpy(blk + (cur - sp), execfn, strlen(execfn) + 1);
    cur += strlen(execfn) + 1;
    uint64_t plat = cur;
    memcpy(blk + (cur - sp), "x86_64", 7);
    cur += 7;
    uint64_t rnd = cur;
    rng_bytes(blk + (cur - sp), 16);
    cur += 16;
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    uint64_t vdso = ux_vdso_map(mm);
    uint64_t aux[NAUX * 2] = {
        vdso ? AT_SYSINFO_EHDR : AT_IGNORE, vdso,
        AT_PHDR, img->phdr, AT_PHENT, img->phent, AT_PHNUM, img->phnum, AT_PAGESZ, 4096,
        AT_BASE, img->base, AT_FLAGS, 0, AT_ENTRY, img->entry, AT_UID, 0, AT_EUID, 0, AT_GID, 0,
        AT_EGID, 0, AT_SECURE, 0, AT_RANDOM, rnd, AT_HWCAP, d, AT_HWCAP2, 0, AT_CLKTCK, 100,
        AT_PLATFORM, plat, AT_EXECFN, fn, AT_MINSIGSTKSZ, 2048, AT_NULL, 0 };
    uint64_t aux_at = sp + 8 * (uint64_t)k;             /* /proc/PID/auxv reads it there (ux_ptrace.c) */
    for (int i = 0; i < NAUX * 2; i++) w[k++] = aux[i];
    r = ucopy_out(mm, sp, blk, total, 1);
    if (!r) ux_auxv_note(mm, aux_at);
    kmfree(blk);
    if (r) return r;
    if (img->base) {                    /* start in the interpreter (AT_BASE) */
        struct ehdr ih;
        r = ucopy_in(mm, &ih, img->base, sizeof ih, 1);
        if (r) return r;
        if (!ux_is_elf((const char *)ih.ident, 4)) return -ELIBBAD;
        img->entry = img->base + ih.entry;
    }
    *rsp_out = sp;
    return 0;
}
