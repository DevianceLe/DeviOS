/* stdexcept.cpp -- the exceptions with a text, and the functions that throw them for the headers */
#include <stdexcept>
#include <stdlib.h>
#include <string.h>

namespace std {

/* the text lies behind a counter */
__shared_text::__shared_text(const char *s)
{
    const size_t n = strlen(s) + 1;
    int *p = static_cast<int *>(operator new(sizeof(int) + n));
    *p = 1;
    memcpy(p + 1, s, n);
    _M_p = reinterpret_cast<const char *>(p + 1);
}
static int *counter(const char *p) { return reinterpret_cast<int *>(const_cast<char *>(p)) - 1; }
__shared_text::__shared_text(const __shared_text &t) noexcept : _M_p(t._M_p) { __atomic_add_fetch(counter(_M_p), 1, __ATOMIC_RELAXED); }
__shared_text &__shared_text::operator=(const __shared_text &t) noexcept
{
    __shared_text u(t);
    const char *p = _M_p;
    _M_p = u._M_p;
    u._M_p = p;
    return *this;
}
__shared_text::~__shared_text() { if (__atomic_sub_fetch(counter(_M_p), 1, __ATOMIC_ACQ_REL) == 0) operator delete(counter(_M_p)); }

logic_error::~logic_error() noexcept {}
const char *logic_error::what() const noexcept { return _M_text.__c_str(); }
runtime_error::~runtime_error() noexcept {}
const char *runtime_error::what() const noexcept { return _M_text.__c_str(); }
domain_error::~domain_error() noexcept {}
invalid_argument::~invalid_argument() noexcept {}
length_error::~length_error() noexcept {}
out_of_range::~out_of_range() noexcept {}
range_error::~range_error() noexcept {}
overflow_error::~overflow_error() noexcept {}
underflow_error::~underflow_error() noexcept {}

void __throw_logic_error(const char *s) { throw logic_error(s); }
void __throw_domain_error(const char *s) { throw domain_error(s); }
void __throw_invalid_argument(const char *s) { throw invalid_argument(s); }
void __throw_length_error(const char *s) { throw length_error(s); }
void __throw_out_of_range(const char *s) { throw out_of_range(s); }
void __throw_runtime_error(const char *s) { throw runtime_error(s); }
void __throw_range_error(const char *s) { throw range_error(s); }
void __throw_overflow_error(const char *s) { throw overflow_error(s); }
void __throw_underflow_error(const char *s) { throw underflow_error(s); }

static char *number(char *end, size_t v) { do *--end = char('0' + v % 10); while (v /= 10); return end; }
void __throw_out_of_range_at(const char *who, size_t index, size_t size)
{
    char text[160], a[24], b[24];
    a[23] = b[23] = 0;
    const char *const pa = number(a + 23, index), *const pb = number(b + 23, size);
    size_t n = strlen(who);
    if (n > 60) n = 60;
    memcpy(text, who, n);
    strcpy(text + n, ": place ");
    strcat(text + n, pa);
    strcat(text + n, ", but the size is ");
    strcat(text + n, pb);
    throw out_of_range(text);
}

}
