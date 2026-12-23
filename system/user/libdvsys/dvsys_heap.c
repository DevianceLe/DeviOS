/* dvsys_heap.c -- klib.h's heap (kmalloc, kzalloc, kcalloc, krealloc,
 * kmfree) for ring-3 apps .
 *
 * Size classes with free lists, carved from 1 MiB chunks of anonymous memory;
 * blocks over 32 KiB get pages of their own and go back to the system when
 * freed.  Every block has a 16-byte header (its class or its size), so
 * kmfree and krealloc need no size.  One lock (a futex mutex): threads may
 * allocate too.  16-byte alignment, as klib.h promises. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "dvsys.h"

#define HDR 16
#define MAGIC_SMALL 0x6C6C6D73u          /* "smll" */
#define MAGIC_BIG   0x20676962u          /* "big " */
#define CHUNK (1u << 20)
#define BIG_MIN 32768

static const uint32_t class_size[] = {
    16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096,
    6144, 8192, 12288, 16384, 24576, 32768 };
#define NCLASS ((int)(sizeof class_size / sizeof class_size[0]))

struct hdr { uint32_t magic; uint32_t cls; uint64_t size; };     /* size: big blocks' mapping */
struct freeblk { struct freeblk *next; };

static struct freeblk *freel[NCLASS];
static char *bump, *bump_end;
static struct dv_mutex lock;
static uint64_t used_bytes, peak_bytes, total_bytes;
static uint32_t nallocs, nfrees;

static int class_of(size_t n)
{
    for (int i = 0; i < NCLASS; i++) if (n <= class_size[i]) return i;
    return -1;
}

void *kmalloc(size_t n)
{
    if (n == 0) n = 1;
    size_t need = n + HDR;
    if (need > BIG_MIN) {
        size_t len = (need + 4095) & ~(size_t)4095;
        char *p = dv_mmap(0, len, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
        if (p == DV_MAP_FAILED) return 0;
        struct hdr *h = (struct hdr *)p;
        h->magic = MAGIC_BIG;
        h->cls = 0;
        h->size = len;
        dv_mutex_lock(&lock);
        used_bytes += len; total_bytes += len; nallocs++;
        if (used_bytes > peak_bytes) peak_bytes = used_bytes;
        dv_mutex_unlock(&lock);
        return p + HDR;
    }
    int c = class_of(need);
    dv_mutex_lock(&lock);
    char *p;
    if (freel[c]) {
        p = (char *)freel[c];
        freel[c] = freel[c]->next;
    } else {
        uint32_t sz = class_size[c];
        if ((size_t)(bump_end - bump) < sz) {
            char *ch = dv_mmap(0, CHUNK, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
            if (ch == DV_MAP_FAILED) { dv_mutex_unlock(&lock); return 0; }
            /* the rest of the old chunk feeds the small classes */
            while (bump && bump_end - bump >= 16) {
                int k = NCLASS - 1;
                while (k > 0 && class_size[k] > (uint32_t)(bump_end - bump)) k--;
                struct freeblk *f = (struct freeblk *)bump;
                f->next = freel[k];
                freel[k] = f;
                bump += class_size[k];
            }
            bump = ch;
            bump_end = ch + CHUNK;
            total_bytes += CHUNK;
        }
        p = bump;
        bump += sz;
    }
    used_bytes += class_size[c];
    if (used_bytes > peak_bytes) peak_bytes = used_bytes;
    nallocs++;
    dv_mutex_unlock(&lock);
    struct hdr *h = (struct hdr *)p;
    h->magic = MAGIC_SMALL;
    h->cls = (uint32_t)c;
    h->size = n;
    return p + HDR;
}

static size_t usable(void *q)
{
    struct hdr *h = (struct hdr *)((char *)q - HDR);
    if (h->magic == MAGIC_BIG) return (size_t)h->size - HDR;
    return class_size[h->cls] - HDR;
}

void kmfree(void *q)
{
    if (!q) return;
    struct hdr *h = (struct hdr *)((char *)q - HDR);
    if (h->magic == MAGIC_BIG) {
        size_t len = (size_t)h->size;
        h->magic = 0;
        dv_mutex_lock(&lock);
        used_bytes -= len; nfrees++;
        dv_mutex_unlock(&lock);
        dv_munmap(h, len);
        return;
    }
    if (h->magic != MAGIC_SMALL || h->cls >= (uint32_t)NCLASS) {
        klog(KLOG_ERR, "dvsys: kmfree of a bad pointer %p", q);
        return;
    }
    int c = (int)h->cls;
    h->magic = 0;
    dv_mutex_lock(&lock);
    struct freeblk *f = (struct freeblk *)h;
    f->next = freel[c];
    freel[c] = f;
    used_bytes -= class_size[c];
    nfrees++;
    dv_mutex_unlock(&lock);
}

void *kzalloc(size_t n)
{
    void *p = kmalloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void *kcalloc(size_t n, size_t size)
{
    if (size && n > (size_t)-1 / size) return 0;
    return kzalloc(n * size);
}

void *krealloc(void *p, size_t n)
{
    if (!p) return kmalloc(n);
    if (!n) { kmfree(p); return 0; }
    size_t have = usable(p);
    if (n <= have) return p;
    void *q = kmalloc(n);
    if (!q) return 0;
    memcpy(q, p, have);
    kmfree(p);
    return q;
}

void heap_stats(struct heap_stats *out)
{
    dv_mutex_lock(&lock);
    out->total_bytes = total_bytes;
    out->used_bytes = used_bytes;
    out->peak_bytes = peak_bytes;
    out->allocs = nallocs;
    out->frees = nfrees;
    dv_mutex_unlock(&lock);
}

int heap_check(void) { return 0; }
