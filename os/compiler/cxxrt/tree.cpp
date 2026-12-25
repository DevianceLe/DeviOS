/* cxxrt/tree.cpp -- walking and balancing the trees of map and set (cxx/tree.h).
 *
 * Red-black: a red node has no red child, and on every way from a node down to an empty place there are
 * equally many black ones.  So no way is more than twice as long as another. */
#include <cxx/tree.h>

namespace std {

typedef __tree_base N;

N *__tree_next(const N *n) noexcept
{
    if (n->_M_right) {
        n = n->_M_right;
        while (n->_M_left) n = n->_M_left;
        return const_cast<N *>(n);
    }
    while (n->_M_up->_M_left != n) n = n->_M_up;             /* the root is the end's left child, so this stops there */
    return n->_M_up;
}

N *__tree_prev(const N *n) noexcept
{
    if (n->_M_left) {
        n = n->_M_left;
        while (n->_M_right) n = n->_M_right;
        return const_cast<N *>(n);
    }
    while (n->_M_up->_M_left == n) n = n->_M_up;
    return n->_M_up;
}

/* __c comes to the place of __n under __n's parent */
static inline void replace(N *n, N *c)
{
    N *up = n->_M_up;
    if (up->_M_left == n) up->_M_left = c; else up->_M_right = c;
    if (c) c->_M_up = up;
}
/* the right child goes up, n becomes its left one; and the other way round */
static void turn_left(N *n)
{
    N *c = n->_M_right;
    n->_M_right = c->_M_left;
    if (c->_M_left) c->_M_left->_M_up = n;
    replace(n, c);
    c->_M_left = n;
    n->_M_up = c;
}
static void turn_right(N *n)
{
    N *c = n->_M_left;
    n->_M_left = c->_M_right;
    if (c->_M_right) c->_M_right->_M_up = n;
    replace(n, c);
    c->_M_right = n;
    n->_M_up = c;
}

void __tree_link(N *n, N *up, bool left, N *end) noexcept
{
    n->_M_left = n->_M_right = nullptr;
    n->_M_up = up;
    n->_M_red = true;
    if (up == end) { end->_M_left = end->_M_right = end->_M_up = n; n->_M_red = false; return; }
    if (left) { up->_M_left = n; if (end->_M_right == up) end->_M_right = n; }
    else { up->_M_right = n; if (end->_M_up == up) end->_M_up = n; }

    while (n->_M_up->_M_red) {                               /* a red parent is not the root: there is a grandparent, black */
        N *p = n->_M_up, *g = p->_M_up;
        const bool at_left = g->_M_left == p;
        N *uncle = at_left ? g->_M_right : g->_M_left;
        if (uncle && uncle->_M_red) {
            p->_M_red = uncle->_M_red = false;
            g->_M_red = true;
            n = g;
            continue;
        }
        if (at_left) {
            if (p->_M_right == n) { turn_left(p); p = n; }
            turn_right(g);
        } else {
            if (p->_M_left == n) { turn_right(p); p = n; }
            turn_left(g);
        }
        p->_M_red = false;
        g->_M_red = true;
        break;
    }
    end->_M_left->_M_red = false;
}

void __tree_unlink(N *n, N *end) noexcept
{
    if (end->_M_right == n) end->_M_right = __tree_next(n);
    if (end->_M_up == n) end->_M_up = end->_M_right == end ? end : __tree_prev(n);

    N *hole, *up;                                            /* what comes to the place where a node is missing in the end; the node above it */
    bool black = !n->_M_red;                                 /* a black one is missing there */
    if (n->_M_left && n->_M_right) {                         /* the next node takes n's place: it has no left child */
        N *s = n->_M_right;
        while (s->_M_left) s = s->_M_left;
        hole = s->_M_right;
        black = !s->_M_red;
        if (s->_M_up == n) up = s;
        else {
            up = s->_M_up;
            replace(s, hole);
            s->_M_right = n->_M_right;
            s->_M_right->_M_up = s;
        }
        replace(n, s);
        s->_M_left = n->_M_left;
        s->_M_left->_M_up = s;
        s->_M_red = n->_M_red;
    } else {
        hole = n->_M_left ? n->_M_left : n->_M_right;
        up = n->_M_up;
        replace(n, hole);
    }
    if (!black) return;

    while (up != end && !(hole && hole->_M_red)) {           /* all ways through the hole have one black node too few */
        if (up->_M_left == hole) {
            N *w = up->_M_right;                             /* the sibling is there: its ways have a black node more */
            if (w->_M_red) { w->_M_red = false; up->_M_red = true; turn_left(up); w = up->_M_right; }
            const bool l = w->_M_left && w->_M_left->_M_red, r = w->_M_right && w->_M_right->_M_red;
            if (!l && !r) { w->_M_red = true; hole = up; up = up->_M_up; continue; }
            if (!r) { w->_M_left->_M_red = false; w->_M_red = true; turn_right(w); w = up->_M_right; }
            w->_M_red = up->_M_red;
            up->_M_red = false;
            w->_M_right->_M_red = false;
            turn_left(up);
        } else {
            N *w = up->_M_left;
            if (w->_M_red) { w->_M_red = false; up->_M_red = true; turn_right(up); w = up->_M_left; }
            const bool l = w->_M_left && w->_M_left->_M_red, r = w->_M_right && w->_M_right->_M_red;
            if (!l && !r) { w->_M_red = true; hole = up; up = up->_M_up; continue; }
            if (!l) { w->_M_right->_M_red = false; w->_M_red = true; turn_left(w); w = up->_M_left; }
            w->_M_red = up->_M_red;
            up->_M_red = false;
            w->_M_left->_M_red = false;
            turn_right(up);
        }
        return;
    }
    if (hole) hole->_M_red = false;
}

void __tree_steal(N *end, N *from) noexcept
{
    *end = *from;
    if (end->_M_left) end->_M_left->_M_up = end;
    else end->_M_right = end->_M_up = end;
    from->_M_left = nullptr;
    from->_M_right = from->_M_up = from;
}

}
