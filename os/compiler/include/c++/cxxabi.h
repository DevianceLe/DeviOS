/* cxxabi.h -- what the compiler calls in the runtime, for programs that want to call it themselves: mostly
 * abi::__cxa_demangle(typeid(x).name(), ...), which makes a readable name (DeviOS's C++ library) */
#ifndef _CXX_CXXABI_H
#define _CXX_CXXABI_H

#include <stddef.h>
#include <typeinfo>

namespace __cxxabiv1 {
extern "C" {
/* the text is malloc'ed (or stands in the given, malloc'ed space of *__n characters);
 * *__status: 0 good, -1 no memory, -2 not a name, -3 wrong arguments */
char *__cxa_demangle(const char *__name, char *__space, size_t *__n, int *__status);

void *__cxa_allocate_exception(size_t) noexcept;
void __cxa_free_exception(void *) noexcept;
[[noreturn]] void __cxa_throw(void *, std::type_info *, void (*)(void *));
[[noreturn]] void __cxa_rethrow();
void *__cxa_begin_catch(void *) noexcept;
void *__cxa_get_exception_ptr(void *) noexcept;
void __cxa_end_catch();
std::type_info *__cxa_current_exception_type() noexcept;
void *__dynamic_cast(const void *, const std::type_info *, const std::type_info *, ptrdiff_t);

int __cxa_atexit(void (*)(void *), void *, void *) noexcept;
int __cxa_thread_atexit(void (*)(void *), void *, void *) noexcept;
int __cxa_guard_acquire(unsigned long *);
void __cxa_guard_release(unsigned long *) noexcept;
void __cxa_guard_abort(unsigned long *) noexcept;
[[noreturn]] void __cxa_pure_virtual();
[[noreturn]] void __cxa_deleted_virtual();

/* arrays of objects: count, size of one, bytes in front for the count */
void *__cxa_vec_new(size_t, size_t, size_t, void (*__make)(void *), void (*__end)(void *));
void *__cxa_vec_new2(size_t, size_t, size_t, void (*__make)(void *), void (*__end)(void *), void *(*__get)(size_t), void (*__free)(void *));
void *__cxa_vec_new3(size_t, size_t, size_t, void (*__make)(void *), void (*__end)(void *), void *(*__get)(size_t), void (*__free)(void *, size_t));
void __cxa_vec_ctor(void *, size_t, size_t, void (*__make)(void *), void (*__end)(void *));
void __cxa_vec_cctor(void *, void *, size_t, size_t, void (*__copy)(void *, void *), void (*__end)(void *));
void __cxa_vec_dtor(void *, size_t, size_t, void (*__end)(void *));
void __cxa_vec_cleanup(void *, size_t, size_t, void (*__end)(void *)) noexcept;
void __cxa_vec_delete(void *, size_t, size_t, void (*__end)(void *));
void __cxa_vec_delete2(void *, size_t, size_t, void (*__end)(void *), void (*__free)(void *));
void __cxa_vec_delete3(void *, size_t, size_t, void (*__end)(void *), void (*__free)(void *, size_t));
}
}
namespace abi = __cxxabiv1;

#endif
