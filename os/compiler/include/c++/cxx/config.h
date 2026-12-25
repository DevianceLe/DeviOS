/* cxx/config.h -- the base of DeviOS's C++ library; every other header includes it.
 *
 * The library's own names start with an underscore, so that a program's #defines cannot
 * hit them.  Its headers contain no `throw`: they call the __throw_ functions below, which
 * live in the runtime (compiler/cxxrt/).  _CXX20C marks functions that are constexpr
 * only from C++20 on. */
#ifndef _CXX_CONFIG_H
#define _CXX_CONFIG_H

#if __cplusplus < 201703L
#error "this C++ library needs C++17 or newer (-std=c++17 or -std=c++20)"
#endif

#define _DEVIOS_CXXLIB 1
#include <cxx/version.h>

#if __cplusplus >= 202002L
#define _CXX20 1
#define _CXX20C constexpr
#else
#define _CXX20C
#endif
#if __cplusplus > 202002L
#define _CXX23 1
#define _CXX23C constexpr
#else
#define _CXX23C
#endif
#if defined(_CXX20) && defined(__cpp_impl_three_way_comparison) && __cpp_impl_three_way_comparison >= 201907L
#define _CXX_SPACESHIP 1
#endif
#if defined(_CXX20) && defined(__cpp_concepts) && __cpp_concepts >= 201907L
#define _CXX_CONCEPTS 1
#endif

/* try and catch where there is no way around them; nothing with -fno-exceptions */
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#define _CXX_EXCEPTIONS 1
#define _CXX_TRY try
#define _CXX_CATCH_ALL catch (...)
#define _CXX_RETHROW throw
#else
#define _CXX_TRY if (true)
#define _CXX_CATCH_ALL else
#define _CXX_RETHROW ((void)0)
#endif
#if defined(__cpp_rtti) || defined(__GXX_RTTI)
#define _CXX_RTTI 1
#endif

#include <stddef.h>                     /* size_t without std:: is there after every header */

extern "C++" {
namespace std {
using ::size_t;
using ::ptrdiff_t;
typedef decltype(nullptr) nullptr_t;

[[noreturn]] void terminate() noexcept;

[[noreturn]] void __throw_bad_alloc();
[[noreturn]] void __throw_bad_array_new_length();
[[noreturn]] void __throw_bad_cast();
[[noreturn]] void __throw_bad_typeid();
[[noreturn]] void __throw_logic_error(const char *);
[[noreturn]] void __throw_domain_error(const char *);
[[noreturn]] void __throw_invalid_argument(const char *);
[[noreturn]] void __throw_length_error(const char *);
[[noreturn]] void __throw_out_of_range(const char *);
[[noreturn]] void __throw_out_of_range_at(const char *, size_t, size_t);    /* where, index, size */
[[noreturn]] void __throw_runtime_error(const char *);
[[noreturn]] void __throw_range_error(const char *);
[[noreturn]] void __throw_overflow_error(const char *);
[[noreturn]] void __throw_underflow_error(const char *);
[[noreturn]] void __throw_bad_function_call();
[[noreturn]] void __throw_bad_optional_access();
[[noreturn]] void __throw_bad_variant_access(bool);                         /* true: valueless */
[[noreturn]] void __throw_bad_any_cast();
[[noreturn]] void __throw_bad_weak_ptr();
[[noreturn]] void __throw_system_error(int);                                /* an errno value */
[[noreturn]] void __throw_system_error(int, const char *);
[[noreturn]] void __throw_future_error(int);
[[noreturn]] void __throw_ios_failure(const char *);
[[noreturn]] void __throw_format_error(const char *);
}
}

#endif
