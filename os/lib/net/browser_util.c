/* browser_util.c -- the browser engine's allocation helpers: a chunked
 * arena (one per document and per layout, freed in one go, so navigating
 * leaks nothing) and a growable byte buffer.  Portable (also the host
 * harness). */
#include "browser.h"

#define CHUNK (64 * 1024)

struct chunk {
    struct chunk *next;
    size_t used, cap;
    /* data follows, 16-aligned */
};

struct br_arena {
    struct chunk *head;
    size_t total;
};

struct br_arena *br_arena_new(void)
{
    return kzalloc(sizeof(struct br_arena));
}

void br_arena_free(struct br_arena *a)
{
    if (!a) return;
    struct chunk *c = a->head;
    while (c) {
        struct chunk *n = c->next;
        kmfree(c);
        c = n;
    }
    kmfree(a);
}

size_t br_arena_bytes(struct br_arena *a) { return a ? a->total : 0; }

void *br_alloc(struct br_arena *a, size_t n)
{
    if (!a) return 0;
    n = (n + 15) & ~(size_t)15;
    struct chunk *c = a->head;
    if (!c || c->cap - c->used < n) {
        size_t cap = n > CHUNK / 2 ? n : CHUNK;
        struct chunk *nc = kmalloc(sizeof(struct chunk) + 16 + cap);
        if (!nc) return 0;
        nc->used = 0;
        nc->cap = cap;
        a->total += cap;
        if (c && n > CHUNK / 2) {           /* a big block: keep filling the current chunk */
            nc->next = c->next;
            c->next = nc;
        } else {
            nc->next = c;
            a->head = nc;
        }
        c = nc;
    }
    char *base = (char *)(((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15);
    void *p = base + c->used;
    c->used += n;
    memset(p, 0, n);
    return p;
}

char *br_strndup(struct br_arena *a, const char *s, size_t n)
{
    char *p = br_alloc(a, n + 1);
    if (!p) return 0;
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *br_strdup(struct br_arena *a, const char *s)
{
    return br_strndup(a, s, strlen(s));
}

void br_buf_put(struct br_buf *b, const void *d, size_t n)
{
    if (b->oom) return;
    if (b->len + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 256;
        while (c < b->len + n + 1) c *= 2;
        char *p = krealloc(b->p, c);
        if (!p) { b->oom = 1; return; }
        b->p = p;
        b->cap = c;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
    b->p[b->len] = 0;
}

void br_buf_putc(struct br_buf *b, char c) { br_buf_put(b, &c, 1); }
void br_buf_puts(struct br_buf *b, const char *s) { br_buf_put(b, s, strlen(s)); }

void br_buf_free(struct br_buf *b)
{
    kmfree(b->p);
    b->p = 0;
    b->len = b->cap = 0;
    b->oom = 0;
}

char *br_buf_cstr(struct br_buf *b)
{
    if (b->oom) return 0;
    if (!b->p) br_buf_put(b, "", 0);
    return b->oom ? 0 : b->p;
}
