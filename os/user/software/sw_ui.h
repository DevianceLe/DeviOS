/* sw_ui.h -- what the pages of Software are drawn with (sw_ui.c).
 *
 * A form is one scrolling column of cards, the sister of Settings' form (user/settings/set_form.c): the same rows with
 * the same names, and a few more.  A page says its rows in build(), again at every form_refresh(); the new rows are
 * compared with the ones on the screen and only a changed form is painted, so refresh as often as you like.  What the
 * user does comes to event().  A page can have several forms (a list, and one thing of it) and its own widgets beside
 * them.  Everything wraps; only names in a list are cut with "...", at the smallest size.
 *
 *     static struct form *f;
 *     static void build(void) { f_head("Your programs"); f_item(1, 0, icon, "GIMP", "3.0.2 is here, 3.0.4 is new", "12 MB", "Update", 0, 0); }
 *     static void event(int id, int arg, int v) { ... }
 *     make():  f = form_new(w, "programs", build, event);
 *     place(): form_place(f, r);      show(): form_show(f, on);      tick(): form_refresh(f);
 *
 * Mouse and keyboard work alike: Tab and Shift+Tab go through what can be pressed, Up and Down through the rows, Left and
 * Right through a row's buttons or choices, Space and Enter press, Page Up/Down, Home and End scroll.
 * With software.marks=1 on the kernel's command line every part that can be pressed is in the log, for tests:
 * "software: at <form> <id>.<arg>.<v> x,y,w,h <value>" (window coordinates). */
#ifndef SW_UI_H
#define SW_UI_H
#include <stdint.h>
#include <stddef.h>
#include "ui.h"
#include "klib.h"
#include "debug.h"
#include "buildnum.h"          /* point releases: Build 289.1 */
#include "clock.h"
#include "update.h"

struct form;
struct form *form_new(ui_window *w, const char *name, void (*build)(void), void (*event)(int id, int arg, int v));
void form_place(struct form *f, struct ui_rect r);
void form_show(struct form *f, int on);                 /* a hidden form costs nothing */
void form_refresh(struct form *f);                      /* build again, paint what changed */
void form_top(struct form *f);                          /* scroll to its top */
void form_find(struct form *f, int id, int arg);        /* bring that row into view and mark it */
void form_focus(struct form *f);                        /* the keyboard goes to it */
void form_choose(struct form *f, int id);               /* Enter presses this row's first button from now on (no ring, no scrolling); 0: nothing */
void form_choose_second(struct form *f, int id);        /* its second one: the harmless one beside a button that no key may press by chance */
int  form_chosen(const struct form *f, int id);         /* which of this row's buttons Enter presses, from 0; -1: none of them */
int  form_ring(const struct form *f);                   /* the ring is on the screen: somebody uses the keyboard here */
int  form_key(struct form *f, const struct input_key *k);   /* a key typed elsewhere (Down in a search field): 1 used */
void form_max_width(struct form *f, int w);             /* the column's; 800 when nothing is said */
int  form_event(const struct ui_event *ev);             /* sw_window.c hands COMMAND and TIMER events here first */

/* ---- rows: only from build() ---- */
void f_head(const char *text);                          /* a heading; the next row starts a new card */
void f_gap(void);                                       /* a new card without a heading */
void f_note(const char *text);                          /* small dim words between two cards */
void f_state(int id, const char *label, const char *value);                     /* shown, not changed here */
void f_switch(int id, int arg, const char *label, const char *note, int on);    /* event v = 1 on, 0 off */
void f_choice(int id, int arg, const char *label, const char *note, const char *const *opts, int n, int sel);   /* v = which; at most 24; opts must stay */
void f_button(int id, int arg, const char *label, const char *note, const char *button);                          /* v = 0 */
/* a thing of a list: a picture (UI_ICON_*, ui_app_icon_id(), -PIC_OK and the like for a small round one, or 0), its name,
 * what is known of it, a word at the right, up to two buttons (v = 0, 1).  With press set, or f_open() after it, the row
 * itself can be pressed: v = 0 without a button, v = 2 beside buttons (then f_off and f_busy are about the buttons only) */
void f_item(int id, int arg, int icon, const char *name, const char *note, const char *right, const char *b1, const char *b2, int press);
void f_progress(const char *label, const char *right, int permille, const char *note);    /* -1: it moves */
void f_chips(int id, const char *const *names, int n, int sel);     /* one of a few, side by side (a filter); v = which; at most 8 */
void f_text(const char *text);                          /* text in a card */
void f_dot(const char *text);                           /* the same with a dot before it: one of several */
void f_sub(const char *text);                           /* a small heading inside a card */

/* ---- the row just made ---- */
void f_busy(const char *text);                          /* instead of its buttons: "Installing"; 0: nothing */
void f_off(int on);                                     /* can't be pressed now */
void f_open(int open);                                  /* the row opens (1: is open) what follows: an arrow, press = v 0 */
void f_run(int permille);                               /* a thin bar below its words: how far it is; -1: it moves */
void f_tone(int tone);                                  /* its right word or value */
enum { TONE_DIM, TONE_GOOD, TONE_WARN, TONE_BAD, TONE_ACCENT };

/* ---- the top of a page: a picture, one line, a sentence, one main button (and one more below it) ----
 * The buttons keep their place whatever the words are. */
enum { PIC_ICON, PIC_OK, PIC_NEW, PIC_LOOK, PIC_DOWN, PIC_WORK, PIC_RESTART, PIC_COUNT, PIC_WAIT, PIC_PAUSE, PIC_AWAY,
       PIC_WARN, PIC_BAD, PIC_NET, PIC_BACK };
struct hero {
    int pic, icon;                                      /* PIC_ICON: icon (as f_item's) */
    const char *title, *text;
    const char *b1, *b2;                                /* 0: none; event v = 0, 1 */
    int plain;                                          /* the main button without the accent colour (Cancel) */
    int off1, off2;
    int bar;                                            /* BAR_NONE, 0..1000, -1: it moves */
    const char *left, *right;                           /* below the bar */
    int secs, of;                                       /* PIC_COUNT: the seconds left, of how many */
};
#define BAR_NONE (-2)
void f_hero(int id, const struct hero *h);

/* ---- words ---- */
void sw_size(uint64_t bytes, char *out, size_t cap);                    /* "10 KB", "57.8 MB" */
void sw_time(int64_t t, char *out, size_t cap);                         /* "2:12 PM" */
void sw_when(int64_t t, char *out, size_t cap);                         /* "Today, 2:12 PM", "Dec 15, 11:40 PM" */
void sw_when_in(int64_t t, char *out, size_t cap);                      /* inside a sentence: "today at 2:12 PM", "on December 15" */
const char *sw_bname(char *out, size_t cap, const char *id, int number);    /* "Build 255"; "a build without a number" */
const char *sw_cap(char *s);                                            /* its first letter large */
void sw_join(const char *list, char *out, size_t cap);                  /* "a\x1f" "b\x1f" "c" as "a, b and c" */
/* what is new in a build, every note in full, one a line (kmalloc'd; n: how many); 0: nothing is known */
char *sw_notes(const char *build, int *n);

/* ---- one status for all pages, read once a tick by the window ---- */
extern struct upd_status sw_st;
int  sw_busy(void);                                     /* an update, a download, an installation or a look runs */
int  sw_pkg_icon(const char *name);                     /* the picture of a part of DeviOS, by its package's name */
void sw_pkg_human(const char *name, char *out, size_t cap);     /* and its name in plain words */

void sw_status(void);                                   /* sw_st anew */
void sw_look(void);                                     /* asks the updater to look for a new build, one look at a time */
void sw_auto_set(int on);                               /* the automatic mode: on the screen at once, in update.conf in a moment */

/* one question; the answer comes to fn when it is yes (sw_window.c) */
void sw_ask(const char *title, const char *text, const char *yes, void (*fn)(int arg), int arg);      /* only the newest question's answer counts */
void sw_tell(const char *title, const char *text);
#endif
