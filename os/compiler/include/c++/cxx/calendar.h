/* cxx/calendar.h -- the calendar of C++20's <chrono>: days, months, years, times of day, and how they are printed */
#ifndef _CXX_CALENDAR_H
#define _CXX_CALENDAR_H

#include <string>

namespace std {
namespace chrono {

template<class _Du> using sys_time = time_point<system_clock, _Du>;
using sys_seconds = sys_time<seconds>;
using sys_days = sys_time<days>;
struct local_t {};
template<class _Du> using local_time = time_point<local_t, _Du>;
using local_seconds = local_time<seconds>;
using local_days = local_time<days>;
struct last_spec { explicit last_spec() = default; };
inline constexpr last_spec last{};

/* days since 1970-01-01.  The year begins in March here, so that the leap day is its last; 400 years have 146097 days. */
constexpr long __to_days(int __y, unsigned __m, unsigned __d) noexcept
{
    if (__m <= 2) --__y;
    const int __era = (__y >= 0 ? __y : __y - 399) / 400;
    const unsigned __yy = static_cast<unsigned>(__y - __era * 400), __dd = (153 * (__m > 2 ? __m - 3 : __m + 9) + 2) / 5 + __d - 1;
    return __era * 146097L + static_cast<long>(__yy * 365 + __yy / 4 - __yy / 100 + __dd) - 719468;
}
struct __civil { int __y; unsigned __m, __d; };
constexpr __civil __from_days(long __n) noexcept
{
    __n += 719468;
    const long __era = (__n >= 0 ? __n : __n - 146096) / 146097;
    const unsigned __e = static_cast<unsigned>(__n - __era * 146097), __yy = (__e - __e / 1460 + __e / 36524 - __e / 146096) / 365, __dd = __e - (365 * __yy + __yy / 4 - __yy / 100), __mm = (5 * __dd + 2) / 153;
    const unsigned __m = __mm < 10 ? __mm + 3 : __mm - 9;
    return {static_cast<int>(__yy) + static_cast<int>(__era * 400) + (__m <= 2), __m, __dd - (153 * __mm + 2) / 5 + 1};
}

/* ------------------------------------------------------------------ day, month, year */
class day {
    unsigned char _M_d;
public:
    day() = default;
    constexpr explicit day(unsigned __d) noexcept : _M_d(static_cast<unsigned char>(__d)) {}
    constexpr explicit operator unsigned() const noexcept { return _M_d; }
    constexpr bool ok() const noexcept { return _M_d >= 1 && _M_d <= 31; }
    constexpr day &operator++() noexcept { ++_M_d; return *this; }
    constexpr day operator++(int) noexcept { day __t(*this); ++_M_d; return __t; }
    constexpr day &operator--() noexcept { --_M_d; return *this; }
    constexpr day operator--(int) noexcept { day __t(*this); --_M_d; return __t; }
    constexpr day &operator+=(const days &__n) noexcept { _M_d = static_cast<unsigned char>(_M_d + __n.count()); return *this; }
    constexpr day &operator-=(const days &__n) noexcept { _M_d = static_cast<unsigned char>(_M_d - __n.count()); return *this; }
    friend constexpr bool operator==(const day &__a, const day &__b) noexcept { return __a._M_d == __b._M_d; }
    friend constexpr strong_ordering operator<=>(const day &__a, const day &__b) noexcept { return __a._M_d <=> __b._M_d; }
    friend constexpr day operator+(const day &__a, const days &__n) noexcept { day __t(__a); return __t += __n; }
    friend constexpr day operator+(const days &__n, const day &__a) noexcept { return __a + __n; }
    friend constexpr day operator-(const day &__a, const days &__n) noexcept { day __t(__a); return __t -= __n; }
    friend constexpr days operator-(const day &__a, const day &__b) noexcept { return days(static_cast<int>(__a._M_d) - static_cast<int>(__b._M_d)); }
};
class month {
    unsigned char _M_m;
public:
    month() = default;
    constexpr explicit month(unsigned __m) noexcept : _M_m(static_cast<unsigned char>(__m)) {}
    constexpr explicit operator unsigned() const noexcept { return _M_m; }
    constexpr bool ok() const noexcept { return _M_m >= 1 && _M_m <= 12; }
    constexpr month &operator+=(const months &__n) noexcept { const long __k = (_M_m + 11 + __n.count() % 12) % 12; _M_m = static_cast<unsigned char>(__k + 1); return *this; }
    constexpr month &operator-=(const months &__n) noexcept { return *this += -__n; }
    constexpr month &operator++() noexcept { return *this += months(1); }
    constexpr month operator++(int) noexcept { month __t(*this); ++*this; return __t; }
    constexpr month &operator--() noexcept { return *this -= months(1); }
    constexpr month operator--(int) noexcept { month __t(*this); --*this; return __t; }
    friend constexpr bool operator==(const month &__a, const month &__b) noexcept { return __a._M_m == __b._M_m; }
    friend constexpr strong_ordering operator<=>(const month &__a, const month &__b) noexcept { return __a._M_m <=> __b._M_m; }
    friend constexpr month operator+(const month &__a, const months &__n) noexcept { month __t(__a); return __t += __n; }
    friend constexpr month operator+(const months &__n, const month &__a) noexcept { return __a + __n; }
    friend constexpr month operator-(const month &__a, const months &__n) noexcept { month __t(__a); return __t -= __n; }
    friend constexpr months operator-(const month &__a, const month &__b) noexcept { return months((static_cast<int>(__a._M_m) - static_cast<int>(__b._M_m) + 12) % 12); }
};
class year {
    short _M_y;
public:
    year() = default;
    constexpr explicit year(int __y) noexcept : _M_y(static_cast<short>(__y)) {}
    constexpr explicit operator int() const noexcept { return _M_y; }
    constexpr bool ok() const noexcept { return _M_y != -32768; }
    constexpr bool is_leap() const noexcept { return _M_y % 4 == 0 && (_M_y % 100 != 0 || _M_y % 400 == 0); }
    static constexpr year min() noexcept { return year(-32767); }
    static constexpr year max() noexcept { return year(32767); }
    constexpr year &operator+=(const years &__n) noexcept { _M_y = static_cast<short>(_M_y + __n.count()); return *this; }
    constexpr year &operator-=(const years &__n) noexcept { _M_y = static_cast<short>(_M_y - __n.count()); return *this; }
    constexpr year &operator++() noexcept { ++_M_y; return *this; }
    constexpr year operator++(int) noexcept { year __t(*this); ++_M_y; return __t; }
    constexpr year &operator--() noexcept { --_M_y; return *this; }
    constexpr year operator--(int) noexcept { year __t(*this); --_M_y; return __t; }
    constexpr year operator+() const noexcept { return *this; }
    constexpr year operator-() const noexcept { return year(-_M_y); }
    friend constexpr bool operator==(const year &__a, const year &__b) noexcept { return __a._M_y == __b._M_y; }
    friend constexpr strong_ordering operator<=>(const year &__a, const year &__b) noexcept { return __a._M_y <=> __b._M_y; }
    friend constexpr year operator+(const year &__a, const years &__n) noexcept { year __t(__a); return __t += __n; }
    friend constexpr year operator+(const years &__n, const year &__a) noexcept { return __a + __n; }
    friend constexpr year operator-(const year &__a, const years &__n) noexcept { year __t(__a); return __t -= __n; }
    friend constexpr years operator-(const year &__a, const year &__b) noexcept { return years(static_cast<int>(__a._M_y) - static_cast<int>(__b._M_y)); }
};
inline constexpr month January(1), February(2), March(3), April(4), May(5), June(6), July(7), August(8), September(9), October(10), November(11), December(12);
/* how many days a month has */
constexpr unsigned __month_days(const year &__y, const month &__m) noexcept { const unsigned __n = static_cast<unsigned>(__m); return __n == 2 ? (__y.is_leap() ? 29 : 28) : __n == 4 || __n == 6 || __n == 9 || __n == 11 ? 30 : 31; }

/* ------------------------------------------------------------------ days of the week */
class weekday_indexed;
class weekday_last;
class weekday {
    unsigned char _M_w;
    static constexpr unsigned char _S_of(long __d) noexcept { const long __w = (__d + 4) % 7; return static_cast<unsigned char>(__w < 0 ? __w + 7 : __w); }
public:
    weekday() = default;
    constexpr explicit weekday(unsigned __w) noexcept : _M_w(static_cast<unsigned char>(__w == 7 ? 0 : __w)) {}
    constexpr weekday(const sys_days &__d) noexcept : _M_w(_S_of(__d.time_since_epoch().count())) {}
    constexpr explicit weekday(const local_days &__d) noexcept : _M_w(_S_of(__d.time_since_epoch().count())) {}
    constexpr unsigned c_encoding() const noexcept { return _M_w; }
    constexpr unsigned iso_encoding() const noexcept { return _M_w == 0 ? 7u : _M_w; }
    constexpr bool ok() const noexcept { return _M_w <= 6; }
    constexpr weekday &operator+=(const days &__n) noexcept { const long __k = (_M_w + __n.count() % 7 + 7) % 7; _M_w = static_cast<unsigned char>(__k); return *this; }
    constexpr weekday &operator-=(const days &__n) noexcept { return *this += -__n; }
    constexpr weekday &operator++() noexcept { return *this += days(1); }
    constexpr weekday operator++(int) noexcept { weekday __t(*this); ++*this; return __t; }
    constexpr weekday &operator--() noexcept { return *this -= days(1); }
    constexpr weekday operator--(int) noexcept { weekday __t(*this); --*this; return __t; }
    constexpr weekday_indexed operator[](unsigned) const noexcept;
    constexpr weekday_last operator[](last_spec) const noexcept;
    friend constexpr bool operator==(const weekday &__a, const weekday &__b) noexcept { return __a._M_w == __b._M_w; }
    friend constexpr weekday operator+(const weekday &__a, const days &__n) noexcept { weekday __t(__a); return __t += __n; }
    friend constexpr weekday operator+(const days &__n, const weekday &__a) noexcept { return __a + __n; }
    friend constexpr weekday operator-(const weekday &__a, const days &__n) noexcept { weekday __t(__a); return __t -= __n; }
    friend constexpr days operator-(const weekday &__a, const weekday &__b) noexcept { return days((static_cast<int>(__a._M_w) - static_cast<int>(__b._M_w) + 7) % 7); }
};
inline constexpr weekday Sunday(0), Monday(1), Tuesday(2), Wednesday(3), Thursday(4), Friday(5), Saturday(6);
class weekday_indexed {
    chrono::weekday _M_w;
    unsigned char _M_i;
public:
    weekday_indexed() = default;
    constexpr weekday_indexed(const chrono::weekday &__w, unsigned __i) noexcept : _M_w(__w), _M_i(static_cast<unsigned char>(__i)) {}
    constexpr chrono::weekday weekday() const noexcept { return _M_w; }
    constexpr unsigned index() const noexcept { return _M_i; }
    constexpr bool ok() const noexcept { return _M_w.ok() && _M_i >= 1 && _M_i <= 5; }
    friend constexpr bool operator==(const weekday_indexed &__a, const weekday_indexed &__b) noexcept { return __a._M_w == __b._M_w && __a._M_i == __b._M_i; }
};
class weekday_last {
    chrono::weekday _M_w;
public:
    constexpr explicit weekday_last(const chrono::weekday &__w) noexcept : _M_w(__w) {}
    constexpr chrono::weekday weekday() const noexcept { return _M_w; }
    constexpr bool ok() const noexcept { return _M_w.ok(); }
    friend constexpr bool operator==(const weekday_last &__a, const weekday_last &__b) noexcept { return __a._M_w == __b._M_w; }
};
constexpr weekday_indexed weekday::operator[](unsigned __i) const noexcept { return weekday_indexed(*this, __i); }
constexpr weekday_last weekday::operator[](last_spec) const noexcept { return weekday_last(*this); }

/* ------------------------------------------------------------------ parts of a date */
class month_day {
    chrono::month _M_m;
    chrono::day _M_d;
public:
    month_day() = default;
    constexpr month_day(const chrono::month &__m, const chrono::day &__d) noexcept : _M_m(__m), _M_d(__d) {}
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::day day() const noexcept { return _M_d; }
    constexpr bool ok() const noexcept { return _M_m.ok() && _M_d.ok() && static_cast<unsigned>(_M_d) <= chrono::__month_days(chrono::year(2000), _M_m); }
    friend constexpr bool operator==(const month_day &__a, const month_day &__b) noexcept { return __a._M_m == __b._M_m && __a._M_d == __b._M_d; }
    friend constexpr strong_ordering operator<=>(const month_day &__a, const month_day &__b) noexcept { const strong_ordering __o = __a._M_m <=> __b._M_m; return __o != 0 ? __o : __a._M_d <=> __b._M_d; }
};
class month_day_last {
    chrono::month _M_m;
public:
    constexpr explicit month_day_last(const chrono::month &__m) noexcept : _M_m(__m) {}
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr bool ok() const noexcept { return _M_m.ok(); }
    friend constexpr bool operator==(const month_day_last &__a, const month_day_last &__b) noexcept { return __a._M_m == __b._M_m; }
    friend constexpr strong_ordering operator<=>(const month_day_last &__a, const month_day_last &__b) noexcept { return __a._M_m <=> __b._M_m; }
};
class month_weekday {
    chrono::month _M_m;
    chrono::weekday_indexed _M_w;
public:
    constexpr month_weekday(const chrono::month &__m, const chrono::weekday_indexed &__w) noexcept : _M_m(__m), _M_w(__w) {}
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::weekday_indexed weekday_indexed() const noexcept { return _M_w; }
    constexpr bool ok() const noexcept { return _M_m.ok() && _M_w.ok(); }
    friend constexpr bool operator==(const month_weekday &__a, const month_weekday &__b) noexcept { return __a._M_m == __b._M_m && __a._M_w == __b._M_w; }
};
class month_weekday_last {
    chrono::month _M_m;
    chrono::weekday_last _M_w;
public:
    constexpr month_weekday_last(const chrono::month &__m, const chrono::weekday_last &__w) noexcept : _M_m(__m), _M_w(__w) {}
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::weekday_last weekday_last() const noexcept { return _M_w; }
    constexpr bool ok() const noexcept { return _M_m.ok() && _M_w.ok(); }
    friend constexpr bool operator==(const month_weekday_last &__a, const month_weekday_last &__b) noexcept { return __a._M_m == __b._M_m && __a._M_w == __b._M_w; }
};
class year_month {
    chrono::year _M_y;
    chrono::month _M_m;
public:
    year_month() = default;
    constexpr year_month(const chrono::year &__y, const chrono::month &__m) noexcept : _M_y(__y), _M_m(__m) {}
    constexpr chrono::year year() const noexcept { return _M_y; }
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr bool ok() const noexcept { return _M_y.ok() && _M_m.ok(); }
    constexpr year_month &operator+=(const months &__n) noexcept
    {
        long __k = static_cast<int>(_M_y) * 12L + static_cast<unsigned>(_M_m) - 1 + __n.count(), __y = __k / 12;
        if (__k % 12 < 0) --__y;
        _M_y = chrono::year(static_cast<int>(__y));
        _M_m = chrono::month(static_cast<unsigned>(__k - __y * 12 + 1));
        return *this;
    }
    constexpr year_month &operator-=(const months &__n) noexcept { return *this += -__n; }
    constexpr year_month &operator+=(const years &__n) noexcept { _M_y += __n; return *this; }
    constexpr year_month &operator-=(const years &__n) noexcept { _M_y -= __n; return *this; }
    friend constexpr bool operator==(const year_month &__a, const year_month &__b) noexcept { return __a._M_y == __b._M_y && __a._M_m == __b._M_m; }
    friend constexpr strong_ordering operator<=>(const year_month &__a, const year_month &__b) noexcept { const strong_ordering __o = __a._M_y <=> __b._M_y; return __o != 0 ? __o : __a._M_m <=> __b._M_m; }
    friend constexpr months operator-(const year_month &__a, const year_month &__b) noexcept { return months((static_cast<int>(__a._M_y) - static_cast<int>(__b._M_y)) * 12L + static_cast<int>(static_cast<unsigned>(__a._M_m)) - static_cast<int>(static_cast<unsigned>(__b._M_m))); }
};
/* + and - of months and years for everything that has a year and a month */
#define _CXX_MOVE_DATE(__name) \
    constexpr __name &operator-=(const months &__n) noexcept { return *this += -__n; } \
    constexpr __name &operator-=(const years &__n) noexcept { return *this += -__n; } \
    friend constexpr __name operator+(const __name &__a, const months &__n) noexcept { __name __t(__a); return __t += __n; } \
    friend constexpr __name operator+(const months &__n, const __name &__a) noexcept { __name __t(__a); return __t += __n; } \
    friend constexpr __name operator-(const __name &__a, const months &__n) noexcept { __name __t(__a); return __t -= __n; } \
    friend constexpr __name operator+(const __name &__a, const years &__n) noexcept { __name __t(__a); return __t += __n; } \
    friend constexpr __name operator+(const years &__n, const __name &__a) noexcept { __name __t(__a); return __t += __n; } \
    friend constexpr __name operator-(const __name &__a, const years &__n) noexcept { __name __t(__a); return __t -= __n; }
constexpr year_month operator+(const year_month &__a, const months &__n) noexcept { year_month __t(__a); return __t += __n; }
constexpr year_month operator+(const months &__n, const year_month &__a) noexcept { return __a + __n; }
constexpr year_month operator-(const year_month &__a, const months &__n) noexcept { year_month __t(__a); return __t -= __n; }
constexpr year_month operator+(const year_month &__a, const years &__n) noexcept { year_month __t(__a); return __t += __n; }
constexpr year_month operator+(const years &__n, const year_month &__a) noexcept { return __a + __n; }
constexpr year_month operator-(const year_month &__a, const years &__n) noexcept { year_month __t(__a); return __t -= __n; }

/* ------------------------------------------------------------------ whole dates */
class year_month_day_last {
    chrono::year _M_y;
    chrono::month_day_last _M_l;
public:
    constexpr year_month_day_last(const chrono::year &__y, const chrono::month_day_last &__l) noexcept : _M_y(__y), _M_l(__l) {}
    constexpr chrono::year year() const noexcept { return _M_y; }
    constexpr chrono::month month() const noexcept { return _M_l.month(); }
    constexpr chrono::month_day_last month_day_last() const noexcept { return _M_l; }
    constexpr chrono::day day() const noexcept { return chrono::day(chrono::__month_days(_M_y, month())); }
    constexpr bool ok() const noexcept { return _M_y.ok() && _M_l.ok(); }
    constexpr operator sys_days() const noexcept { return sys_days(days(chrono::__to_days(static_cast<int>(_M_y), static_cast<unsigned>(month()), static_cast<unsigned>(day())))); }
    constexpr explicit operator local_days() const noexcept { return local_days(sys_days(*this).time_since_epoch()); }
    constexpr year_month_day_last &operator+=(const months &__n) noexcept { const year_month __t = year_month(_M_y, month()) + __n; _M_y = __t.year(); _M_l = chrono::month_day_last(__t.month()); return *this; }
    constexpr year_month_day_last &operator+=(const years &__n) noexcept { _M_y += __n; return *this; }
    _CXX_MOVE_DATE(year_month_day_last)
    friend constexpr bool operator==(const year_month_day_last &__a, const year_month_day_last &__b) noexcept { return __a._M_y == __b._M_y && __a._M_l == __b._M_l; }
    friend constexpr strong_ordering operator<=>(const year_month_day_last &__a, const year_month_day_last &__b) noexcept { const strong_ordering __o = __a._M_y <=> __b._M_y; return __o != 0 ? __o : __a._M_l <=> __b._M_l; }
};
class year_month_day {
    chrono::year _M_y;
    chrono::month _M_m;
    chrono::day _M_d;
    static constexpr year_month_day _S_of(long __n) noexcept { const __civil __c = chrono::__from_days(__n); return year_month_day(chrono::year(__c.__y), chrono::month(__c.__m), chrono::day(__c.__d)); }
public:
    year_month_day() = default;
    constexpr year_month_day(const chrono::year &__y, const chrono::month &__m, const chrono::day &__d) noexcept : _M_y(__y), _M_m(__m), _M_d(__d) {}
    constexpr year_month_day(const year_month_day_last &__l) noexcept : _M_y(__l.year()), _M_m(__l.month()), _M_d(__l.day()) {}
    constexpr year_month_day(const sys_days &__d) noexcept : year_month_day(_S_of(__d.time_since_epoch().count())) {}
    constexpr explicit year_month_day(const local_days &__d) noexcept : year_month_day(_S_of(__d.time_since_epoch().count())) {}
    constexpr chrono::year year() const noexcept { return _M_y; }
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::day day() const noexcept { return _M_d; }
    constexpr bool ok() const noexcept { return _M_y.ok() && _M_m.ok() && _M_d.ok() && static_cast<unsigned>(_M_d) <= chrono::__month_days(_M_y, _M_m); }
    constexpr operator sys_days() const noexcept { return sys_days(days(chrono::__to_days(static_cast<int>(_M_y), static_cast<unsigned>(_M_m), 1) + static_cast<long>(static_cast<unsigned>(_M_d)) - 1)); }
    constexpr explicit operator local_days() const noexcept { return local_days(sys_days(*this).time_since_epoch()); }
    constexpr year_month_day &operator+=(const months &__n) noexcept { const year_month __t = year_month(_M_y, _M_m) + __n; _M_y = __t.year(); _M_m = __t.month(); return *this; }
    constexpr year_month_day &operator+=(const years &__n) noexcept { _M_y += __n; return *this; }
    _CXX_MOVE_DATE(year_month_day)
    friend constexpr bool operator==(const year_month_day &__a, const year_month_day &__b) noexcept { return __a._M_y == __b._M_y && __a._M_m == __b._M_m && __a._M_d == __b._M_d; }
    friend constexpr strong_ordering operator<=>(const year_month_day &__a, const year_month_day &__b) noexcept { strong_ordering __o = __a._M_y <=> __b._M_y; if (__o == 0) __o = __a._M_m <=> __b._M_m; return __o != 0 ? __o : __a._M_d <=> __b._M_d; }
};
class year_month_weekday {
    chrono::year _M_y;
    chrono::month _M_m;
    chrono::weekday_indexed _M_w;
    static constexpr year_month_weekday _S_of(const sys_days &__d) noexcept { const year_month_day __t(__d); return year_month_weekday(__t.year(), __t.month(), chrono::weekday(__d)[(static_cast<unsigned>(__t.day()) - 1) / 7 + 1]); }
public:
    year_month_weekday() = default;
    constexpr year_month_weekday(const chrono::year &__y, const chrono::month &__m, const chrono::weekday_indexed &__w) noexcept : _M_y(__y), _M_m(__m), _M_w(__w) {}
    constexpr year_month_weekday(const sys_days &__d) noexcept : year_month_weekday(_S_of(__d)) {}
    constexpr explicit year_month_weekday(const local_days &__d) noexcept : year_month_weekday(_S_of(sys_days(__d.time_since_epoch()))) {}
    constexpr chrono::year year() const noexcept { return _M_y; }
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::weekday weekday() const noexcept { return _M_w.weekday(); }
    constexpr unsigned index() const noexcept { return _M_w.index(); }
    constexpr chrono::weekday_indexed weekday_indexed() const noexcept { return _M_w; }
    constexpr operator sys_days() const noexcept
    {
        const sys_days __first(days(chrono::__to_days(static_cast<int>(_M_y), static_cast<unsigned>(_M_m), 1)));
        return __first + (weekday() - chrono::weekday(__first)) + days((static_cast<long>(index()) - 1) * 7);
    }
    constexpr explicit operator local_days() const noexcept { return local_days(sys_days(*this).time_since_epoch()); }
    constexpr bool ok() const noexcept { return _M_y.ok() && _M_m.ok() && _M_w.ok() && (index() < 5 || year_month_day(sys_days(*this)).month() == _M_m); }
    constexpr year_month_weekday &operator+=(const months &__n) noexcept { const year_month __t = year_month(_M_y, _M_m) + __n; _M_y = __t.year(); _M_m = __t.month(); return *this; }
    constexpr year_month_weekday &operator+=(const years &__n) noexcept { _M_y += __n; return *this; }
    _CXX_MOVE_DATE(year_month_weekday)
    friend constexpr bool operator==(const year_month_weekday &__a, const year_month_weekday &__b) noexcept { return __a._M_y == __b._M_y && __a._M_m == __b._M_m && __a._M_w == __b._M_w; }
};
class year_month_weekday_last {
    chrono::year _M_y;
    chrono::month _M_m;
    chrono::weekday_last _M_w;
public:
    constexpr year_month_weekday_last(const chrono::year &__y, const chrono::month &__m, const chrono::weekday_last &__w) noexcept : _M_y(__y), _M_m(__m), _M_w(__w) {}
    constexpr chrono::year year() const noexcept { return _M_y; }
    constexpr chrono::month month() const noexcept { return _M_m; }
    constexpr chrono::weekday weekday() const noexcept { return _M_w.weekday(); }
    constexpr chrono::weekday_last weekday_last() const noexcept { return _M_w; }
    constexpr bool ok() const noexcept { return _M_y.ok() && _M_m.ok() && _M_w.ok(); }
    constexpr operator sys_days() const noexcept { const sys_days __l = year_month_day_last(_M_y, month_day_last(_M_m)); return __l - (chrono::weekday(__l) - weekday()); }
    constexpr explicit operator local_days() const noexcept { return local_days(sys_days(*this).time_since_epoch()); }
    constexpr year_month_weekday_last &operator+=(const months &__n) noexcept { const year_month __t = year_month(_M_y, _M_m) + __n; _M_y = __t.year(); _M_m = __t.month(); return *this; }
    constexpr year_month_weekday_last &operator+=(const years &__n) noexcept { _M_y += __n; return *this; }
    _CXX_MOVE_DATE(year_month_weekday_last)
    friend constexpr bool operator==(const year_month_weekday_last &__a, const year_month_weekday_last &__b) noexcept { return __a._M_y == __b._M_y && __a._M_m == __b._M_m && __a._M_w == __b._M_w; }
};
#undef _CXX_MOVE_DATE

/* ------------------------------------------------------------------ 2026y/December/23, December/23/2026, 23d/December/2026 */
constexpr year_month operator/(const year &__y, const month &__m) noexcept { return year_month(__y, __m); }
constexpr year_month operator/(const year &__y, int __m) noexcept { return year_month(__y, month(static_cast<unsigned>(__m))); }
constexpr month_day operator/(const month &__m, const day &__d) noexcept { return month_day(__m, __d); }
constexpr month_day operator/(const month &__m, int __d) noexcept { return month_day(__m, day(static_cast<unsigned>(__d))); }
constexpr month_day operator/(int __m, const day &__d) noexcept { return month_day(month(static_cast<unsigned>(__m)), __d); }
constexpr month_day operator/(const day &__d, const month &__m) noexcept { return month_day(__m, __d); }
constexpr month_day operator/(const day &__d, int __m) noexcept { return month_day(month(static_cast<unsigned>(__m)), __d); }
constexpr month_day_last operator/(const month &__m, last_spec) noexcept { return month_day_last(__m); }
constexpr month_day_last operator/(int __m, last_spec) noexcept { return month_day_last(month(static_cast<unsigned>(__m))); }
constexpr month_day_last operator/(last_spec, const month &__m) noexcept { return month_day_last(__m); }
constexpr month_day_last operator/(last_spec, int __m) noexcept { return month_day_last(month(static_cast<unsigned>(__m))); }
constexpr month_weekday operator/(const month &__m, const weekday_indexed &__w) noexcept { return month_weekday(__m, __w); }
constexpr month_weekday operator/(int __m, const weekday_indexed &__w) noexcept { return month_weekday(month(static_cast<unsigned>(__m)), __w); }
constexpr month_weekday operator/(const weekday_indexed &__w, const month &__m) noexcept { return month_weekday(__m, __w); }
constexpr month_weekday operator/(const weekday_indexed &__w, int __m) noexcept { return month_weekday(month(static_cast<unsigned>(__m)), __w); }
constexpr month_weekday_last operator/(const month &__m, const weekday_last &__w) noexcept { return month_weekday_last(__m, __w); }
constexpr month_weekday_last operator/(int __m, const weekday_last &__w) noexcept { return month_weekday_last(month(static_cast<unsigned>(__m)), __w); }
constexpr month_weekday_last operator/(const weekday_last &__w, const month &__m) noexcept { return month_weekday_last(__m, __w); }
constexpr month_weekday_last operator/(const weekday_last &__w, int __m) noexcept { return month_weekday_last(month(static_cast<unsigned>(__m)), __w); }
constexpr year_month_day operator/(const year_month &__a, const day &__d) noexcept { return year_month_day(__a.year(), __a.month(), __d); }
constexpr year_month_day operator/(const year_month &__a, int __d) noexcept { return year_month_day(__a.year(), __a.month(), day(static_cast<unsigned>(__d))); }
constexpr year_month_day operator/(const year &__y, const month_day &__a) noexcept { return year_month_day(__y, __a.month(), __a.day()); }
constexpr year_month_day operator/(int __y, const month_day &__a) noexcept { return year_month_day(year(__y), __a.month(), __a.day()); }
constexpr year_month_day operator/(const month_day &__a, const year &__y) noexcept { return year_month_day(__y, __a.month(), __a.day()); }
constexpr year_month_day operator/(const month_day &__a, int __y) noexcept { return year_month_day(year(__y), __a.month(), __a.day()); }
constexpr year_month_day_last operator/(const year_month &__a, last_spec) noexcept { return year_month_day_last(__a.year(), month_day_last(__a.month())); }
constexpr year_month_day_last operator/(const year &__y, const month_day_last &__a) noexcept { return year_month_day_last(__y, __a); }
constexpr year_month_day_last operator/(int __y, const month_day_last &__a) noexcept { return year_month_day_last(year(__y), __a); }
constexpr year_month_day_last operator/(const month_day_last &__a, const year &__y) noexcept { return year_month_day_last(__y, __a); }
constexpr year_month_day_last operator/(const month_day_last &__a, int __y) noexcept { return year_month_day_last(year(__y), __a); }
constexpr year_month_weekday operator/(const year_month &__a, const weekday_indexed &__w) noexcept { return year_month_weekday(__a.year(), __a.month(), __w); }
constexpr year_month_weekday operator/(const year &__y, const month_weekday &__a) noexcept { return year_month_weekday(__y, __a.month(), __a.weekday_indexed()); }
constexpr year_month_weekday operator/(int __y, const month_weekday &__a) noexcept { return year(__y) / __a; }
constexpr year_month_weekday operator/(const month_weekday &__a, const year &__y) noexcept { return __y / __a; }
constexpr year_month_weekday operator/(const month_weekday &__a, int __y) noexcept { return year(__y) / __a; }
constexpr year_month_weekday_last operator/(const year_month &__a, const weekday_last &__w) noexcept { return year_month_weekday_last(__a.year(), __a.month(), __w); }
constexpr year_month_weekday_last operator/(const year &__y, const month_weekday_last &__a) noexcept { return year_month_weekday_last(__y, __a.month(), __a.weekday_last()); }
constexpr year_month_weekday_last operator/(int __y, const month_weekday_last &__a) noexcept { return year(__y) / __a; }
constexpr year_month_weekday_last operator/(const month_weekday_last &__a, const year &__y) noexcept { return __y / __a; }
constexpr year_month_weekday_last operator/(const month_weekday_last &__a, int __y) noexcept { return year(__y) / __a; }

/* ------------------------------------------------------------------ times of day */
constexpr bool is_am(const hours &__h) noexcept { return __h.count() >= 0 && __h.count() <= 11; }
constexpr bool is_pm(const hours &__h) noexcept { return __h.count() >= 12 && __h.count() <= 23; }
constexpr hours make12(const hours &__h) noexcept { const long __n = __h.count() % 12; return hours(__n == 0 ? 12 : __n); }
constexpr hours make24(const hours &__h, bool __pm) noexcept { const long __n = __h.count() % 12; return hours(__pm ? __n + 12 : __n); }
/* how many decimal places does a period need?  6 if they never end */
constexpr unsigned __places(long __den) noexcept { unsigned __n = 0; long __r = 1; while (__r % __den != 0) { if (__n == 18) return 6; __r = __r % __den * 10; ++__n; } return __n; }
constexpr long __ten_to(unsigned __n) noexcept { long __r = 1; while (__n--) __r *= 10; return __r; }
template<class _Du> class hh_mm_ss {
    static_assert(__is_duration<_Du>, "std::chrono::hh_mm_ss needs a duration");
public:
    static constexpr unsigned fractional_width = chrono::__places(_Du::period::den);
    using precision = duration<common_type_t<typename _Du::rep, chrono::seconds::rep>, ratio<1, chrono::__ten_to(fractional_width)>>;
private:
    bool _M_neg;
    chrono::hours _M_h;
    chrono::minutes _M_m;
    chrono::seconds _M_s;
    precision _M_ss;
public:
    constexpr hh_mm_ss() noexcept : hh_mm_ss(_Du::zero()) {}
    constexpr explicit hh_mm_ss(_Du __d) : _M_neg(__d < _Du::zero()), _M_h(), _M_m(), _M_s(), _M_ss()
    {
        const auto __a = _M_neg ? -__d : +__d;
        _M_h = chrono::duration_cast<chrono::hours>(__a);
        _M_m = chrono::duration_cast<chrono::minutes>(__a - _M_h);
        _M_s = chrono::duration_cast<chrono::seconds>(__a - _M_h - _M_m);
        if constexpr (treat_as_floating_point_v<typename precision::rep>) _M_ss = __a - _M_h - _M_m - _M_s;
        else _M_ss = chrono::duration_cast<precision>(__a - _M_h - _M_m - _M_s);
    }
    constexpr bool is_negative() const noexcept { return _M_neg; }
    constexpr chrono::hours hours() const noexcept { return _M_h; }
    constexpr chrono::minutes minutes() const noexcept { return _M_m; }
    constexpr chrono::seconds seconds() const noexcept { return _M_s; }
    constexpr precision subseconds() const noexcept { return _M_ss; }
    constexpr precision to_duration() const noexcept { const precision __d = _M_h + _M_m + _M_s + _M_ss; return _M_neg ? -__d : __d; }
    constexpr explicit operator precision() const noexcept { return to_duration(); }
};

/* ------------------------------------------------------------------ as text */
inline string __two(long __n) { string __s = std::to_string(__n); return __s.size() < 2 ? "0" + __s : __s; }
template<class _Pd> string __unit()
{
    using _Pt = typename _Pd::type;
    if constexpr (is_same_v<_Pt, atto>) return "as"; else if constexpr (is_same_v<_Pt, femto>) return "fs"; else if constexpr (is_same_v<_Pt, pico>) return "ps";
    else if constexpr (is_same_v<_Pt, nano>) return "ns"; else if constexpr (is_same_v<_Pt, micro>) return "us"; else if constexpr (is_same_v<_Pt, milli>) return "ms";
    else if constexpr (is_same_v<_Pt, centi>) return "cs"; else if constexpr (is_same_v<_Pt, deci>) return "ds"; else if constexpr (is_same_v<_Pt, ratio<1>>) return "s";
    else if constexpr (is_same_v<_Pt, deca>) return "das"; else if constexpr (is_same_v<_Pt, hecto>) return "hs"; else if constexpr (is_same_v<_Pt, kilo>) return "ks";
    else if constexpr (is_same_v<_Pt, mega>) return "Ms"; else if constexpr (is_same_v<_Pt, giga>) return "Gs"; else if constexpr (is_same_v<_Pt, tera>) return "Ts";
    else if constexpr (is_same_v<_Pt, peta>) return "Ps"; else if constexpr (is_same_v<_Pt, exa>) return "Es"; else if constexpr (is_same_v<_Pt, ratio<60>>) return "min";
    else if constexpr (is_same_v<_Pt, ratio<3600>>) return "h"; else if constexpr (is_same_v<_Pt, ratio<86400>>) return "d";
    else if constexpr (_Pt::den == 1) return "[" + std::to_string(_Pt::num) + "]s";
    else return "[" + std::to_string(_Pt::num) + "/" + std::to_string(_Pt::den) + "]s";
}
template<class _Rp, class _Pd> string __text(const duration<_Rp, _Pd> &__d);
inline string __text(const day &__d) { const string __s = chrono::__two(static_cast<unsigned>(__d)); return __d.ok() ? __s : __s + " is not a valid day"; }
inline string __text(const month &__m) { return __m.ok() ? string("JanFebMarAprMayJunJulAugSepOctNovDec").substr(static_cast<unsigned>(__m) * 3 - 3, 3) : std::to_string(static_cast<unsigned>(__m)) + " is not a valid month"; }
inline string __text(const year &__y)
{
    const int __n = static_cast<int>(__y);
    string __s = std::to_string(__n < 0 ? -__n : __n);
    while (__s.size() < 4) __s.insert(0, 1, '0');
    if (__n < 0) __s.insert(0, 1, '-');
    return __y.ok() ? __s : __s + " is not a valid year";
}
inline string __text(const weekday &__w) { return __w.ok() ? string("SunMonTueWedThuFriSat").substr(__w.c_encoding() * 3, 3) : std::to_string(__w.c_encoding()) + " is not a valid weekday"; }
inline string __text(const weekday_indexed &__w) { const string __s = chrono::__text(__w.weekday()) + "[" + std::to_string(__w.index()); return __w.index() >= 1 && __w.index() <= 5 ? __s + "]" : __s + " is not a valid index]"; }
inline string __text(const weekday_last &__w) { return chrono::__text(__w.weekday()) + "[last]"; }
inline string __text(const month_day &__a) { return chrono::__text(__a.month()) + "/" + chrono::__text(__a.day()); }
inline string __text(const month_day_last &__a) { return chrono::__text(__a.month()) + "/last"; }
inline string __text(const month_weekday &__a) { return chrono::__text(__a.month()) + "/" + chrono::__text(__a.weekday_indexed()); }
inline string __text(const month_weekday_last &__a) { return chrono::__text(__a.month()) + "/" + chrono::__text(__a.weekday_last()); }
inline string __text(const year_month &__a) { return chrono::__text(__a.year()) + "/" + chrono::__text(__a.month()); }
inline string __text(const year_month_day &__a)
{
    const int __n = static_cast<int>(__a.year());
    string __s = chrono::__text(year(__n == -32768 ? 0 : __n));
    __s += "-" + chrono::__two(static_cast<unsigned>(__a.month())) + "-" + chrono::__two(static_cast<unsigned>(__a.day()));
    return __a.ok() ? __s : __s + " is not a valid date";
}
inline string __text(const year_month_day_last &__a) { return chrono::__text(__a.year()) + "/" + chrono::__text(__a.month_day_last()); }
inline string __text(const year_month_weekday &__a) { return chrono::__text(__a.year()) + "/" + chrono::__text(__a.month()) + "/" + chrono::__text(__a.weekday_indexed()); }
inline string __text(const year_month_weekday_last &__a) { return chrono::__text(__a.year()) + "/" + chrono::__text(__a.month()) + "/" + chrono::__text(__a.weekday_last()); }
template<class _Du> string __text(const hh_mm_ss<_Du> &__t)
{
    string __s = __t.is_negative() ? "-" : "";
    __s += chrono::__two(__t.hours().count()) + ":" + chrono::__two(__t.minutes().count()) + ":" + chrono::__two(__t.seconds().count());
    constexpr unsigned __w = hh_mm_ss<_Du>::fractional_width;
    if constexpr (__w > 0) { const string __f = std::to_string(static_cast<long>(__t.subseconds().count())); __s += "." + string(__f.size() < __w ? __w - __f.size() : 0, '0') + __f; }
    return __s;
}
template<class _Du> string __text(const sys_time<_Du> &__t)
{
    const sys_days __d = chrono::floor<days>(__t);
    if constexpr (is_same_v<_Du, days> || ratio_greater_equal_v<typename _Du::period, days::period>) return chrono::__text(year_month_day(__d));
    else return chrono::__text(year_month_day(__d)) + " " + chrono::__text(hh_mm_ss(__t - __d));
}
template<class _Du> string __text(const local_time<_Du> &__t) { return chrono::__text(sys_time<_Du>(__t.time_since_epoch())); }

/* everything with a __text can be written to a stream; counts look as the stream wants them */
template<class _Ch, class _Tr, class _Tp, class = decltype(chrono::__text(std::declval<const _Tp &>()))> basic_ostream<_Ch, _Tr> &operator<<(basic_ostream<_Ch, _Tr> &__o, const _Tp &__v)
{
    if constexpr (__is_duration<_Tp>) {
        const string __u = chrono::__unit<typename _Tp::period>();
        if constexpr (treat_as_floating_point_v<typename _Tp::rep>) return __o.__with_unit(static_cast<long double>(__v.count()), __u.c_str());
        else return __o.__with_unit(static_cast<long>(__v.count()), __u.c_str());
    } else { const string __s = chrono::__text(__v); return __o << __s.c_str(); }
}
template<class _Rp, class _Pd> string __text(const duration<_Rp, _Pd> &__d) { return std::to_string(__d.count()) + chrono::__unit<_Pd>(); }

}

inline namespace literals {
inline namespace chrono_literals {
constexpr chrono::day operator""d(unsigned long long __d) noexcept { return chrono::day(static_cast<unsigned>(__d)); }
constexpr chrono::year operator""y(unsigned long long __y) noexcept { return chrono::year(static_cast<int>(__y)); }
}
}

}

#endif
