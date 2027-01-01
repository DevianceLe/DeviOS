/* aml.c -- a small ACPI AML interpreter (aml.h): enough of ACPI 6's AML to
 * load the DSDT and SSDTs and run what Linux runs before S5: _TTS, _PTS,
 * _PRW (and the GPRW-style methods behind it), _DSW, _PSW, power resources.
 *
 * How it works: AML is run straight from the table bytes.  Loading a table
 * runs its top level: Scope, Device, Method (the body is only remembered),
 * Name, OperationRegion (the address and length are read at first use, as
 * ACPICA does), Field, IndexField, BankField, If/Else at the top level.  A
 * method runs by parsing its body as it goes; names resolve at that moment
 * (so a call knows its argument count from the namespace), and the bodies of
 * branches not taken are skipped by their PkgLength.
 *
 * Covered: integers (64 bits, 32 for a DSDT before revision 2), strings,
 * buffers, packages, references (RefOf, Index, DerefOf, CondRefOf), locals
 * and arguments, If/Else/While/Break/Continue/Return, Store and CopyObject
 * with ACPI's implicit conversions, the arithmetic, logic and conversion
 * operators, Concatenate, Mid, Match, SizeOf, ObjectType, buffer fields,
 * field units of SystemMemory, SystemIO and PCI_Config regions (every access
 * type and update rule; Linux's "slack" rule for the region's end), index
 * and bank fields, methods with arguments (nested to AML_CALL_MAX), objects a
 * method creates (gone when it returns), \_OSI as Linux answers it.
 * Mutexes and events do nothing (one thread); Notify does nothing either, unless
 * the host compiles this file with AML_WITH_NOTIFY and gives a handler
 * (aml_set_notify: acpi.ko's OS mode, osmode.c).
 *
 * Not covered (the evaluation stops, aml_why says so): Load/LoadTable,
 * Fatal, other region spaces (EmbeddedControl, SMBus, CMOS, GPIO ...),
 * fields behind a Connection.  Neither _INI nor _REG is run.
 * EmbeddedControl only for a host that compiles this file with AML_WITH_EC
 * and turns it on (aml_set_ec): its bytes go to aml_io as AML_SPACE_EC, one
 * byte an access (sensors.ko's ASUS fan curves; acpi.ko in its OS mode,
 * osmode.c, off by default); i2c-hid does not.
 *
 * aml_check walks a method before it runs for real: every branch of it and of
 * every method it names, without running anything; it fails when one of them
 * could reach a region DeviOS does not serve or an opcode it does not have.
 * acpi.ko runs _PTS only then, so a _PTS never stops half done.
 *
 * Bounds: every byte read is checked against the method's or table's end;
 * AML_OPS_MAX opcodes and AML_SLEEP_MAX_MS of Sleep/Stall per evaluation;
 * AML_DEPTH_MAX nested expressions; AML_ARENA_MAX bytes of memory. */
#include <stdarg.h>
#include "aml.h"

#define AML_ARENA_CHUNK   (64u * 1024)
#define AML_ARENA_MAX     (12u << 20)
#define AML_CALL_MAX      16        /* nested method calls */
#define AML_DEPTH_MAX     48        /* nested expressions, all calls together (the kernel stack) */
#define AML_OPS_MAX       2000000u
#define AML_SLEEP_MAX_MS  5000u
#define AML_OBJ_MAX       (1u << 20)        /* the largest buffer or string made */

/* values */
#define AV_NONE 0
#define AV_INT  1
#define AV_STR  2
#define AV_BUF  3
#define AV_PKG  4
#define AV_REF  5
/* reference kinds */
#define RK_NODE  1
#define RK_SLOT  2      /* a local (idx 0) or an argument (idx 1) */
#define RK_IDX   3      /* element idx of o, o's kind in i */
#define RK_DEBUG 4

/* node types */
#define NT_SCOPE   1
#define NT_DEVICE  2
#define NT_METHOD  3
#define NT_NAME    4
#define NT_REGION  5
#define NT_FIELD   6
#define NT_IFIELD  7
#define NT_BFIELD  8      /* a bank field */
#define NT_BUFFLD  9      /* a buffer field (CreateDWordField ...) */
#define NT_MUTEX   10
#define NT_EVENT   11
#define NT_PROC    12
#define NT_POWER   13
#define NT_THERMAL 14
#define NT_ALIAS   15

#define NF_TEMP    1      /* made by a running method */
#define NF_CONN    2      /* a field unit behind a Connection: not reachable */

#define FLOW_RETURN   1
#define FLOW_BREAK    2
#define FLOW_CONTINUE 3

struct aobj;
struct av {
    uint8_t t, rk;
    uint32_t idx;
    uint64_t i;
    struct aobj *o;
    struct aml_node *n;
    struct av *slot;
};
struct aobj { uint32_t len; uint8_t *b; struct av *e; };

struct aml_node {
    uint32_t name;
    uint8_t type, flags, mflags, space, facc, fupd, rready;
    struct aml_node *parent, *child, *next, *tnext;
    const uint8_t *code, *lim;          /* a method's body; a region's deferred arguments */
    struct av val;                      /* NT_NAME */
    uint64_t base, rlen;                /* NT_REGION */
    int64_t pci;                        /* NT_REGION in PCI_Config: AML_PCI_ADDR(bus, dev, fn, 0), -1 not yet known */
    struct aml_node *r1, *r2;           /* field: region or index unit / data or bank unit; alias: r1 */
    uint64_t bank;
    uint32_t bit, bits;                 /* field units and buffer fields */
    uint32_t seen;                      /* aml_check: walked in check number `seen` */
    struct aobj *bf;                    /* buffer field: its buffer */
    void (*native)(struct aml *a, struct av *args, struct av *out);
};

struct frame {
    struct av loc[8], arg[7], ret;
    struct aml_node *scope, *temps;
    int flow;
};

struct chunk { struct chunk *next; size_t used, cap; };

struct aml {
    struct aml_io io;
    struct chunk *chunks;
    size_t arena;
    struct aml_node *root, *spare;      /* spare: nodes of methods that returned, for reuse */
    uint64_t ones;
    int rev2;
    const uint8_t *pc, *lim;
    struct frame *f;
    struct frame frames[AML_CALL_MAX + 2];
    int ncall, depth, skip, load, probe, err, scan;
    uint32_t gen;                       /* aml_check's count */
    uint32_t ops, sleep_ms, tables, nodes, load_errors, reads, writes;
    uint64_t timer;
    char why[120], load_why[120];
#ifdef AML_WITH_EC
    int ec;                             /* aml_set_ec: EmbeddedControl regions go to aml_io as AML_SPACE_EC */
#endif
#ifdef AML_WITH_NOTIFY
    void (*notify)(struct aml *a, struct aml_node *n, uint64_t v);   /* aml_set_notify: Notify(n, v) goes to the host */
#endif
};

/* a region space this interpreter does not reach (EmbeddedControl only where the host serves it: AML_WITH_EC, aml_set_ec) */
#ifdef AML_WITH_EC
#define AML_SPACE_FAR(a, s) ((s) > AML_SPACE_PCI && !((a)->ec && (s) == AML_SPACE_EC))
#else
#define AML_SPACE_FAR(a, s) ((s) > AML_SPACE_PCI)
#endif

static void exec_one(struct aml *a, const uint8_t *end);

/* ------------------------------------------------------------ small helpers */
static void am_zero(void *p, size_t n) { uint8_t *d = p; while (n--) *d++ = 0; }
static void am_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) *d++ = *s++;
}
static size_t am_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

/* why: a tiny formatter: %s, %c, %d, %x (int), %lx (long) */
static void am_put(char *b, int cap, int *k, char c) { if (*k < cap - 1) b[(*k)++] = c; }
static void am_puthex(char *b, int cap, int *k, uint64_t v)
{
    char t[17];
    int n = 0;
    do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v && n < 16);
    while (n) am_put(b, cap, k, t[--n]);
}
static void am_putdec(char *b, int cap, int *k, long v)
{
    char t[21];
    int n = 0;
    unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v;
    if (v < 0) am_put(b, cap, k, '-');
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < 20);
    while (n) am_put(b, cap, k, t[--n]);
}

static void fail(struct aml *a, const char *f, ...)
{
    if (a->err) return;
    a->err = 1;
    va_list ap;
    va_start(ap, f);
    int k = 0, cap = (int)sizeof a->why;
    for (; *f; f++) {
        if (*f != '%') { am_put(a->why, cap, &k, *f); continue; }
        f++;
        int lng = 0;
        if (*f == 'l') { lng = 1; f++; }
        if (*f == 's') { const char *s = va_arg(ap, const char *); while (s && *s) am_put(a->why, cap, &k, *s++); }
        else if (*f == 'c') am_put(a->why, cap, &k, (char)va_arg(ap, int));
        else if (*f == 'd') am_putdec(a->why, cap, &k, lng ? va_arg(ap, long) : (long)va_arg(ap, int));
        else if (*f == 'x') am_puthex(a->why, cap, &k, lng ? (uint64_t)va_arg(ap, unsigned long) : (uint64_t)va_arg(ap, unsigned int));
        else if (!*f) break;
    }
    a->why[k] = 0;
    va_end(ap);
}

/* the arena: chunks of AML_ARENA_CHUNK, zeroed, all given back by aml_close */
static void *am_alloc(struct aml *a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    struct chunk *c = a->chunks;
    if (!c || c->used + n > c->cap) {
        size_t cap = n > AML_ARENA_CHUNK - 64 ? n + 64 : AML_ARENA_CHUNK;
        if (a->arena + cap > AML_ARENA_MAX) { fail(a, "out of memory (%d KB)", (int)(a->arena >> 10)); return 0; }
        c = a->io.alloc(a->io.h, cap);
        if (!c) { fail(a, "out of memory"); return 0; }
        a->arena += cap;
        c->next = a->chunks;
        c->used = (sizeof *c + 15) & ~(size_t)15;
        c->cap = cap;
        a->chunks = c;
    }
    void *p = (uint8_t *)c + c->used;
    c->used += n;
    am_zero(p, n);
    return p;
}

/* ------------------------------------------------------------ reading the code */
static int peek(struct aml *a)
{
    if (a->pc >= a->lim) { fail(a, "the code runs past its end"); return -1; }
    return *a->pc;
}
static int peek2(struct aml *a) { return a->pc + 1 < a->lim ? a->pc[1] : -1; }
static int next8(struct aml *a)
{
    int c = peek(a);
    if (c >= 0) a->pc++;
    return c < 0 ? 0 : c;
}
static uint64_t nextn(struct aml *a, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)next8(a) << (8 * i);
    return v;
}
static uint32_t pkglen_val(struct aml *a)
{
    int b0 = next8(a), n = b0 >> 6;
    if (!n) return (uint32_t)(b0 & 0x3F);
    uint32_t v = (uint32_t)(b0 & 0x0F);
    for (int k = 0; k < n; k++) v |= (uint32_t)next8(a) << (4 + 8 * k);
    return v;
}
/* a PkgLength at pc: the end of the package it starts (checked against the block) */
static const uint8_t *pkg_end(struct aml *a)
{
    const uint8_t *s = a->pc;
    uint32_t len = pkglen_val(a);
    if (a->err) return a->pc;
    if (len > (uint32_t)(a->lim - s) || s + len < a->pc) { fail(a, "a package runs past its block"); return a->pc; }
    return s + len;
}

struct aname { uint8_t root, up, n; const uint8_t *seg; };

static int lead_char(int c) { return c == '\\' || c == '^' || c == 0x2E || c == 0x2F || c == '_' || (c >= 'A' && c <= 'Z'); }
static int name_char(int c) { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

static void name_parse(struct aml *a, struct aname *nm)
{
    nm->root = nm->up = nm->n = 0;
    nm->seg = a->pc;
    if (peek(a) == '\\') { nm->root = 1; a->pc++; }
    else while (peek(a) == '^' && nm->up < 255) { nm->up++; a->pc++; }
    int c = peek(a);
    if (a->err) return;
    if (c == 0) { a->pc++; nm->seg = a->pc; return; }
    if (c == 0x2E) { a->pc++; nm->n = 2; }
    else if (c == 0x2F) { a->pc++; nm->n = (uint8_t)next8(a); }
    else nm->n = 1;
    nm->seg = a->pc;
    if ((size_t)(a->lim - a->pc) < (size_t)4 * nm->n) { fail(a, "a name runs past its block"); return; }
    for (int i = 0; i < 4 * nm->n; i++)
        if (!name_char(a->pc[i]) || (i % 4 == 0 && a->pc[i] >= '0' && a->pc[i] <= '9')) {
            fail(a, "not a name at %lx", (unsigned long)(uintptr_t)(a->pc + i));
            return;
        }
    a->pc += 4 * nm->n;
}

static uint32_t seg32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void seg_text(uint32_t s, char *t)
{
    for (int i = 0; i < 4; i++) t[i] = (char)(s >> (8 * i));
    t[4] = 0;
}

/* ------------------------------------------------------------ the namespace */
static struct aml_node *alias_of(struct aml_node *n)
{
    for (int i = 0; n && n->type == NT_ALIAS && i < 8; i++) n = n->r1;
    return n;
}

static struct aml_node *child_of(struct aml_node *s, uint32_t name)
{
    for (struct aml_node *c = s->child; c; c = c->next)
        if (c->name == name) return c;
    return 0;
}

static struct aml_node *node_new(struct aml *a, struct aml_node *parent, uint32_t name, int type)
{
    struct aml_node *n = a->spare;
    if (n) { a->spare = n->tnext; am_zero(n, sizeof *n); }
    else n = am_alloc(a, sizeof *n);
    if (!n) return 0;
    n->name = name;
    n->type = (uint8_t)type;
    n->pci = -1;
    n->parent = parent;
    if (parent) { n->next = parent->child; parent->child = n; }
    if (a->f && !a->load && parent) {           /* made by a running method: gone when it returns */
        n->flags |= NF_TEMP;
        n->tnext = a->f->temps;
        a->f->temps = n;
    }
    a->nodes++;
    return n;
}

static void node_unlink(struct aml_node *n)
{
    struct aml_node *p = n->parent;
    if (!p) return;
    for (struct aml_node **pp = &p->child; *pp; pp = &(*pp)->next)
        if (*pp == n) { *pp = n->next; break; }
    n->parent = 0;
}

/* a name as a reference: ACPI's search rule for a single NameSeg (the scope, then each parent) */
static struct aml_node *resolve(struct aml *a, struct aml_node *scope, const struct aname *nm)
{
    struct aml_node *s = nm->root ? a->root : scope;
    for (int i = 0; i < nm->up; i++) {
        if (!s->parent) return 0;
        s = s->parent;
    }
    if (!nm->n) return s;
    if (!nm->root && !nm->up && nm->n == 1) {
        uint32_t want = seg32(nm->seg);
        for (; s; s = s->parent) {
            struct aml_node *c = child_of(s, want);
            if (c) return alias_of(c);
        }
        return 0;
    }
    for (int i = 0; i < nm->n && s; i++) s = child_of(alias_of(s), seg32(nm->seg + 4 * i));
    return alias_of(s);
}

/* a name being defined: its scope must exist; *had the object already there */
static struct aml_node *define(struct aml *a, struct aml_node *scope, const struct aname *nm, int type, int *had)
{
    *had = 0;
    if (!nm->n) { fail(a, "a definition without a name"); return 0; }
    struct aml_node *p = nm->root ? a->root : scope;
    for (int i = 0; i < nm->up; i++) {
        if (!p->parent) { fail(a, "a name above the root"); return 0; }
        p = p->parent;
    }
    for (int i = 0; i + 1 < nm->n; i++) {
        struct aml_node *c = child_of(p, seg32(nm->seg + 4 * i));
        if (!c) { char t[5]; seg_text(seg32(nm->seg + 4 * i), t); fail(a, "no scope %s for a definition", t); return 0; }
        p = alias_of(c);
    }
    uint32_t last = seg32(nm->seg + 4 * (nm->n - 1));
    struct aml_node *c = child_of(p, last);
    if (c) { *had = 1; return c; }
    return node_new(a, p, last, type);
}

static struct aml_node *find_text(struct aml *a, struct aml_node *scope, const char *path)
{
    struct aml_node *s = scope ? scope : a->root;
    const char *p = path;
    if (*p == '\\') { s = a->root; p++; }
    while (*p == '^') { if (s->parent) s = s->parent; p++; }
    if (!*p) return s;
    int search = path[0] != '\\' && path[0] != '^';
    for (const char *q = p; *q; q++) if (*q == '.') search = 0;
    while (*p && s) {
        uint8_t seg[4] = { '_', '_', '_', '_' };
        int k = 0;
        while (*p && *p != '.') { if (k < 4) seg[k++] = (uint8_t)*p; p++; }
        if (*p == '.') p++;
        uint32_t want = seg32(seg);
        if (search) {
            for (; s; s = s->parent) {
                struct aml_node *c = child_of(s, want);
                if (c) return alias_of(c);
            }
            return 0;
        }
        s = alias_of(child_of(alias_of(s), want));
    }
    return s;
}

/* ------------------------------------------------------------ values */
static void v_int(struct av *v, uint64_t i) { am_zero(v, sizeof *v); v->t = AV_INT; v->i = i; }

static struct aobj *obj_new(struct aml *a, int kind, uint32_t len)
{
    if (len > AML_OBJ_MAX) { fail(a, "an object of %d bytes", (int)len); len = 0; }
    struct aobj *o = am_alloc(a, sizeof *o);
    if (!o) return 0;
    if (kind == AV_PKG) {
        o->e = len ? am_alloc(a, len * sizeof(struct av)) : 0;
        if (len && !o->e) return 0;
    } else {
        o->b = am_alloc(a, len + 1);
        if (!o->b) return 0;
    }
    o->len = len;
    return o;
}

static int v_obj(struct aml *a, struct av *v, int kind, uint32_t len)
{
    am_zero(v, sizeof *v);
    v->t = (uint8_t)kind;
    v->o = obj_new(a, kind, len);
    if (!v->o) { v->t = AV_INT; return -1; }
    return 0;
}

static void v_str(struct aml *a, struct av *v, const char *s, uint32_t n)
{
    if (v_obj(a, v, AV_STR, n)) return;
    am_copy(v->o->b, s, n);
}

static void v_dup(struct aml *a, struct av *d, const struct av *s, int depth)
{
    *d = *s;
    if ((s->t == AV_STR || s->t == AV_BUF) && s->o) {
        if (v_obj(a, d, s->t, s->o->len)) return;
        am_copy(d->o->b, s->o->b, s->o->len);
    } else if (s->t == AV_PKG && s->o) {
        if (depth > 8) { fail(a, "packages nested too deep"); return; }
        if (v_obj(a, d, AV_PKG, s->o->len)) return;
        for (uint32_t i = 0; i < s->o->len; i++) v_dup(a, &d->o->e[i], &s->o->e[i], depth + 1);
    }
}

static void field_read(struct aml *a, struct aml_node *fu, struct av *out);
static void field_write(struct aml *a, struct aml_node *fu, const struct av *v);
static void call(struct aml *a, struct aml_node *m, struct av *args, int argc, struct av *out);

/* what a reference or a name stands for, as a value (one step: a package element that names an object gives that
 * object's value too) */
static void deref(struct aml *a, const struct av *in, struct av *out)
{
    *out = *in;
    for (int step = 0; step < 4 && out->t == AV_REF && !a->err; step++) {
        struct av r = *out;
        if (r.rk == RK_SLOT) { *out = *r.slot; continue; }
        if (r.rk == RK_DEBUG) { v_int(out, 0); return; }
        if (r.rk == RK_IDX) {
            if (!r.o || r.idx >= r.o->len) { fail(a, "an index past the end"); v_int(out, 0); return; }
            if (r.i == AV_PKG) { *out = r.o->e[r.idx]; continue; }
            v_int(out, r.o->b[r.idx]);
            return;
        }
        struct aml_node *n = r.n;
        if (!n) { v_int(out, 0); return; }
        switch (n->type) {
        case NT_NAME: *out = n->val; break;
        case NT_FIELD: case NT_IFIELD: case NT_BFIELD: case NT_BUFFLD: field_read(a, n, out); return;
        default: return;                         /* a device, region ...: stays a reference */
        }
    }
}

static uint64_t str_hex(const struct aobj *o, int explicit_)
{
    uint64_t v = 0;
    uint32_t i = 0;
    while (i < o->len && (o->b[i] == ' ' || o->b[i] == '\t')) i++;
    int hex = !explicit_;
    if (i + 1 < o->len && o->b[i] == '0' && (o->b[i + 1] == 'x' || o->b[i + 1] == 'X')) { hex = 1; i += 2; }
    for (; i < o->len; i++) {
        int c = o->b[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = v * (hex ? 16 : 10) + (uint64_t)d;
    }
    return v;
}

static uint64_t to_int(struct aml *a, const struct av *in)
{
    struct av v;
    deref(a, in, &v);
    if (a->err) return 0;
    switch (v.t) {
    case AV_INT: return v.i & a->ones;
    case AV_BUF: {
        uint64_t x = 0;
        uint32_t n = v.o->len < (a->rev2 ? 8u : 4u) ? v.o->len : (a->rev2 ? 8u : 4u);
        for (uint32_t i = 0; i < n; i++) x |= (uint64_t)v.o->b[i] << (8 * i);
        return x;
    }
    case AV_STR: return str_hex(v.o, 0) & a->ones;
    case AV_NONE: return 0;
    }
    if (!a->skip) fail(a, "not an integer (type %d)", v.t);
    return 0;
}

static void to_buf(struct aml *a, const struct av *in, struct av *out)
{
    struct av v;
    deref(a, in, &v);
    if (a->err) { v_int(out, 0); return; }
    if (v.t == AV_BUF) { *out = v; return; }
    if (v.t == AV_INT) {
        int n = a->rev2 ? 8 : 4;
        if (v_obj(a, out, AV_BUF, (uint32_t)n)) return;
        for (int i = 0; i < n; i++) out->o->b[i] = (uint8_t)(v.i >> (8 * i));
        return;
    }
    if (v.t == AV_STR) {                          /* the characters and their terminator */
        if (v_obj(a, out, AV_BUF, v.o->len + 1)) return;
        am_copy(out->o->b, v.o->b, v.o->len);
        return;
    }
    if (v.t == AV_NONE) { v_obj(a, out, AV_BUF, 0); return; }
    fail(a, "no buffer from type %d", v.t);
    v_int(out, 0);
}

static void hex_text(char *t, int *k, int cap, uint64_t x, int digits)
{
    for (int d = digits - 1; d >= 0; d--) am_put(t, cap, k, "0123456789ABCDEF"[(x >> (4 * d)) & 15]);
}

static void to_str(struct aml *a, const struct av *in, struct av *out, int dec)
{
    struct av v;
    deref(a, in, &v);
    if (a->err) { v_int(out, 0); return; }
    char t[256];
    int k = 0;
    if (v.t == AV_STR) { *out = v; return; }
    if (v.t == AV_INT) {
        if (dec) am_putdec(t, (int)sizeof t, &k, (long)v.i);
        else hex_text(t, &k, (int)sizeof t, v.i, a->rev2 ? 16 : 8);
    } else if (v.t == AV_BUF) {
        for (uint32_t i = 0; i < v.o->len && k < (int)sizeof t - 8; i++) {
            if (i) am_put(t, (int)sizeof t, &k, ',');
            if (dec) am_putdec(t, (int)sizeof t, &k, v.o->b[i]);
            else { am_put(t, (int)sizeof t, &k, '0'); am_put(t, (int)sizeof t, &k, 'x'); hex_text(t, &k, (int)sizeof t, v.o->b[i], 2); }
        }
    } else if (v.t == AV_NONE) {
    } else { fail(a, "no string from type %d", v.t); v_int(out, 0); return; }
    v_str(a, out, t, (uint32_t)k);
}

static void ref_node(struct av *v, struct aml_node *n) { am_zero(v, sizeof *v); v->t = AV_REF; v->rk = RK_NODE; v->n = n; }
static void ref_slot(struct av *v, struct av *slot, int arg) { am_zero(v, sizeof *v); v->t = AV_REF; v->rk = RK_SLOT; v->slot = slot; v->idx = (uint32_t)arg; }

/* ------------------------------------------------------------ regions and fields */
static void eval_term(struct aml *a, struct av *out);

/* the region's address and length, read now if the table load left them for later */
static int region_ready(struct aml *a, struct aml_node *r)
{
    if (r->rready) return 0;
    if (!r->code) { fail(a, "a region without arguments"); return -1; }
    if (a->ncall >= AML_CALL_MAX) { fail(a, "methods nested too deep"); return -1; }
    const uint8_t *spc = a->pc, *slim = a->lim;
    struct frame *sf = a->f;
    struct frame *f = &a->frames[++a->ncall];
    am_zero(f, sizeof *f);
    f->scope = r->parent;
    a->f = f;
    a->pc = r->code;
    a->lim = r->lim;
    struct av x, y;
    int sload = a->load;
    a->load = 0;
    eval_term(a, &x);
    uint64_t base = to_int(a, &x);
    eval_term(a, &y);
    uint64_t len = to_int(a, &y);
    a->load = sload;
    a->pc = spc;
    a->lim = slim;
    a->f = sf;
    a->ncall--;
    if (a->err) return -1;
    r->base = base;
    r->rlen = len;
    r->rready = 1;
    return 0;
}

static int node_int(struct aml *a, struct aml_node *n, const char *name, uint64_t *v);

static uint32_t eisa(const char *s)
{
    uint32_t c1 = (uint32_t)(s[0] - 0x40) & 31, c2 = (uint32_t)(s[1] - 0x40) & 31, c3 = (uint32_t)(s[2] - 0x40) & 31;
    uint32_t h[4];
    for (int i = 0; i < 4; i++) { char c = s[3 + i]; h[i] = (uint32_t)(c >= 'A' ? c - 'A' + 10 : c - '0') & 15; }
    return (c1 << 2 | c2 >> 3) | ((c2 & 7) << 5 | c3) << 8 | (h[0] << 4 | h[1]) << 16 | (h[2] << 4 | h[3]) << 24;
}

static int id_is_root(struct aml *a, const struct av *v)
{
    if (v->t == AV_INT) return (uint32_t)v->i == eisa("PNP0A08") || (uint32_t)v->i == eisa("PNP0A03");
    if (v->t == AV_STR && v->o->len == 7) {
        const uint8_t *b = v->o->b;
        return b[0] == 'P' && b[1] == 'N' && b[2] == 'P' && b[3] == '0' && b[4] == 'A' && b[5] == '0' && (b[6] == '8' || b[6] == '3');
    }
    if (v->t == AV_PKG)
        for (uint32_t i = 0; i < v->o->len; i++) if (id_is_root(a, &v->o->e[i])) return 1;
    return 0;
}

/* a PCI root bridge: _HID or _CID PNP0A08/PNP0A03 (names only, or methods of \_SB's own children) */
static const char aml_id_names[2][5] = { "_HID", "_CID" };
static int is_root_bridge(struct aml *a, struct aml_node *n)
{
    if (n->type != NT_DEVICE) return 0;
    for (int k = 0; k < 2; k++) {
        struct aml_node *c = child_of(n, seg32((const uint8_t *)aml_id_names[k]));
        if (!c) continue;
        struct av v;
        if (c->type == NT_NAME) v = c->val;
        else if (c->type == NT_METHOD && n->parent && n->parent->parent == a->root) {
            call(a, c, 0, 0, &v);
            if (a->err) return 0;
        } else continue;
        if (id_is_root(a, &v)) return 1;
    }
    return 0;
}

static int pci_rd(struct aml *a, int bus, int dev, int fn, int off, int bits, uint64_t *v)
{
    *v = ~(uint64_t)0;
    if (!a->io.rd) return -1;
    a->reads++;
    return a->io.rd(a->io.h, AML_SPACE_PCI, AML_PCI_ADDR(bus, dev, fn, off), bits, v);
}

/* the bus number below the bridge at bus:dev.fn, or -1 */
static int bridge_bus(struct aml *a, int bus, int dev, int fn)
{
    uint64_t ht, b;
    if (pci_rd(a, bus, dev, fn, 0x0E, 8, &ht) || (ht & 0x7F) != 1) return -1;
    if (pci_rd(a, bus, dev, fn, 0x18, 32, &b)) return -1;
    return (int)((b >> 8) & 0xFF);
}

/* the PCI address of a PCI_Config region: the nearest device above it, its _ADR, and the bus through the bridges from
 * its root bridge's _BBN down (as ACPICA's acpi_hw_derive_pci_id) */
static int region_pci(struct aml *a, struct aml_node *r)
{
    if (r->pci >= 0) return 0;
    struct aml_node *chain[16];
    int n = 0;
    struct aml_node *rb = 0;
    for (struct aml_node *p = r->parent; p && p != a->root; p = p->parent) {
        if (p->type != NT_DEVICE) continue;
        if (n < 16) chain[n++] = p;
        if (is_root_bridge(a, p)) { rb = p; break; }
        if (a->err) return -1;
    }
    if (!n) { fail(a, "a PCI_Config region outside a device"); return -1; }
    uint64_t bus = 0, adr = 0;
    if (rb) node_int(a, rb, "_BBN", &bus);
    if (a->err) return -1;
    int top = rb ? n - 2 : n - 1;                /* below the root bridge */
    for (int i = top; i >= 1; i--) {             /* the bridges between the root and the device */
        adr = 0;
        if (node_int(a, chain[i], "_ADR", &adr) <= 0) continue;
        int sec = bridge_bus(a, (int)bus, (int)(adr >> 16) & 31, (int)adr & 7);
        if (sec >= 0) bus = (uint64_t)sec;
    }
    adr = 0;
    node_int(a, chain[0], "_ADR", &adr);
    if (a->err) return -1;
    r->pci = (int64_t)AML_PCI_ADDR(bus & 0xFF, (adr >> 16) & 31, adr & 7, 0);
    return 0;
}

/* one access of w bytes at offset off of the region */
static int region_rw(struct aml *a, struct aml_node *r, int wr, uint64_t off, int w, uint64_t *v)
{
    if (r->type != NT_REGION) { fail(a, "a field on something that is not a region"); return -1; }
    if (region_ready(a, r)) return -1;
    if (off + (uint64_t)w > r->rlen) {
        /* Linux's slack rule: within the region's length rounded up to the access width */
        uint64_t up = (r->rlen + (uint64_t)w - 1) / (uint64_t)w * (uint64_t)w;
        if (off + (uint64_t)w > up) {
            char t[5];
            seg_text(r->name, t);
            fail(a, "an access at %lx+%d outside region %s (length %lx)", (unsigned long)off, w, t, (unsigned long)r->rlen);
            return -1;
        }
    }
    if (a->probe && (wr || r->space == AML_SPACE_IO)) { fail(a, "the boot check reads no ports and writes nothing"); return -1; }
    uint64_t addr;
    int space = r->space;
    if (space == AML_SPACE_MEM) addr = r->base + off;
    else if (space == AML_SPACE_IO) {
        addr = r->base + off;
        if (addr + (uint64_t)w > 0x10000) { fail(a, "an I/O port above 0xffff"); return -1; }
        if (w == 8) {                             /* two 32-bit accesses */
            uint64_t lo = *v & 0xFFFFFFFFu, hi = *v >> 32;
            if (region_rw(a, r, wr, off, 4, &lo) || region_rw(a, r, wr, off + 4, 4, &hi)) return -1;
            if (!wr) *v = lo | hi << 32;
            return 0;
        }
    } else if (space == AML_SPACE_PCI) {
        if (region_pci(a, r)) return -1;
        uint64_t o = r->base + off;
        if (o + (uint64_t)w > 4096 || w > 4) { fail(a, "a PCI configuration access at %lx", (unsigned long)o); return -1; }
        addr = (uint64_t)r->pci | o;
#ifdef AML_WITH_EC
    } else if (space == AML_SPACE_EC && a->ec) {     /* the embedded controller's 256 bytes, one byte a transaction (as ACPICA) */
        addr = r->base + off;
        if (addr + (uint64_t)w > 0x100) { fail(a, "an embedded controller byte above 0xff"); return -1; }
        uint64_t x = 0;
        for (int i = 0; i < w; i++) {
            uint64_t b = wr ? (*v >> (8 * i)) & 0xFF : 0;
            int rc = wr ? (a->writes++, a->io.wr ? a->io.wr(a->io.h, space, addr + (uint64_t)i, 8, b) : -1)
                        : (a->reads++, a->io.rd ? a->io.rd(a->io.h, space, addr + (uint64_t)i, 8, &b) : -1);
            if (rc) { fail(a, "the embedded controller refused a %s at %lx", wr ? "write" : "read", (unsigned long)(addr + (uint64_t)i)); return -1; }
            x |= (b & 0xFF) << (8 * i);
        }
        if (!wr) *v = x;
        return 0;
#endif
    } else {
        char t[5];
        seg_text(r->name, t);
        fail(a, "region %s is in space %d, which DeviOS does not reach", t, space);
        return -1;
    }
    int rc;
    if (wr) { a->writes++; rc = a->io.wr ? a->io.wr(a->io.h, space, addr, w * 8, *v) : -1; }
    else { a->reads++; *v = 0; rc = a->io.rd ? a->io.rd(a->io.h, space, addr, w * 8, v) : -1; }
    if (rc) { fail(a, "the machine refused a %s of %d bytes at %lx in space %d", wr ? "write" : "read", w, (unsigned long)addr, space); return -1; }
    if (w < 8) *v &= ((uint64_t)1 << (w * 8)) - 1;
    return 0;
}

static int field_width(struct aml_node *fu, int space)
{
    int w;
    switch (fu->facc) {
    case 1: w = 1; break;
    case 2: w = 2; break;
    case 3: w = 4; break;
    case 4: w = 8; break;
    default: w = 1; break;                       /* AnyAcc and BufferAcc: bytes, as ACPICA does */
    }
    if (space != AML_SPACE_MEM && w > 4) w = 4;
    return w;
}

static void int_write(struct aml *a, struct aml_node *fu, uint64_t x)
{
    struct av v;
    v_int(&v, x);
    field_write(a, fu, &v);
}

/* one datum of the field unit's region (or of its index/data pair) */
static int datum_rw(struct aml *a, struct aml_node *fu, int wr, uint64_t off, int w, uint64_t *v)
{
    if (fu->type == NT_IFIELD) {
        int_write(a, fu->r1, off);                /* the index register: the datum's byte offset */
        if (a->err) return -1;
        if (wr) { int_write(a, fu->r2, *v); return a->err ? -1 : 0; }
        struct av d;
        field_read(a, fu->r2, &d);
        *v = to_int(a, &d);
        return a->err ? -1 : 0;
    }
    if (fu->type == NT_BFIELD) {
        int_write(a, fu->r2, fu->bank);           /* the bank register first */
        if (a->err) return -1;
    }
    return region_rw(a, fu->r1, wr, off, w, v);
}

static int unit_space(struct aml_node *fu)
{
    if (fu->type == NT_IFIELD) return AML_SPACE_IO;      /* width rules as for ports (4 bytes at most) */
    return fu->r1 && fu->r1->type == NT_REGION ? fu->r1->space : AML_SPACE_MEM;
}

/* the field's bits, as bytes into bits[] (nb bytes): read (wr 0) or written with the update rule (wr 1) */
static void unit_bits(struct aml *a, struct aml_node *fu, int wr, uint8_t *bits, uint32_t nb)
{
    if (fu->flags & NF_CONN) { fail(a, "a field behind a Connection (GPIO or serial bus)"); return; }
    if (fu->type == NT_BUFFLD) {
        struct aobj *o = fu->bf;
        if (!o || (uint64_t)fu->bit + fu->bits > (uint64_t)o->len * 8) { fail(a, "a buffer field past its buffer"); return; }
        for (uint32_t i = 0; i < fu->bits; i++) {
            uint32_t s = fu->bit + i;
            if (wr) {
                int b = (bits[i / 8] >> (i % 8)) & 1;
                o->b[s / 8] = (uint8_t)((o->b[s / 8] & ~(1u << (s % 8))) | (unsigned)b << (s % 8));
            } else if ((o->b[s / 8] >> (s % 8)) & 1) bits[i / 8] |= (uint8_t)(1u << (i % 8));
        }
        return;
    }
    int w = field_width(fu, unit_space(fu));
    uint32_t wb = (uint32_t)w * 8;
    uint64_t first = (uint64_t)(fu->bit / 8) / (uint64_t)w * (uint64_t)w;     /* byte offset of the first datum */
    uint32_t shift = fu->bit - (uint32_t)first * 8;
    uint32_t n = (shift + fu->bits + wb - 1) / wb;
    (void)nb;
    for (uint32_t k = 0; k < n && !a->err; k++) {
        uint64_t mask = 0, val = 0, d = 0;
        for (uint32_t j = 0; j < wb; j++) {
            int64_t g = (int64_t)k * wb + j - shift;
            if (g < 0 || g >= (int64_t)fu->bits) continue;
            mask |= (uint64_t)1 << j;
            if (wr && ((bits[g / 8] >> (g % 8)) & 1)) val |= (uint64_t)1 << j;
        }
        uint64_t full = wb == 64 ? ~(uint64_t)0 : ((uint64_t)1 << wb) - 1;
        uint64_t off = first + (uint64_t)k * (uint64_t)w;
        if (!wr) {
            if (datum_rw(a, fu, 0, off, w, &d)) return;
            for (uint32_t j = 0; j < wb; j++) {
                int64_t g = (int64_t)k * wb + j - shift;
                if (g >= 0 && g < (int64_t)fu->bits && ((d >> j) & 1)) bits[g / 8] |= (uint8_t)(1u << (g % 8));
            }
            continue;
        }
        if (mask != full) {
            if (fu->fupd == 1) d = full;                      /* WriteAsOnes */
            else if (fu->fupd == 2) d = 0;                    /* WriteAsZeros */
            else if (datum_rw(a, fu, 0, off, w, &d)) return;  /* Preserve */
        }
        d = (d & ~mask) | val;
        if (datum_rw(a, fu, 1, off, w, &d)) return;
    }
}

static void field_read(struct aml *a, struct aml_node *fu, struct av *out)
{
    v_int(out, 0);
    if (a->skip) return;
    uint32_t nb = (fu->bits + 7) / 8;
    if (fu->bits <= (a->rev2 ? 64u : 32u)) {
        uint8_t b[8] = { 0 };
        unit_bits(a, fu, 0, b, nb);
        uint64_t x = 0;
        for (int i = 0; i < 8; i++) x |= (uint64_t)b[i] << (8 * i);
        out->i = x;
        return;
    }
    if (v_obj(a, out, AV_BUF, nb)) return;
    unit_bits(a, fu, 0, out->o->b, nb);
}

static void field_write(struct aml *a, struct aml_node *fu, const struct av *v)
{
    if (a->skip) return;
    uint32_t nb = (fu->bits + 7) / 8;
    struct av s;
    deref(a, v, &s);
    if (a->err) return;
    uint8_t small[8] = { 0 };
    uint8_t *bits = small;
    if (nb > 8) {
        bits = am_alloc(a, nb);
        if (!bits) return;
    }
    if (s.t == AV_INT) {
        for (uint32_t i = 0; i < nb && i < 8; i++) bits[i] = (uint8_t)(s.i >> (8 * i));
    } else if (s.t == AV_BUF || s.t == AV_STR) {
        for (uint32_t i = 0; i < nb && i < s.o->len; i++) bits[i] = s.o->b[i];
    } else { fail(a, "a field write of type %d", s.t); return; }
    if (fu->bits % 8) bits[nb - 1] &= (uint8_t)((1u << (fu->bits % 8)) - 1);
    unit_bits(a, fu, 1, bits, nb);
}

/* ------------------------------------------------------------ store */
static void store(struct aml *a, const struct av *src, const struct av *dst, int convert, int depth)
{
    if (a->skip || a->err || dst->t == AV_NONE) return;
    if (dst->t != AV_REF) { fail(a, "a store into a value of type %d", dst->t); return; }
    if (depth > 4) { fail(a, "references nested too deep"); return; }
    switch (dst->rk) {
    case RK_DEBUG: return;
    case RK_SLOT: {
        struct av *slot = dst->slot;
        if (dst->idx == 1 && slot->t == AV_REF && slot->rk != RK_DEBUG) {   /* an argument holding a reference */
            store(a, src, slot, convert, depth + 1);
            return;
        }
        v_dup(a, slot, src, 0);
        return;
    }
    case RK_IDX: {
        struct aobj *o = dst->o;
        if (!o || dst->idx >= o->len) { fail(a, "a store past the end of a package or buffer"); return; }
        if (dst->i == AV_PKG) {
            struct av v;
            deref(a, src, &v);
            v_dup(a, &o->e[dst->idx], &v, 0);
        } else o->b[dst->idx] = (uint8_t)to_int(a, src);
        return;
    }
    }
    struct aml_node *n = dst->n;
    if (!n) return;
    switch (n->type) {
    case NT_FIELD: case NT_IFIELD: case NT_BFIELD: case NT_BUFFLD:
        field_write(a, n, src);
        return;
    case NT_NAME: {
        struct av v;
        deref(a, src, &v);
        if (a->err) return;
        int t = n->val.t;
        if (convert && t == AV_INT) { uint64_t x = to_int(a, &v); v_int(&n->val, x); return; }
        if (convert && t == AV_STR) { struct av s; to_str(a, &v, &s, 0); v_dup(a, &n->val, &s, 0); return; }
        if (convert && t == AV_BUF && n->val.o) {
            struct av b;
            to_buf(a, &v, &b);
            if (a->err) return;
            struct aobj *o = n->val.o;
            am_zero(o->b, o->len);
            am_copy(o->b, b.o->b, b.o->len < o->len ? b.o->len : o->len);
            return;
        }
        v_dup(a, &n->val, &v, 0);
        return;
    }
    case NT_METHOD: case NT_DEVICE: case NT_SCOPE: case NT_REGION:
    default: {
        char t[5];
        seg_text(n->name, t);
        fail(a, "a store into %s, which holds no value", t);
    }
    }
}

/* ------------------------------------------------------------ evaluation */
#define SN_CALL  1      /* a method named here is called (its result must be a reference) */
#define SN_QUIET 2      /* a missing name gives AV_NONE, no failure (CondRefOf) */

static void eval_name(struct aml *a, struct av *out);
static void scan_ref(struct aml *a, struct aml_node *n);

/* a SuperName or Target: where a value goes; AV_NONE for "no target" */
static void eval_super(struct aml *a, struct av *loc, int how)
{
    am_zero(loc, sizeof *loc);
    int c = peek(a);
    if (a->err) return;
    if (c == 0x00) { a->pc++; return; }
    if (c >= 0x60 && c <= 0x67) { a->pc++; ref_slot(loc, &a->f->loc[c - 0x60], 0); return; }
    if (c >= 0x68 && c <= 0x6E) { a->pc++; ref_slot(loc, &a->f->arg[c - 0x68], 1); return; }
    if (c == 0x5B && peek2(a) == 0x31) { a->pc += 2; loc->t = AV_REF; loc->rk = RK_DEBUG; return; }
    if (lead_char(c)) {
        struct aname nm;
        const uint8_t *start = a->pc;
        name_parse(a, &nm);
        if (a->err) return;
        struct aml_node *n = resolve(a, a->f->scope, &nm);
        if (n && a->scan) scan_ref(a, n);
        if (!n) {
            if ((how & SN_QUIET) || a->skip) return;
            char t[5];
            seg_text(nm.n ? seg32(nm.seg + 4 * (nm.n - 1)) : 0x5F5F5F5Fu, t);
            fail(a, "no object %s", t);
            return;
        }
        if (n->type == NT_METHOD && (how & SN_CALL)) {
            a->pc = start;                        /* read it again as a call */
            struct av r;
            eval_name(a, &r);
            if (a->err) return;
            if (r.t != AV_REF && !a->skip) { fail(a, "a method as a target that returns no reference"); return; }
            *loc = r;
            return;
        }
        ref_node(loc, n);
        return;
    }
    if (c == 0x83) {                              /* DerefOf: its operand is where the value goes */
        a->pc++;
        struct av r;
        eval_term(a, &r);
        if (a->err) return;
        if (r.t == AV_REF) { *loc = r; return; }
        if (r.t == AV_STR) {
            char t[64];
            uint32_t k = r.o->len < 63 ? r.o->len : 63;
            am_copy(t, r.o->b, k);
            t[k] = 0;
            struct aml_node *n = find_text(a, a->f->scope, t);
            if (n) { ref_node(loc, n); return; }
        }
        if (!a->skip) fail(a, "DerefOf of something that is not a reference");
        return;
    }
    struct av r;
    eval_term(a, &r);                             /* RefOf, Index, a method returning a reference */
    if (a->err) return;
    if (r.t == AV_REF) { *loc = r; return; }
    if (!a->skip) fail(a, "a target that is not a place (opcode %x)", c);
}

static void call(struct aml *a, struct aml_node *m, struct av *args, int argc, struct av *out)
{
    v_int(out, 0);
    if (a->skip || a->err) return;
#ifdef AML_TRACE_CALL
    AML_TRACE_CALL(a, m, args, argc);             /* the PC's tests only */
#endif
    if (m->native) {
        struct av none[7];
        if (!args) { am_zero(none, sizeof none); args = none; }
        m->native(a, args, out);
        return;
    }
    if (a->ncall >= AML_CALL_MAX) { fail(a, "methods nested deeper than %d", AML_CALL_MAX); return; }
    const uint8_t *spc = a->pc, *slim = a->lim;
    struct frame *sf = a->f;
    int sload = a->load;
    struct frame *f = &a->frames[++a->ncall];
    am_zero(f, sizeof *f);
    f->scope = m;
    for (int i = 0; i < argc && i < 7; i++) f->arg[i] = args[i];
    a->f = f;
    a->load = 0;
    a->pc = m->code;
    a->lim = m->lim;
    while (!a->err && a->pc < a->lim && !f->flow) exec_one(a, a->lim);
    if (f->flow == FLOW_RETURN) {
        *out = f->ret;
        if (out->t == AV_REF && out->rk == RK_SLOT && out->slot >= &f->loc[0] && out->slot <= &f->arg[6])
            *out = *out->slot;                    /* a reference to this call's own local dies with it */
    }
    for (struct aml_node *t = f->temps, *nx; t; t = nx) {     /* what the method made goes, its nodes are reused */
        nx = t->tnext;
        node_unlink(t);
        if (!t->child) { t->tnext = a->spare; a->spare = t; }
    }
    a->pc = spc;
    a->lim = slim;
    a->f = sf;
    a->load = sload;
    a->ncall--;
}

/* a NameString in a TermArg: a call, a value, a field read, or a reference to the object */
static void eval_name(struct aml *a, struct av *out)
{
    struct aname nm;
    v_int(out, 0);
    name_parse(a, &nm);
    if (a->err) return;
    struct aml_node *n = resolve(a, a->f->scope, &nm);
    if (n && a->scan) scan_ref(a, n);
    if (!n) {
        if (a->skip) return;                      /* parse only: not a method, no arguments */
        char t[5], u[5] = "";
        seg_text(nm.n ? seg32(nm.seg + 4 * (nm.n - 1)) : 0x5F5F5F5Fu, t);
        if (nm.n > 1) seg_text(seg32(nm.seg), u);
        fail(a, "no object %s%s%s", u, u[0] ? "..." : "", t);
        return;
    }
    if (n->type == NT_METHOD) {
        int argc = n->mflags & 7;
        struct av args[7];
        for (int i = 0; i < argc && !a->err; i++) eval_term(a, &args[i]);
        if (a->err) return;
        call(a, n, args, argc, out);
        return;
    }
    if (a->skip) return;
    switch (n->type) {
    case NT_NAME: *out = n->val; return;
    case NT_FIELD: case NT_IFIELD: case NT_BFIELD: case NT_BUFFLD: field_read(a, n, out); return;
    default: ref_node(out, n); return;
    }
}

/* a package's elements: data, nested packages, or names (references, resolved now when they can be) */
static void pkg_elems(struct aml *a, const uint8_t *e, uint32_t num, struct av *out)
{
    if (num > 4096) { fail(a, "a package of %d elements", (int)num); return; }
    if (v_obj(a, out, AV_PKG, num)) return;
    for (uint32_t k = 0; a->pc < e && !a->err; k++) {
        struct av el;
        int c = peek(a);
        if (lead_char(c)) {
            struct aname nm;
            name_parse(a, &nm);
            struct aml_node *n = a->err ? 0 : resolve(a, a->f->scope, &nm);
            if (n) ref_node(&el, n);
            else {                                /* resolved by DerefOf later */
                char t[80];
                int k = 0;
                if (nm.root) t[k++] = '\\';
                for (int u = 0; u < nm.up && k < 8; u++) t[k++] = '^';
                for (int sgi = 0; sgi < nm.n && k < 74; sgi++) {
                    if (sgi) t[k++] = '.';
                    am_copy(t + k, nm.seg + 4 * sgi, 4);
                    k += 4;
                }
                v_str(a, &el, t, (uint32_t)k);
            }
        } else eval_term(a, &el);
        if (k < num) out->o->e[k] = el;
    }
    a->pc = e;
}

static int lcompare(struct aml *a, const struct av *x0, const struct av *y0)
{
    struct av x;
    deref(a, x0, &x);
    if (a->err) return 0;
    if (x.t == AV_STR || x.t == AV_BUF) {
        struct av y;
        if (x.t == AV_STR) to_str(a, y0, &y, 0); else to_buf(a, y0, &y);
        if (a->err) return 0;
        uint32_t n = x.o->len < y.o->len ? x.o->len : y.o->len;
        for (uint32_t i = 0; i < n; i++)
            if (x.o->b[i] != y.o->b[i]) return x.o->b[i] < y.o->b[i] ? -1 : 1;
        return x.o->len == y.o->len ? 0 : x.o->len < y.o->len ? -1 : 1;
    }
    uint64_t p = to_int(a, &x), q = to_int(a, y0);
    return p == q ? 0 : p < q ? -1 : 1;
}

static void concat(struct aml *a, const struct av *x0, const struct av *y0, struct av *out)
{
    struct av x, y;
    deref(a, x0, &x);
    if (a->err) return;
    if (x.t == AV_STR) {
        to_str(a, y0, &y, 0);
        if (a->err) return;
        if (v_obj(a, out, AV_STR, x.o->len + y.o->len)) return;
        am_copy(out->o->b, x.o->b, x.o->len);
        am_copy(out->o->b + x.o->len, y.o->b, y.o->len);
        return;
    }
    struct av bx;
    to_buf(a, &x, &bx);
    to_buf(a, y0, &y);
    if (a->err) return;
    if (v_obj(a, out, AV_BUF, bx.o->len + y.o->len)) return;
    am_copy(out->o->b, bx.o->b, bx.o->len);
    am_copy(out->o->b + bx.o->len, y.o->b, y.o->len);
}

static int obj_type(struct aml *a, const struct av *v)
{
    struct av r = *v;
    if (r.t == AV_REF && r.rk == RK_NODE && r.n) {
        switch (r.n->type) {
        case NT_NAME: r = r.n->val; break;
        case NT_FIELD: case NT_IFIELD: case NT_BFIELD: return 5;
        case NT_DEVICE: return 6;
        case NT_EVENT: return 7;
        case NT_METHOD: return 8;
        case NT_MUTEX: return 9;
        case NT_REGION: return 10;
        case NT_POWER: return 11;
        case NT_PROC: return 12;
        case NT_THERMAL: return 13;
        case NT_BUFFLD: return 14;
        default: return 0;
        }
    } else if (r.t == AV_REF) deref(a, v, &r);
    if (r.t == AV_REF && r.rk == RK_DEBUG) return 16;
    switch (r.t) { case AV_INT: return 1; case AV_STR: return 2; case AV_BUF: return 3; case AV_PKG: return 4; }
    return 0;
}

static int match_op(struct aml *a, int op, const struct av *el, const struct av *x)
{
    if (op == 0) return 1;                        /* MTR */
    struct av e;
    deref(a, el, &e);
    if (e.t != AV_INT && e.t != AV_STR && e.t != AV_BUF) return 0;
    int c = lcompare(a, &e, x);
    switch (op) { case 1: return c == 0; case 2: return c <= 0; case 3: return c < 0; case 4: return c >= 0; case 5: return c > 0; }
    return 0;
}

/* \_OSI as Linux answers: every "Windows ..." and these features */
static const char *const aml_osi_yes[] = { "Windows", "Module Device", "Processor Device", "3.0 Thermal Model",
                                           "Extended Address Space Descriptor", "3.0 _SCP Extensions", "Processor Aggregator Device" };
static void native_osi(struct aml *a, struct av *args, struct av *out)
{
    struct av s;
    to_str(a, &args[0], &s, 0);
    v_int(out, 0);
    if (a->err || s.t != AV_STR) return;
    for (unsigned i = 0; i < sizeof aml_osi_yes / sizeof aml_osi_yes[0]; i++) {
        size_t n = am_strlen(aml_osi_yes[i]);
        if (s.o->len < n) continue;
        uint32_t k = 0;
        while (k < n && s.o->b[k] == (uint8_t)aml_osi_yes[i][k]) k++;
        if (k == n && (i == 0 || s.o->len == n)) { out->i = a->ones; return; }
    }
}

static void def_buffield(struct aml *a, int op, struct av *out);

static void sleep_ms(struct aml *a, uint64_t ms, int us)
{
    if (a->skip) return;
    uint64_t t = us ? (ms + 999) / 1000 : ms;
    if (a->sleep_ms + t > AML_SLEEP_MAX_MS) { fail(a, "more than %d ms of Sleep", (int)AML_SLEEP_MAX_MS); return; }
    a->sleep_ms += (uint32_t)t;
    if (a->io.stall) a->io.stall(a->io.h, (uint32_t)(us ? ms : ms * 1000));
}

static void store_result(struct aml *a, struct av *out)
{
    struct av t;
    eval_super(a, &t, SN_CALL);
    store(a, out, &t, 1, 0);
}

static void eval_term(struct aml *a, struct av *out)
{
    v_int(out, 0);
    if (a->err) return;
    if (++a->ops > AML_OPS_MAX) { fail(a, "more than %d opcodes: a loop that does not end?", (int)AML_OPS_MAX); return; }
    if (++a->depth > AML_DEPTH_MAX) { fail(a, "expressions nested too deep"); a->depth--; return; }
    int op = peek(a);
    struct av x, y, z;
    uint64_t p, q;
    if (a->err) goto done;
    if (op != 0x5B) a->pc++;
    switch (op) {
    case 0x00: break;
    case 0x01: out->i = 1; break;
    case 0xFF: out->i = a->ones; break;
    case 0x0A: out->i = nextn(a, 1); break;
    case 0x0B: out->i = nextn(a, 2); break;
    case 0x0C: out->i = nextn(a, 4); break;
    case 0x0E: out->i = nextn(a, 8) & a->ones; break;
    case 0x0D: {
        const uint8_t *s = a->pc;
        while (a->pc < a->lim && *a->pc) a->pc++;
        if (a->pc >= a->lim) { fail(a, "a string runs past its block"); break; }
        v_str(a, out, (const char *)s, (uint32_t)(a->pc - s));
        a->pc++;
        break;
    }
    case 0x11: {                                  /* Buffer */
        const uint8_t *e = pkg_end(a);
        eval_term(a, &x);
        p = to_int(a, &x);
        if (a->err) break;
        uint32_t init = (uint32_t)(e - a->pc);
        if (p > AML_OBJ_MAX) { fail(a, "a buffer of %lx bytes", (unsigned long)p); break; }
        uint32_t n = (uint32_t)p > init ? (uint32_t)p : init;
        if (!a->skip && !v_obj(a, out, AV_BUF, n)) am_copy(out->o->b, a->pc, init);
        a->pc = e;
        break;
    }
    case 0x12: case 0x13: {                       /* Package, VarPackage */
        const uint8_t *e = pkg_end(a);
        uint32_t num;
        if (op == 0x12) num = (uint32_t)next8(a);
        else { eval_term(a, &x); num = (uint32_t)to_int(a, &x); }
        if (a->err) break;
        pkg_elems(a, e, num, out);
        break;
    }
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
        *out = a->f->loc[op - 0x60];
        break;
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E:
        *out = a->f->arg[op - 0x68];
        break;
    case 0x70:                                    /* Store */
        eval_term(a, &x);
        eval_super(a, &y, SN_CALL);
        store(a, &x, &y, 1, 0);
        *out = x;
        break;
    case 0x71:                                    /* RefOf */
        eval_super(a, out, 0);
        break;
    case 0x72: case 0x74: case 0x77: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: case 0x85:
        eval_term(a, &x);
        eval_term(a, &y);
        p = to_int(a, &x);
        q = to_int(a, &y);
        if (a->err) break;
        switch (op) {
        case 0x72: p += q; break;
        case 0x74: p -= q; break;
        case 0x77: p *= q; break;
        case 0x79: p = q >= 64 ? 0 : p << q; break;
        case 0x7A: p = q >= 64 ? 0 : p >> q; break;
        case 0x7B: p &= q; break;
        case 0x7C: p = ~(p & q); break;
        case 0x7D: p |= q; break;
        case 0x7E: p = ~(p | q); break;
        case 0x7F: p ^= q; break;
        case 0x85: if (!q) { if (!a->skip) fail(a, "Mod by zero"); break; } p %= q; break;
        }
        v_int(out, p & a->ones);
        store_result(a, out);
        break;
    case 0x73: case 0x84:                         /* Concatenate, ConcatenateResTemplate */
        eval_term(a, &x);
        eval_term(a, &y);
        if (a->skip) { eval_super(a, &z, SN_CALL); break; }
        if (op == 0x73) concat(a, &x, &y, out);
        else {
            struct av bx, by;
            to_buf(a, &x, &bx);
            to_buf(a, &y, &by);
            if (a->err) break;
            uint32_t lx = bx.o->len >= 2 ? bx.o->len - 2 : 0;    /* without the first's end tag */
            if (!v_obj(a, out, AV_BUF, lx + by.o->len)) {
                am_copy(out->o->b, bx.o->b, lx);
                am_copy(out->o->b + lx, by.o->b, by.o->len);
            }
        }
        store_result(a, out);
        break;
    case 0x75: case 0x76:                         /* Increment, Decrement */
        eval_super(a, &x, SN_CALL);
        if (a->err || a->skip) break;
        p = to_int(a, &x);
        v_int(out, (op == 0x75 ? p + 1 : p - 1) & a->ones);
        store(a, out, &x, 1, 0);
        break;
    case 0x78:                                    /* Divide */
        eval_term(a, &x);
        eval_term(a, &y);
        p = to_int(a, &x);
        q = to_int(a, &y);
        if (a->err) break;
        if (!q && !a->skip) { fail(a, "Divide by zero"); break; }
        {
            struct av r;
            v_int(&r, q ? p % q : 0);
            v_int(out, q ? p / q : 0);
            store_result(a, &r);
            store_result(a, out);
        }
        break;
    case 0x80: case 0x81: case 0x82:              /* Not, FindSetLeftBit, FindSetRightBit */
        eval_term(a, &x);
        p = to_int(a, &x);
        if (op == 0x80) p = ~p & a->ones;
        else if (!p) p = 0;
        else if (op == 0x81) { int b = 63; while (!((p >> b) & 1)) b--; p = (uint64_t)b + 1; }
        else { int b = 0; while (!((p >> b) & 1)) b++; p = (uint64_t)b + 1; }
        v_int(out, p);
        store_result(a, out);
        break;
    case 0x83:                                    /* DerefOf */
        eval_term(a, &x);
        if (a->err || a->skip) break;
        if (x.t == AV_STR) {
            char t[64];
            uint32_t k = x.o->len < 63 ? x.o->len : 63;
            am_copy(t, x.o->b, k);
            t[k] = 0;
            struct aml_node *n = find_text(a, a->f->scope, t);
            if (!n) { fail(a, "DerefOf of a missing object"); break; }
            ref_node(&x, n);
        }
        if (x.t != AV_REF) { fail(a, "DerefOf of something that is not a reference"); break; }
        deref(a, &x, out);
        break;
    case 0x86:                                    /* Notify: no OS handlers here (AML_WITH_NOTIFY: the host's, aml_set_notify) */
        eval_super(a, &x, 0);
        eval_term(a, &y);
#ifdef AML_WITH_NOTIFY
        if (!a->err && !a->skip && a->notify && x.t == AV_REF && x.rk == RK_NODE && x.n) a->notify(a, alias_of(x.n), to_int(a, &y));
#endif
        break;
    case 0x87:                                    /* SizeOf */
        eval_super(a, &x, 0);
        if (a->err || a->skip) break;
        deref(a, &x, &y);
        if (y.t == AV_STR || y.t == AV_BUF || y.t == AV_PKG) out->i = y.o->len;
        else if (!a->err) fail(a, "SizeOf of type %d", y.t);
        break;
    case 0x88: {                                  /* Index */
        eval_term(a, &x);
        eval_term(a, &y);
        q = to_int(a, &y);
        if (a->err) break;
        struct av src;
        deref(a, &x, &src);
        if (a->skip) { eval_super(a, &z, SN_CALL); break; }
        if (src.t != AV_PKG && src.t != AV_BUF && src.t != AV_STR) { if (!a->err) fail(a, "Index into type %d", src.t); break; }
        if (q >= src.o->len) { fail(a, "Index %d past the end (%d)", (int)q, (int)src.o->len); break; }
        am_zero(out, sizeof *out);
        out->t = AV_REF;
        out->rk = RK_IDX;
        out->o = src.o;
        out->idx = (uint32_t)q;
        out->i = src.t;
        eval_super(a, &z, SN_CALL);
        store(a, out, &z, 0, 0);
        break;
    }
    case 0x89: {                                  /* Match */
        eval_term(a, &x);
        int o1 = next8(a);
        eval_term(a, &y);
        int o2 = next8(a);
        eval_term(a, &z);
        struct av st;
        eval_term(a, &st);
        q = to_int(a, &st);
        if (a->err || a->skip) break;
        struct av pk;
        deref(a, &x, &pk);
        if (pk.t != AV_PKG) { fail(a, "Match on type %d", pk.t); break; }
        out->i = a->ones;
        for (uint64_t i = q; i < pk.o->len && !a->err; i++)
            if (match_op(a, o1, &pk.o->e[i], &y) && match_op(a, o2, &pk.o->e[i], &z)) { out->i = i; break; }
        break;
    }
    case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8F:
        def_buffield(a, op, out);
        break;
    case 0x8E:                                    /* ObjectType */
        eval_super(a, &x, 0);
        if (!a->err && !a->skip) out->i = (uint64_t)obj_type(a, &x);
        break;
    case 0x90: case 0x91:                         /* LAnd, LOr: both operands are always evaluated */
        eval_term(a, &x);
        eval_term(a, &y);
        p = to_int(a, &x);
        q = to_int(a, &y);
        out->i = (op == 0x90 ? (p && q) : (p || q)) ? a->ones : 0;
        break;
    case 0x92: {                                  /* LNot, LNotEqual, LLessEqual, LGreaterEqual */
        int nx = peek(a);
        if (nx == 0x93 || nx == 0x94 || nx == 0x95) {
            a->pc++;
            eval_term(a, &x);
            eval_term(a, &y);
            if (a->skip) break;
            int c = lcompare(a, &x, &y);
            int r = nx == 0x93 ? c != 0 : nx == 0x94 ? c <= 0 : c >= 0;
            out->i = r ? a->ones : 0;
            break;
        }
        eval_term(a, &x);
        out->i = to_int(a, &x) ? 0 : a->ones;
        break;
    }
    case 0x93: case 0x94: case 0x95: {            /* LEqual, LGreater, LLess */
        eval_term(a, &x);
        eval_term(a, &y);
        if (a->skip) break;
        int c = lcompare(a, &x, &y);
        int r = op == 0x93 ? c == 0 : op == 0x94 ? c > 0 : c < 0;
        out->i = r ? a->ones : 0;
        break;
    }
    case 0x96:                                    /* ToBuffer */
        eval_term(a, &x);
        if (!a->skip) to_buf(a, &x, out);
        store_result(a, out);
        break;
    case 0x97: case 0x98:                         /* ToDecimalString, ToHexString */
        eval_term(a, &x);
        if (!a->skip) to_str(a, &x, out, op == 0x97);
        store_result(a, out);
        break;
    case 0x99:                                    /* ToInteger */
        eval_term(a, &x);
        if (!a->skip) {
            deref(a, &x, &y);
            if (y.t == AV_STR) v_int(out, str_hex(y.o, 1) & a->ones);
            else v_int(out, to_int(a, &y));
        }
        store_result(a, out);
        break;
    case 0x9C: {                                  /* ToString (buffer, length) */
        eval_term(a, &x);
        eval_term(a, &y);
        q = to_int(a, &y);
        if (!a->skip && !a->err) {
            struct av b;
            to_buf(a, &x, &b);
            if (a->err) break;
            uint32_t n = 0;
            while (n < b.o->len && b.o->b[n] && n < q) n++;
            v_str(a, out, (const char *)b.o->b, n);
        }
        store_result(a, out);
        break;
    }
    case 0x9D:                                    /* CopyObject: no conversion */
        eval_term(a, &x);
        eval_super(a, &y, SN_CALL);
        if (a->err || a->skip) break;
        if (y.t == AV_REF && y.rk == RK_NODE && y.n && y.n->type == NT_NAME) { deref(a, &x, &z); v_dup(a, &y.n->val, &z, 0); }
        else store(a, &x, &y, 0, 0);
        *out = x;
        break;
    case 0x9E: {                                  /* Mid */
        eval_term(a, &x);
        eval_term(a, &y);
        eval_term(a, &z);
        p = to_int(a, &y);
        q = to_int(a, &z);
        if (!a->skip && !a->err) {
            struct av s;
            deref(a, &x, &s);
            if (s.t != AV_STR && s.t != AV_BUF) { fail(a, "Mid of type %d", s.t); break; }
            uint32_t len = s.o->len, from = p > len ? len : (uint32_t)p;
            uint32_t n = q > len - from ? len - from : (uint32_t)q;
            if (!v_obj(a, out, s.t, n)) am_copy(out->o->b, s.o->b + from, n);
        }
        store_result(a, out);
        break;
    }
    case 0x5B: {
        int x2 = peek2(a);
        a->pc += 2;
        switch (x2) {
        case 0x12: {                              /* CondRefOf */
            eval_super(a, &x, SN_QUIET);
            eval_super(a, &y, SN_CALL);
            if (a->err || a->skip) break;
            if (x.t == AV_REF) { out->i = a->ones; store(a, &x, &y, 0, 0); }
            break;
        }
        case 0x13: def_buffield(a, 0x5B13, out); break;
        case 0x21: eval_term(a, &x); sleep_ms(a, to_int(a, &x), 1); break;   /* Stall (us) */
        case 0x22: eval_term(a, &x); sleep_ms(a, to_int(a, &x), 0); break;   /* Sleep (ms) */
        case 0x23: eval_super(a, &x, 0); nextn(a, 2); break;                  /* Acquire: got it */
        case 0x24: case 0x26: case 0x27: eval_super(a, &x, 0); break;         /* Signal, Reset, Release */
        case 0x25: eval_super(a, &x, 0); eval_term(a, &y); break;             /* Wait: signalled */
        case 0x28: case 0x29: {                   /* FromBCD, ToBCD */
            eval_term(a, &x);
            p = to_int(a, &x);
            uint64_t r = 0, m = 1;
            if (x2 == 0x28) { while (p) { r += (p & 15) * m; m *= 10; p >>= 4; } }
            else { int s = 0; while (p && s < 64) { r |= (p % 10) << s; p /= 10; s += 4; } }
            v_int(out, r & a->ones);
            store_result(a, out);
            break;
        }
        case 0x30: out->i = 0x20260000; break;    /* Revision */
        case 0x31: break;                         /* Debug as a value */
        case 0x33: a->timer += 10000; out->i = a->timer; break;   /* Timer, in 100 ns */
        case 0x1F: case 0x20: case 0x2A:
            if (!a->skip || a->scan) fail(a, "Load, LoadTable and Unload are not done");
            break;
        case 0x32:
            if (!a->skip || a->scan) fail(a, "the AML may ask for Fatal");
            break;
        default:
            fail(a, "unknown opcode 5b %x", x2);
            break;
        }
        break;
    }
    default:
        if (lead_char(op)) { a->pc--; eval_name(a, out); break; }
        a->pc--;
        fail(a, "unknown opcode %x", op);
        break;
    }
done:
    a->depth--;
}

/* CreateBitField .. CreateQWordField, CreateField: a named window on a buffer */
static void def_buffield(struct aml *a, int op, struct av *out)
{
    struct av src, ix, nb;
    eval_term(a, &src);
    eval_term(a, &ix);
    uint64_t bits = 0;
    if (op == 0x5B13) { eval_term(a, &nb); bits = to_int(a, &nb); }
    struct aname nm;
    name_parse(a, &nm);
    uint64_t i = to_int(a, &ix);
    v_int(out, 0);
    if (a->err || a->skip) return;
    struct av b;
    deref(a, &src, &b);
    if (b.t != AV_BUF) { fail(a, "a buffer field on type %d", b.t); return; }
    uint64_t bit;
    switch (op) {
    case 0x8D: bit = i; bits = 1; break;
    case 0x8C: bit = i * 8; bits = 8; break;
    case 0x8B: bit = i * 8; bits = 16; break;
    case 0x8A: bit = i * 8; bits = 32; break;
    case 0x8F: bit = i * 8; bits = 64; break;
    default: bit = i; break;
    }
    if (!bits || bit + bits > (uint64_t)b.o->len * 8) { fail(a, "a buffer field past its buffer"); return; }
    int had;
    struct aml_node *n = define(a, a->f->scope, &nm, NT_BUFFLD, &had);
    if (!n) return;
    if (had && n->type != NT_BUFFLD) return;
    n->type = NT_BUFFLD;
    n->bf = b.o;
    n->bit = (uint32_t)bit;
    n->bits = (uint32_t)bits;
}

/* ------------------------------------------------------------ statements and definitions */
static void exec_list(struct aml *a, const uint8_t *end);

/* at a table load, a failure inside a definition with a PkgLength skips that definition only (as ACPICA goes on
 * after a Scope of an object that does not exist); the first problem is kept for aml_load_why */
static void load_recover(struct aml *a, const uint8_t *end)
{
    if (!a->err || !a->load) return;
    a->load_errors++;
    if (!a->load_why[0]) am_copy(a->load_why, a->why, sizeof a->why);
#ifdef AML_TEST_LOAD_PROBLEM
    AML_TEST_LOAD_PROBLEM(a);
#endif
    a->err = 0;
    a->why[0] = 0;
    a->pc = end;
}

/* the body of a Scope, Device ... */
static void exec_block(struct aml *a, const uint8_t *end, struct aml_node *scope)
{
    struct aml_node *ss = a->f->scope;
    if (scope) a->f->scope = scope;
    exec_list(a, end);
    load_recover(a, end);
    if (!a->err) a->pc = end;
    a->f->scope = ss;
}

static void field_list(struct aml *a, const uint8_t *e, int type, struct aml_node *r1, struct aml_node *r2, uint64_t bank, int flags)
{
    uint32_t bit = 0;
    int conn = 0;
    while (a->pc < e && !a->err) {
        int c = peek(a);
        if (c == 0x00) { a->pc++; bit += pkglen_val(a); continue; }
        if (c == 0x01) { a->pc++; int t = next8(a); next8(a); flags = (flags & ~0x0F) | (t & 0x0F); continue; }
        if (c == 0x03) { a->pc++; int t = next8(a); next8(a); next8(a); flags = (flags & ~0x0F) | (t & 0x0F); continue; }
        if (c == 0x02) {                          /* Connection: the fields after it are GPIO or serial bus */
            a->pc++;
            conn = 1;
            if (peek(a) == 0x11) { struct av d; a->skip++; eval_term(a, &d); a->skip--; }
            else { struct aname nm; name_parse(a, &nm); }
            continue;
        }
        if (a->pc + 4 > e) { fail(a, "a field list runs past its end"); return; }
        struct aname nm = { 0, 0, 1, a->pc };
        if (!name_char(a->pc[0]) || !name_char(a->pc[1]) || !name_char(a->pc[2]) || !name_char(a->pc[3])) {
            fail(a, "a bad field name");
            return;
        }
        a->pc += 4;
        uint32_t len = pkglen_val(a);
        int had;
        struct aml_node *n = define(a, a->f->scope, &nm, type, &had);
        if (n && !had) {
            n->r1 = r1;
            n->r2 = r2;
            n->bank = bank;
            n->bit = bit;
            n->bits = len;
            n->facc = (uint8_t)(flags & 0x0F);
            n->fupd = (uint8_t)((flags >> 5) & 3);
            if (conn) n->flags |= NF_CONN;
        }
        bit += len;
    }
    a->pc = e;
}

static struct aml_node *named(struct aml *a, const char *what)
{
    struct aname nm;
    name_parse(a, &nm);
    if (a->err) return 0;
    struct aml_node *n = resolve(a, a->f->scope, &nm);
    if (!n && !a->skip) {
        char t[5];
        seg_text(nm.n ? seg32(nm.seg + 4 * (nm.n - 1)) : 0x5F5F5F5Fu, t);
        fail(a, "%s %s does not exist", what, t);
    }
    return n;
}

static void exec_list(struct aml *a, const uint8_t *end)
{
    while (!a->err && a->pc < end && !a->f->flow) exec_one(a, end);
}

static void exec_one(struct aml *a, const uint8_t *end)
{
    int op = peek(a), had;
    struct aname nm;
    struct aml_node *n = 0;
    struct av x;
    if (a->err) return;
    if (++a->ops > AML_OPS_MAX) { fail(a, "more than %d opcodes: a loop that does not end?", (int)AML_OPS_MAX); return; }
    switch (op) {
    case 0xA0: {                                  /* If [Else] */
        a->pc++;
        const uint8_t *e = pkg_end(a);
        if (a->scan) {                            /* aml_check: both bodies */
            eval_term(a, &x);
            exec_list(a, e);
            if (a->err) return;
            a->pc = e;
            if (a->pc < end && *a->pc == 0xA1) { a->pc++; const uint8_t *e2 = pkg_end(a); exec_list(a, e2); if (!a->err) a->pc = e2; }
            return;
        }
        eval_term(a, &x);
        uint64_t c = to_int(a, &x);
        if (a->err) { load_recover(a, e); if (a->load && a->pc < end && *a->pc == 0xA1) { a->pc++; a->pc = pkg_end(a); } return; }
        if (c) {
            exec_list(a, e);
            load_recover(a, e);
            if (a->err || a->f->flow) return;
            a->pc = e;
            if (a->pc < end && *a->pc == 0xA1) { a->pc++; a->pc = pkg_end(a); }
        } else {
            a->pc = e;
            if (a->pc < end && *a->pc == 0xA1) {
                a->pc++;
                const uint8_t *e2 = pkg_end(a);
                exec_list(a, e2);
                load_recover(a, e2);
                if (a->err || a->f->flow) return;
                a->pc = e2;
            }
        }
        return;
    }
    case 0xA1: a->pc++; a->pc = pkg_end(a); return;      /* an Else on its own */
    case 0xA2: {                                  /* While */
        a->pc++;
        const uint8_t *e = pkg_end(a), *start = a->pc;
        if (a->scan) { eval_term(a, &x); exec_list(a, e); if (!a->err) a->pc = e; return; }
        for (;;) {
            a->pc = start;
            eval_term(a, &x);
            uint64_t c = to_int(a, &x);
            if (a->err || !c) break;
            exec_list(a, e);
            if (a->err) return;
            if (a->f->flow == FLOW_BREAK) { a->f->flow = 0; break; }
            if (a->f->flow == FLOW_CONTINUE) a->f->flow = 0;
            if (a->f->flow) return;
        }
        if (!a->err) a->pc = e;
        return;
    }
    case 0xA4:                                    /* Return */
        a->pc++;
        eval_term(a, &a->f->ret);
        if (!a->err && !a->scan) a->f->flow = FLOW_RETURN;
        return;
    case 0xA5: a->pc++; if (!a->scan) a->f->flow = FLOW_BREAK; return;
    case 0x9F: a->pc++; if (!a->scan) a->f->flow = FLOW_CONTINUE; return;
    case 0xA3: case 0xCC: a->pc++; return;
    case 0x10: {                                  /* Scope */
        a->pc++;
        const uint8_t *e = pkg_end(a);
        if (a->scan) { a->pc = e; return; }       /* aml_check: definitions inside a method are not walked */
        n = named(a, "the scope");
        if (a->err) { load_recover(a, e); return; }
        exec_block(a, e, n);
        return;
    }
    case 0x14: {                                  /* Method */
        a->pc++;
        const uint8_t *e = pkg_end(a);
        if (a->scan) { a->pc = e; return; }
        name_parse(a, &nm);
        int flags = next8(a);
        if (!a->err) n = define(a, a->f->scope, &nm, NT_METHOD, &had);
        if (a->err) { load_recover(a, e); return; }
        if (n && !had) { n->code = a->pc; n->lim = e; n->mflags = (uint8_t)flags; }
        a->pc = e;
        return;
    }
    case 0x08:                                    /* Name */
        a->pc++;
        name_parse(a, &nm);
        eval_term(a, &x);
        if (a->err || a->scan) return;
        n = define(a, a->f->scope, &nm, NT_NAME, &had);
        if (n && !had) n->val = x;
        return;
    case 0x06: {                                  /* Alias */
        a->pc++;
        struct aml_node *t = named(a, "the alias's object");
        name_parse(a, &nm);
        if (a->err || a->scan) return;
        n = define(a, a->f->scope, &nm, NT_ALIAS, &had);
        if (n && !had) n->r1 = t;
        return;
    }
    case 0x15:                                    /* External: nothing to make */
        a->pc++;
        name_parse(a, &nm);
        nextn(a, 2);
        return;
    case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8F:
        a->pc++;
        def_buffield(a, op, &x);
        return;
    case 0x5B: {
        int x2 = peek2(a);
        switch (x2) {
        case 0x80: {                              /* OperationRegion */
            a->pc += 2;
            name_parse(a, &nm);
            int space = next8(a);
            if (a->err) return;
            if (a->scan) {                        /* aml_check: a region the method makes */
                if (AML_SPACE_FAR(a, space)) { fail(a, "it may make a region in space %d", space); return; }
                struct av d;
                eval_term(a, &d);
                eval_term(a, &d);
                return;
            }
            const uint8_t *args = a->pc;
            struct av b, l;
            uint64_t base = 0, len = 0;
            int ready = !a->load;
            if (ready) { eval_term(a, &b); base = to_int(a, &b); eval_term(a, &l); len = to_int(a, &l); }
            else { a->skip++; eval_term(a, &b); eval_term(a, &l); a->skip--; }   /* read at first use */
            if (a->err) return;
            n = define(a, a->f->scope, &nm, NT_REGION, &had);
            if (n && (!had || (n->flags & NF_TEMP))) {
                n->type = NT_REGION;
                n->space = (uint8_t)space;
                n->code = args;
                n->lim = a->lim;
                n->base = base;
                n->rlen = len;
                n->rready = (uint8_t)ready;
                n->pci = -1;
            }
            return;
        }
        case 0x81: case 0x86: case 0x87: {        /* Field, IndexField, BankField */
            a->pc += 2;
            const uint8_t *e = pkg_end(a);
            if (a->scan) {                        /* aml_check: the region's space; the units are not made */
                struct aml_node *r = named(a, "the region");
                if (r && x2 != 0x86 && r->type == NT_REGION && AML_SPACE_FAR(a, r->space)) fail(a, "it may reach a region in space %d", r->space);
                if (!a->err) a->pc = e;
                return;
            }
            struct aml_node *r1 = named(a, x2 == 0x86 ? "the index field" : "the region"), *r2 = 0;
            uint64_t bank = 0;
            if (x2 != 0x81) r2 = named(a, x2 == 0x86 ? "the data field" : "the bank field");
            if (x2 == 0x87) { eval_term(a, &x); bank = to_int(a, &x); }
            int flags = next8(a);
            if (!a->err) field_list(a, e, x2 == 0x81 ? NT_FIELD : x2 == 0x86 ? NT_IFIELD : NT_BFIELD, r1, r2, bank, flags);
            load_recover(a, e);
            return;
        }
        case 0x82: case 0x85: case 0x83: case 0x84: {    /* Device, ThermalZone, Processor, PowerResource */
            a->pc += 2;
            const uint8_t *e = pkg_end(a);
            if (a->scan) { a->pc = e; return; }
            name_parse(a, &nm);
            if (x2 == 0x83) nextn(a, 6);
            if (x2 == 0x84) nextn(a, 3);
            int t = x2 == 0x82 ? NT_DEVICE : x2 == 0x85 ? NT_THERMAL : x2 == 0x83 ? NT_PROC : NT_POWER;
            n = a->err ? 0 : define(a, a->f->scope, &nm, t, &had);
            if (!n) { load_recover(a, e); return; }
            exec_block(a, e, n);
            return;
        }
        case 0x01: a->pc += 2; name_parse(a, &nm); next8(a); if (!a->err && !a->scan) define(a, a->f->scope, &nm, NT_MUTEX, &had); return;
        case 0x02: a->pc += 2; name_parse(a, &nm); if (!a->err && !a->scan) define(a, a->f->scope, &nm, NT_EVENT, &had); return;
        case 0x88: {                              /* DataTableRegion: a region DeviOS does not reach */
            a->pc += 2;
            name_parse(a, &nm);
            struct av d;
            a->skip++;
            eval_term(a, &d); eval_term(a, &d); eval_term(a, &d);
            a->skip--;
            if (a->err || a->scan) return;
            n = define(a, a->f->scope, &nm, NT_REGION, &had);
            if (n && !had) { n->space = 0xFE; n->rready = 1; }
            return;
        }
        }
        break;
    }
    }
    eval_term(a, &x);                             /* an expression as a statement: a call, a Store ... */
}

/* ------------------------------------------------------------ aml_check */
static void scan_unit(struct aml *a, struct aml_node *fu, int depth)
{
    if (!fu || depth > 4 || a->err) return;
    char t[5];
    seg_text(fu->name, t);
    if (fu->flags & NF_CONN) { fail(a, "it may reach %s, a field behind a Connection", t); return; }
    if (fu->type == NT_IFIELD) { scan_unit(a, fu->r1, depth + 1); scan_unit(a, fu->r2, depth + 1); return; }
    if (fu->type == NT_BFIELD) scan_unit(a, fu->r2, depth + 1);
    if (fu->type != NT_FIELD && fu->type != NT_BFIELD) return;
    struct aml_node *r = fu->r1;
    if (!r || r->type != NT_REGION) { fail(a, "it may reach %s, a field without a region", t); return; }
    if (AML_SPACE_FAR(a, r->space)) {
        char u[5];
        seg_text(r->name, u);
        fail(a, "it may reach %s in region %s, space %d", t, u, r->space);
    }
}

static void scan_body(struct aml *a, struct aml_node *m)
{
    if (m->native || m->seen == a->gen) return;
    m->seen = a->gen;
    if (a->ncall >= AML_CALL_MAX) { fail(a, "it calls deeper than %d", AML_CALL_MAX); return; }
    const uint8_t *spc = a->pc, *slim = a->lim;
    struct frame *sf = a->f;
    struct frame *f = &a->frames[++a->ncall];
    am_zero(f, sizeof *f);
    f->scope = m;
    a->f = f;
    a->pc = m->code;
    a->lim = m->lim;
    exec_list(a, a->lim);
    a->pc = spc;
    a->lim = slim;
    a->f = sf;
    a->ncall--;
}

/* a name the walked code uses: a method is walked too, a field or region must be in a space DeviOS serves */
static void scan_ref(struct aml *a, struct aml_node *n)
{
    if (a->err) return;
    switch (n->type) {
    case NT_METHOD: scan_body(a, n); return;
    case NT_FIELD: case NT_IFIELD: case NT_BFIELD: scan_unit(a, n, 0); return;
    case NT_REGION:
        if (AML_SPACE_FAR(a, n->space)) { char t[5]; seg_text(n->name, t); fail(a, "it may reach region %s, space %d", t, n->space); }
        return;
    }
}

int aml_check(struct aml *a, struct aml_node *scope, const char *path)
{
    struct aml_node *n = find_text(a, scope, path);
    if (!n) return 0;
    if (n->type != NT_METHOD) return 1;
    a->err = 0;
    a->why[0] = 0;
    a->ops = 0;
    a->depth = 0;
    a->ncall = 0;
    a->f = &a->frames[0];
    am_zero(a->f, sizeof *a->f);
    a->f->scope = a->root;
    a->gen++;
    a->scan = 1;
    a->skip++;
    const uint8_t *spc = a->pc, *slim = a->lim;
    scan_body(a, n);
    a->pc = spc;
    a->lim = slim;
    a->skip--;
    a->scan = 0;
    return a->err ? -1 : 1;
}

/* ------------------------------------------------------------ the API */
static void reset_run(struct aml *a)
{
    a->err = 0;
    a->why[0] = 0;
    a->ops = 0;
    a->sleep_ms = 0;
    a->depth = 0;
    a->ncall = 0;
    a->skip = 0;
    a->f = &a->frames[0];
    am_zero(a->f, sizeof *a->f);
    a->f->scope = a->root;
}

static const char aml_predef[5][5] = { "_GPE", "_PR_", "_SB_", "_SI_", "_TZ_" };
struct aml *aml_open(const struct aml_io *io)
{
    struct aml *a = io->alloc(io->h, sizeof *a);
    if (!a) return 0;
    am_zero(a, sizeof *a);
    a->io = *io;
    a->ones = ~(uint64_t)0;
    a->rev2 = 1;
    a->root = node_new(a, 0, 0x5F5F5F5Cu, NT_SCOPE);     /* "\___" */
    if (!a->root) { aml_close(a); return 0; }
    for (int i = 0; i < 5; i++) node_new(a, a->root, seg32((const uint8_t *)aml_predef[i]), i == 2 ? NT_DEVICE : NT_SCOPE);
    struct aml_node *n = node_new(a, a->root, seg32((const uint8_t *)"_OSI"), NT_METHOD);
    if (n) { n->native = native_osi; n->mflags = 1; }
    n = node_new(a, a->root, seg32((const uint8_t *)"_OS_"), NT_NAME);
    if (n) v_str(a, &n->val, "Microsoft Windows NT", 20);
    n = node_new(a, a->root, seg32((const uint8_t *)"_REV"), NT_NAME);
    if (n) v_int(&n->val, 2);
    node_new(a, a->root, seg32((const uint8_t *)"_GL_"), NT_MUTEX);
    a->nodes = 0;
    reset_run(a);
    return a;
}

void aml_close(struct aml *a)
{
    if (!a) return;
    struct chunk *c = a->chunks;
    while (c) { struct chunk *nx = c->next; a->io.release(a->io.h, c); c = nx; }
    a->io.release(a->io.h, a);
}

int aml_load(struct aml *a, const void *table, uint32_t len)
{
    const uint8_t *t = table;
    if (len < 36 || !((t[0] == 'D' && t[1] == 'S' && t[2] == 'D' && t[3] == 'T') || (t[0] == 'S' && t[1] == 'S' && t[2] == 'D' && t[3] == 'T')))
        return -1;
    if (t[0] == 'D' && t[8] < 2) { a->rev2 = 0; a->ones = 0xFFFFFFFFu; }
    reset_run(a);
    a->load = 1;
    a->pc = t + 36;
    a->lim = t + len;
    exec_block(a, a->lim, a->root);
    a->load = 0;
    a->tables++;
    a->err = 0;
    a->f = &a->frames[0];
    return 0;
}

struct aml_node *aml_find(struct aml *a, struct aml_node *scope, const char *path)
{
    return find_text(a, scope, path);
}

struct aml_node *aml_parent(struct aml_node *n) { return n ? n->parent : 0; }

static int run_node(struct aml *a, struct aml_node *n, int argc, const uint64_t *argv, struct av *out)
{
    const uint8_t *spc = a->pc, *slim = a->lim;
    int outer = a->f == 0 || a->ncall == 0;
    if (outer) reset_run(a);
    v_int(out, 0);
    if (n->type == NT_METHOD) {
        struct av args[7];
        int k = n->mflags & 7;
        for (int i = 0; i < 7; i++) v_int(&args[i], i < argc && i < k ? argv[i] : 0);
        call(a, n, args, k, out);
    } else if (n->type == NT_NAME) *out = n->val;
    else { struct av r; ref_node(&r, n); deref(a, &r, out); }
    a->pc = spc;
    a->lim = slim;
    return a->err ? -1 : 1;
}

int aml_call(struct aml *a, struct aml_node *scope, const char *path, int argc, const uint64_t *argv, uint64_t *ret)
{
    if (ret) *ret = 0;
    struct aml_node *n = find_text(a, scope, path);
    if (!n) return 0;
    struct av out;
    int rc = run_node(a, n, argc, argv, &out);
    if (rc > 0 && ret) {
        struct av v;
        deref(a, &out, &v);
        if (v.t == AV_INT) *ret = v.i;
    }
    if (a->err) rc = -1;
    return rc;
}

/* a child object's integer (a name or a method without arguments): 1, 0 absent, -1 failed */
static int node_int(struct aml *a, struct aml_node *n, const char *name, uint64_t *v)
{
    struct aml_node *c = child_of(n, seg32((const uint8_t *)name));
    if (!c) return 0;
    struct av out;
    if (c->type == NT_NAME) out = c->val;
    else if (c->type == NT_METHOD) call(a, c, 0, 0, &out);
    else return 0;
    if (a->err) return -1;
    *v = to_int(a, &out);
    return a->err ? -1 : 1;
}

int aml_prw(struct aml *a, struct aml_node *dev, int *gpe, int *sleep, struct aml_node **power, int *npower, int cap)
{
    *gpe = -1;
    *sleep = 0;
    if (npower) *npower = 0;
    struct aml_node *c = child_of(dev, seg32((const uint8_t *)"_PRW"));
    if (!c) return 0;
    struct av out, p;
    if (run_node(a, c, 0, 0, &out) < 0) return -1;
    deref(a, &out, &p);
    if (a->err) return -1;
    if (p.t != AV_PKG || p.o->len < 2) { fail(a, "_PRW is not a package of two or more"); return -1; }
    struct av g;
    deref(a, &p.o->e[0], &g);
    if (g.t == AV_INT) *gpe = (int)(g.i & 0xFFFF);
    else if (g.t != AV_PKG) { fail(a, "_PRW names its GPE oddly (type %d)", g.t); return -1; }
    *sleep = (int)to_int(a, &p.o->e[1]);
    for (uint32_t i = 2; npower && i < p.o->len && *npower < cap; i++) {
        const struct av *e = &p.o->e[i];
        if (e->t == AV_REF && e->rk == RK_NODE && e->n && e->n->type == NT_POWER) power[(*npower)++] = e->n;
    }
    return a->err ? -1 : 1;
}

/* the device below `node` (bus `bus`) for bus:dev.fn, through its children's _ADR and the bridges' bus numbers */
static struct aml_node *pci_walk(struct aml *a, struct aml_node *node, int bus, int tb, int td, int tf, int depth)
{
    if (depth > 8) return 0;
    for (struct aml_node *c = node->child; c && !a->err; c = c->next) {
        if (c->type != NT_DEVICE) continue;
        uint64_t adr;
        if (node_int(a, c, "_ADR", &adr) <= 0) { a->err = 0; continue; }
        int d = (int)(adr >> 16) & 0xFFFF, f = (int)adr & 0xFFFF;
        if (d > 31) continue;
        if (bus == tb && d == td && (f == tf || f == 0xFFFF)) return c;
        if (bus < tb && f <= 7) {
            uint64_t b;
            int sec = bridge_bus(a, bus, d, f);
            if (sec <= bus || pci_rd(a, bus, d, f, 0x18, 32, &b)) continue;
            int sub = (int)((b >> 16) & 0xFF);
            if (tb >= sec && tb <= sub) {
                struct aml_node *r = pci_walk(a, c, sec, tb, td, tf, depth + 1);
                if (r) return r;
            }
        }
    }
    return 0;
}

static struct aml_node *roots_walk(struct aml *a, struct aml_node *s, int tb, int td, int tf, int depth)
{
    for (struct aml_node *c = s->child; c; c = c->next) {
        if (c->type != NT_DEVICE) continue;
        if (is_root_bridge(a, c)) {
            uint64_t bbn = 0;
            node_int(a, c, "_BBN", &bbn);
            a->err = 0;
            struct aml_node *r = pci_walk(a, c, (int)(bbn & 0xFF), tb, td, tf, 0);
            a->err = 0;
            if (r) return r;
        } else if (depth < 3) {
            a->err = 0;
            struct aml_node *r = roots_walk(a, c, tb, td, tf, depth + 1);
            if (r) return r;
        }
    }
    return 0;
}

struct aml_node *aml_pci_node(struct aml *a, int bus, int dev, int fn)
{
    reset_run(a);
    struct aml_node *sb = child_of(a->root, seg32((const uint8_t *)"_SB_"));
    struct aml_node *r = sb ? roots_walk(a, sb, bus, dev, fn, 0) : 0;
    a->err = 0;
    return r;
}

int aml_path(struct aml_node *n, char *buf, int cap)
{
    struct aml_node *chain[32];
    int k = 0, len = 0;
    for (; n && n->parent && k < 32; n = n->parent) chain[k++] = n;
    if (cap > 0) buf[len++] = '\\';
    while (k--) {
        char t[5];
        seg_text(chain[k]->name, t);
        for (int i = 0; i < 4 && len < cap - 1; i++) buf[len++] = t[i];
        if (k && len < cap - 1) buf[len++] = '.';
    }
    if (cap > 0) buf[len < cap ? len : cap - 1] = 0;
    return len;
}

const char *aml_why(struct aml *a) { return a->why; }
const char *aml_load_why(struct aml *a) { return a->load_why; }

void aml_stats(struct aml *a, struct aml_stats *st)
{
    st->tables = a->tables;
    st->nodes = a->nodes;
    st->load_errors = a->load_errors;
    st->reads = a->reads;
    st->writes = a->writes;
    st->ops = a->ops;
    st->arena_kb = (uint32_t)(a->arena >> 10);
}

void aml_set_probe(struct aml *a, int on) { a->probe = on; }
#ifdef AML_WITH_NOTIFY
void aml_set_notify(struct aml *a, void (*fn)(struct aml *a, struct aml_node *n, uint64_t v)) { a->notify = fn; }
#endif
#ifdef AML_WITH_EC
void aml_set_ec(struct aml *a, int on) { a->ec = on; }
#endif
