/* cxxrt/hashtable.cpp -- chain and buckets of the unordered containers (cxx/hashtable.h) */
#include <cxx/hashtable.h>

namespace std {

static inline __hash_base *node(__hash_link *p) { return static_cast<__hash_base *>(p); }

__hash_link *__hash_core::__before(const __hash_link *n) const noexcept
{
    __hash_link *p = _M_buckets[__bucket(n)];
    while (p->_M_next != n) p = p->_M_next;
    return p;
}

/* a chain of nodes, all for the bucket b, comes to the beginning of it; an empty bucket goes before all others */
static void put_chain(__hash_core &c, size_t b, __hash_link *first, __hash_link *last)
{
    if (__hash_link *before = c._M_buckets[b]) {
        last->_M_next = before->_M_next;
        before->_M_next = first;
        return;
    }
    last->_M_next = c._M_first._M_next;
    c._M_first._M_next = first;
    if (last->_M_next) c._M_buckets[c.__bucket(last->_M_next)] = last;
    c._M_buckets[b] = &c._M_first;
}
void __hash_core::__put(__hash_base *n) noexcept { put_chain(*this, __bucket(n), n, n); ++_M_n; }

void __hash_core::__put_after(__hash_link *p, __hash_base *n) noexcept
{
    n->_M_next = p->_M_next;
    p->_M_next = n;
    if (n->_M_next) {                                        /* it may be the last of its bucket now */
        const size_t b = __bucket(n->_M_next);
        if (b != __bucket(n)) _M_buckets[b] = n;
    }
    ++_M_n;
}

void __hash_core::__take_out(__hash_link *before) noexcept
{
    __hash_link *n = before->_M_next, *next = n->_M_next;
    const size_t b = __bucket(n);
    if (!next || __bucket(next) != b) {                      /* the last of its bucket ... */
        if (next) _M_buckets[__bucket(next)] = before;
        if (_M_buckets[b] == before) _M_buckets[b] = nullptr;         /* ... and the first too */
    }
    before->_M_next = next;
    --_M_n;
}

/* ------------------------------------------------------------------ how many buckets: prime numbers */
static bool prime(size_t n)
{
    if (n < 4) return n > 1;
    if (n % 2 == 0) return false;
    for (size_t d = 3; d <= n / d; d += 2) if (n % d == 0) return false;
    return true;
}
/* a table that grows element by element takes these; so it shows its elements in the order known from other systems */
static const unsigned steps[] = {127, 257, 541, 1109, 2357, 5087, 10273, 20753, 42043, 85229, 172933, 351061, 712697, 1447153, 2938679, 5967347};
static size_t good_number(size_t n, bool growing)
{
    if (growing && n > 97) for (unsigned s : steps) if (s >= n) return s;
    while (!prime(n)) ++n;
    return n;
}
static size_t whole(double x) { return x >= 9e18 ? size_t(9e18) : size_t(x); }

size_t __hash_core::__least(size_t n) const noexcept
{
    const double x = double(n) / double(_M_load);
    const size_t w = whole(x);
    return double(w) < x ? w + 1 : w;
}
size_t __hash_core::__fit(size_t n) noexcept
{
    n = good_number(n, false);
    _M_most = whole(double(n) * double(_M_load));
    return n;
}
size_t __hash_core::__room_for(size_t more) noexcept
{
    const size_t all = _M_n + more;
    if (all <= _M_most) return 0;
    const double need = double(!_M_most && all < 11 ? 11 : all) / double(_M_load);
    size_t n = 0;
    if (need >= double(_M_count)) {
        n = whole(need) + 1;
        n = good_number(n < 2 * _M_count ? 2 * _M_count : n, true);
    }
    _M_most = whole(double(n ? n : _M_count) * double(_M_load));
    return n;
}

void __hash_core::__spread(__hash_link **buckets, size_t count, bool multi) noexcept
{
    __hash_link *p = _M_first._M_next;
    for (size_t i = 0; i < count; i++) buckets[i] = nullptr;
    _M_buckets = buckets;
    _M_count = count;
    _M_first._M_next = nullptr;
    while (p) {
        __hash_link *last = p;
        const size_t b = __bucket(p);
        if (multi) while (last->_M_next && __bucket(last->_M_next) == b) last = last->_M_next;      /* equal ones stay together */
        __hash_link *next = last->_M_next;
        put_chain(*this, b, p, last);
        p = next;
    }
}

void __hash_core::__adopt(__hash_core &c) noexcept
{
    *this = c;
    if (_M_buckets == &c._M_one) _M_buckets = &_M_one;
    if (_M_first._M_next) _M_buckets[__bucket(_M_first._M_next)] = &_M_first;
    c.__init();
}
void __hash_core::__forget() noexcept
{
    for (size_t i = 0; i < _M_count; i++) _M_buckets[i] = nullptr;
    _M_first._M_next = nullptr;
    _M_n = 0;
}

}
