/* pw_base.c -- screen-share, libpipewire-0.3.so.0 for Discord (pw.h): memory, text, the log, properties, listeners, and the
 * functions of libpipewire that need nothing else.  No pointer in static data (pw.h). */
#include "pw.h"

enum { NR_read = 0, NR_write = 1, NR_open = 2, NR_close = 3, NR_mmap = 9, NR_munmap = 11, NR_getpid = 39, NR_clock_gettime = 228 };

/* ------------------------------------------------------------ memory: a mapping of its own for each piece (we keep few, and
 * no list of free pieces means nothing shared between Discord's threads but the system's own bookkeeping) */
void *pwi_alloc(size_t n)
{
    size_t all = (n + 16 + 4095) & ~(size_t)4095;
    long p = pwi_sys(NR_mmap, 0, (long)all, 3, 0x22, -1, 0);                  /* read, write; private, anonymous */
    if (p < 0 && p > -4096) return 0;
    *(size_t *)p = all;
    return (uint8_t *)p + 16;                            /* the system gives zeroes */
}
void pwi_free(void *p)
{
    if (!p) return;
    uint8_t *b = (uint8_t *)p - 16;
    pwi_sys(NR_munmap, (long)b, (long)*(size_t *)b, 0, 0, 0, 0);
}
void pwi_cpy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
void pwi_set(void *d, int c, size_t n) { uint8_t *a = d; while (n--) *a++ = (uint8_t)c; }
size_t pwi_len(const char *s) { size_t n = 0; while (s && s[n]) n++; return n; }
int pwi_cmp(const char *a, const char *b)
{
    if (!a || !b) return a != b;
    while (*a && *a == *b) a++, b++;
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}
char *pwi_dup(const char *s)
{
    if (!s) return 0;
    size_t n = pwi_len(s);
    char *d = pwi_alloc(n + 1);
    if (d) pwi_cpy(d, s, n);
    return d;
}
uint64_t pwi_now_ns(void)
{
    int64_t ts[2] = { 0, 0 };
    pwi_sys(NR_clock_gettime, 1, (long)ts, 0, 0, 0, 0);                     /* CLOCK_MONOTONIC */
    return (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
}
int pwi_close(int fd) { return fd < 0 ? 0 : (int)pwi_sys(NR_close, fd, 0, 0, 0, 0, 0); }
void pwi_lock(volatile int *l) { while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) { } }
void pwi_unlock(volatile int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

/* ------------------------------------------------------------ the log: only when PW_LOG is there, 256 KB from each process */
static int log_fd = -2, log_pid;
static uint32_t log_sent;
static volatile int log_lk;
static char *num(char *o, char *e, uint64_t v, int base, int neg)
{
    char t[24];
    int n = 0;
    do { int d = (int)(v % (uint64_t)base); t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= (uint64_t)base; } while (v && n < 22);
    if (neg && o < e) *o++ = '-';
    while (n && o < e) *o++ = t[--n];
    return o;
}
void pwi_log(const char *fmt, ...)
{
    if (log_fd == -1) return;
    pwi_lock(&log_lk);
    if (log_fd == -2) {
        log_fd = (int)pwi_sys(NR_open, (long)PW_LOG, 01 | 02000 | 02000000, 0, 0, 0, 0);    /* write, append, close on exec; never made */
        if (log_fd < 0) log_fd = -1;
        log_pid = (int)pwi_sys(NR_getpid, 0, 0, 0, 0, 0, 0);
    }
    if (log_fd < 0 || log_sent > 256 * 1024) { pwi_unlock(&log_lk); return; }
    char b[300], *o = b, *e = b + sizeof b - 1;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    const char *pre = "pwcast ";
    while (*pre) *o++ = *pre++;
    o = num(o, e, (uint64_t)log_pid, 10, 0);
    *o++ = ' ';
    o = num(o, e, pwi_now_ns() / 1000000u, 10, 0);
    *o++ = ':';
    *o++ = ' ';
    for (const char *f = fmt; *f && o < e; f++) {
        if (*f != '%') { *o++ = *f; continue; }
        f++;
        if (*f == 's') { const char *s = __builtin_va_arg(ap, const char *); if (!s) s = "(null)"; while (*s && o < e) *o++ = *s++; }
        else if (*f == 'd') { int v = __builtin_va_arg(ap, int); o = num(o, e, (uint64_t)(v < 0 ? -(int64_t)v : v), 10, v < 0); }
        else if (*f == 'u') o = num(o, e, __builtin_va_arg(ap, uint32_t), 10, 0);
        else if (*f == 'x') o = num(o, e, __builtin_va_arg(ap, uint32_t), 16, 0);
        else if (*f == 'p') { if (o + 2 < e) { *o++ = '0'; *o++ = 'x'; } o = num(o, e, (uint64_t)(uintptr_t)__builtin_va_arg(ap, void *), 16, 0); }
        else if (!*f) break;
        else *o++ = *f;
    }
    __builtin_va_end(ap);
    *o++ = '\n';
    log_sent += (uint32_t)(o - b);
    pwi_sys(NR_write, log_fd, (long)b, (long)(o - b), 0, 0, 0);
    pwi_unlock(&log_lk);
}

/* ------------------------------------------------------------ listeners (spa_hook_list) */
void pwi_hook_add(struct spa_list *head, struct spa_hook *h, const void *funcs, void *data)
{
    pwi_set(h, 0, sizeof *h);
    h->cb.funcs = funcs;
    h->cb.data = data;
    if (!head->next) head->next = head->prev = head;
    h->link.prev = head->prev;                           /* at the end, as spa_hook_list_append */
    h->link.next = head;
    head->prev->next = &h->link;
    head->prev = &h->link;
}
void pwi_hooks_clean(struct spa_list *head)               /* spa_hook_list_clean: Discord may remove its hook later, harmlessly */
{
    if (!head->next) return;
    while (head->next != head) {
        struct spa_list *l = head->next;
        struct spa_hook *h = (struct spa_hook *)l;
        head->next = l->next;
        l->next->prev = head;
        l->next = l->prev = l;
        if (h->removed) { pwi_busy++; h->removed(h); pwi_busy--; }
    }
}

/* ------------------------------------------------------------ properties */
struct pwi_props { struct pw_properties pub; uint32_t cap; struct spa_dict_item *it; };
const char *pwi_dict_get(const struct spa_dict *d, const char *key)
{
    for (uint32_t i = 0; d && key && i < d->n_items; i++) if (d->items[i].key && !pwi_cmp(d->items[i].key, key)) return d->items[i].value;
    return 0;
}
static struct pwi_props *props_new(void)
{
    struct pwi_props *p = pwi_alloc(sizeof *p);
    if (!p) return 0;
    p->cap = 16;
    if (!(p->it = pwi_alloc(p->cap * sizeof *p->it))) { pwi_free(p); return 0; }
    p->pub.dict.items = p->it;
    return p;
}
int pw_properties_set(struct pw_properties *pp, const char *key, const char *value)
{
    struct pwi_props *p = (struct pwi_props *)pp;
    if (!p || !key) return 0;
    for (uint32_t i = 0; i < p->pub.dict.n_items; i++) {
        if (pwi_cmp(p->it[i].key, key)) continue;
        if (value && !pwi_cmp(p->it[i].value, value)) return 0;
        pwi_free((void *)p->it[i].value);
        if (value) { p->it[i].value = pwi_dup(value); return 1; }
        pwi_free((void *)p->it[i].key);
        p->it[i] = p->it[--p->pub.dict.n_items];
        return 1;
    }
    if (!value) return 0;
    if (p->pub.dict.n_items == p->cap) {
        struct spa_dict_item *n = pwi_alloc(p->cap * 2 * sizeof *n);
        if (!n) return 0;
        pwi_cpy(n, p->it, p->cap * sizeof *n);
        pwi_free(p->it);
        p->it = n;
        p->cap *= 2;
        p->pub.dict.items = n;
    }
    p->it[p->pub.dict.n_items].key = pwi_dup(key);
    p->it[p->pub.dict.n_items].value = pwi_dup(value);
    p->pub.dict.n_items++;
    return 1;
}
struct pw_properties *pw_properties_new(const char *key, ...)
{
    struct pwi_props *p = props_new();
    __builtin_va_list ap;
    __builtin_va_start(ap, key);
    for (const char *k = key; k && p; k = __builtin_va_arg(ap, const char *)) pw_properties_set(&p->pub, k, __builtin_va_arg(ap, const char *));
    __builtin_va_end(ap);
    return p ? &p->pub : 0;
}
struct pw_properties *pw_properties_new_dict(const struct spa_dict *d)
{
    struct pwi_props *p = props_new();
    for (uint32_t i = 0; p && d && i < d->n_items; i++) pw_properties_set(&p->pub, d->items[i].key, d->items[i].value);
    return p ? &p->pub : 0;
}
struct pw_properties *pw_properties_copy(const struct pw_properties *q) { return pw_properties_new_dict(q ? &q->dict : 0); }
/* "key=value key2=\"two words\"", as webrtc writes them; braces, commas and colons are spaces */
struct pw_properties *pw_properties_new_string(const char *s)
{
    struct pwi_props *p = props_new();
    char k[128], v[256];
    while (p && s && *s) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == ',' || *s == '{' || *s == '}') s++;
        size_t n = 0;
        while (*s && *s != '=' && *s != ':' && *s != ' ' && n + 1 < sizeof k) k[n++] = *s++;
        k[n] = 0;
        while (*s == ' ') s++;
        if (*s != '=' && *s != ':') { while (*s && *s != ' ') s++; continue; }
        s++;
        while (*s == ' ') s++;
        n = 0;
        if (*s == '"') { s++; while (*s && *s != '"' && n + 1 < sizeof v) v[n++] = *s++; if (*s == '"') s++; }
        else while (*s && *s != ' ' && *s != ',' && *s != '}' && n + 1 < sizeof v) v[n++] = *s++;
        v[n] = 0;
        if (k[0]) pw_properties_set(&p->pub, k, v);
    }
    return p ? &p->pub : 0;
}
const char *pw_properties_get(const struct pw_properties *p, const char *key) { return p ? pwi_dict_get(&p->dict, key) : 0; }
void pw_properties_clear(struct pw_properties *pp)
{
    struct pwi_props *p = (struct pwi_props *)pp;
    if (!p) return;
    for (uint32_t i = 0; i < p->pub.dict.n_items; i++) { pwi_free((void *)p->it[i].key); pwi_free((void *)p->it[i].value); }
    p->pub.dict.n_items = 0;
}
void pw_properties_free(struct pw_properties *pp)
{
    struct pwi_props *p = (struct pwi_props *)pp;
    if (!p) return;
    pw_properties_clear(pp);
    pwi_free(p->it);
    pwi_free(p);
}

/* ------------------------------------------------------------ the rest of what Discord looks up */
extern void pwi_tables_loop(void), pwi_tables_core(void);
static volatile int tables_lk, tables_done;
void pw_tables(void)
{
    if (__atomic_load_n(&tables_done, __ATOMIC_ACQUIRE)) return;
    pwi_lock(&tables_lk);
    if (!tables_done) { pwi_tables_loop(); pwi_tables_core(); __atomic_store_n(&tables_done, 1, __ATOMIC_RELEASE); }
    pwi_unlock(&tables_lk);
}
void pw_init(int *argc, char ***argv) { (void)argc; (void)argv; pw_tables(); pwi_log("pw_init (DeviOS's stand-in, screen-share)"); }
void pw_deinit(void) { }
const char *pw_get_library_version(void) { return PW_VERSION_STR; }
/* what libpipewire copies for a program (pw_*_info_update) and frees here: we never hand out such a copy */
void pw_client_info_free(void *i) { (void)i; }
void pw_device_info_free(void *i) { (void)i; }
void pw_factory_info_free(void *i) { (void)i; }
void pw_link_info_free(void *i) { (void)i; }
void pw_module_info_free(void *i) { (void)i; }
void pw_node_info_free(void *i) { (void)i; }
void pw_port_info_free(void *i) { (void)i; }
