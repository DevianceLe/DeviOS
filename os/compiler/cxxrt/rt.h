/* rt.h -- what the parts of the C++ runtime share (compiler/cxxrt/) */
#ifndef _CXXRT_H
#define _CXXRT_H

#include <stddef.h>
#include <unwind.h>
#include <typeinfo>
#include <exception>
#include <new>

namespace __cxxabiv1 {

/* in front of a thrown object.  The ABI fixes only that _Unwind_Exception is the last part. */
struct __exc {
    void *primary;                      /* set: this one only stands for that object (rethrow_exception) */
    size_t refs;                        /* the catches and the exception_ptrs that use the object */
    std::type_info *type;
    void (*dtor)(void *);
    __exc *next;                        /* the exception that was being handled before this one */
    int handlers;                       /* how many catch blocks have it; negative: thrown again */
    int selector;
    void *adjusted;                     /* the object as the handler sees it (its base class part, a pointer's value) */
    void *unused;                       /* (so that the whole is a multiple of 16) */
    _Unwind_Exception ue;
};
struct __eh_globals {
    __exc *caught;                      /* the ones being handled, the newest first */
    unsigned uncaught;
};
constexpr unsigned long __our_class = 0x4445564943582B00ul;  /* "DEVICX+" */

inline __exc *__head(void *obj) { return static_cast<__exc *>(obj) - 1; }
inline __exc *__of(_Unwind_Exception *u) { return reinterpret_cast<__exc *>(reinterpret_cast<char *>(u + 1) - sizeof(__exc)); }
inline void *__object(__exc *h) { return h->primary ? h->primary : h + 1; }
inline bool __native(const _Unwind_Exception *u) { return u->exception_class == __our_class; }

extern "C" {
__eh_globals *__cxa_get_globals() noexcept;
__eh_globals *__cxa_get_globals_fast() noexcept;
void *__cxa_allocate_exception(size_t) noexcept;
void __cxa_free_exception(void *) noexcept;
[[noreturn]] void __cxa_throw(void *, std::type_info *, void (*)(void *));
[[noreturn]] void __cxa_rethrow();
void *__cxa_begin_catch(void *) noexcept;
void *__cxa_get_exception_ptr(void *) noexcept;
void __cxa_end_catch();
std::type_info *__cxa_current_exception_type() noexcept;
void *__dynamic_cast(const void *, const std::type_info *, const std::type_info *, ptrdiff_t);
[[noreturn]] void __dv_stop(const char *, const char *) noexcept;    /* says it on stderr, then abort() */
}
void __drop(void *) noexcept;           /* one user less; the last one ends the object */

/* ------------------------------------------------------------------ type information: made by the compiler in this form */
class __fundamental_type_info : public std::type_info { public: ~__fundamental_type_info() override; };
class __array_type_info : public std::type_info { public: ~__array_type_info() override; };
class __enum_type_info : public std::type_info { public: ~__enum_type_info() override; };
class __function_type_info : public std::type_info { public: ~__function_type_info() override; int __kind() const noexcept override; };

/* the way through an object's base classes: for catch (is there one public base of this type?) and for
 * dynamic_cast (also: which objects of the wanted type contain the part we came from?) */
struct __search {
    const std::type_info *want;         /* the type to find */
    const char *found;                  /* its object; */
    int count;                          /*   how many different ones there are, */
    bool open;                          /*   and whether a public way leads to it */
    const std::type_info *src;          /* dynamic_cast: the static type and the object it was called with */
    const char *src_obj;
    bool src_open;                      /* it is a public base of the whole */
    const char *down;                   /* the object of the wanted type that it is a part of */
    int downs;
    bool down_open;
    bool no_object;                     /* a null pointer was thrown: there are only types, no vtables to look into */
    const char *in;                     /* on the way: the object of the wanted type we are in, */
    bool in_open;                       /*   and whether all steps since then were public */
};
class __class_type_info : public std::type_info {
public:
    ~__class_type_info() override;
    int __kind() const noexcept override;
    bool __catches(const std::type_info *, void **, unsigned) const override;
    /* obj is of this type and was reached publicly or not: note it, then look at its bases */
    void __look(__search &, const char *obj, bool open) const;
    virtual void __look_bases(__search &, const char *obj, bool open) const;
};
class __si_class_type_info : public __class_type_info {      /* one public base at the start */
public:
    const __class_type_info *__base_type;
    ~__si_class_type_info() override;
    void __look_bases(__search &, const char *, bool) const override;
};
struct __base_class_type_info {
    const __class_type_info *__base_type;
    long __offset_flags;                /* the offset << 8 | 2: public | 1: virtual (then the offset is one in the vtable) */
};
class __vmi_class_type_info : public __class_type_info {
public:
    unsigned __flags;                   /* 1: a base class is there more than once; 2: a virtual one can be reached in several ways */
    unsigned __base_count;
    __base_class_type_info __base_info[1];
    ~__vmi_class_type_info() override;
    void __look_bases(__search &, const char *, bool) const override;
};
class __pbase_type_info : public std::type_info {
public:
    unsigned __flags;                   /* 1 const, 2 volatile, 4 restrict, 8, 16: to an incomplete type; 32: transaction safe, 64: noexcept function */
    const std::type_info *__pointee;
    ~__pbase_type_info() override;
    bool __catches(const std::type_info *, void **, unsigned) const override;
};
class __pointer_type_info : public __pbase_type_info { public: ~__pointer_type_info() override; int __kind() const noexcept override; };
class __pointer_to_member_type_info : public __pbase_type_info {
public:
    const __class_type_info *__context;
    ~__pointer_to_member_type_info() override;
    int __kind() const noexcept override;
};

}
namespace abi = __cxxabiv1;
namespace std { bool __at_thread_exit(void (*)(void *) noexcept, void *) noexcept; }      /* after the thread's own objects have ended; false: no memory */

#endif
