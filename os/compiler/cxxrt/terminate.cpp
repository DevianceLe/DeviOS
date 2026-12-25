/* terminate.cpp -- the end of a program that cannot go on, with a word about why */
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace __cxxabiv1 {

static void say(const char *s) { for (size_t n = strlen(s); n; ) { const long k = write(2, s, n); if (k <= 0) break; s += k; n -= k; } }

/* the name of a simple class in readable form; others as they are.  (__cxa_demangle knows them all, but is large.) */
static void say_type(const char *n)
{
    char out[200];
    size_t o = 0;
    const char *p = n;
    const bool nested = *p == 'N';
    if (nested) p++;
    if (p[0] == 'S' && p[1] == 't') { strcpy(out, "std::"); o = 5; p += 2; }
    bool first = true;
    while (*p >= '1' && *p <= '9') {
        size_t len = 0;
        while (*p >= '0' && *p <= '9') len = len * 10 + (*p++ - '0');
        if (len > strlen(p) || o + len + 3 > sizeof out) return say(n);
        if (len >= 10 && !memcmp(p, "_GLOBAL__N", 10)) { p += len; continue; }
        if (!first) { out[o++] = ':'; out[o++] = ':'; }
        memcpy(out + o, p, len);
        o += len;
        p += len;
        first = false;
        if (!nested) break;
    }
    if (first || (nested ? strcmp(p, "E") : *p)) {
        static const char *const plain[] = {"i", "int", "j", "unsigned int", "l", "long", "m", "unsigned long", "c", "char", "b", "bool", "d", "double", "f", "float", "PKc", "const char *", "Pc", "char *",
            "Ss", "std::string", "St12basic_stringIcSt11char_traitsIcESaIcEE", "std::string", nullptr};
        for (int k = 0; plain[k]; k += 2) if (!strcmp(n, plain[k])) return say(plain[k + 1]);
        return say(n);
    }
    out[o] = 0;
    say(out);
}
extern "C" [[noreturn]] void __dv_stop(const char *a, const char *b) noexcept
{
    say(a);
    if (b) say(b);
    say("\n");
    abort();
}
static void last_words()
{
    static char busy;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQ_REL)) abort();
    __exc *h = __cxa_get_globals()->caught;
    if (!h) say("the program ends itself: std::terminate() was called");
    else if (!__native(&h->ue)) say("the program ends: an exception of another language was not caught");
    else {
        say("the program ends: an exception was not caught: ");
        say_type(h->type->name());
        void *obj = __object(h);
        if (typeid(std::exception).__catches(h->type, &obj, 1)) { say(": "); say(static_cast<std::exception *>(obj)->what()); }
        else if (!strcmp(h->type->name(), "PKc") || !strcmp(h->type->name(), "Pc")) { say(": "); say(*static_cast<const char **>(obj)); }
    }
    say("\n");
    abort();
}
static std::terminate_handler handler = last_words;

extern "C" [[noreturn]] void __cxa_pure_virtual() { __dv_stop("the program ends: a pure virtual function was called", nullptr); }
extern "C" [[noreturn]] void __cxa_deleted_virtual() { __dv_stop("the program ends: a deleted virtual function was called", nullptr); }

}

namespace std {

terminate_handler set_terminate(terminate_handler h) noexcept { return __atomic_exchange_n(&__cxxabiv1::handler, h ? h : __cxxabiv1::last_words, __ATOMIC_ACQ_REL); }
terminate_handler get_terminate() noexcept { return __atomic_load_n(&__cxxabiv1::handler, __ATOMIC_ACQUIRE); }
void terminate() noexcept
{
    get_terminate()();
    __cxxabiv1::__dv_stop("the program ends: its terminate handler returned", nullptr);
}

}
