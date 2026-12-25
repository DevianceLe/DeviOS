/* gpudemo.c -- a ring-3 DeviOS program that drives the Radeon through Linux's amdgpu
 * DRM interface (/dev/dri/renderD128, kernel/addons/gpu/gpu_drm.c) with plain ioctls, the way RADV and libdrm do:
 *
 *   1. VERSION, INFO (DEV_INFO), a context, two syncobjs;
 *   2. four buffers: code (GTT), image A and image B (VRAM, 256 x 256 BGRA), a user-fence page (GTT),
 *      each mapped into this program's own GPU VM (GEM_VA) and into its address space (GEM_MMAP + mmap);
 *   3. a COMPUTE job: a hand-assembled GFX9 shader writes A[i] = base + 3 * i (65536 threads), and
 *      signals syncobj 1;
 *   4. a GFX job that waits for syncobj 1: CP DMA copies A into B (a blit) and clears a rectangle of B;
 *      it signals syncobj 2;
 *   5. SYNCOBJ_WAIT on syncobj 2, WAIT_CS, the user fences; the CPU checks every pixel of A and B;
 *   6. DEVIOS_SHOW: B in a desktop window (until the Wayland compositor takes buffers).
 *
 * Built by the OS's own compiler (build.dv step gpudemo -> /usr/bin/gpudemo) with compiler/runtime.c
 * (-DRT_ABI_LINUX).  usage: gpudemo [LOGFILE]  (the lines also go to LOGFILE; the gpu self-test passes one).
 * Exit 0 = every check passed. */
#include "rt.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long i64;

/* ------------------------------------------------------------ system calls */
#define NR_CLOSE   3
#define NR_MMAP    9
#define NR_MUNMAP 11
#define NR_IOCTL  16
#define NR_OPEN    2
#define NR_CLOCK 228

static long sys6(long nr, long a, long b, long c, long d, long e, long f)
{
    long args[6];
    long *p = args, ret, junk;
    args[0] = a; args[1] = b; args[2] = c; args[3] = d; args[4] = e; args[5] = f;
    __asm__ volatile ("movq 0(%%rcx), %%rdi\n\t"
                      "movq 8(%%rcx), %%rsi\n\t"
                      "movq 16(%%rcx), %%rdx\n\t"
                      "movq 24(%%rcx), %%r10\n\t"
                      "movq 32(%%rcx), %%r8\n\t"
                      "movq 40(%%rcx), %%r9\n\t"
                      "syscall"
                      : "=a"(ret), "=c"(junk)
                      : "0"(nr), "1"(p)
                      : "rdi", "rsi", "rdx", "r8", "r9", "r10", "r11", "memory", "cc");
    return ret;
}

static i64 now_ns(void)
{
    i64 ts[2];
    ts[0] = ts[1] = 0;
    sys6(NR_CLOCK, 1, (long)ts, 0, 0, 0, 0);                    /* CLOCK_MONOTONIC */
    return ts[0] * 1000000000ll + ts[1];
}

/* ------------------------------------------------------------ output */
static int logfd = -1;
static char line[256];
static int ll;

static void put(const char *s)
{
    while (*s && ll < (int)sizeof line - 2) line[ll++] = *s++;
}

static void putu(u64 v)
{
    char b[24];
    int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) { char c[2]; c[0] = b[--n]; c[1] = 0; put(c); }
}

static void puth(u64 v)
{
    char c[2];
    int sh = 60;
    put("0x");
    while (sh > 0 && !((v >> sh) & 15)) sh -= 4;
    for (; sh >= 0; sh -= 4) { c[0] = "0123456789abcdef"[(v >> sh) & 15]; c[1] = 0; put(c); }
}

static void end(void)
{
    line[ll++] = '\n';
    rt_write(1, line, (unsigned long)ll);
    if (logfd >= 0) rt_write(logfd, line, (unsigned long)ll);
    ll = 0;
}

static int fail(const char *what, long r)
{
    put("gpudemo: FAILED "); put(what);
    if (r < 0) { put(": error "); putu((u64)-r); }
    end();
    return 1;
}

/* ------------------------------------------------------------ the uAPI (include/drm-uapi, Linux 6.16) */
#define IOC(dir, nr, size) (((u32)(dir) << 30) | ((u32)(size) << 16) | (0x64u << 8) | (u32)(nr))
#define IOW  1
#define IOWR 3
#define DRM_VERSION          IOC(IOWR, 0x00, 64)
#define DRM_GEM_CLOSE        IOC(IOW,  0x09, 8)
#define DRM_SYNCOBJ_CREATE   IOC(IOWR, 0xBF, 8)
#define DRM_SYNCOBJ_DESTROY  IOC(IOWR, 0xC0, 8)
#define DRM_SYNCOBJ_WAIT     IOC(IOWR, 0xC3, 40)
#define AMDGPU_GEM_CREATE    IOC(IOWR, 0x40, 32)
#define AMDGPU_GEM_MMAP      IOC(IOWR, 0x41, 8)
#define AMDGPU_CTX           IOC(IOWR, 0x42, 16)
#define AMDGPU_CS            IOC(IOWR, 0x44, 24)
#define AMDGPU_INFO          IOC(IOW,  0x45, 32)
#define AMDGPU_GEM_VA        IOC(IOW,  0x48, 64)
#define AMDGPU_WAIT_CS       IOC(IOWR, 0x49, 32)
#define DEVIOS_SHOW          IOC(IOW,  0x60, 56)

static int fd = -1;

static long io(u32 req, void *arg) { return sys6(NR_IOCTL, fd, req, (long)arg, 0, 0, 0); }

static void zero(void *p, unsigned long n) { rt_memset(p, 0, n); }
static void w32(void *p, unsigned long off, u32 v) { rt_memcpy((u8 *)p + off, &v, 4); }
static void w64(void *p, unsigned long off, u64 v) { rt_memcpy((u8 *)p + off, &v, 8); }
static u32 r32(const void *p, unsigned long off) { u32 v; rt_memcpy(&v, (const u8 *)p + off, 4); return v; }
static u64 r64(const void *p, unsigned long off) { u64 v; rt_memcpy(&v, (const u8 *)p + off, 8); return v; }

struct bo { u32 handle; u64 size, va; void *cpu; };

/* a buffer: created, mapped at va in the GPU VM, mapped for the CPU */
static int bo_make(struct bo *b, u64 size, u32 domain, u64 flags, u64 va, u32 vaflags, const char *name)
{
    u8 a[64];
    long r;
    zero(a, 32);
    w64(a, 0, size); w64(a, 8, 4096); w64(a, 16, domain); w64(a, 24, flags);
    if ((r = io(AMDGPU_GEM_CREATE, a)) < 0) return fail("GEM_CREATE", r);
    b->handle = r32(a, 0);
    b->size = size;
    b->va = va;
    zero(a, 64);
    w32(a, 0, b->handle); w32(a, 8, 1); w32(a, 12, vaflags); w64(a, 16, va); w64(a, 24, 0); w64(a, 32, size);
    if ((r = io(AMDGPU_GEM_VA, a)) < 0) return fail("GEM_VA map", r);
    zero(a, 8);
    w32(a, 0, b->handle);
    if ((r = io(AMDGPU_GEM_MMAP, a)) < 0) return fail("GEM_MMAP", r);
    long m = sys6(NR_MMAP, 0, (long)size, 3, 1, fd, (long)r64(a, 0));     /* PROT_READ|WRITE, MAP_SHARED */
    if (m < 0 && m > -4096) return fail("mmap", m);
    b->cpu = (void *)m;
    put("gpudemo: buffer "); put(name); put(": handle "); putu(b->handle); put(", ");
    putu(size >> 10); put(domain == 4 ? " KiB VRAM" : " KiB GTT"); put(" at GPU VA "); puth(va);
    put(", CPU "); puth((u64)m);
    end();
    return 0;
}

static void bo_free(struct bo *b)
{
    u8 a[64];
    if (b->cpu) sys6(NR_MUNMAP, (long)b->cpu, (long)b->size, 0, 0, 0, 0);
    zero(a, 64);
    w32(a, 0, b->handle); w32(a, 8, 2); w64(a, 16, b->va); w64(a, 32, b->size);
    io(AMDGPU_GEM_VA, a);
    zero(a, 8);
    w32(a, 0, b->handle);
    io(DRM_GEM_CLOSE, a);
}

/* ------------------------------------------------------------ the GPU's work */
#define PKT3(op, n)   ((3u << 30) | (((op) & 0xFFu) << 8) | (((u32)(n) & 0x3FFFu) << 16))
#define OP_DISPATCH_DIRECT 0x15
#define OP_EVENT_WRITE     0x46
#define OP_DMA_DATA        0x50
#define OP_SET_SH_REG      0x76
#define SH(r)              ((r) - 0x2c00u)

/* the hand-assembled GFX9 (wave64) shader of kernel/addons/gpu/gpu_gfx.c: buf[i] = base + 3 * i,
 * i = group * 64 + thread; s[0:1] = buf, s2 = base (user data), s3 = group id */
static const u32 shader[] = {
    0x8E048603u,                        /* s_lshl_b32 s4, s3, 6 */
    0x68020004u,                        /* v_add_u32 v1, s4, v0 */
    0x24040282u,                        /* v_lshlrev_b32 v2, 2, v1 */
    0x7E060201u,                        /* v_mov_b32 v3, s1 */
    0x32040400u,                        /* v_add_co_u32 v2, vcc, s0, v2 */
    0x38060680u,                        /* v_addc_co_u32 v3, vcc, 0, v3, vcc */
    0x10080283u,                        /* v_mul_u32_u24 v4, 3, v1 */
    0x68080802u,                        /* v_add_u32 v4, s2, v4 */
    0xDC708000u, 0x007F0402u,           /* global_store_dword v[2:3], v4, off */
    0xBF8C0000u,                        /* s_waitcnt 0 */
    0xBF810000u,                        /* s_endpgm */
};

static u32 sh(u32 *ib, u32 n, u32 reg, u32 v)
{
    ib[n++] = PKT3(OP_SET_SH_REG, 1);
    ib[n++] = SH(reg);
    ib[n++] = v;
    return n;
}

static u32 compute_ib(u32 *ib, u64 code, u64 dst, u32 base, u32 groups)
{
    u32 n = 0;
    n = sh(ib, n, 0x2e0c, (u32)(code >> 8));            /* COMPUTE_PGM_LO */
    n = sh(ib, n, 0x2e0d, (u32)(code >> 40));           /* COMPUTE_PGM_HI */
    n = sh(ib, n, 0x2e12, 1u | (2u << 6));              /* COMPUTE_PGM_RSRC1: 8 VGPRs, 24 SGPRs */
    n = sh(ib, n, 0x2e13, (3u << 1) | (1u << 7));       /* COMPUTE_PGM_RSRC2: 3 user SGPRs, group id X */
    n = sh(ib, n, 0x2e15, 0);                           /* COMPUTE_RESOURCE_LIMITS */
    n = sh(ib, n, 0x2e18, 0);                           /* COMPUTE_TMPRING_SIZE */
    n = sh(ib, n, 0x2e16, 0xFFFFFFFFu);                 /* COMPUTE_STATIC_THREAD_MGMT_SE0..3 */
    n = sh(ib, n, 0x2e17, 0xFFFFFFFFu);
    n = sh(ib, n, 0x2e19, 0xFFFFFFFFu);
    n = sh(ib, n, 0x2e1a, 0xFFFFFFFFu);
    n = sh(ib, n, 0x2e07, 64);                          /* COMPUTE_NUM_THREAD_X/Y/Z */
    n = sh(ib, n, 0x2e08, 1);
    n = sh(ib, n, 0x2e09, 1);
    n = sh(ib, n, 0x2e04, 0);                           /* COMPUTE_START_X/Y/Z */
    n = sh(ib, n, 0x2e05, 0);
    n = sh(ib, n, 0x2e06, 0);
    n = sh(ib, n, 0x2e40, (u32)dst);                    /* COMPUTE_USER_DATA_0..2 */
    n = sh(ib, n, 0x2e41, (u32)(dst >> 32));
    n = sh(ib, n, 0x2e42, base);
    ib[n++] = PKT3(OP_DISPATCH_DIRECT, 3);
    ib[n++] = groups;
    ib[n++] = 1;
    ib[n++] = 1;
    ib[n++] = 1u | 4u;                                  /* COMPUTE_SHADER_EN, FORCE_START_AT_000 */
    ib[n++] = PKT3(OP_EVENT_WRITE, 0);
    ib[n++] = 7u | (4u << 8);                           /* CS_PARTIAL_FLUSH */
    return n;
}

/* CP DMA: dst = src (bytes), then fill rows of a rectangle with v */
#define W 256
#define H 256
#define RX 64
#define RY 96
#define RW 128
#define RH 64
#define FILL 0xFFE8B0F8u                                /* a light orchid */
#define BASE 0xFF400000u

static u32 gfx_ib(u32 *ib, u64 src, u64 dst)
{
    u32 n = 0, bytes = W * H * 4;
    ib[n++] = PKT3(OP_DMA_DATA, 5);
    ib[n++] = (1u << 31) | (3u << 29) | (3u << 20);     /* CP_SYNC, memory -> memory, both through L2 */
    ib[n++] = (u32)src;
    ib[n++] = (u32)(src >> 32);
    ib[n++] = (u32)dst;
    ib[n++] = (u32)(dst >> 32);
    ib[n++] = bytes | (1u << 30);                       /* RAW_WAIT */
    for (u32 y = RY; y < RY + RH; y++) {
        u64 a = dst + ((u64)y * W + RX) * 4;
        ib[n++] = PKT3(OP_DMA_DATA, 5);
        ib[n++] = (1u << 31) | (2u << 29) | (3u << 20); /* CP_SYNC, from DATA, to memory through L2 */
        ib[n++] = FILL;
        ib[n++] = 0;
        ib[n++] = (u32)a;
        ib[n++] = (u32)(a >> 32);
        ib[n++] = (RW * 4) | (1u << 30);
    }
    return n;
}

/* one job: an IB on ip (0 gfx, 1 compute), its user fence at fence + fo, optional in/out syncobjs */
static u64 chunk_data[4][8];
static u64 chunk_hdr[4][2];
static u64 chunk_ptr[4];

static long submit(u32 ctx, u32 ip, u64 ib_va, u32 ib_dw, u32 fence_handle, u32 fo, u32 so_in, u32 so_out)
{
    u32 n = 0;
    u8 a[24];
    zero(chunk_data, sizeof chunk_data);
    w32(chunk_data[n], 4, 0); w64(chunk_data[n], 8, ib_va); w32(chunk_data[n], 16, ib_dw * 4);
    w32(chunk_data[n], 20, ip);
    w32(chunk_hdr[n], 0, 1); w32(chunk_hdr[n], 4, 8); w64(chunk_hdr[n], 8, (u64)chunk_data[n]);   /* IB */
    n++;
    w32(chunk_data[n], 0, fence_handle); w32(chunk_data[n], 4, fo);
    w32(chunk_hdr[n], 0, 2); w32(chunk_hdr[n], 4, 2); w64(chunk_hdr[n], 8, (u64)chunk_data[n]);   /* FENCE */
    n++;
    if (so_in) {
        w32(chunk_data[n], 0, so_in);
        w32(chunk_hdr[n], 0, 4); w32(chunk_hdr[n], 4, 1); w64(chunk_hdr[n], 8, (u64)chunk_data[n]); /* SYNCOBJ_IN */
        n++;
    }
    if (so_out) {
        w32(chunk_data[n], 0, so_out);
        w32(chunk_hdr[n], 0, 5); w32(chunk_hdr[n], 4, 1); w64(chunk_hdr[n], 8, (u64)chunk_data[n]); /* SYNCOBJ_OUT */
        n++;
    }
    for (u32 i = 0; i < n; i++) chunk_ptr[i] = (u64)chunk_hdr[i];
    zero(a, 24);
    w32(a, 0, ctx); w32(a, 8, n); w64(a, 16, (u64)chunk_ptr);
    long r = io(AMDGPU_CS, a);
    return r < 0 ? r : (long)r64(a, 0);
}

/* ------------------------------------------------------------ main */
int main(int argc, char **argv)
{
    u8 a[64];
    long r;
    if (argc > 1) logfd = rt_open(argv[1], RT_O_WRITE);
    i64 t0 = now_ns();
    fd = (int)sys6(NR_OPEN, (long)"/dev/dri/renderD128", 02000002, 0, 0, 0, 0);      /* O_RDWR | O_CLOEXEC */
    if (fd < 0) return fail("open /dev/dri/renderD128", fd);

    char name[16], date[16], desc[48];
    zero(a, 64); zero(name, sizeof name); zero(desc, sizeof desc);
    w64(a, 16, sizeof name - 1); w64(a, 24, (u64)name);
    w64(a, 32, sizeof date - 1); w64(a, 40, (u64)date);
    w64(a, 48, sizeof desc - 1); w64(a, 56, (u64)desc);
    if ((r = io(DRM_VERSION, a)) < 0) return fail("VERSION", r);
    put("gpudemo: /dev/dri/renderD128: "); put(name); put(" "); putu(r32(a, 0)); put("."); putu(r32(a, 4));
    put("."); putu(r32(a, 8)); put(" ("); put(desc); put(")");
    end();

    static u8 dev[448];
    zero(a, 32);
    w64(a, 0, (u64)dev); w32(a, 8, sizeof dev); w32(a, 12, 0x16);
    if ((r = io(AMDGPU_INFO, a)) < 0) return fail("INFO DEV_INFO", r);
    put("gpudemo: device "); puth(r32(dev, 0)); put(" family "); putu(r32(dev, 16)); put(", ");
    putu(r32(dev, 48)); put(" CUs, GPU VA "); puth(r64(dev, 144)); put(".."); puth(r64(dev, 152));
    end();

    zero(a, 16);
    w32(a, 0, 1);
    if ((r = io(AMDGPU_CTX, a)) < 0) return fail("CTX alloc", r);
    u32 ctx = r32(a, 0);
    u32 so[2];
    for (int i = 0; i < 2; i++) {
        zero(a, 8);
        if ((r = io(DRM_SYNCOBJ_CREATE, a)) < 0) return fail("SYNCOBJ_CREATE", r);
        so[i] = r32(a, 0);
    }
    put("gpudemo: context "); putu(ctx); put(", syncobjs "); putu(so[0]); put(" and "); putu(so[1]);
    end();

    struct bo code, ia, ib, fence;
    zero(&code, sizeof code); zero(&ia, sizeof ia); zero(&ib, sizeof ib); zero(&fence, sizeof fence);
    /* VA flags: READ 2, WRITE 4, EXEC 8 */
    if (bo_make(&code, 64 << 10, 2, 0, 0x100000000ull, 2 | 8, "code") ||
        bo_make(&ia, W * H * 4, 4, 1, 0x101000000ull, 2 | 4, "image A") ||        /* CPU_ACCESS_REQUIRED */
        bo_make(&ib, W * H * 4, 4, 1, 0x102000000ull, 2 | 4, "image B") ||
        bo_make(&fence, 4096, 2, 0, 0x103000000ull, 2 | 4, "fence"))
        return 1;

    u32 *cpu_code = code.cpu, *pa = ia.cpu, *pb = ib.cpu;
    volatile u64 *uf = fence.cpu;
    for (u32 i = 0; i < sizeof shader / 4; i++) cpu_code[i] = shader[i];
    for (u32 i = 0; i < W * H; i++) { pa[i] = 0xEEEEEEEEu; pb[i] = 0xDDDDDDDDu; }
    uf[0] = uf[1] = 0;
    u32 *cib = cpu_code + 0x1000 / 4, *gib = cpu_code + 0x2000 / 4;
    u32 cn = compute_ib(cib, code.va, ia.va, BASE, W * H / 64);
    u32 gn = gfx_ib(gib, ia.va, ib.va);

    i64 t1 = now_ns();
    long cseq = submit(ctx, 1, code.va + 0x1000, cn, fence.handle, 0, 0, so[0]);
    if (cseq < 0) return fail("CS compute", cseq);
    long gseq = submit(ctx, 0, code.va + 0x2000, gn, fence.handle, 8, so[0], so[1]);
    if (gseq < 0) return fail("CS gfx", gseq);
    put("gpudemo: submitted: compute job "); putu((u64)cseq); put(" ("); putu(cn); put(" dwords, 1024 x 64 threads), gfx job ");
    putu((u64)gseq); put(" ("); putu(gn); put(" dwords: blit 256 KiB + clear 128 x 64), waiting on syncobj "); putu(so[1]);
    end();

    zero(a, 40);
    w64(a, 0, (u64)&so[1]); w64(a, 8, (u64)(now_ns() + 2000000000ll)); w32(a, 16, 1); w32(a, 20, 1);  /* WAIT_ALL */
    if ((r = io(DRM_SYNCOBJ_WAIT, a)) < 0) return fail("SYNCOBJ_WAIT", r);
    i64 t2 = now_ns();
    zero(a, 32);
    w64(a, 0, (u64)gseq); w64(a, 8, 0); w32(a, 16, 0);
    if ((r = io(AMDGPU_WAIT_CS, a)) < 0) return fail("WAIT_CS", r);
    u64 busy = r64(a, 0);

    u32 bad_a = 0, bad_b = 0, first_b = ~0u;
    for (u32 i = 0; i < W * H; i++) {
        u32 x = i % W, y = i / W, want = BASE + 3 * i;
        if (pa[i] != want) bad_a++;
        if (x >= RX && x < RX + RW && y >= RY && y < RY + RH) want = FILL;
        if (pb[i] != want) { if (first_b == ~0u) first_b = i; bad_b++; }
    }
    put("gpudemo: done in "); putu((u64)(t2 - t1) / 1000); put(" us: syncobj signalled, WAIT_CS busy "); putu(busy);
    put(", user fences compute "); putu(uf[0]); put(" gfx "); putu(uf[1]);
    end();
    put("gpudemo: the CPU checked "); putu(W * H); put(" pixels of A (compute) and B (blit + clear): ");
    putu(bad_a); put(" and "); putu(bad_b); put(" wrong");
    if (bad_b) { put(" (B["); putu(first_b); put("] = "); puth(pb[first_b]); put(")"); }
    end();
    int ok = !bad_a && !bad_b && !busy && uf[0] == (u64)cseq && uf[1] == (u64)gseq;

    zero(a, 56);
    w32(a, 0, ib.handle); w32(a, 4, W); w32(a, 8, H); w32(a, 12, W * 4); w64(a, 16, 0);
    rt_memcpy(a + 24, "GPU: compute + blit (gpudemo)", 30);
    /* the kernel has no windows any more: -EOPNOTSUPP (95) is not a failure */
    if ((r = io(DEVIOS_SHOW, a)) < 0 && r != -95) { fail("DEVIOS_SHOW", r); ok = 0; }
    else if (r < 0) { put("gpudemo: DEVIOS_SHOW: no kernel windows (the compositor shows buffers)"); end(); }

    bo_free(&code); bo_free(&ia); bo_free(&ib); bo_free(&fence);
    for (int i = 0; i < 2; i++) { zero(a, 8); w32(a, 0, so[i]); io(DRM_SYNCOBJ_DESTROY, a); }
    zero(a, 16); w32(a, 0, 2); w32(a, 8, ctx); io(AMDGPU_CTX, a);
    sys6(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    put(ok ? "gpudemo: PASS" : "gpudemo: FAIL"); put(" ("); putu((u64)(now_ns() - t0) / 1000000); put(" ms in all)");
    end();
    if (logfd >= 0) rt_close(logfd);
    return ok ? 0 : 1;
}
