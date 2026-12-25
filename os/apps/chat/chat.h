/* chat.h -- what two programs share: Chat (dv-chat, the bubble) and DeviBuilder (dv-builder, apps/builder):
 *   chat_view.c  what the conversation looks like: the messages, the input, the buttons
 *   chat_talk.c  the conversation: messages, the requests to the model, the answer, the saved state
 *   chat_net.c   one HTTP request at a time, never blocking, with the streamed answer
 *   chat_util.c  growing text, JSON both ways
 * Each program says in its struct chatprog what is different.  Only in Chat:
 *   dv-chat.c    the session device (the bubble, the panel's window), input, the main loop
 *   chat_clip.c  the clipboard, for a panel that never has the Wayland focus
 * Everything runs on one thread; nothing here waits for the network. */
#ifndef CHAT_H
#define CHAT_H
#include <stdint.h>
#include <stddef.h>
#include "ui_priv.h"
#include "dvsys.h"

/* ------------------------------------------------------------ what each program brings */
struct sb;
struct att;
struct msg;
struct look;
enum { WD_HEAD, WD_HELLO, WD_HELLO2, WD_HELLO3, WD_HINT };      /* the line at the top; the empty window; the empty input */
struct chatprog {
    const char *tag;                                /* its name in the log */
    const char *dir;                                /* where its state is kept */
    const char *(*words)(int which);                /* WD_*; 0: nothing there */
    void (*about)(struct sb *o);                    /* the system message */
    /* the rest may be 0 */
    const char *(*tools)(void);                     /* the request's "tools" */
    int  (*most)(void);                             /* how many calls one answer may make, not counting those that brought nothing */
    int  (*tools_run)(struct msg *m);               /* m->lk: fills res, and m's own text; 1: goes on, talk_tool_done() ends it */
    void (*tools_end)(struct look *k, int row);     /* after every call: its answer is there; row: with it, so many in a row brought nothing (if look.vain) */
    int  (*tools_fold)(const char *line);           /* 1: this small line is a lookup, 2: a call that came to nothing; many in a row are shown as one */
    void (*tools_stop)(void);                       /* the call that goes on is not wanted any more */
    int  (*doing)(const char *name, const char *args, int n, char *out, int cap);      /* 1: in words, what is on its way */
    void (*now)(struct sb *o);                      /* goes along with the newest question: how things stand */
    const char *(*question)(const struct att *a);   /* what is asked when something is sent without words */
    void (*forget)(void);                           /* the picture of the screen is sent or taken away */
    int  (*head)(int y);                            /* rows below the line at the top; returns their bottom */
    int  (*hello)(int y, int w, int draw);          /* below the words of the empty window; returns its height */
    int  (*draw)(int bottom);                       /* what stands above the input; returns its top */
    void (*side)(void);                             /* what stands left of the talk (x < 0) */
    int  (*press)(int id, int arg);                 /* a button of its own; 1: it was one */
    int  (*wheel)(int dy);                          /* 1: it was over something of its own */
    uint32_t (*colour)(int id);                     /* a button's own colour, 0: the desktop's */
    const char *(*model)(void);                     /* the model's name, "" none: this program does not read chat.conf */
    const char *(*net_why)(int err);                /* a sentence of its own about NE_*, or 0 */
};
extern const struct chatprog P;

/* ------------------------------------------------------------ chat_util.c */
struct sb { char *p; int n, cap, bad; };            /* p is NUL-terminated once anything was put */
void sb_put(struct sb *s, const char *d, int n);    /* n < 0: up to the NUL */
void sb_fmt(struct sb *s, const char *fmt, ...);
void sb_json(struct sb *s, const char *d, int n);   /* escaped, bytes that are no UTF-8 replaced; no quotes */
void sb_free(struct sb *s);
const char *js_skip(const char *p, const char *e);                     /* past the value at p; 0: broken */
const char *js_get(const char *p, const char *e, const char *key);     /* an object's member, or 0 */
const char *js_at(const char *p, const char *e, int i);                /* an array's element, or 0 */
int  js_str(const char *p, const char *e, struct sb *out);             /* appends the string at p; 0, -1: not one */
long js_int(const char *p, const char *e, long dflt);

/* ------------------------------------------------------------- chat_net.c */
enum { NE_NONE, NE_HOST, NE_NONET, NE_NOPC, NE_REFUSED, NE_HTTP, NE_LOST, NE_EMPTY, NE_SLOW, NE_MEM };
/* path with a body: POST, else GET.  The body is taken over.  data: each SSE "data:" line, or the whole
 * answer when it is not a stream; done: once, at the end (never after net_stop). */
int  net_start(const char *host, int port, const char *path, struct sb *body,
               void (*data)(const char *p, int n), void (*done)(int err, int http));
void net_stop(void);
int  net_fd(short *events);                         /* what to poll, -1: nothing */
void net_run(void);                                 /* after every poll */

/* ------------------------------------------------------------ chat_talk.c */
enum { W_YOU, W_CHAT, W_NOTE, W_LOOK };             /* W_LOOK: something was looked up */
struct run { int x, y, w, h, off, n; uint8_t font, kind; };
/* something that goes along with a question (DeviBuilder; old states of Chat).  Only its name is kept on disk. */
enum { A_GONE, A_TEXT, A_PIC };
struct att {
    int kind;
    char name[80], about[64];                       /* "This screen", "picture, 1920 x 1080, 812 KB" */
    struct sb data;                                 /* the text, or a picture's data: URL */
    struct image pic;                               /* a picture for the panel, until it is sent */
    int screen;                                     /* 1 the whole screen, 2 its front window */
};
#define MAXATT 4
struct look {                                       /* a call of the model's, until a restart */
    char name[40];
    struct sb args, res;
    int round;                                      /* 0: a line of the program's own; the model does not get it */
    struct sb show;                                 /* what a click on its line shows, */
    char title[100];
    int vain, again, broken, own;                   /* it brought nothing; it was a repeat; its arguments could not be read; so much of res is its own answer */
    uint64_t at;                                    /* when it was made */
    struct att *pic;                                /* under these pictures' last one; they go to a model that sees */
    int npic;
};
struct msg {
    int who;
    struct sb t;
    struct look *lk;
    struct att *att;
    int natt;
    int busy;                                       /* the answer is still coming */
    int open;                                       /* the first of many lookups in a row: they are all shown */
    struct msg *th;                                 /* what the model thought before it (only its text is used); not kept over a restart */
    int th_s, th_open;                              /* for how many seconds; the owner has opened it */
    /* the view's layout of it */
    struct run *runs;
    int nruns, cruns, lay_w, lay_n, h;
};
#define MAXMSG 400
void att_free(struct att *a);
extern struct msg msgs[MAXMSG];
extern int nmsg;
extern int talk_busy;                               /* a question is being answered */
extern uint64_t talk_since;                         /* ... since */
extern int talk_quiet;                              /* nothing of the answer has come yet (it thinks) */
extern struct sb thought;                           /* what it thinks just now, as it comes in */
extern int think_shown;                             /* the owner wants to read along; kept in the state */
int  talk_steps(void);                              /* the calls of this answer so far */
int  talk_can_join(void);                           /* the owner can write while it works */
extern int talk_eyes;                               /* does the model take pictures: 1 yes, 0 no, -1 its server does not say */
struct msg *msg_add(int who, const char *text, int n);
void talk_send(const char *text, int n);             /* with what is in pend[] */
extern struct att pend[MAXATT];
extern int npend;
struct att *pend_add(const char *name);             /* 0: there are four already */
void pend_drop(int i);
void talk_stop(void);
void talk_again(void);                              /* the last question once more */
int  talk_can_again(void);
void talk_go_on(void);                              /* it stopped at its number of calls: on from there */
int  talk_can_go_on(void);
void talk_new(void);
int  talk_doing(char *out, int cap);                /* 1: what goes on now, in words */
struct msg *talk_tool(void);                        /* the call that goes on, 0: none */
void talk_tool_done(void);                          /* its res is there: on with the answer */
extern char talk_file[64];                          /* the state's name: "main", or a project's */
void talk_switch(const char *file);                 /* saves this conversation and loads that one */
void talk_save(int shown);
int  talk_load(void);                               /* 1: the panel was up when the state was saved for an update */

/* ------------------------------------------------------------ chat_view.c */
enum { B_NONE, B_SEND, B_STOP, B_NEW, B_COPY, B_AGAIN, B_INPUT, B_MSGS, B_BAR,
       B_SCREEN, B_FILE, B_COMPUTER, B_CLIP, B_CHIP, B_UNCHIP, B_FRONT, B_BACK, B_STEP, B_OWN,        /* from B_OWN on: the program's */
       B_GOON = 100, B_FOLD, B_THINK, B_THOUGHT };           /* B_THINK: show or hide what it thinks now; B_THOUGHT: an older one */
extern int win_w, win_h;
extern int view_dirty;
extern struct sb in;                                /* the input's text */
extern int in_car, in_sel;                          /* the caret and the other end of the selection */
extern int win_focus_on;
void view_init(void);
void view_draw(ui_gc *g);                           /* win_w x win_h from the gc's origin */
void view_mouse(int kind, int x, int y, int button, int clicks, int mods);   /* kind: 1 down 2 up 3 move 4 leave */
void view_wheel(int x, int y, int dy);
void view_key(uint32_t code, uint32_t mods, uint32_t ch);
void view_bottom(void);                             /* follow the newest message */
void view_theme(void);                              /* the theme file changed? */
int  view_animating(void);
void view_say(const char *text);                    /* a line above the buttons, until the next click; "" none */
void view_over(const char *title, const struct sb *text, const struct image *pic);   /* shown in place of the messages, the text below the picture; both 0: the messages again */
const void *view_over_is(void);                     /* the picture or the text that is shown, 0: the messages */
/* for chatprog.draw: */
#define VIEW_PAD 14
extern ui_gc view_gc;
extern int hot_id, hot_arg;                         /* what the pointer is over */
extern int view_top;                                /* where the messages begin: below the rows at the top */
void view_hit(int x, int y, int w, int h, int id, int arg);
void view_button(int x, int y, int w, int h, const char *label, int id, int arg, int style);   /* 0 plain, 1 accent, 2 a link */
int  view_button_w(const char *label, int style);

/* ----------------------------------------------------------- chat_clip.c: the clipboard shared with other programs */
struct dv_pollfd;
#define CLIP_FDS 5
void clip_connect(void);                            /* when it is not connected: at the start and when the panel opens */
int  clip_fds(struct dv_pollfd *p);                 /* fills up to CLIP_FDS */
void clip_run(const struct dv_pollfd *p, int n);
void clip_flush(void);

extern int want_w, want_h;                          /* the window's size, kept in the state (chat_talk.c) */
#endif
