/* cxx/loc.h -- class locale (the rest of <locale> is there).
 *
 * There are two kinds of data: "C" (also as "POSIX" and "C.UTF-8") and "en_US.UTF-8"; other names throw.  A program
 * can put facets of its own into a locale. */
#ifndef _CXX_LOC_H
#define _CXX_LOC_H

#include <string>

namespace std {

struct __locale_data;                   /* the facets, counted; in the runtime */
class locale {
    __locale_data *_M_d;
    explicit locale(__locale_data *__d) noexcept : _M_d(__d) {}
public:
    class facet {
        friend struct __locale_data;
        friend class locale;
        mutable int _M_refs;
    protected:
        explicit facet(size_t __refs = 0) noexcept : _M_refs(__refs ? 1 : 0) {}
        virtual ~facet();
    public:
        facet(const facet &) = delete;
        facet &operator=(const facet &) = delete;
    };
    class id {
        mutable size_t _M_n = 0;
    public:
        constexpr id() noexcept {}
        id(const id &) = delete;
        id &operator=(const id &) = delete;
        size_t __nr() const noexcept;                       /* 1, 2, 3 ... in the order of their first use */
    };
    typedef int category;
    static constexpr category none = 0, ctype = 1, numeric = 2, collate = 4, time = 8, monetary = 16, messages = 32, all = 63;

    locale() noexcept;                                      /* the global one */
    locale(const locale &) noexcept;
    explicit locale(const char *);
    explicit locale(const string &__n) : locale(__n.c_str()) {}
    locale(const locale &, const char *, category);
    locale(const locale &__l, const string &__n, category __c) : locale(__l, __n.c_str(), __c) {}
    locale(const locale &, const locale &, category);
    template<class _Fc> locale(const locale &__l, _Fc *__f) : locale(__l, __f, __f ? _Fc::id.__nr() : 0) {}
    locale(const locale &, const facet *, size_t);          /* for the library */
    ~locale();
    const locale &operator=(const locale &) noexcept;
    template<class _Fc> locale combine(const locale &__l) const { return locale(*this, __l.__get(_Fc::id.__nr()), _Fc::id.__nr()); }
    string name() const;
    bool operator==(const locale &) const;
#ifndef _CXX_SPACESHIP
    bool operator!=(const locale &__l) const { return !(*this == __l); }
#endif
    template<class _Tr, class _Al> bool operator()(const basic_string<char, _Tr, _Al> &__a, const basic_string<char, _Tr, _Al> &__b) const { return __before(__a.data(), __a.data() + __a.size(), __b.data(), __b.data() + __b.size()); }
    template<class _Tr, class _Al> bool operator()(const basic_string<wchar_t, _Tr, _Al> &__a, const basic_string<wchar_t, _Tr, _Al> &__b) const { return __before(__a.data(), __a.data() + __a.size(), __b.data(), __b.data() + __b.size()); }
    static locale global(const locale &);
    static const locale &classic();
    /* for the library */
    const facet *__get(size_t) const noexcept;              /* null: not there */
    bool __plain() const noexcept;                          /* numbers look as in C */
    bool __before(const char *, const char *, const char *, const char *) const;
    bool __before(const wchar_t *, const wchar_t *, const wchar_t *, const wchar_t *) const;
};

}

#endif
