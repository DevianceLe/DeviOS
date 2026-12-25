/* app.h -- the one header an app made in DeviOS includes.
 * The toolkit is ui.h; below are the usual C functions and a few of the kit's own.  They live in
 * libapp.a (app_rt.c), which `appkit build` links.  The guide for the model is ../guide.md. */
#ifndef APP_H
#define APP_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <limits.h>
#include "ui.h"
#include "klib.h"          /* strlen strcmp strchr strstr strlcpy memcpy ... */

/* ---------------------------------------------------------------- the kit */
/* Opens a window w x h (content) named after the app, in the middle of the screen; flags: UI_WIN_RESIZABLE or 0. */
ui_window *app_window(int w, int h, uint32_t flags, ui_handler on_event);
uint64_t app_ms(void);                                     /* milliseconds, for measuring time; app_ms() % 1000: the part of the second that time() shows */
int app_random(int n);                                     /* 0 .. n-1 */
void app_progress(ui_widget *bar, double part, double whole);   /* a progress bar: part of whole, both in the same unit */

/* What the toolkit's lists lack (when ui.h gets the same, these go). */
int  ui_list_count(ui_widget *list);                       /* how many rows it has */
const char *ui_list_text(ui_widget *list, int row);        /* a row's text, "" when there is no such row; good until the list changes */
void ui_list_remove(ui_widget *list, int row);             /* takes one row out; the rows below move up */

/* A list with boxes to tick.  A click on a box turns it and sends UI_EV_COMMAND with the list's number; ev->command.value is the row. */
int  app_tick_add(ui_widget *list, const char *text, int ticked);   /* adds a row */
int  app_ticked(ui_widget *list, int row);                 /* 1 or 0 */

/* A list that is there again at the next start: called once, right after ui_list.  It adds the rows of the last time and from then on
 * keeps every change of the rows and their ticks by itself.  How many rows it added. */
int  app_keep_list(ui_widget *list, const char *name);     /* app_keep_list(list, "todo.txt") */

/* What the app keeps between two starts (its own data folder; no paths needed). */
int  app_get_int(const char *key, int first);              /* the number kept under key; first when there is none yet */
void app_set_int(const char *key, int value);
const char *app_get_text(const char *key, const char *first);   /* the text kept under key, never 0 */
void app_set_text(const char *key, const char *value);
int app_load(const char *name, char *buf, size_t cap);     /* a whole file: the length read (0 when there is no file yet); buf always ends in 0 */
int app_save(const char *name, const char *text);          /* 0, or a negative number when it could not be written */
const char *app_file(const char *name);                    /* the full path of a file in the data folder */

/* Sounds.  They play on their own: nothing waits for them. */
void app_tone(int hz, int ms);                             /* a tone; more calls play one after the other; hz 0: a pause */
int  app_sound(const char *name);                          /* "ring.wav" of the project, or "notify" "bell" "error" "click"; 0, -1: no such file */
void app_quiet(void);                                      /* stops all that plays */

/* A game or anything that moves: step() runs fps times a second (60 at most) and the canvas is painted after it.
 * It has the keyboard as long as it runs.  fps 0 stops it. */
void app_game(ui_widget *canvas, int fps, void (*step)(void));
int  app_key(int key);                                     /* 1 while a key is down: app_key(KEY_LEFT), app_key('a') */

/* The internet, when the owner has allowed it for this app.  app_fetch gets a text from an address (https:// or http://) and returns at once; the
 * window goes on.  When it is there, or cannot be had, the window gets UI_EV_COMMAND with id: ev->command.value is 0, or negative. */
void app_fetch(ui_window *win, const char *url, int id);   /* one more with the same id takes the place of the one before */
const char *app_fetched(void);                             /* in that event: the text that came, "" when it did not */
const char *app_fetch_why(void);                           /* in that event: why not, a sentence for the owner */
char *app_url(char *out, size_t cap, const char *text);    /* what somebody typed, ready for an address ("New York" becomes New%20York); returns out */
/* One value of a JSON text by its path: "current.temperature_2m", "results[0].name", "[2].id" */
int app_json(const char *text, const char *path, char *out, size_t cap);           /* the value as text; 1, or 0: it is not there (out is "") */
double app_json_num(const char *text, const char *path, double otherwise);         /* as a number; otherwise when it is not there */
int app_json_count(const char *text, const char *path);    /* how many entries the list there has */

/* Pictures: a PNG (or JPEG, BMP, GIF) of the project or of the data folder; never 0. */
struct image *app_picture(const char *name);               /* ui_image(g, x, y, app_picture("ball.png")) */
struct image *app_new_picture(int w, int h, ui_color c);   /* an empty one to draw on */
ui_gc *app_draw_on(struct image *pic);                     /* for the drawing functions, at any time: ui_fill(app_draw_on(pic), ...) */
int app_save_picture(const char *name, const struct image *pic);    /* as a PNG into the data folder; 0 or a negative number */

/* Text in any size from 10 to 120 pixels. */
void app_text_size(ui_widget *label, int pixels);          /* a label's text: "make the numbers bigger"; the label needs that height and a fifth more */
const struct font *app_font(int pixels);                   /* for a canvas: ui_text(g, app_font(60), x, y, "12:30", -1, colour) */

/* A text of that size in the middle of a box: a card, a field of a board, a button you draw yourself. */
void app_text_in(ui_gc *g, int x, int y, int w, int h, const char *text, int pixels, ui_color c);

/* Two more shapes; both are smooth. */
void app_line(ui_gc *g, int x0, int y0, int x1, int y1, int width, ui_color c);     /* round ends */
void app_circle(ui_gc *g, int cx, int cy, int radius, ui_color c);

int app_key_(int key, const char *as);
#define app_key(key) app_key_(key, #key)                   /* it sees whether 'a' was written or KEY_A */

/* more flags for ui_label */
#define UI_LABEL_HEADING 0x10000
#define UI_LABEL_SMALL   0x20000
#define UI_LABEL_DIM     0x40000

/* ----------------------------------------------------- the usual functions */
void *malloc(size_t n);
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t n);
void  free(void *p);
char *strdup(const char *s);
char *strcpy(char *d, const char *s);
char *strcat(char *d, const char *s);
char *strncpy(char *d, const char *s, size_t n);
char *strncat(char *d, const char *s, size_t n);
char *strtok(char *s, const char *sep);
char *strtok_r(char *s, const char *sep, char **next);
size_t strspn(const char *s, const char *set);
size_t strcspn(const char *s, const char *set);
char *strpbrk(const char *s, const char *set);
int   atoi(const char *s);
long  atol(const char *s);
double atof(const char *s);
long  strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
double strtod(const char *s, char **end);
int   abs(int v);
long  labs(long v);
int   rand(void);
void  srand(unsigned seed);
#define RAND_MAX 0x7FFFFFFF
void  qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
void  exit(int code) __attribute__((noreturn));
void  abort(void) __attribute__((noreturn));
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

int isdigit(int c);
int isxdigit(int c);
int isalpha(int c);
int isalnum(int c);
int isspace(int c);
int isupper(int c);
int islower(int c);
int isprint(int c);
int ispunct(int c);
int toupper(int c);
int tolower(int c);

/* printf: %d %i %u %x %X %o %c %s %p %f %g %e %%, flags, width, precision, h l ll z */
typedef struct app_stream FILE;
extern FILE *const stdin, *const stdout, *const stderr;
#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
int printf(const char *fmt, ...);                          /* shown in DeviBuilder, not on the screen */
int puts(const char *s);
int putchar(int c);
int snprintf(char *buf, size_t cap, const char *fmt, ...);
int sprintf(char *buf, const char *fmt, ...);
int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap);
int sscanf(const char *s, const char *fmt, ...);           /* %d %i %u %x %ld %s %c %f %lf %[..], widths, * */
FILE *fopen(const char *path, const char *mode);           /* "r" "w" "a"; a plain name lies in the data folder */
int   fclose(FILE *f);
char *fgets(char *buf, int cap, FILE *f);
int   fgetc(FILE *f);
int   fputs(const char *s, FILE *f);
int   fputc(int c, FILE *f);
int   fprintf(FILE *f, const char *fmt, ...);
size_t fread(void *p, size_t size, size_t n, FILE *f);
size_t fwrite(const void *p, size_t size, size_t n, FILE *f);
int   fseek(FILE *f, long off, int whence);
long  ftell(FILE *f);
int   feof(FILE *f);
int   fflush(FILE *f);
int   remove(const char *path);
int   rename(const char *from, const char *to);
#define getc fgetc
#define putc fputc

typedef long time_t;
typedef long clock_t;
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
time_t time(time_t *t);
struct tm *localtime(const time_t *t);                     /* tm_mon 0-11, tm_year since 1900; 0: now */
struct tm *gmtime(const time_t *t);
time_t mktime(struct tm *tm);                              /* local time; days and months past the end count on */
double difftime(time_t a, time_t b);
clock_t clock(void);
#define CLOCKS_PER_SEC 1000000
size_t strftime(char *buf, size_t cap, const char *fmt, const struct tm *tm);

#define M_PI 3.14159265358979323846
#define M_E  2.71828182845904523536
double sqrt(double x);
double fabs(double x);
double floor(double x);
double ceil(double x);
double round(double x);
double trunc(double x);
double fmod(double x, double y);
double sin(double x);
double cos(double x);
double tan(double x);
double asin(double x);
double acos(double x);
double atan(double x);
double atan2(double y, double x);
double exp(double x);
double log(double x);
double log10(double x);
double pow(double x, double y);
double hypot(double x, double y);
#define sqrtf(x)  ((float)sqrt(x))
#define fabsf(x)  ((float)fabs(x))
#define floorf(x) ((float)floor(x))
#define ceilf(x)  ((float)ceil(x))
#define roundf(x) ((float)round(x))
#define sinf(x)   ((float)sin(x))
#define cosf(x)   ((float)cos(x))
#define powf(x, y) ((float)pow(x, y))
#define fmodf(x, y) ((float)fmod(x, y))
#define atan2f(y, x) ((float)atan2(y, x))

#endif
