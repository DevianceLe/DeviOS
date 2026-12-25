/* new.cpp -- operator new and delete, on malloc */
#include <new>
#include <stdlib.h>

namespace std {

const nothrow_t nothrow{};
static new_handler the_handler;
new_handler set_new_handler(new_handler h) noexcept { return __atomic_exchange_n(&the_handler, h, __ATOMIC_ACQ_REL); }
new_handler get_new_handler() noexcept { return __atomic_load_n(&the_handler, __ATOMIC_ACQUIRE); }

}

static void *get(std::size_t n, std::size_t align)
{
    if (!n) n = 1;
    if (align > 16) {
        if (n > std::size_t(-1) - align) return nullptr;
        return aligned_alloc(align, (n + align - 1) & ~(align - 1));
    }
    return malloc(n);
}
static void *get_or_throw(std::size_t n, std::size_t align)
{
    for (;;) {
        if (void *p = get(n, align)) return p;
        std::new_handler h = std::get_new_handler();
        if (!h) std::__throw_bad_alloc();
        h();
    }
}

/* the pairs call each other, so that a program that replaces one gets all */
__attribute__((weak)) void *operator new(std::size_t n) { return get_or_throw(n, 0); }
__attribute__((weak)) void *operator new[](std::size_t n) { return operator new(n); }
__attribute__((weak)) void operator delete(void *p) noexcept { free(p); }
__attribute__((weak)) void operator delete[](void *p) noexcept { operator delete(p); }
__attribute__((weak)) void operator delete(void *p, std::size_t) noexcept { operator delete(p); }
__attribute__((weak)) void operator delete[](void *p, std::size_t) noexcept { operator delete[](p); }
__attribute__((weak)) void *operator new(std::size_t n, const std::nothrow_t &) noexcept { try { return operator new(n); } catch (...) { return nullptr; } }
__attribute__((weak)) void *operator new[](std::size_t n, const std::nothrow_t &) noexcept { try { return operator new[](n); } catch (...) { return nullptr; } }
__attribute__((weak)) void operator delete(void *p, const std::nothrow_t &) noexcept { operator delete(p); }
__attribute__((weak)) void operator delete[](void *p, const std::nothrow_t &) noexcept { operator delete[](p); }
__attribute__((weak)) void *operator new(std::size_t n, std::align_val_t a) { return get_or_throw(n, std::size_t(a)); }
__attribute__((weak)) void *operator new[](std::size_t n, std::align_val_t a) { return operator new(n, a); }
__attribute__((weak)) void operator delete(void *p, std::align_val_t) noexcept { free(p); }
__attribute__((weak)) void operator delete[](void *p, std::align_val_t a) noexcept { operator delete(p, a); }
__attribute__((weak)) void operator delete(void *p, std::size_t, std::align_val_t a) noexcept { operator delete(p, a); }
__attribute__((weak)) void operator delete[](void *p, std::size_t, std::align_val_t a) noexcept { operator delete[](p, a); }
__attribute__((weak)) void *operator new(std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { try { return operator new(n, a); } catch (...) { return nullptr; } }
__attribute__((weak)) void *operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { try { return operator new[](n, a); } catch (...) { return nullptr; } }
__attribute__((weak)) void operator delete(void *p, std::align_val_t a, const std::nothrow_t &) noexcept { operator delete(p, a); }
__attribute__((weak)) void operator delete[](void *p, std::align_val_t a, const std::nothrow_t &) noexcept { operator delete[](p, a); }
