/* stop.cpp -- the state that stop_source, stop_token and stop_callback share (C++20) */
#include <condition_variable>
#include <stop_token>

namespace std {

struct __stop_state {
    mutex m;
    condition_variable c;
    int refs = 1, sources = 1;
    bool asked = false;
    pthread_t runner{};                                     /* who runs the callbacks */
    __stop_node *first = nullptr, *running = nullptr;
};
__stop_state *__stop_new() { return new __stop_state; }
void __stop_hold(__stop_state *s) noexcept { __atomic_fetch_add(&s->refs, 1, __ATOMIC_RELAXED); }
void __stop_drop(__stop_state *s) noexcept { if (__atomic_fetch_sub(&s->refs, 1, __ATOMIC_ACQ_REL) == 1) delete s; }
void __stop_source_more(__stop_state *s) noexcept { __atomic_fetch_add(&s->sources, 1, __ATOMIC_RELAXED); }
void __stop_source_less(__stop_state *s) noexcept { __atomic_fetch_sub(&s->sources, 1, __ATOMIC_ACQ_REL); }
bool __stop_asked(const __stop_state *s) noexcept { return __atomic_load_n(&s->asked, __ATOMIC_ACQUIRE); }
bool __stop_can(const __stop_state *s) noexcept { return __stop_asked(s) || __atomic_load_n(&s->sources, __ATOMIC_ACQUIRE) > 0; }

bool __stop_add(__stop_state *s, __stop_node *n) noexcept
{
    lock_guard<mutex> l(s->m);
    if (s->asked || !__stop_can(s)) return false;
    n->__in = 1; n->__prev = nullptr; n->__next = s->first;
    if (s->first) s->first->__prev = n;
    s->first = n;
    return true;
}
static void take_out(__stop_state *s, __stop_node *n) noexcept
{
    if (n->__prev) n->__prev->__next = n->__next; else s->first = n->__next;
    if (n->__next) n->__next->__prev = n->__prev;
}
bool __stop_ask(__stop_state *s) noexcept
{
    unique_lock<mutex> l(s->m);
    if (s->asked) return false;
    __atomic_store_n(&s->asked, true, __ATOMIC_RELEASE);
    s->runner = pthread_self();
    while (__stop_node *n = s->first) {
        bool gone = false;
        take_out(s, n);
        n->__in = 2; n->__gone = &gone;
        s->running = n;
        l.unlock();
        n->__call(n);
        l.lock();
        s->running = nullptr;
        if (!gone) { n->__in = 3; n->__gone = nullptr; }
        s->c.notify_all();
    }
    return true;
}
void __stop_remove(__stop_state *s, __stop_node *n) noexcept
{
    unique_lock<mutex> l(s->m);
    if (n->__in == 1) take_out(s, n);
    else if (n->__in == 2) {
        if (pthread_equal(s->runner, pthread_self())) *n->__gone = true;       /* the callback ends itself */
        else while (s->running == n) s->c.wait(l);
    }
}

}
