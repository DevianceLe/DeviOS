/* ux_cage.c -- what sshd puts around its half that talks to strangers (part of linux.ko).
 *
 *   chroot("/var/empty")       from then on no name leads to a file, for the process and its children.  All of chroot that DeviOS has: any other
 *                              folder says -ENOSYS as before
 *   prctl(PR_SET_SECCOMP, 2)   Linux's filter of system calls (classic BPF over nr, arch, ip and the arguments), really run at each call.  Only for a
 *                              process that is in the empty folder already: every other program hears -EINVAL as before and does not begin to lean on
 *                              it (Firefox and QEMU would).  Answers: allow, log (= allow), errno, and for all others the process ends (SIGSYS)
 *
 * Several filters: the sternest answer counts, as on Linux.  A program behind DeviOS's own fence (docs/fence.md) can call neither. */
#define SF_MAX 512
struct sf { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct cage { int refs, n; struct cage *up; struct sf f[]; };

static void cage_put(struct cage *c)
{
    while (c && --c->refs == 0) { struct cage *up = c->up; kmfree(c); c = up; }
}
static void cage_born(struct uproc *up) { struct cage *c = UCAGE(up); if (c) c->refs++; }
static void cage_drop(struct uproc *up) { cage_put(UCAGE(up)); up->sa[0].flags = 0; }
static int cage_path(char *abs, size_t cap)
{
    if (strcmp(abs, "/") && strcmp(abs, EMPTY_DIR)) return -ENOENT;
    strlcpy(abs, EMPTY_DIR, cap);
    return 0;
}
static long cage_chroot(struct uthread *t, const char *abs)
{
    int r = 0, some = 0;
    if (strcmp(abs, EMPTY_DIR)) return -ENOSYS;
    if (CAGED(t)) return 0;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    struct cage *c = kzalloc(sizeof *c);
    vfs_file *d = de && c ? vfs_open(EMPTY_DIR, O_RDONLY, 0, &r) : 0;
    while (d && vfs_readdir(d, de) > 0) some |= strcmp(de->name, ".") && strcmp(de->name, "..");
    if (d) vfs_close(d);
    kmfree(de);
    if (!d || some) { kmfree(c); return some ? -ENOTEMPTY : r ? r : -ENOMEM; }
    c->refs = 1;
    t->up->sa[0].flags = (uint64_t)(uintptr_t)c;
    return 0;
}
/* the instructions a filter may have; every jump goes forward and stays inside, and the last one is an answer: so it ends */
static int sf_good(const struct sf *f, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t left = (uint32_t)(n - i - 1);
        switch (f[i].code) {
        case 0x20: if (f[i].k > 60 || f[i].k & 3) return 0; break;                 /* ld [k] */
        case 0x00: case 0x54: case 0x44: case 0x04: case 0x14: break;              /* ld #k, and, or, add, sub */
        case 0x74: case 0x64: if (f[i].k > 31) return 0; break;                    /* rsh, lsh */
        case 0x05: if (f[i].k >= left) return 0; break;                            /* ja */
        case 0x15: case 0x25: case 0x35: case 0x45: if (f[i].jt >= left || f[i].jf >= left) return 0; break;
        case 0x06: break;                                                          /* ret #k */
        default: return 0;
        }
    }
    return n > 0 && f[n - 1].code == 0x06;
}
static uint32_t sf_run(const struct sf *f, const uint32_t *d)
{
    uint32_t a = 0;
    for (;; f++) {
        int yes;
        switch (f->code) {
        case 0x20: a = d[f->k >> 2]; continue;
        case 0x00: a = f->k; continue;
        case 0x54: a &= f->k; continue;
        case 0x44: a |= f->k; continue;
        case 0x04: a += f->k; continue;
        case 0x14: a -= f->k; continue;
        case 0x74: a >>= f->k; continue;
        case 0x64: a <<= f->k; continue;
        case 0x05: f += f->k; continue;
        case 0x15: yes = a == f->k; break;
        case 0x25: yes = a > f->k; break;
        case 0x35: yes = a >= f->k; break;
        case 0x45: yes = (a & f->k) != 0; break;
        case 0x06: return f->k;
        default: return 0;
        }
        f += yes ? f->jt : f->jf;
    }
}
static long cage_filter(struct uthread *t, uint64_t mode, uint64_t uprog)
{
    uint8_t h[16];
    uint64_t u;
    uint16_t n;
    if (mode != 2 || !CAGED(t)) return -EINVAL;
    if (ucopy_in(t->up->mm, h, uprog, sizeof h, 1)) return -EFAULT;
    memcpy(&n, h, 2);
    memcpy(&u, h + 8, 8);
    if (!n || n > SF_MAX) return -EINVAL;
    struct cage *c = kzalloc(sizeof *c + n * sizeof(struct sf));
    if (!c) return -ENOMEM;
    if (ucopy_in(t->up->mm, c->f, u, n * sizeof(struct sf), 1)) { kmfree(c); return -EFAULT; }
    if (!sf_good(c->f, n)) { kmfree(c); return -EINVAL; }
    c->refs = 1;
    c->n = n;
    c->up = UCAGE(t->up);                                       /* the process's hold on the older one goes to this one */
    t->up->sa[0].flags = (uint64_t)(uintptr_t)c;
    return 0;
}
static long cage_call(struct uthread *t, long nr)
{
    uint64_t v[8] = { (uint32_t)nr | 0xC000003Eull << 32, t->regs.rip, UARG0(t), UARG1(t), UARG2(t), UARG3(t), UARG4(t), UARG5(t) };
    uint32_t d[16];                                             /* struct seccomp_data, which a filter reads in 32-bit words */
    for (int i = 0; i < 8; i++) { d[2 * i] = (uint32_t)v[i]; d[2 * i + 1] = (uint32_t)(v[i] >> 32); }
    uint32_t worst = 0x7fff0000;
    for (struct cage *c = UCAGE(t->up); c; c = c->up) {
        uint32_t a = c->n ? sf_run(c->f, d) : 0x7fff0000;
        if ((int32_t)(a & 0xffff0000) < (int32_t)(worst & 0xffff0000)) worst = a;
    }
    switch (worst & 0xffff0000) {
    case 0x7fff0000: case 0x7ffc0000: break;
    case 0x00050000: return -(long)(worst & 0xffff);
    default:
        klog(KLOG_WARN, "linux: pid %d (%s) called %ld, which its own filter forbids: ended", proc_pid(t->p), proc_name(t->p), nr);
        ux_group_exit(t, 31);
    }
    return nr == DV_SYS_FENCE || nr == 1024 ? -EPERM : NEED;    /* a program started by the kernel would be outside */
}
