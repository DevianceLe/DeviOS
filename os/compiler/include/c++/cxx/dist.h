/* cxx/dist.h -- the distributions of <random> */
#ifndef _CXX_DIST_H
#define _CXX_DIST_H

namespace std {

/* what all distributions have; each has its parameters in _M_p, and operator()(generator, parameters) */
#define _CXX_DIST(__name) \
    using __is_random = void; \
    explicit __name(const param_type &__p) : _M_p(__p) {} \
    param_type param() const { return _M_p; } \
    void param(const param_type &__p) { _M_p = __p; } \
    template<class _Gn> result_type operator()(_Gn &__g) { return (*this)(__g, _M_p); } \
    friend bool operator!=(const __name &__a, const __name &__b) { return !(__a == __b); }
/* a distribution with one parameter and with two: types, names and usual values */
#define _CXX_DIST1(__name, __res, __t1, __n1, __d1) \
public: \
    using result_type = __res; \
    class param_type { \
        __t1 _M_a; \
    public: \
        using distribution_type = __name; \
        param_type() : param_type(__d1) {} \
        explicit param_type(__t1 __x) : _M_a(__x) {} \
        __t1 __n1() const { return _M_a; } \
        friend bool operator==(const param_type &__x, const param_type &__y) { return __x._M_a == __y._M_a; } \
        friend bool operator!=(const param_type &__x, const param_type &__y) { return !(__x == __y); } \
        template<class _Fn> void __each(_Fn &__f) { __f(_M_a); } \
    }; \
    __name() {} \
    explicit __name(__t1 __x) : _M_p(__x) {} \
    __t1 __n1() const { return _M_p.__n1(); } \
    _CXX_DIST(__name) \
private: \
    param_type _M_p; \
public:
#define _CXX_DIST2(__name, __res, __t1, __n1, __d1, __t2, __n2, __d2) \
public: \
    using result_type = __res; \
    class param_type { \
        __t1 _M_a; \
        __t2 _M_b; \
    public: \
        using distribution_type = __name; \
        param_type() : param_type(__d1) {} \
        explicit param_type(__t1 __x, __t2 __y = __d2) : _M_a(__x), _M_b(__y) {} \
        __t1 __n1() const { return _M_a; } \
        __t2 __n2() const { return _M_b; } \
        friend bool operator==(const param_type &__x, const param_type &__y) { return __x._M_a == __y._M_a && __x._M_b == __y._M_b; } \
        friend bool operator!=(const param_type &__x, const param_type &__y) { return !(__x == __y); } \
        template<class _Fn> void __each(_Fn &__f) { __f(_M_a); __f(_M_b); } \
    }; \
    __name() {} \
    explicit __name(__t1 __x, __t2 __y = __d2) : _M_p(__x, __y) {} \
    __t1 __n1() const { return _M_p.__n1(); } \
    __t2 __n2() const { return _M_p.__n2(); } \
    _CXX_DIST(__name) \
private: \
    param_type _M_p; \
public:
/* ... that remembers nothing from one number to the next */
#define _CXX_DIST_PLAIN(__name) \
    void reset() {} \
    friend bool operator==(const __name &__a, const __name &__b) { return __a._M_p == __b._M_p; } \
    template<class _Fn> void __each(_Fn &__f) { _M_p.__each(__f); }
/* ... that is made from other distributions */
#define _CXX_DIST_ON(__name, __x) \
    void reset() { __x.reset(); } \
    friend bool operator==(const __name &__a, const __name &__b) { return __a._M_p == __b._M_p && __a.__x == __b.__x; } \
    template<class _Fn> void __each(_Fn &__f) { _M_p.__each(__f); __x.__each(__f); }

template<class _Tp> inline constexpr bool __rand_int = is_integral_v<_Tp> && !is_same_v<_Tp, bool>;

/* ------------------------------------------------------------------ all equally often */
template<class _Tp = int> class uniform_int_distribution {
    static_assert(__rand_int<_Tp>, "std::uniform_int_distribution is for whole numbers");
    _CXX_DIST2(uniform_int_distribution, _Tp, _Tp, a, 0, _Tp, b, (numeric_limits<_Tp>::max()))
    _CXX_DIST_PLAIN(uniform_int_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return static_cast<_Tp>(std::__rand_upto(__g, static_cast<unsigned long>(__p.b()) - static_cast<unsigned long>(__p.a())) + static_cast<unsigned long>(__p.a())); }
    _Tp min() const { return a(); }
    _Tp max() const { return b(); }
};
template<class _Tp = double> class uniform_real_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::uniform_real_distribution is for float, double and long double");
    _CXX_DIST2(uniform_real_distribution, _Tp, _Tp, a, 0, _Tp, b, 1)
    _CXX_DIST_PLAIN(uniform_real_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return std::__canon<_Tp>(__g) * (__p.b() - __p.a()) + __p.a(); }
    _Tp min() const { return a(); }
    _Tp max() const { return b(); }
};

/* ------------------------------------------------------------------ yes or no, and how often */
class bernoulli_distribution {
    using _Tp = bool;
public:
    using result_type = bool;
    class param_type {
        double _M_a;
    public:
        using distribution_type = bernoulli_distribution;
        param_type() : param_type(0.5) {}
        explicit param_type(double __x) : _M_a(__x) {}
        double p() const { return _M_a; }
        friend bool operator==(const param_type &__x, const param_type &__y) { return __x._M_a == __y._M_a; }
        friend bool operator!=(const param_type &__x, const param_type &__y) { return !(__x == __y); }
        template<class _Fn> void __each(_Fn &__f) { __f(_M_a); }
    };
    bernoulli_distribution() {}
    explicit bernoulli_distribution(double __x) : _M_p(__x) {}
    double p() const { return _M_p.p(); }
    _CXX_DIST(bernoulli_distribution)
private:
    param_type _M_p;
public:
    _CXX_DIST_PLAIN(bernoulli_distribution)
    template<class _Gn> bool operator()(_Gn &__g, const param_type &__p) { return std::__canon<double>(__g) < __p.p(); }
    bool min() const { return false; }
    bool max() const { return true; }
};
template<class _Tp = int> class geometric_distribution {
    static_assert(__rand_int<_Tp>, "std::geometric_distribution is for whole numbers");
    _CXX_DIST1(geometric_distribution, _Tp, double, p, 0.5)
    _CXX_DIST_PLAIN(geometric_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const double __l = std::log1p(-__p.p()), __top = static_cast<double>(numeric_limits<_Tp>::max());
        for (;;) { const double __v = std::floor(std::log(1 - std::__canon<double>(__g)) / __l); if (__v < __top) return static_cast<_Tp>(__v); }
    }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};

/* ------------------------------------------------------------------ the bell curve and what comes from it */
template<class _Tp = double> class normal_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::normal_distribution is for float, double and long double");
    _CXX_DIST2(normal_distribution, _Tp, _Tp, mean, 0, _Tp, stddev, 1)
    void reset() { _M_has = false; }
    friend bool operator==(const normal_distribution &__a, const normal_distribution &__b) { return __a._M_p == __b._M_p && __a._M_has == __b._M_has && (!__a._M_has || __a._M_next == __b._M_next); }
    template<class _Fn> void __each(_Fn &__f) { _M_p.__each(__f); __f(_M_has); __f(_M_next); }
    /* the polar method of Marsaglia: two numbers at a time */
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        if (_M_has) { _M_has = false; return _M_next * __p.stddev() + __p.mean(); }
        _Tp __x, __y, __r;
        do {
            __x = 2 * std::__canon<_Tp>(__g) - 1;
            __y = 2 * std::__canon<_Tp>(__g) - 1;
            __r = __x * __x + __y * __y;
        } while (__r > 1 || __r == 0);
        const _Tp __m = std::sqrt(-2 * std::log(__r) / __r);
        _M_next = __x * __m;
        _M_has = true;
        return __y * __m * __p.stddev() + __p.mean();
    }
    _Tp min() const { return numeric_limits<_Tp>::lowest(); }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
private:
    _Tp _M_next = 0;
    bool _M_has = false;
};
template<class _Tp = double> class lognormal_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::lognormal_distribution is for float, double and long double");
    normal_distribution<_Tp> _M_nd;
    _CXX_DIST2(lognormal_distribution, _Tp, _Tp, m, 0, _Tp, s, 1)
    _CXX_DIST_ON(lognormal_distribution, _M_nd)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return std::exp(__p.s() * _M_nd(__g) + __p.m()); }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class cauchy_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::cauchy_distribution is for float, double and long double");
    _CXX_DIST2(cauchy_distribution, _Tp, _Tp, a, 0, _Tp, b, 1)
    _CXX_DIST_PLAIN(cauchy_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        _Tp __u;
        do __u = std::__canon<_Tp>(__g); while (__u == _Tp(0.5));
        return __p.a() + __p.b() * std::tan(_Tp(3.141592653589793238462643383279502884L) * __u);
    }
    _Tp min() const { return numeric_limits<_Tp>::lowest(); }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};

/* ------------------------------------------------------------------ waiting times */
template<class _Tp = double> class exponential_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::exponential_distribution is for float, double and long double");
    _CXX_DIST1(exponential_distribution, _Tp, _Tp, lambda, 1)
    _CXX_DIST_PLAIN(exponential_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return -std::log(1 - std::__canon<_Tp>(__g)) / __p.lambda(); }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class weibull_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::weibull_distribution is for float, double and long double");
    _CXX_DIST2(weibull_distribution, _Tp, _Tp, a, 1, _Tp, b, 1)
    _CXX_DIST_PLAIN(weibull_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return __p.b() * std::pow(-std::log(1 - std::__canon<_Tp>(__g)), 1 / __p.a()); }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class extreme_value_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::extreme_value_distribution is for float, double and long double");
    _CXX_DIST2(extreme_value_distribution, _Tp, _Tp, a, 0, _Tp, b, 1)
    _CXX_DIST_PLAIN(extreme_value_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return __p.a() - __p.b() * std::log(-std::log(1 - std::__canon<_Tp>(__g))); }
    _Tp min() const { return numeric_limits<_Tp>::lowest(); }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class gamma_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::gamma_distribution is for float, double and long double");
    normal_distribution<_Tp> _M_nd;
    _CXX_DIST2(gamma_distribution, _Tp, _Tp, alpha, 1, _Tp, beta, 1)
    _CXX_DIST_ON(gamma_distribution, _M_nd)
    /* G. Marsaglia, W. W. Tsang: A simple method for generating gamma variables (2000) */
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const _Tp __a = __p.alpha() < 1 ? __p.alpha() + 1 : __p.alpha(), __d = __a - _Tp(1) / 3, __c = 1 / std::sqrt(9 * __d);
        _Tp __n, __v, __u;
        do {
            do { __n = _M_nd(__g); __v = 1 + __c * __n; } while (__v <= 0);
            __v = __v * __v * __v;
            __u = std::__canon<_Tp>(__g);
        } while (__u > 1 - _Tp(0.0331) * __n * __n * __n * __n && std::log(__u) > _Tp(0.5) * __n * __n + __d * (1 - __v + std::log(__v)));
        if (__p.alpha() >= 1) return __d * __v * __p.beta();
        do __u = std::__canon<_Tp>(__g); while (__u == 0);
        return std::pow(__u, 1 / __p.alpha()) * __d * __v * __p.beta();
    }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class chi_squared_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::chi_squared_distribution is for float, double and long double");
    gamma_distribution<_Tp> _M_gd;
    _CXX_DIST1(chi_squared_distribution, _Tp, _Tp, n, 1)
    _CXX_DIST_ON(chi_squared_distribution, _M_gd)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return 2 * _M_gd(__g, typename gamma_distribution<_Tp>::param_type(__p.n() / 2)); }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class fisher_f_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::fisher_f_distribution is for float, double and long double");
    gamma_distribution<_Tp> _M_gx, _M_gy;
    _CXX_DIST2(fisher_f_distribution, _Tp, _Tp, m, 1, _Tp, n, 1)
    void reset() { _M_gx.reset(); _M_gy.reset(); }
    friend bool operator==(const fisher_f_distribution &__a, const fisher_f_distribution &__b) { return __a._M_p == __b._M_p && __a._M_gx == __b._M_gx && __a._M_gy == __b._M_gy; }
    template<class _Fn> void __each(_Fn &__f) { _M_p.__each(__f); _M_gx.__each(__f); _M_gy.__each(__f); }
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        using _Pa = typename gamma_distribution<_Tp>::param_type;
        const _Tp __x = _M_gx(__g, _Pa(__p.m() / 2)), __y = _M_gy(__g, _Pa(__p.n() / 2));
        return __x * __p.n() / (__y * __p.m());
    }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = double> class student_t_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::student_t_distribution is for float, double and long double");
    normal_distribution<_Tp> _M_nd;
    gamma_distribution<_Tp> _M_gd;
    _CXX_DIST1(student_t_distribution, _Tp, _Tp, n, 1)
    void reset() { _M_nd.reset(); _M_gd.reset(); }
    friend bool operator==(const student_t_distribution &__a, const student_t_distribution &__b) { return __a._M_p == __b._M_p && __a._M_nd == __b._M_nd && __a._M_gd == __b._M_gd; }
    template<class _Fn> void __each(_Fn &__f) { _M_p.__each(__f); _M_nd.__each(__f); _M_gd.__each(__f); }
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const _Tp __x = _M_nd(__g);
        return __x * std::sqrt(__p.n() / _M_gd(__g, typename gamma_distribution<_Tp>::param_type(__p.n() / 2, 2)));
    }
    _Tp min() const { return numeric_limits<_Tp>::lowest(); }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};

/* ------------------------------------------------------------------ how many out of many.
 * For big numbers W. Hoermann's transformed rejection (PTRS and BTRS, 1993). */
template<class _Gn> double __rand_poisson(_Gn &__g, double __mean)
{
    if (__mean < 12) {
        const double __low = std::exp(-__mean);
        double __x = -1, __m = 1;
        do { __m *= std::__canon<double>(__g); __x += 1; } while (__m > __low);
        return __x;
    }
    const double __l = std::log(__mean), __b = 0.931 + 2.53 * std::sqrt(__mean), __a = -0.059 + 0.02483 * __b, __i = 1.1239 + 1.1328 / (__b - 3.4), __r = 0.9277 - 3.6224 / (__b - 2);
    for (;;) {
        const double __u = std::__canon<double>(__g) - 0.5, __v = 1 - std::__canon<double>(__g), __s = 0.5 - std::fabs(__u);
        const double __k = std::floor((2 * __a / __s + __b) * __u + __mean + 0.43);
        if (__s >= 0.07 && __v <= __r) return __k;
        if (__k < 0 || (__s < 0.013 && __v > __s)) continue;
        if (std::log(__v) + std::log(__i) - std::log(__a / (__s * __s) + __b) <= __k * __l - __mean - std::lgamma(__k + 1)) return __k;
    }
}
template<class _Gn> double __rand_binomial(_Gn &__g, double __n, double __p)
{
    const double __q = __p > 0.5 ? 1 - __p : __p;
    double __k = 0;
    if (__n * __q < 10) {                                   /* the gaps between one success and the next */
        const double __l = -std::log1p(-__q);
        double __s = 0;
        if (__q > 0) for (; __k < __n; __k += 1) { __s += -std::log(1 - std::__canon<double>(__g)) / (__n - __k); if (__s > __l) break; }
    } else {
        const double __d = std::sqrt(__n * __q * (1 - __q)), __b = 1.15 + 2.53 * __d, __a = -0.0873 + 0.0248 * __b + 0.01 * __q, __c = __n * __q + 0.5, __r = 0.92 - 4.2 / __b;
        const double __al = (2.83 + 5.1 / __b) * __d, __lo = std::log(__q / (1 - __q)), __m = std::floor((__n + 1) * __q), __h = std::lgamma(__m + 1) + std::lgamma(__n - __m + 1);
        for (;;) {
            const double __u = std::__canon<double>(__g) - 0.5, __s = 0.5 - std::fabs(__u);
            double __v = 1 - std::__canon<double>(__g);
            __k = std::floor((2 * __a / __s + __b) * __u + __c);
            if (__s >= 0.07 && __v <= __r) break;
            if (__k < 0 || __k > __n) continue;
            __v = std::log(__v * __al / (__a / (__s * __s) + __b));
            if (__v <= __h - std::lgamma(__k + 1) - std::lgamma(__n - __k + 1) + (__k - __m) * __lo) break;
        }
    }
    return __p > 0.5 ? __n - __k : __k;
}
template<class _Tp = int> class poisson_distribution {
    static_assert(__rand_int<_Tp>, "std::poisson_distribution is for whole numbers");
    _CXX_DIST1(poisson_distribution, _Tp, double, mean, 1)
    _CXX_DIST_PLAIN(poisson_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { for (;;) { const double __v = std::__rand_poisson(__g, __p.mean()); if (__v < static_cast<double>(numeric_limits<_Tp>::max())) return static_cast<_Tp>(__v); } }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};
template<class _Tp = int> class binomial_distribution {
    static_assert(__rand_int<_Tp>, "std::binomial_distribution is for whole numbers");
    _CXX_DIST2(binomial_distribution, _Tp, _Tp, t, 1, double, p, 0.5)
    _CXX_DIST_PLAIN(binomial_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return static_cast<_Tp>(std::__rand_binomial(__g, static_cast<double>(__p.t()), __p.p())); }
    _Tp min() const { return 0; }
    _Tp max() const { return t(); }
};
template<class _Tp = int> class negative_binomial_distribution {
    static_assert(__rand_int<_Tp>, "std::negative_binomial_distribution is for whole numbers");
    gamma_distribution<double> _M_gd;
    _CXX_DIST2(negative_binomial_distribution, _Tp, _Tp, k, 1, double, p, 0.5)
    _CXX_DIST_ON(negative_binomial_distribution, _M_gd)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const double __m = _M_gd(__g, gamma_distribution<double>::param_type(static_cast<double>(__p.k()), (1 - __p.p()) / __p.p()));
        for (;;) { const double __v = std::__rand_poisson(__g, __m); if (__v < static_cast<double>(numeric_limits<_Tp>::max())) return static_cast<_Tp>(__v); }
    }
    _Tp min() const { return 0; }
    _Tp max() const { return numeric_limits<_Tp>::max(); }
};

/* ------------------------------------------------------------------ with given weights */
template<class _Tp> struct __rand_sums {                    /* 0 <= the sums of the parts, one after the other <= 1 */
    vector<double> _M_s;
    size_t __find(double __u) const { size_t __i = 0, __n = _M_s.size(); while (__n > 0) { const size_t __h = __n / 2; if (_M_s[__i + __h] < __u) { __i += __h + 1; __n -= __h + 1; } else __n = __h; } return __i < _M_s.size() ? __i : _M_s.size() - 1; }
    void __set(vector<double> &__v)                         /* __v becomes parts of 1 */
    {
        double __sum = 0;
        for (double __x : __v) __sum += __x;
        for (double &__x : __v) __x /= __sum;
        __sum = 0;
        _M_s.clear();
        for (double __x : __v) _M_s.push_back(__sum += __x);
        _M_s.back() = 1;
    }
    double __before(size_t __i) const { return __i ? _M_s[__i - 1] : 0; }
};
template<class _Vc, class _Fn> void __rand_each(_Vc &__v, _Fn &__f) { size_t __n = __v.size(); __f(__n); if (__n > (1UL << 32)) __n = 0; __v.resize(__n); for (auto &__x : __v) __f(__x); }

template<class _Tp = int> class discrete_distribution {
    static_assert(__rand_int<_Tp>, "std::discrete_distribution is for whole numbers");
public:
    using result_type = _Tp;
    class param_type {
        friend class discrete_distribution;
        vector<double> _M_w;                                /* empty: always 0 */
        __rand_sums<_Tp> _M_c;
        void _M_go() { if (_M_w.size() < 2) { _M_w.clear(); _M_c._M_s.clear(); } else _M_c.__set(_M_w); }
    public:
        using distribution_type = discrete_distribution;
        param_type() {}
        template<class _It> param_type(_It __f, _It __e) : _M_w(__f, __e) { _M_go(); }
        param_type(initializer_list<double> __l) : _M_w(__l) { _M_go(); }
        template<class _Fn> param_type(size_t __n, double __lo, double __hi, _Fn __fn)
        {
            if (!__n) __n = 1;
            const double __d = (__hi - __lo) / static_cast<double>(__n);
            for (size_t __i = 0; __i < __n; ++__i) _M_w.push_back(__fn(__lo + static_cast<double>(__i) * __d + __d / 2));
            _M_go();
        }
        vector<double> probabilities() const { return _M_w.empty() ? vector<double>(1, 1.0) : _M_w; }
        friend bool operator==(const param_type &__a, const param_type &__b) { return __a._M_w == __b._M_w; }
        friend bool operator!=(const param_type &__a, const param_type &__b) { return !(__a == __b); }
        template<class _Fn> void __each(_Fn &__f) { std::__rand_each(_M_w, __f); std::__rand_each(_M_c._M_s, __f); }
    };
    discrete_distribution() {}
    template<class _It> discrete_distribution(_It __f, _It __e) : _M_p(__f, __e) {}
    discrete_distribution(initializer_list<double> __l) : _M_p(__l) {}
    template<class _Fn> discrete_distribution(size_t __n, double __lo, double __hi, _Fn __fn) : _M_p(__n, __lo, __hi, __fn) {}
    _CXX_DIST(discrete_distribution)
private:
    param_type _M_p;
public:
    _CXX_DIST_PLAIN(discrete_distribution)
    vector<double> probabilities() const { return _M_p.probabilities(); }
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p) { return __p._M_w.empty() ? _Tp(0) : static_cast<_Tp>(__p._M_c.__find(std::__canon<double>(__g))); }
    _Tp min() const { return 0; }
    _Tp max() const { return _M_p._M_w.empty() ? _Tp(0) : static_cast<_Tp>(_M_p._M_w.size() - 1); }
};

/* pieces from one border to the next: with the same density everywhere in a piece, or with a straight line */
#define _CXX_DIST_PIECES(__name) \
    __name() {} \
    template<class _Ib, class _Iw> __name(_Ib __f, _Ib __e, _Iw __w) : _M_p(__f, __e, __w) {} \
    template<class _Fn> __name(initializer_list<_Tp> __l, _Fn __fn) : _M_p(__l, __fn) {} \
    template<class _Fn> __name(size_t __n, _Tp __lo, _Tp __hi, _Fn __fn) : _M_p(__n, __lo, __hi, __fn) {} \
    _CXX_DIST(__name) \
private: \
    param_type _M_p; \
public: \
    _CXX_DIST_PLAIN(__name) \
    vector<_Tp> intervals() const { return _M_p.intervals(); } \
    vector<double> densities() const { return _M_p.densities(); } \
    _Tp min() const { return _M_p._M_b.front(); } \
    _Tp max() const { return _M_p._M_b.back(); }

template<class _Tp = double> class piecewise_constant_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::piecewise_constant_distribution is for float, double and long double");
public:
    using result_type = _Tp;
    class param_type {
        friend class piecewise_constant_distribution;
        vector<_Tp> _M_b;
        vector<double> _M_d;                                /* the densities */
        __rand_sums<_Tp> _M_c;
        void _M_go()
        {
            if (_M_b.size() < 2) { _M_b = {_Tp(0), _Tp(1)}; _M_d.assign(1, 1.0); }
            _M_c.__set(_M_d);
            for (size_t __i = 0; __i < _M_d.size(); ++__i) _M_d[__i] /= static_cast<double>(_M_b[__i + 1] - _M_b[__i]);
        }
        template<class _Fn> void _M_ask(_Fn __fn) { for (size_t __i = 0; __i + 1 < _M_b.size(); ++__i) _M_d.push_back(static_cast<double>(__fn(_Tp(0.5) * (_M_b[__i + 1] + _M_b[__i])))); _M_go(); }
    public:
        using distribution_type = piecewise_constant_distribution;
        param_type() { _M_go(); }
        template<class _Ib, class _Iw> param_type(_Ib __f, _Ib __e, _Iw __w) : _M_b(__f, __e) { for (size_t __i = 0; __i + 1 < _M_b.size(); ++__i) { _M_d.push_back(static_cast<double>(*__w)); ++__w; } _M_go(); }
        template<class _Fn> param_type(initializer_list<_Tp> __l, _Fn __fn) : _M_b(__l) { _M_ask(__fn); }
        template<class _Fn> param_type(size_t __n, _Tp __lo, _Tp __hi, _Fn __fn) { if (!__n) __n = 1; const _Tp __d = (__hi - __lo) / static_cast<_Tp>(__n); for (size_t __i = 0; __i <= __n; ++__i) _M_b.push_back(__lo + static_cast<_Tp>(__i) * __d); _M_ask(__fn); }
        vector<_Tp> intervals() const { return _M_b; }
        vector<double> densities() const { return _M_d; }
        friend bool operator==(const param_type &__a, const param_type &__b) { return __a._M_b == __b._M_b && __a._M_d == __b._M_d; }
        friend bool operator!=(const param_type &__a, const param_type &__b) { return !(__a == __b); }
        template<class _Fn> void __each(_Fn &__f) { std::__rand_each(_M_b, __f); std::__rand_each(_M_d, __f); std::__rand_each(_M_c._M_s, __f); }
    };
    _CXX_DIST_PIECES(piecewise_constant_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const double __u = std::__canon<double>(__g);
        const size_t __i = __p._M_c.__find(__u);
        return static_cast<_Tp>(static_cast<double>(__p._M_b[__i]) + (__u - __p._M_c.__before(__i)) / __p._M_d[__i]);
    }
};
template<class _Tp = double> class piecewise_linear_distribution {
    static_assert(is_floating_point_v<_Tp>, "std::piecewise_linear_distribution is for float, double and long double");
public:
    using result_type = _Tp;
    class param_type {
        friend class piecewise_linear_distribution;
        vector<_Tp> _M_b;
        vector<double> _M_d;                                /* the densities at the borders */
        __rand_sums<_Tp> _M_c;
        void _M_go()
        {
            if (_M_b.size() < 2 || (_M_b.size() == 2 && _M_b[0] == 0 && _M_b[1] == 1 && _M_d[0] == _M_d[1])) { _M_b = {_Tp(0), _Tp(1)}; _M_d.assign(2, 1.0); }
            vector<double> __v;
            double __sum = 0;
            for (size_t __i = 0; __i + 1 < _M_b.size(); ++__i) { __v.push_back(0.5 * (_M_d[__i + 1] + _M_d[__i]) * static_cast<double>(_M_b[__i + 1] - _M_b[__i])); __sum += __v.back(); }
            for (double &__x : _M_d) __x /= __sum;
            _M_c.__set(__v);
        }
        template<class _Fn> void _M_ask(_Fn __fn) { for (_Tp __x : _M_b) _M_d.push_back(static_cast<double>(__fn(__x))); _M_go(); }
    public:
        using distribution_type = piecewise_linear_distribution;
        param_type() { _M_go(); }
        template<class _Ib, class _Iw> param_type(_Ib __f, _Ib __e, _Iw __w) : _M_b(__f, __e) { for (size_t __i = 0; __i < _M_b.size(); ++__i) { _M_d.push_back(static_cast<double>(*__w)); ++__w; } _M_go(); }
        template<class _Fn> param_type(initializer_list<_Tp> __l, _Fn __fn) : _M_b(__l) { _M_ask(__fn); }
        template<class _Fn> param_type(size_t __n, _Tp __lo, _Tp __hi, _Fn __fn) { if (!__n) __n = 1; const _Tp __d = (__hi - __lo) / static_cast<_Tp>(__n); for (size_t __i = 0; __i <= __n; ++__i) _M_b.push_back(__lo + static_cast<_Tp>(__i) * __d); _M_ask(__fn); }
        vector<_Tp> intervals() const { return _M_b; }
        vector<double> densities() const { return _M_d; }
        friend bool operator==(const param_type &__a, const param_type &__b) { return __a._M_b == __b._M_b && __a._M_d == __b._M_d; }
        friend bool operator!=(const param_type &__a, const param_type &__b) { return !(__a == __b); }
        template<class _Fn> void __each(_Fn &__f) { std::__rand_each(_M_b, __f); std::__rand_each(_M_d, __f); std::__rand_each(_M_c._M_s, __f); }
    };
    _CXX_DIST_PIECES(piecewise_linear_distribution)
    template<class _Gn> _Tp operator()(_Gn &__g, const param_type &__p)
    {
        const double __u = std::__canon<double>(__g);
        const size_t __i = __p._M_c.__find(__u);
        /* how far into the piece?  __r = __a * x + __m / 2 * x * x */
        const double __r = __u - __p._M_c.__before(__i), __a = __p._M_d[__i], __m = (__p._M_d[__i + 1] - __a) / static_cast<double>(__p._M_b[__i + 1] - __p._M_b[__i]);
        const double __x = __m == 0 ? __r / __a : (std::sqrt(__a * __a + 2 * __m * __r) - __a) / __m;
        return static_cast<_Tp>(static_cast<double>(__p._M_b[__i]) + __x);
    }
};
#undef _CXX_DIST
#undef _CXX_DIST1
#undef _CXX_DIST2
#undef _CXX_DIST_PLAIN
#undef _CXX_DIST_ON
#undef _CXX_DIST_PIECES

}

#endif
