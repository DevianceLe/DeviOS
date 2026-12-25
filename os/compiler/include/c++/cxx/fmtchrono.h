/* cxx/fmtchrono.h -- format for the types of <chrono>: format("{:%Y-%m-%d %H:%M}", now)
 * (comes with whichever of <chrono> and <format> is the second) */
#ifndef _CXX_FMTCHRONO_H
#define _CXX_FMTCHRONO_H

namespace std {

/* what the runtime needs to know about a time */
struct __time_parts {
    enum { __year = 1, __month = 2, __day = 4, __week = 8, __clock = 16, __length = 32, __whole = 64, __zone = 128 };
    unsigned __has = 0;                                     /* which of these there are; __whole: a complete date */
    int __y = 0;
    unsigned __m = 0, __d = 0, __w = 0;
    long __days = 0;                                        /* since 1970; or of a duration */
    bool __neg = false;                                     /* a duration below zero; the rest is without a sign */
    long __h = 0;
    unsigned __min = 0, __s = 0;
    string __frac;                                          /* the digits behind the seconds */
    string __count, __unit;
    string __plain;                                         /* when the format says nothing: as a stream shows it */
};
void __fmt_time(format_context &, const __fmt_spec &, string_view, const __time_parts &);     /* in the runtime */
string __fmt_real(double);                                  /* as a stream shows a number */

template<class _Tp> inline constexpr bool __is_time = false;
template<class _Rp, class _Pd> inline constexpr bool __is_time<chrono::duration<_Rp, _Pd>> = true;
template<class _Du> inline constexpr bool __is_time<chrono::sys_time<_Du>> = true;
template<class _Du> inline constexpr bool __is_time<chrono::local_time<_Du>> = true;
template<class _Du> inline constexpr bool __is_time<chrono::hh_mm_ss<_Du>> = true;
#define _CXX_TIME(__name) template<> inline constexpr bool __is_time<chrono::__name> = true;
_CXX_TIME(day) _CXX_TIME(month) _CXX_TIME(year) _CXX_TIME(weekday) _CXX_TIME(weekday_indexed) _CXX_TIME(weekday_last) _CXX_TIME(month_day) _CXX_TIME(month_day_last) _CXX_TIME(month_weekday) _CXX_TIME(month_weekday_last)
_CXX_TIME(year_month) _CXX_TIME(year_month_day) _CXX_TIME(year_month_day_last) _CXX_TIME(year_month_weekday) _CXX_TIME(year_month_weekday_last)
#undef _CXX_TIME

template<class _Du> void __parts(__time_parts &__p, const chrono::hh_mm_ss<_Du> &__t)
{
    __p.__has |= __time_parts::__clock;
    __p.__neg = __t.is_negative();
    __p.__h = __t.hours().count();
    __p.__min = static_cast<unsigned>(__t.minutes().count());
    __p.__s = static_cast<unsigned>(__t.seconds().count());
    constexpr unsigned __n = chrono::hh_mm_ss<_Du>::fractional_width;
    if constexpr (__n > 0) { const string __f = std::to_string(static_cast<long>(__t.subseconds().count())); __p.__frac = string(__f.size() < __n ? __n - __f.size() : 0, '0') + __f; }
}
inline void __parts(__time_parts &__p, const chrono::year_month_day &__t)
{
    __p.__has |= __time_parts::__year | __time_parts::__month | __time_parts::__day;
    __p.__y = static_cast<int>(__t.year());
    __p.__m = static_cast<unsigned>(__t.month());
    __p.__d = static_cast<unsigned>(__t.day());
    if (!__t.month().ok()) return;
    const chrono::sys_days __n = __t;
    __p.__has |= __time_parts::__whole | __time_parts::__week;
    __p.__days = __n.time_since_epoch().count();
    __p.__w = chrono::weekday(__n).c_encoding();
}
template<class _Tp> void __parts(__time_parts &__p, const _Tp &__t)
{
    using namespace chrono;
    if constexpr (is_same_v<_Tp, day>) { __p.__has = __time_parts::__day; __p.__d = static_cast<unsigned>(__t); }
    else if constexpr (is_same_v<_Tp, month>) { __p.__has = __time_parts::__month; __p.__m = static_cast<unsigned>(__t); }
    else if constexpr (is_same_v<_Tp, year>) { __p.__has = __time_parts::__year; __p.__y = static_cast<int>(__t); }
    else if constexpr (is_same_v<_Tp, weekday>) { __p.__has = __time_parts::__week; __p.__w = __t.c_encoding(); }
    else if constexpr (is_same_v<_Tp, weekday_indexed> || is_same_v<_Tp, weekday_last>) std::__parts(__p, __t.weekday());
    else if constexpr (is_same_v<_Tp, month_day>) { __p.__has = __time_parts::__month | __time_parts::__day; __p.__m = static_cast<unsigned>(__t.month()); __p.__d = static_cast<unsigned>(__t.day()); }
    else if constexpr (is_same_v<_Tp, month_day_last>) std::__parts(__p, __t.month());
    else if constexpr (is_same_v<_Tp, month_weekday>) { __p.__has = __time_parts::__month | __time_parts::__week; __p.__m = static_cast<unsigned>(__t.month()); __p.__w = __t.weekday_indexed().weekday().c_encoding(); }
    else if constexpr (is_same_v<_Tp, month_weekday_last>) { __p.__has = __time_parts::__month | __time_parts::__week; __p.__m = static_cast<unsigned>(__t.month()); __p.__w = __t.weekday_last().weekday().c_encoding(); }
    else if constexpr (is_same_v<_Tp, year_month>) { __p.__has = __time_parts::__year | __time_parts::__month; __p.__y = static_cast<int>(__t.year()); __p.__m = static_cast<unsigned>(__t.month()); }
    else std::__parts(__p, year_month_day(sys_days(__t)));  /* 2026y/December/last and its like */
}
template<class _Rp, class _Pd> void __parts(__time_parts &__p, const chrono::duration<_Rp, _Pd> &__t)
{
    std::__parts(__p, chrono::hh_mm_ss<chrono::duration<_Rp, _Pd>>(__t));
    __p.__has |= __time_parts::__length;
    __p.__days = __p.__h / 24;
    __p.__unit = chrono::__unit<_Pd>();
    if constexpr (chrono::treat_as_floating_point_v<_Rp>) { const _Rp __n = __t.count() < 0 ? -__t.count() : __t.count(); __p.__count = std::format("{}", __n); }
    else { const string __s = std::to_string(__t.count()); __p.__count = __s[0] == '-' ? __s.substr(1) : __s; }
}
template<class _Ck, class _Du> void __parts(__time_parts &__p, const chrono::time_point<_Ck, _Du> &__t)
{
    const chrono::sys_time<_Du> __s(__t.time_since_epoch());
    const chrono::sys_days __d = chrono::floor<chrono::days>(__s);
    std::__parts(__p, chrono::year_month_day(__d));
    std::__parts(__p, chrono::hh_mm_ss(__s - __d));
    if constexpr (is_same_v<_Ck, chrono::system_clock>) __p.__has |= __time_parts::__zone;
}
template<class _Tp> inline constexpr bool __real_time = false;
template<class _Rp, class _Pd> inline constexpr bool __real_time<chrono::duration<_Rp, _Pd>> = chrono::treat_as_floating_point_v<_Rp>;

template<class _Tp> requires __is_time<_Tp> struct formatter<_Tp, char> {
    __fmt_spec _M_s;
    string_view _M_how;                                     /* from the first % on */
    constexpr const char *parse(format_parse_context &__c)
    {
        const char *__p = std::__fmt_parse(_M_s, __c, __ff_time), *const __b = __p;
        if (_M_s.__prec != -1 && !__real_time<_Tp>) std::__throw_format_error("only durations with real numbers have a precision");
        if (__p != __c.end() && *__p != '}' && *__p != '%') std::__throw_format_error("the format of a time begins with a %");
        while (__p != __c.end() && *__p != '}') ++__p;
        _M_how = string_view(__b, static_cast<size_t>(__p - __b));
        return __p;
    }
    format_context::iterator format(const _Tp &__t, format_context &__c) const
    {
        __time_parts __p;
        if (_M_how.empty()) {
            if constexpr (__real_time<_Tp>) __p.__plain = std::__fmt_real(static_cast<double>(__t.count())) + chrono::__unit<typename _Tp::period>();
            else __p.__plain = chrono::__text(__t);
        } else std::__parts(__p, __t);
        std::__fmt_time(__c, _M_s, _M_how, __p);
        return __c.out();
    }
};

}

#endif
