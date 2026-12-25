/* vec.cpp -- making and ending arrays of objects (__cxa_vec_...) */
#include <cxxabi.h>
#include <exception>
#include <new>

using Fn = void (*)(void *);

/* ends the first n objects, the last one first.  One that throws does not keep the others from ending. */
static void end(char *p, size_t n, size_t size, Fn dtor)
{
    while (n) {
        n--;
        try { dtor(p + n * size); }
        catch (...) { abi::__cxa_vec_cleanup(p, n, size, dtor); throw; }
    }
}
static size_t bytes(size_t n, size_t size, size_t pad)
{
    size_t r;
    if (__builtin_mul_overflow(n, size, &r) || __builtin_add_overflow(r, pad, &r)) std::__throw_bad_array_new_length();
    return r;
}
static char *start(void *p, size_t n, size_t pad) { char *a = static_cast<char *>(p) + pad; if (pad) reinterpret_cast<size_t *>(a)[-1] = n; return a; }

extern "C" {

void abi::__cxa_vec_cleanup(void *a, size_t n, size_t size, Fn dtor) noexcept { if (dtor) end(static_cast<char *>(a), n, size, dtor); }
void abi::__cxa_vec_dtor(void *a, size_t n, size_t size, Fn dtor) { if (dtor) end(static_cast<char *>(a), n, size, dtor); }
void abi::__cxa_vec_ctor(void *a, size_t n, size_t size, Fn ctor, Fn dtor)
{
    char *p = static_cast<char *>(a);
    size_t i = 0;
    if (!ctor) return;
    try { for (; i < n; i++) ctor(p + i * size); }
    catch (...) { __cxa_vec_cleanup(a, i, size, dtor); throw; }
}
void abi::__cxa_vec_cctor(void *to, void *from, size_t n, size_t size, void (*copy)(void *, void *), Fn dtor)
{
    char *p = static_cast<char *>(to), *q = static_cast<char *>(from);
    size_t i = 0;
    if (!copy) return;
    try { for (; i < n; i++) copy(p + i * size, q + i * size); }
    catch (...) { __cxa_vec_cleanup(to, i, size, dtor); throw; }
}
void *abi::__cxa_vec_new2(size_t n, size_t size, size_t pad, Fn ctor, Fn dtor, void *(*get)(size_t), void (*give)(void *))
{
    void *p = get(bytes(n, size, pad));
    if (!p) return nullptr;
    char *a = start(p, n, pad);
    try { __cxa_vec_ctor(a, n, size, ctor, dtor); } catch (...) { give(p); throw; }
    return a;
}
void *abi::__cxa_vec_new3(size_t n, size_t size, size_t pad, Fn ctor, Fn dtor, void *(*get)(size_t), void (*give)(void *, size_t))
{
    const size_t all = bytes(n, size, pad);
    void *p = get(all);
    if (!p) return nullptr;
    char *a = start(p, n, pad);
    try { __cxa_vec_ctor(a, n, size, ctor, dtor); } catch (...) { give(p, all); throw; }
    return a;
}
void *abi::__cxa_vec_new(size_t n, size_t size, size_t pad, Fn ctor, Fn dtor) { return __cxa_vec_new2(n, size, pad, ctor, dtor, &operator new[], &operator delete[]); }
void abi::__cxa_vec_delete2(void *a, size_t size, size_t pad, Fn dtor, void (*give)(void *))
{
    if (!a) return;
    char *p = static_cast<char *>(a) - pad;
    if (pad && dtor) { try { __cxa_vec_dtor(a, static_cast<size_t *>(a)[-1], size, dtor); } catch (...) { give(p); throw; } }
    give(p);
}
void abi::__cxa_vec_delete3(void *a, size_t size, size_t pad, Fn dtor, void (*give)(void *, size_t))
{
    if (!a) return;
    char *p = static_cast<char *>(a) - pad;
    const size_t n = pad ? static_cast<size_t *>(a)[-1] : 0, all = n * size + pad;
    if (pad && dtor) { try { __cxa_vec_dtor(a, n, size, dtor); } catch (...) { give(p, all); throw; } }
    give(p, all);
}
void abi::__cxa_vec_delete(void *a, size_t size, size_t pad, Fn dtor) { __cxa_vec_delete2(a, size, pad, dtor, &operator delete[]); }

}
