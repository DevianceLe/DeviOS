/* syserr.cpp -- the two error categories of the system, and what throws a system_error */
#include <system_error>
#include <string.h>

namespace std {

error_category::~error_category() {}
error_condition error_category::default_error_condition(int __v) const noexcept { return error_condition(__v, *this); }
bool error_category::equivalent(int __v, const error_condition &__c) const noexcept { return default_error_condition(__v) == __c; }
bool error_category::equivalent(const error_code &__e, int __v) const noexcept { return *this == __e.category() && __e.value() == __v; }
system_error::~system_error() noexcept {}

namespace {
struct Generic : error_category {
    const char *name() const noexcept override { return "generic"; }
    string message(int v) const override { return strerror(v); }
};
struct System : error_category {
    const char *name() const noexcept override { return "system"; }
    string message(int v) const override { return strerror(v); }
    error_condition default_error_condition(int v) const noexcept override { return v >= 0 && v < 134 ? error_condition(v, generic_category()) : error_condition(v, *this); }
};
/* never ended: a program's last static destructors may still use them */
template<class T> struct Forever { union { T v; }; Forever() : v() {} ~Forever() {} };
}
const error_category &generic_category() noexcept { static Forever<Generic> c; return c.v; }
const error_category &system_category() noexcept { static Forever<System> c; return c.v; }

void __throw_system_error(int v) { throw system_error(v, generic_category()); }
void __throw_system_error(int v, const char *why) { throw system_error(v, generic_category(), why); }

}
