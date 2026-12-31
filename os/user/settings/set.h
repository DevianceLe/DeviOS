/* set.h -- Settings, DeviOS's control panel (dv-settings, package app-settings).
 *
 *   settings.c   the window: the pages at the side, the search, `dv-settings [PAGE]`, the "keep this?" bar
 *   set_form.c   the form a page is drawn with (one canvas: headings, switches, choices, sliders, buttons)
 *   set_lib.c    files, "key=value" settings, other programs, small dialogs
 *   pg_*.c       the pages (pg_displays.c: several monitors, Settings > Displays); pg_ext.c the pages other packages bring (/usr/share/settings/<id>.page)
 *
 * A page is a function that says its rows (build), run again every second and after every change, so a row always
 * shows what the system has now, whoever changed it; and a function that gets what the user did (event).  Settings
 * keeps no value of its own: each one lives with the service that uses it.
 *
 * Markers (never a network's name): "settings: open <page>", "settings: page <page>", "settings: <what> <value>";
 * with settings.marks=1 also "settings: at <page> <id>.<arg>.<part> x,y,w,h <value>" (window coordinates). */
#ifndef SET_H
#define SET_H
#include <stdint.h>
#include <stddef.h>
#include "ui.h"
#include "ui_priv.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

/* ------------------------------------------------------------ the pages */
#define SET_SIDE 232                            /* the width of the list of pages */
struct page {
    const char *id, *name;
    int icon;                                   /* G_*: the small drawing at the side */
    const char *words;                          /* more names `dv-settings NAME` and the search know, blank separated */
    void (*build)(void);
    void (*event)(int id, int arg, int v);
    void (*enter)(int on);                      /* opened (1), left (0); may be 0 */
    int (*raw)(const struct ui_event *ev);      /* a page of widgets made in enter() instead of the form: the window's events first; else 0 */
};
enum { G_LOOK, G_SCREEN, G_SOUND, G_NET, G_POWER, G_INPUT, G_CLOCK, G_LOCK, G_PROGS, G_UPDATE, G_DISK, G_CHIP, G_REMOTE,
       G_RECOVER, G_DEV, G_INFO, G_USERS, G_PRINT, G_EXT };
void glyph(ui_gc *g, int icon, int x, int y, ui_color c);      /* 20 x 20 */

extern const struct page pg_look, pg_display, pg_displays, pg_sound, pg_net, pg_power, pg_input, pg_time, pg_accounts, pg_programs, pg_updates, pg_storage,
                         pg_devices, pg_printers, pg_recovery, pg_dev, pg_about;
/* what the search finds beside the page's names: "page\0id\0what it is\0more words" */
struct sfind { const char *page; int id; const char *text, *words; };

/* ------------------------------------------------------------ the form (set_form.c) */
void f_head(const char *text);                                                  /* starts a new card */
void f_note(const char *text);                                                  /* plain words under a card */
void f_state(int id, const char *label, const char *value);                     /* shown, not changed here */
void f_switch(int id, int arg, const char *label, const char *note, int on);    /* event v = 1 on, 0 off */
void f_choice(int id, int arg, const char *label, const char *note, const char *const *opts, int n, int sel);   /* v = which */
void f_slider(int id, int arg, const char *label, const char *note, int min, int max, int v, const char *unit);  /* v = value */
void f_button(int id, int arg, const char *label, const char *note, const char *button);                          /* v = 0 */
void f_colors(int id, const char *label, const uint32_t *rgb, const char *const *names, int n, int sel);          /* v = which */
void f_pictures(int id, const char *const *names, const struct image *imgs, int n, int sel);                      /* v = which */
/* a thing of a list: a picture (UI_ICON_* or 0), its name, what is known of it, up to two buttons (v = 0, 1);
 * without a button the row itself can be pressed when press is set (v = 0) */
void f_item(int id, int arg, int icon, const char *name, const char *note, const char *right, const char *b1, const char *b2, int press);
void f_pic(const struct image *img);                                            /* the last row: this round picture at its left (40 x 40) */
void f_bar(const char *label, const char *note, int permille);                  /* how full something is */
/* a drawing of the page's own, the whole width of a card, h high: paint gets its rectangle (canvas coordinates), mouse
 * gets 0 down, 1 move (held), 2 up with the point; sig changes when the drawing does (the form paints it again) */
struct f_drawn { void (*paint)(ui_gc *g, struct ui_rect a); void (*mouse)(int what, int x, int y, struct ui_rect a); };
void f_draw(int id, int h, const struct f_drawn *d, int sig);
void f_busy(int on);                                                            /* the last row: it is being worked on */
void f_late(void);                                                              /* the last slider counts when it is let go */
void f_off(int on);                                                             /* the last row can't be changed now */

ui_widget *form_new(ui_window *w, int x, int y, int cw, int ch);
void form_page(const struct page *p);                                           /* show p from its top */
void form_refresh(void);                                                        /* build again, paint what changed */
void form_show(int id);                                                         /* bring the row into view and mark it */
void form_repaint(void);                                                        /* a picture came */
int  form_busy_mouse(void);                                                     /* a slider is held: do not rebuild */
void form_menu(int command);                                                    /* a choice's menu answered */
#define CMD_MENU 5000

/* ------------------------------------------------------------ the window (settings.c) */
extern ui_window *set_win;
extern int set_marks;
void set_open(const char *page);
/* the change just made can cut the user off: ask, and undo it after 15 s without a "Keep" */
void set_keep(const char *what, void (*undo)(void), void (*keep)(void));
void set_keep_left(int seconds);                /* the service counts itself (dv-netd): show its count, 0 = over */
int  set_find(const char *q, int i, char *text, size_t cap, char *page, size_t pcap, int *id);    /* the i-th hit */

/* ------------------------------------------------------------ helpers (set_lib.c) */
char *rd(const char *path, size_t max);                         /* a file's text (kmfree it), 0 when there is none */
int  wr(const char *path, const char *text);                    /* write one command or value to a /proc or /dev file */
int  save(const char *path, const char *text, int mode);        /* a settings file: another name, then renamed */
int  field(const char *t, const char *key, char *out, size_t cap);      /* "key value" at a line's start: 1 found */
int  conf(const char *path, const char *key, char *out, size_t cap);    /* "key=value" in a file */
int  conf_set(const char *path, const char *key, const char *value);    /* the other lines stay; 0 removes the key */
long conf_n(const char *path, const char *key, long dflt);
int  exists(const char *path);
#define NAME_CONF "/etc/hostname"
void name_get(char *out, size_t cap);                           /* the computer's name, "devios" when there is none */
void name_ask(void);                                            /* the box that changes it */
void cmd_say(const char *what, int rc);                         /* "settings: <what>" in the log, a message when rc < 0 */
int  devctl(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  dc_field(const char *key, char *out, size_t cap);          /* /proc/devctl */
long dc_n(const char *key, long dflt);
void size_text(uint64_t bytes, char *b, size_t cap);            /* "12.3 GB" */
void say_error(const char *what, int err);

/* another program, off the window's thread; done runs on it */
struct job {
    char argv[10][200];
    int argc, rc, arg;                                          /* rc: exit status, 128 + signal, or -errno */
    char *out;                                                  /* what it printed (at most 256 KB) */
    size_t n;
    void (*work)(struct job *);                                 /* instead of a program */
    void (*done)(struct job *);
};
int  job_run(void (*done)(struct job *), int arg, const char *a0, const char *a1, const char *a2, const char *a3, const char *a4);
int  job_work(void (*work)(struct job *), void (*done)(struct job *), int arg);
int  start_program(const char *const *av);                      /* on its own; its pid or -errno */
int  run_wait(struct job *j);                                   /* on a job's thread */

/* questions; the answer comes to fn on the window's thread */
void ask(const char *title, const char *text, const char *yes, void (*fn)(int arg), int arg);
void ask_text(const char *title, const char *prompt, const char *initial, int secret, void (*fn)(const char *text, int arg), int arg);
void pick(const char *title, const char *const *items, int n, int sel, void (*fn)(int which, int arg), int arg);
/* a file to open; nothing of its folder or name goes to the log (UI_FD_PRIVATE) */
void ask_file(const char *title, const char *start, const char *filter, void (*fn)(const char *path, int arg), int arg);
int  lib_command(const struct ui_event *ev);                    /* settings.c hands COMMANDs here first */
#define CMD_ASK 5100
#define CMD_FILE 5101
#endif
