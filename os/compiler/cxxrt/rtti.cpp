/* rtti.cpp -- type_info, what a catch accepts, and dynamic_cast */
#include "rt.h"
#include <string.h>

namespace std {

type_info::~type_info() {}
bool type_info::__same_name(const char *a, const char *b) noexcept { return a[0] != '*' && strcmp(a, b) == 0; }
bool type_info::before(const type_info &t) const noexcept
{
    if (__name[0] == '*' && t.__name[0] == '*') return __name < t.__name;
    return strcmp(__name, t.__name) < 0;
}
size_t __hash_bytes(const void *, size_t) noexcept;
size_t type_info::__hash_name(const char *s) noexcept { return __hash_bytes(s, strlen(s)); }
bool type_info::__catches(const type_info *thrown, void **, unsigned) const { return *this == *thrown; }
int type_info::__kind() const noexcept { return 0; }

}

namespace __cxxabiv1 {

__fundamental_type_info::~__fundamental_type_info() {}     /* (where this is defined, the compiler puts the type_infos of int and the like) */
__array_type_info::~__array_type_info() {}
__enum_type_info::~__enum_type_info() {}
__function_type_info::~__function_type_info() {}
int __function_type_info::__kind() const noexcept { return 2; }
__class_type_info::~__class_type_info() {}
int __class_type_info::__kind() const noexcept { return 3; }
__si_class_type_info::~__si_class_type_info() {}
__vmi_class_type_info::~__vmi_class_type_info() {}
__pbase_type_info::~__pbase_type_info() {}
__pointer_type_info::~__pointer_type_info() {}
int __pointer_type_info::__kind() const noexcept { return 1; }
__pointer_to_member_type_info::~__pointer_to_member_type_info() {}
int __pointer_to_member_type_info::__kind() const noexcept { return 4; }

/* ------------------------------------------------------------------ classes */
void __class_type_info::__look(__search &s, const char *obj, bool open) const
{
    const char *const in = s.in;
    const bool in_open = s.in_open;
    if (*this == *s.want) {
        if (!s.count) { s.found = obj; s.count = 1; s.open = open; }
        else if (s.found == obj) s.open = s.open || open;
        else s.count++;
        s.in = obj;
        s.in_open = true;
    }
    if (s.src && obj == s.src_obj && *this == *s.src) {
        if (open) s.src_open = true;
        if (s.in) {
            if (!s.downs) { s.down = s.in; s.downs = 1; s.down_open = s.in_open; }
            else if (s.down == s.in) s.down_open = s.down_open || s.in_open;
            else s.downs++;
        }
    }
    __look_bases(s, obj, open);
    s.in = in;
    s.in_open = in_open;
}
void __class_type_info::__look_bases(__search &, const char *, bool) const {}
void __si_class_type_info::__look_bases(__search &s, const char *obj, bool open) const { __base_type->__look(s, obj, open); }
void __vmi_class_type_info::__look_bases(__search &s, const char *obj, bool open) const
{
    for (unsigned k = 0; k < __base_count; k++) {
        const __base_class_type_info &b = __base_info[k];
        const bool pub = (b.__offset_flags & 2) != 0, in_open = s.in_open;
        long off = b.__offset_flags >> 8;
        const char *to = obj;
        if (!(b.__offset_flags & 1)) to += off;
        else if (s.no_object) to = reinterpret_cast<const char *>(b.__base_type);     /* there is one of it: any address of its own will do */
        else to += *reinterpret_cast<const ptrdiff_t *>(*reinterpret_cast<const char *const *>(obj) + off);
        s.in_open = in_open && pub;
        b.__base_type->__look(s, to, open && pub);
        s.in_open = in_open;
    }
}
bool __class_type_info::__catches(const std::type_info *thrown, void **obj, unsigned outer) const
{
    if (*this == *thrown) return true;
    if (outer >= 4 || thrown->__kind() != 3) return false;   /* pointers to pointers do not become ones to bases */
    __search s = {};
    s.want = this;
    s.no_object = !*obj;
    static_cast<const __class_type_info *>(thrown)->__look(s, *obj ? static_cast<const char *>(*obj) : reinterpret_cast<const char *>(1ul << 40), true);
    if (s.count != 1 || !s.open) return false;
    if (*obj) *obj = const_cast<char *>(s.found);
    return true;
}

/* ------------------------------------------------------------------ pointers */
static void *const null_function[2] = {nullptr, nullptr};
static const long null_member = -1;
bool __pbase_type_info::__catches(const std::type_info *thrown, void **obj, unsigned outer) const
{
    if (*this == *thrown) return true;
    if (outer == 1 && *thrown == typeid(decltype(nullptr))) {
        if (__kind() == 1) *obj = nullptr;
        else *obj = __pointee->__kind() == 2 ? const_cast<void **>(null_function) : static_cast<void *>(const_cast<long *>(&null_member));
        return true;
    }
    if (thrown->__kind() != __kind() || !(outer & 1)) return false;     /* (below a level that is not const nothing may change) */
    const __pbase_type_info *t = static_cast<const __pbase_type_info *>(thrown);
    if (t->__flags & ~__flags & 7) return false;             /* it would lose a const */
    if (__flags & ~t->__flags & 64) return false;            /* not every function is noexcept */
    if (!(__flags & 1)) outer &= ~1u;
    if (__kind() == 1) {
        if (outer < 2 && *__pointee == typeid(void)) return t->__pointee->__kind() != 2;
    } else if (*static_cast<const __pointer_to_member_type_info *>(this)->__context != *static_cast<const __pointer_to_member_type_info *>(t)->__context) return false;
    if (__kind() == 4) return *__pointee == *t->__pointee || (__pointee->__kind() == 1 && __pointee->__catches(t->__pointee, obj, outer + 4));
    return __pointee->__catches(t->__pointee, obj, outer + 2);
}

/* ------------------------------------------------------------------ dynamic_cast */
extern "C" void *__dynamic_cast(const void *obj, const std::type_info *src, const std::type_info *want, ptrdiff_t hint)
{
    if (!obj) return nullptr;
    const void *const *vt = *static_cast<const void *const *const *>(obj);
    const char *whole = static_cast<const char *>(obj) + reinterpret_cast<ptrdiff_t>(vt[-2]);
    const __class_type_info *type = static_cast<const __class_type_info *>(vt[-1]);
    if (hint >= 0 && static_cast<const char *>(obj) - hint == whole && *type == *want) return const_cast<char *>(whole);
    __search s = {};
    s.want = want;
    s.src = src;
    s.src_obj = static_cast<const char *>(obj);
    type->__look(s, whole, true);
    if (s.downs == 1 && s.down_open) return const_cast<char *>(s.down);
    if (s.src_open && s.count == 1 && s.open) return const_cast<char *>(s.found);
    return nullptr;
}
extern "C" [[noreturn]] void __cxa_bad_cast() { std::__throw_bad_cast(); }
extern "C" [[noreturn]] void __cxa_bad_typeid() { std::__throw_bad_typeid(); }

}
