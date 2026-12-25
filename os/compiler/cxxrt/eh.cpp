/* eh.cpp -- throwing and catching (the Itanium C++ ABI's level 2) */
#include "rt.h"
#include <stdlib.h>
#include <string.h>

namespace __cxxabiv1 {

static thread_local __eh_globals the_globals;

extern "C" __eh_globals *__cxa_get_globals() noexcept { return &the_globals; }
extern "C" __eh_globals *__cxa_get_globals_fast() noexcept { return &the_globals; }

/* ------------------------------------------------------------------ memory for thrown objects; some is kept for when there is no more */
static const int SPARE = 8, SPARE_SIZE = 512;
alignas(16) static char spare[SPARE][SPARE_SIZE];
static char spare_used[SPARE];

extern "C" void *__cxa_allocate_exception(size_t size) noexcept
{
    const size_t all = sizeof(__exc) + size;
    void *p = malloc(all);
    if (!p && all <= size_t(SPARE_SIZE)) {
        for (int k = 0; k < SPARE && !p; k++) if (!__atomic_exchange_n(&spare_used[k], 1, __ATOMIC_ACQUIRE)) p = spare[k];
    }
    if (!p) std::terminate();
    memset(p, 0, sizeof(__exc));
    return static_cast<__exc *>(p) + 1;
}
extern "C" void __cxa_free_exception(void *obj) noexcept
{
    char *p = reinterpret_cast<char *>(__head(obj));
    if (p >= spare[0] && p < spare[0] + sizeof spare) __atomic_store_n(&spare_used[(p - spare[0]) / SPARE_SIZE], 0, __ATOMIC_RELEASE);
    else free(p);
}

void __drop(void *obj) noexcept
{
    __exc *h = __head(obj);
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (h->dtor) h->dtor(obj);
        __cxa_free_exception(obj);
    }
}
static void drop_head(__exc *h) noexcept     /* the thrown exception h itself is not needed any more */
{
    if (h->primary) {
        void *obj = h->primary;
        __cxa_free_exception(h + 1);
        __drop(obj);
    } else __drop(h + 1);
}
static void cleanup(_Unwind_Reason_Code, _Unwind_Exception *u) { drop_head(__of(u)); }

[[noreturn]] static void raise(__exc *h)
{
    h->ue.exception_class = __our_class;
    h->ue.exception_cleanup = cleanup;
    the_globals.uncaught++;
    _Unwind_RaiseException(&h->ue);
    __cxa_begin_catch(&h->ue);           /* nobody catches it: terminate() can still look at it */
    std::terminate();
}
extern "C" void __cxa_throw(void *obj, std::type_info *type, void (*dtor)(void *))
{
    __exc *h = __head(obj);
    h->refs = 1;
    h->type = type;
    h->dtor = dtor;
    raise(h);
}
extern "C" void *__cxa_init_primary_exception(void *obj, std::type_info *type, void (*dtor)(void *)) noexcept
{
    __exc *h = __head(obj);
    h->type = type;
    h->dtor = dtor;
    h->ue.exception_class = __our_class;
    h->ue.exception_cleanup = cleanup;
    return h;
}

extern "C" void *__cxa_get_exception_ptr(void *u) noexcept { return __of(static_cast<_Unwind_Exception *>(u))->adjusted; }
extern "C" void *__cxa_begin_catch(void *p) noexcept
{
    _Unwind_Exception *u = static_cast<_Unwind_Exception *>(p);
    __eh_globals *g = &the_globals;
    __exc *h = __of(u);
    if (!__native(u)) {                 /* from another language: it has no place in our list, so it must be the only one */
        if (g->caught) std::terminate();
        g->caught = h;
        return u + 1;
    }
    h->handlers = h->handlers < 0 ? -h->handlers + 1 : h->handlers + 1;
    g->uncaught--;
    if (g->caught != h) { h->next = g->caught; g->caught = h; }
    return h->adjusted;
}
extern "C" void __cxa_end_catch()
{
    __eh_globals *g = &the_globals;
    __exc *h = g->caught;
    if (!h) return;
    if (!__native(&h->ue)) {
        g->caught = nullptr;
        _Unwind_DeleteException(&h->ue);
        return;
    }
    if (h->handlers < 0) {              /* thrown again: it lives on */
        if (++h->handlers == 0) g->caught = h->next;
    } else if (--h->handlers == 0) {
        g->caught = h->next;
        drop_head(h);
    }
}
extern "C" void __cxa_rethrow()
{
    __eh_globals *g = &the_globals;
    __exc *h = g->caught;
    if (!h) std::terminate();
    if (__native(&h->ue)) {
        h->handlers = -h->handlers;
        g->uncaught++;
    } else g->caught = nullptr;
    _Unwind_Resume_or_Rethrow(&h->ue);
    __cxa_begin_catch(&h->ue);
    std::terminate();
}
extern "C" std::type_info *__cxa_current_exception_type() noexcept
{
    __exc *h = the_globals.caught;
    return h && __native(&h->ue) ? h->type : nullptr;
}
extern "C" [[noreturn]] void __cxa_call_terminate(void *u) noexcept
{
    if (u) __cxa_begin_catch(u);
    std::terminate();
}
extern "C" [[noreturn]] void __cxa_call_unexpected(void *u) { __cxa_call_terminate(u); }

/* ------------------------------------------------------------------ the personality of C++ functions: reads what the compiler wrote about each call */
static unsigned long uleb(const unsigned char *&p)
{
    unsigned long v = 0;
    int sh = 0;
    unsigned char b;
    do { b = *p++; if (sh < 64) v |= (unsigned long)(b & 0x7f) << sh; sh += 7; } while (b & 0x80);
    return v;
}
static long sleb(const unsigned char *&p)
{
    unsigned long v = 0;
    int sh = 0;
    unsigned char b;
    do { b = *p++; if (sh < 64) v |= (unsigned long)(b & 0x7f) << sh; sh += 7; } while (b & 0x80);
    if (sh < 64 && (b & 0x40)) v |= ~0ul << sh;
    return long(v);
}
template<class T> static T get(const unsigned char *p) { T v; memcpy(&v, p, sizeof v); return v; }
static unsigned long pointer(const unsigned char *&p, unsigned char enc)
{
    const unsigned long at = reinterpret_cast<unsigned long>(p);
    unsigned long v;
    if (enc == 0xff) return 0;
    switch (enc & 0x0f) {
    case 0x00: case 0x04: case 0x0c: v = get<unsigned long>(p); p += 8; break;
    case 0x01: v = uleb(p); break;
    case 0x02: v = get<unsigned short>(p); p += 2; break;
    case 0x03: v = get<unsigned int>(p); p += 4; break;
    case 0x09: v = sleb(p); break;
    case 0x0a: v = long(get<short>(p)); p += 2; break;
    case 0x0b: v = long(get<int>(p)); p += 4; break;
    default: abort();
    }
    if (!v) return 0;
    if ((enc & 0x70) == 0x10) v += at;
    else if (enc & 0x70) abort();
    if (enc & 0x80) v = *reinterpret_cast<unsigned long *>(v);
    return v;
}
static const std::type_info *type_at(const unsigned char *types, unsigned char enc, long k)
{
    static const unsigned char width[16] = {8, 0, 2, 4, 8, 0, 0, 0, 0, 0, 2, 4, 8, 0, 0, 0};
    if (!types || enc == 0xff || !width[enc & 0x0f]) abort();
    const unsigned char *p = types - k * width[enc & 0x0f];
    return reinterpret_cast<const std::type_info *>(pointer(p, enc));
}

enum { NOTHING, CLEANUP, HANDLER, TERMINATE };
struct place { int what; unsigned long pad; long selector; void *adjusted; };

static bool fits(const std::type_info *want, const std::type_info *thrown, void *obj, void **adjusted)
{
    void *p = obj;
    if (thrown->__kind() == 1) p = *static_cast<void **>(obj);      /* a pointer: the handler gets its value */
    if (!want->__catches(thrown, &p, 1)) return false;
    *adjusted = p;
    return true;
}
static place look(_Unwind_Context *c, _Unwind_Exception *u, bool native, bool forced)
{
    place r = {NOTHING, 0, 0, nullptr};
    const unsigned char *p = reinterpret_cast<const unsigned char *>(_Unwind_GetLanguageSpecificData(c));
    if (!p) return r;
    const unsigned long start = _Unwind_GetRegionStart(c);
    int exact = 0;
    unsigned long ip = _Unwind_GetIPInfo(c, &exact);
    if (!exact) ip--;
    unsigned long pads = start;
    const unsigned char pad_enc = *p++;
    if (pad_enc != 0xff) pads = pointer(p, pad_enc);
    const unsigned char type_enc = *p++;
    const unsigned char *types = nullptr;
    if (type_enc != 0xff) { const unsigned long n = uleb(p); types = p + n; }
    const unsigned char site_enc = *p++;
    const unsigned long n = uleb(p);
    const unsigned char *const actions = p + n;
    unsigned long pad = 0, action = 0;
    bool known = false;
    while (p < actions) {
        const unsigned long from = pointer(p, site_enc & 0x0f), len = pointer(p, site_enc & 0x0f), to = pointer(p, site_enc & 0x0f), act = uleb(p);
        if (ip < start + from) break;    /* they are sorted */
        if (ip < start + from + len) { known = true; pad = to; action = act; break; }
    }
    if (!known) { r.what = TERMINATE; return r; }            /* nothing may be thrown here */
    if (!pad) return r;
    r.pad = pads + pad;
    if (!action) { r.what = CLEANUP; return r; }
    __exc *h = __of(u);
    p = actions + action - 1;
    for (;;) {
        const long filter = sleb(p);
        const unsigned char *const here = p;
        const long next = sleb(p);
        if (filter == 0) { if (r.what == NOTHING) r.what = CLEANUP; }
        else if (forced) ;               /* no handler gets it, only the cleanups run */
        else if (filter > 0) {
            const std::type_info *want = type_at(types, type_enc, filter);
            void *adj = nullptr;
            if (!want) adj = native ? (h->type->__kind() == 1 ? *static_cast<void **>(__object(h)) : __object(h)) : static_cast<void *>(u + 1);
            if (!want || (native && fits(want, h->type, __object(h), &adj))) { r.what = HANDLER; r.selector = filter; r.adjusted = adj; return r; }
        } else {                         /* a list of what may be thrown (throw(...)): not in it means caught here */
            const unsigned char *q = types + (-filter - 1);
            bool in = false;
            for (unsigned long k; (k = uleb(q)) != 0 && !in; ) {
                void *adj;
                const std::type_info *want = type_at(types, type_enc, long(k));
                in = native && want && fits(want, h->type, __object(h), &adj);
            }
            if (!in) { r.what = HANDLER; r.selector = filter; r.adjusted = native ? __object(h) : static_cast<void *>(u + 1); return r; }
        }
        if (!next) break;
        p = here + next;
    }
    if (r.what == NOTHING) r.pad = 0;    /* only handlers, and none fits */
    return r;
}

extern "C" _Unwind_Reason_Code __gxx_personality_v0(int version, _Unwind_Action a, _Unwind_Exception_Class cls, _Unwind_Exception *u, _Unwind_Context *c)
{
    if (version != 1) return _URC_FATAL_PHASE1_ERROR;
    const bool native = cls == __our_class;
    const place r = look(c, u, native, (a & _UA_FORCE_UNWIND) != 0);
    if (a & _UA_SEARCH_PHASE) {
        if (r.what == NOTHING || r.what == CLEANUP) return _URC_CONTINUE_UNWIND;
        if (native) __of(u)->adjusted = r.adjusted;
        return _URC_HANDLER_FOUND;
    }
    if (r.what == NOTHING) return _URC_CONTINUE_UNWIND;
    if (r.what == TERMINATE) {
        if (a & _UA_FORCE_UNWIND) return _URC_CONTINUE_UNWIND;
        __cxa_call_terminate(u);
    }
    if (r.what == HANDLER && native) __of(u)->adjusted = r.adjusted;
    _Unwind_SetGR(c, 0, reinterpret_cast<unsigned long>(u));
    _Unwind_SetGR(c, 1, static_cast<unsigned long>(r.selector));
    _Unwind_SetIP(c, r.pad);
    return _URC_INSTALL_CONTEXT;
}

}

/* ------------------------------------------------------------------ std:: */
namespace std {

using namespace __cxxabiv1;

int uncaught_exceptions() noexcept { return int(__cxa_get_globals()->uncaught); }
bool uncaught_exception() noexcept { return __cxa_get_globals()->uncaught != 0; }

void exception_ptr::_M_get() const noexcept { __atomic_add_fetch(&__head(_M_obj)->refs, 1, __ATOMIC_RELAXED); }
void exception_ptr::_M_put() noexcept { __drop(_M_obj); _M_obj = nullptr; }
exception_ptr current_exception() noexcept
{
    __exc *h = __cxa_get_globals()->caught;
    if (!h || !__native(&h->ue)) return exception_ptr();
    exception_ptr e(__object(h));
    e._M_get();
    return e;
}
void rethrow_exception(exception_ptr e)
{
    if (!e._M_obj) terminate();
    __exc *h = __head(__cxa_allocate_exception(0));
    h->primary = e._M_obj;               /* its count goes with it */
    h->type = __head(e._M_obj)->type;
    e._M_obj = nullptr;
    raise(h);
}

}
