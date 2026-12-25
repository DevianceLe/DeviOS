/* cxx/monostate.h -- a type with one value (<variant>, <format>) */
#ifndef _CXX_MONOSTATE_H
#define _CXX_MONOSTATE_H

#include <cxx/cmp3.h>

namespace std {

struct monostate {};
constexpr bool operator==(monostate, monostate) noexcept { return true; }
#ifdef _CXX_SPACESHIP
constexpr strong_ordering operator<=>(monostate, monostate) noexcept { return strong_ordering::equal; }
#else
constexpr bool operator!=(monostate, monostate) noexcept { return false; }
constexpr bool operator<(monostate, monostate) noexcept { return false; }
constexpr bool operator>(monostate, monostate) noexcept { return false; }
constexpr bool operator<=(monostate, monostate) noexcept { return true; }
constexpr bool operator>=(monostate, monostate) noexcept { return true; }
#endif

}

#endif
