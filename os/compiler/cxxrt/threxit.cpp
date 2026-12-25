/* threxit.cpp -- the end of a thread: the destructors of its thread_local objects, then what else was asked for.
 *
 * Where the C library has __cxa_thread_atexit_impl (glibc) it does the first part.  Elsewhere both lists hang on a
 * pthread key; the thread that ends the program is served by atexit(), which was called with the first such object:
 * static objects made later than that end before it. */
#include "rt.h"
#include <pthread.h>
#include <stdlib.h>

extern "C" int __cxa_thread_atexit_impl(void (*)(void *), void *, void *) __attribute__((__weak__));

namespace {
struct Entry { Entry *next; void (*f)(void *); void *obj; };
thread_local Entry *locals, *later;
pthread_key_t key;
pthread_once_t once = PTHREAD_ONCE_INIT;
bool have_key;

void run(Entry *&list) noexcept
{
    while (Entry *e = list) { list = e->next; e->f(e->obj); free(e); }
}
void end_thread(void *) { run(locals); run(later); run(locals); }
void end_program() { run(locals); }
void make_key() { have_key = pthread_key_create(&key, end_thread) == 0; if (!__cxa_thread_atexit_impl) atexit(end_program); }
bool add(Entry *&list, void (*f)(void *), void *obj) noexcept
{
    pthread_once(&once, make_key);
    if (!have_key || pthread_setspecific(key, &locals)) return false;
    Entry *e = static_cast<Entry *>(malloc(sizeof *e));
    if (!e) return false;
    e->next = list; e->f = f; e->obj = obj; list = e;
    return true;
}
}

extern "C" int __cxa_thread_atexit(void (*f)(void *), void *obj, void *dso) noexcept
{
    if (__cxa_thread_atexit_impl) return __cxa_thread_atexit_impl(f, obj, dso);
    return add(locals, f, obj) ? 0 : -1;
}
bool std::__at_thread_exit(void (*f)(void *) noexcept, void *obj) noexcept { return add(later, f, obj); }
