/* cxx/fmtrange.h -- format for everything with begin and end, for pairs and tuples: [1, 2], {"a": 1}, (1, "x") (part of <format>, C++23) */
#ifndef _CXX_FMTRANGE_H
#define _CXX_FMTRANGE_H

#include <tuple>

namespace std {

enum class range_format { disabled, map, set, sequence, string, debug_string };
template<class _Rg> using __fmt_ref = decltype(*std::begin(std::declval<_Rg &>()));
template<class _Rg> using __fmt_elem = remove_cvref_t<__fmt_ref<_Rg>>;
template<class _Rg> concept __fmt_range = requires(_Rg &__r) { std::begin(__r) != std::end(__r); typename __fmt_elem<_Rg>; } && !is_same_v<__fmt_elem<_Rg>, remove_cv_t<_Rg>> && !is_array_v<_Rg>;
template<class _Tp> inline constexpr bool __is_two = false;
template<class _Ta, class _Tb> inline constexpr bool __is_two<pair<_Ta, _Tb>> = true;
template<class _Ta, class _Tb> inline constexpr bool __is_two<tuple<_Ta, _Tb>> = true;
template<class _Rg> constexpr range_format __fmt_kind_of()
{
    if constexpr (requires { typename _Rg::key_type; typename _Rg::mapped_type; } && __is_two<__fmt_elem<_Rg>>) return range_format::map;
    else if constexpr (requires { typename _Rg::key_type; }) return range_format::set;
    else return range_format::sequence;
}
template<class _Rg> inline constexpr range_format format_kind = std::__fmt_kind_of<_Rg>();

/* the text of a part, made aside when the whole has a width */
template<class _Fn> format_context::iterator __fmt_aside(const __fmt_spec &__s, format_context &__c, _Fn __f)
{
    if (__s.__width <= 0 && __s.__width_arg < 0) { __f(__c); return __c.out(); }
    __fmt_spec __k = __s;
    std::__fmt_resolve(__k, __c);
    string __t;
    format_context __d(__t, __c.__args(), __c.__loc());
    __f(__d);
    std::__fmt_pad(__c.__text(), __k, __t, std::__fmt_width(__t), '<');
    return __c.out();
}

/* ------------------------------------------------------------------ pairs and tuples */
template<class... _Ts> struct __tuple_formatter {
    __fmt_spec _M_s;
    tuple<formatter<remove_cvref_t<_Ts>, char>...> _M_f;
    string_view _M_open = "(", _M_close = ")", _M_sep = ", ";
    constexpr void set_separator(string_view __s) noexcept { _M_sep = __s; }
    constexpr void set_brackets(string_view __a, string_view __b) noexcept { _M_open = __a; _M_close = __b; }
    template<class _Fm> static constexpr void _S_part(_Fm &__f, format_parse_context &__c) { __f.parse(__c); if constexpr (requires { __f.set_debug_format(); }) __f.set_debug_format(); }
    template<size_t... _Ix> constexpr void _M_parts(format_parse_context &__c, index_sequence<_Ix...>) { (_S_part(std::get<_Ix>(_M_f), __c), ...); }
    constexpr const char *parse(format_parse_context &__c)
    {
        const char *__p = std::__fmt_parse(_M_s, __c, __ff_range);
        if (__p != __c.end() && *__p == 'm') {
            if (sizeof...(_Ts) != 2) std::__throw_format_error("only a pair can have the type m");
            set_separator(": "); set_brackets("", ""); ++__p;
        } else if (__p != __c.end() && *__p == 'n') { set_brackets("", ""); ++__p; }
        if (__p != __c.end() && *__p != '}') std::__throw_format_error("something is wrong behind the colon of a tuple");
        __c.advance_to(__p);
        _M_parts(__c, index_sequence_for<_Ts...>());
        return __p;
    }
    template<class _Tp, size_t... _Ix> void _M_put(_Tp &__t, format_context &__c, index_sequence<_Ix...>) const
    {
        __c.__text().append(_M_open);
        ((_Ix ? (void)__c.__text().append(_M_sep) : void(), (void)std::get<_Ix>(_M_f).format(std::get<_Ix>(__t), __c)), ...);
        __c.__text().append(_M_close);
    }
    template<class _Tp> format_context::iterator format(_Tp &&__t, format_context &__c) const { return std::__fmt_aside(_M_s, __c, [&](format_context &__d) { _M_put(__t, __d, index_sequence_for<_Ts...>()); }); }
};
template<class _Ta, class _Tb> requires (__has_formatter<remove_cvref_t<_Ta>> && __has_formatter<remove_cvref_t<_Tb>>) struct formatter<pair<_Ta, _Tb>, char> : __tuple_formatter<_Ta, _Tb> {};
template<class... _Ts> requires (__has_formatter<remove_cvref_t<_Ts>> && ...) struct formatter<tuple<_Ts...>, char> : __tuple_formatter<_Ts...> {};

/* ------------------------------------------------------------------ ranges; _Tp is the type of the elements */
template<class _Tp, class _Ch = char> class range_formatter {
    __fmt_spec _M_s;
    formatter<_Tp, char> _M_f;
    string_view _M_open = "[", _M_close = "]", _M_sep = ", ";
    char _M_as = 0;                                         /* s: the characters are one text; ?: the same with quotes */
public:
    constexpr void set_separator(string_view __s) noexcept { _M_sep = __s; }
    constexpr void set_brackets(string_view __a, string_view __b) noexcept { _M_open = __a; _M_close = __b; }
    constexpr formatter<_Tp, char> &underlying() noexcept { return _M_f; }
    constexpr const formatter<_Tp, char> &underlying() const noexcept { return _M_f; }
    constexpr const char *parse(format_parse_context &__c)
    {
        const char *__p = std::__fmt_parse(_M_s, __c, __ff_range), *const __e = __c.end();
        if (__p != __e && *__p == 'n') { set_brackets("", ""); ++__p; }
        if (__p != __e && *__p == 'm') {
            if constexpr (__is_two<_Tp>) { set_brackets("{", "}"); _M_f.set_brackets("", ""); _M_f.set_separator(": "); }
            else std::__throw_format_error("only ranges of pairs can have the type m");
            ++__p;
        } else if (__p != __e && (*__p == 's' || *__p == '?')) {
            if (*__p == '?' && (__p + 1 == __e || __p[1] != 's')) std::__throw_format_error("a ? has no s");
            if (!is_same_v<_Tp, char>) std::__throw_format_error("only ranges of characters can have the type s");
            _M_as = *__p;
            __p += *__p == '?' ? 2 : 1;
        }
        const bool __own = __p != __e && *__p == ':';
        if (__own) { if (_M_as) std::__throw_format_error("a text has no format for its characters"); ++__p; }
        else if (__p != __e && *__p != '}') std::__throw_format_error("something is wrong behind the colon of a range");
        __c.advance_to(__p);
        __p = _M_f.parse(__c);
        if constexpr (requires { _M_f.set_debug_format(); }) if (!__own) _M_f.set_debug_format();
        return __p;
    }
    template<class _Rg> format_context::iterator format(_Rg &&__r, format_context &__c) const
    {
        if constexpr (is_same_v<_Tp, char>) if (_M_as) {
            string __t;
            for (auto &&__x : __r) __t.push_back(__x);
            __fmt_spec __k = _M_s;
            __k.__type = _M_as == '?' ? '?' : 0;
            std::__fmt_put(__c, __k, __format_arg::__of(__t));
            return __c.out();
        }
        return std::__fmt_aside(_M_s, __c, [&](format_context &__d) {
            bool __first = true;
            __d.__text().append(_M_open);
            for (auto &&__x : __r) { if (!__first) __d.__text().append(_M_sep); __first = false; _M_f.format(__x, __d); }
            __d.__text().append(_M_close);
        });
    }
};
template<class _Rg> requires (__fmt_range<_Rg> && format_kind<_Rg> != range_format::disabled && __has_formatter<__fmt_elem<_Rg>>) struct formatter<_Rg, char> : range_formatter<__fmt_elem<_Rg>, char> {
    constexpr formatter()
    {
        if constexpr (format_kind<_Rg> == range_format::map) { this->set_brackets("{", "}"); this->underlying().set_brackets("", ""); this->underlying().set_separator(": "); }
        else if constexpr (format_kind<_Rg> == range_format::set) this->set_brackets("{", "}");
    }
};
class __bit_ref;                                            /* vector<bool> */
template<> struct formatter<__bit_ref, char> : formatter<bool, char> {};

template<class _Tp, class _Ch = char> concept formattable = is_same_v<_Ch, char> && __has_formatter<remove_reference_t<_Tp>>;

}

#endif
