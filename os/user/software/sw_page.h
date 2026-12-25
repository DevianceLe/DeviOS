/* sw_page.h -- a page of the Software window (three of them: Updates, Programs, History).
 *
 * The window (sw_window.c) owns the tabs, the size, the timer and the title.  It asks the page on show to place
 * itself, to draw and to take events.  A page makes its widgets once, hidden, and shows them in show().
 * Every page fits a window of any size from SW_MIN_W x SW_MIN_H up: text wraps, lists grow, nothing is cut off with
 * "..." that the user needs to read.  Words are plain English: no codes, no file names, no addresses.
 *
 * Command and widget ids: Updates 100-199, Programs 200-299, History 300-399, the window 1-99. */
#ifndef SW_PAGE_H
#define SW_PAGE_H
#include "ui.h"

#define SW_MIN_W 640
#define SW_MIN_H 460

struct sw_page {
    const char *id, *title;                       /* "programs", "Programs"; `dv-software ID` opens it */
    void (*make)(ui_window *w);                   /* once: its widgets, hidden */
    void (*place)(struct ui_rect r);              /* its area (window coordinates), at the start and after each resize */
    void (*show)(int on, const char *arg);        /* on show or not; arg: where to go in it (a program's id, "check", ...), or 0 */
    void (*paint)(ui_gc *g, struct ui_rect r);
    int  (*event)(const struct ui_event *ev);     /* 1: it was for this page */
    void (*tick)(void);                           /* every 250 ms while on show, every 2 s while not */
    int  (*badge)(void);                          /* a number beside its tab, 0: none; may be 0 */
};
extern const struct sw_page page_updates, page_programs, page_history;

extern ui_window *sw_win;
void sw_win_go(const char *page, const char *arg);     /* from one page to another */
void sw_win_badges(void);                              /* a badge may have changed */
#endif
