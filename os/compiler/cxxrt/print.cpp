/* print.cpp -- std::print and std::println */
#include <cerrno>
#include <ostream>
#include <print>

namespace std {

static string text(string_view f, const format_args &a, bool line)
{
    string s;
    __fmt_all(s, f, a, nullptr);
    if (line) s += '\n';
    return s;
}
void __print(FILE *o, string_view f, const format_args &a, bool line)
{
    const string s = text(f, a, line);
    if (fwrite(s.data(), 1, s.size(), o) != s.size()) __throw_system_error(errno ? errno : EIO, "std::print");
}
void __print(ostream &o, string_view f, const format_args &a, bool line)
{
    const string s = text(f, a, line);
    o.write(s.data(), static_cast<streamsize>(s.size()));
}

}
