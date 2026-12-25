/* values.cpp -- what function, optional, variant and any throw */
#include "rt.h"
#include <any>
#include <functional>
#include <optional>
#include <variant>

namespace std {

bad_function_call::~bad_function_call() noexcept {}
const char *bad_function_call::what() const noexcept { return "bad_function_call"; }
bad_optional_access::~bad_optional_access() noexcept {}
const char *bad_optional_access::what() const noexcept { return "bad_optional_access"; }
bad_variant_access::~bad_variant_access() noexcept {}
const char *bad_variant_access::what() const noexcept { return _M_why; }
bad_any_cast::~bad_any_cast() noexcept {}
const char *bad_any_cast::what() const noexcept { return "bad_any_cast"; }

void __throw_bad_function_call() { throw bad_function_call(); }
void __throw_bad_optional_access() { throw bad_optional_access(); }
void __throw_bad_variant_access(bool __empty) { throw bad_variant_access(__empty ? "bad_variant_access: the variant has no value" : "bad_variant_access: the variant holds another type"); }
void __throw_bad_any_cast() { throw bad_any_cast(); }

}
