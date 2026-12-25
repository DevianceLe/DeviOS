/* app_int.h -- what the kit's own files share.  Not for apps: it is not in /usr/lib/appkit/include. */
#ifndef APP_INT_H
#define APP_INT_H
#include <stdint.h>
#include <stddef.h>
#include "input.h"

/* app_ui.c */
extern int app_kit_looking;                      /* 1: `appkit look` plays the steps, there is no compositor */
extern int64_t app_kit_ahead;                    /* ms the app's clock is ahead of the computer's (look) */
extern uint8_t app_kit_down[KEY_MAX], app_kit_hit[KEY_MAX];
uint64_t app_kit_ms(void);
void app_kit_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int (*app_kit_busy)(void);                /* how many texts from the internet are on their way (app_net.c), 0: nobody has ever asked for one */
extern unsigned app_kit_lists;                   /* counts what lists have sent (a double click, Enter) */
extern int app_kit_boxes[2];
struct ui_widget;
int app_kit_box(struct ui_widget *list, int row);        /* a row's box to tick: 0 none, 1 empty, 2 ticked */
void app_kit_number(struct ui_widget *field);            /* a field that just got the keyboard: a number in it is selected whole, the next digit takes its place */
/* app_gfx.c: 0, or who is told every text that is drawn (look) */
struct ui_gc;
struct font;
extern void (*app_kit_text)(struct ui_gc *g, int x, int y, int w, int h, const char *s, int n);
int app_kit_size(int px);                        /* text in another size: its number, kept in a label's flags */
const struct font *app_kit_label_font(struct ui_widget *label);
int app_kit_cut(struct ui_widget *label);        /* 1: its text is higher than the label */
/* app_kit.c */
const char *app_kit_find(const char *name);      /* the path of a file to read */
void app_kit_flush(void);                        /* writes what app_set_... kept */
/* app_png.c */
uint8_t *app_kit_png(const uint32_t *px, int stride, int w, int h, int alpha, size_t *len);

#endif
