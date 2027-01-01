/* chat.h -- DeviBuilder's conversation (dv-builder, apps/builder; the keeper links chat_net and chat_util). Chat, the
 * bubble (dv-chat.c, chat_clip.c), shared it, when it went: DeviBuilder does what it did.
 *   chat_view.c  what the conversation looks like: the messages, the input, the buttons, in two looks (Window, the default, and Terminal)
 *   chat_gui.c   the Window look's own drawing: its icons, the spinner, the diff panel
 *   chat_talk.c  the conversation: messages, the requests to the model, the answer, the saved state
 *   chat_net.c   one HTTP request at a time, never blocking, with the streamed answer
 *   chat_util.c  growing text, JSON both ways
 * The program says in its struct chatprog what is its own.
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
struct steplook;
struct pick;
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
    int  (*step)(const struct msg *m, struct steplook *o);         /* how a call's one line looks (struct steplook); 0: plain */
    void (*away)(void);                             /* Esc in an empty input while nothing goes on: the window goes out of the way */
    int  (*cmds)(struct pick *out, int max);        /* the commands: what "/" and Ctrl+P offer; returns how many */
    void (*cmd)(int id, int arg);                   /* one of them was picked */
    int  (*enter)(void);                            /* Enter in an empty input; 1: it was its own */
    void (*save)(struct sb *o);                     /* lines KEY=VALUE of its own for the state */
    int  (*load)(const char *l, int n);             /* a line of the state that chat_talk.c does not know; 1: it was its own */
    int  (*attach)(int i);                          /* the Window look's composer: the B_* of its i-th attach button (B_SCREEN ...), 0: no more */
    /* the plain look (view_plain, the Help chat): the program draws the whole window, the mouse and the wheel are its own; the keys edit `in` as always */
    void (*plain)(ui_gc *g);
    void (*plain_mouse)(int kind, int x, int y);
    void (*plain_wheel)(int dy);
    void (*sent)(void);                             /* the input goes out just now (before talk_send) */
    int  (*take)(const char *t, int n);             /* Enter with words: 1: they were the program's own (a name it asked for), nothing is sent */
};
/* a line of a list to pick from (view_pick): Ctrl+P's commands, the sessions, the models; "/" offers the commands by their key */
struct pick {
    char label[100];                                /* "New session" */
    char key[24];                                   /* "new": typed as /new; "" none */
    char hint[60];                                  /* dim at the right: a date, "tab" */
    int  id, arg;
    int  icon;                                      /* the Window look: VI_* before it, 0 none */
};
/* how the one line of a call looks, terminal-style: "-> Read main.c", "<- Changed main.c (+3 -1)", "$ Built Egg Timer" */
struct steplook {
    char glyph[8];                                  /* drawn in its own colour before the line */
    int  colour;                                    /* VC_* (below) of the glyph */
    int  verb;                                      /* so many bytes of the text are drawn bold */
    int  add, del;                                  /* lines in and out, shown as "+3 -1"; both 0: none */
    int  icon;                                      /* the Window look: VI_* (below) on its card */
    int  state;                                     /* ST_*: how its card says it went */
};
enum { ST_DONE, ST_FAILED, ST_ASKS, ST_YES };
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

/* ------------------------------------------------------------- chat_net.c (the keeper), bld_model.c (the window: one request of the session that is loaded) */
enum { NE_NONE, NE_HOST, NE_NONET, NE_NOPC, NE_REFUSED, NE_HTTP, NE_LOST, NE_EMPTY, NE_SLOW, NE_MEM };
/* path with a body: POST, else GET.  The body is taken over.  data: each SSE "data:" line, or the whole
 * answer when it is not a stream; done: once, at the end (never after net_stop). */
int  net_start(const char *host, int port, const char *path, struct sb *body,
               void (*data)(const char *p, int n), void (*done)(int err, int http));
void net_stop(void);
int  net_fd(short *events);                         /* what to poll, -1: nothing */
void net_run(void);                                 /* after every poll */
/* chat_net.c: several at once.  0 and *h its number, or NE_*; u goes to data and done.  net_end: not wanted any more, done is not called */
#define NET_MAX 8
int  net_go(const char *host, int port, const char *path, struct sb *body, void *u,
            void (*data)(void *u, const char *p, int n), void (*done)(void *u, int err, int http), int *h);
void net_end(int h);
int  net_fds(struct dv_pollfd *p, int max);         /* what to poll: so many filled */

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
    int add, del;                                   /* a file it wrote or changed: lines in and out (the sidebar's "Modified files") */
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
    int exp;                                        /* a call's line: its detail is shown under it (a failed command's: hidden) */
    /* a call that runs something (DeviBuilder, bld_steps.c): what it runs, exactly as the window shows it, and how it went.  cmd, code and ms are
     * kept in the state (cmd=, ran=), the end of its output too (out=).  Never in the log: that goes to the PC */
    struct sb cmd;                                  /* the command line; the build and its project; the program and its arguments; the file and its lines */
    struct sb tail;                                 /* while it runs: the end of what it writes, a few lines */
    uint64_t t0;                                    /* it began to run (clock_ms); 0 not yet, or it waits for a click */
    int ms;                                         /* it took so long; -1 not known */
    int code;                                       /* its exit status; CODE_NONE it has none */
    int did;                                        /* cmd is no command line but what is done to a file ("write PATH"): no "$" before it */
    /* the view's layout of it */
    struct run *runs;
    int nruns, cruns, lay_w, lay_n, h;
};
#define MAXMSG 3000                                /* in memory; older ones go to <talk>.older on the disk, never away (chat_talk.c) */
#define CODE_NONE (-100000)
void att_free(struct att *a);
extern struct msg *msgs;                            /* MAXMSG of them: the loaded talk's (talk_vars) */
extern int nmsg;
extern int talk_busy;                               /* a question is being answered */
extern int talk_sent;                               /* msgs[0 .. talk_sent - 1] went out with the last request; the owner's words after them wait */
extern uint64_t talk_since;                         /* ... since */
extern int talk_quiet;                              /* nothing of the answer has come yet (it thinks) */
extern struct sb thought;                           /* what it thinks just now, as it comes in */
extern int think_shown;                             /* the owner wants to read along; kept in the state */
int  talk_steps(void);                              /* the calls of this answer so far */
int  talk_can_join(void);                           /* the owner can write while it works */
extern int talk_eyes;                               /* does the model take pictures: 1 yes, 0 no, -1 its server does not say */
extern int talk_agent;                              /* 0 Build, 1 Plan: it only reads and proposes (kept in the state as agent=1) */
extern int talk_ctx, talk_ctx_max;                  /* tokens of the last request as the server counted them (or a guess from its size), and the model's context; 0 not known */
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
void talk_find_model(void);                         /* no model named: ask the server which one it runs (talk_found then) */
const char *talk_found(void);                       /* that name, "" not known yet */
int  talk_doing(char *out, int cap);                /* 1: what goes on now, in words */
struct msg *talk_tool(void);                        /* the call that goes on, 0: none */
void talk_tool_done(void);                          /* its res is there: on with the answer */
extern char talk_file[64];                          /* the state's name: "main", or a project's */
void talk_switch(const char *file);                 /* saves this conversation and loads that one */
void talk_reload(void);                             /* loads talk_file again, without saving what is here (its file was swapped) */
int  talk_take(int from, struct msg *out, int max); /* messages from `from` on move out, the caller's now (/undo); how many */
void talk_give(struct msg *m, int n);               /* and back at the end (/redo) */
void talk_free(struct msg *m, int n);               /* moved out, and not wanted any more */
void talk_compact(void);                            /* /compact: the model sums up the talk; that stands for it from then on */
extern struct sb talk_summary;                      /* what /compact left, in the system message; kept in the state */
extern char talk_model[96];                         /* the model the owner picked with /models, "" the server's first */
void talk_save(int shown);
int  talk_load(void);                               /* 1: the panel was up when the state was saved for an update */
void talk_vars(void (*var)(void *p, size_t n));     /* names each variable that is the talk's own (several talks side by side: apps/builder/bld_sess.c) */
void talk_close(void);                              /* its talk was saved: stop, and free it all */

/* ------------------------------------------------------------ chat_view.c */
enum { B_NONE, B_SEND, B_STOP, B_NEW, B_COPY, B_AGAIN, B_INPUT, B_MSGS, B_BAR,
       B_SCREEN, B_FILE, B_COMPUTER, B_CLIP, B_CHIP, B_UNCHIP, B_FRONT, B_BACK, B_STEP, B_OWN,        /* from B_OWN on: the program's */
       B_GOON = 100, B_FOLD, B_THINK, B_THOUGHT, B_STEPALL, B_AGENT, B_PICK, B_PICKBG, B_SLASH,
       B_MODELS, B_SEG, B_PANEL, B_CMDCOPY, B_OUTPUT, B_OVERCOPY };
/* B_CMDCOPY: "Copy command" of a step, B_OUTPUT its "Show output", B_OVERCOPY "Copy" over a text shown in place of the messages.
 * B_THINK: show or hide what it thinks now; B_THOUGHT: an older one; B_STEPALL: a call's whole detail; B_AGENT: Build / Plan; B_PICK: a line of the list
 * to pick from, B_SLASH: of what "/" offers.  The Window look: B_MODELS the model's name (the program opens the list), B_SEG Build|Plan (arg 0, 1),
 * B_PANEL the panel at the right */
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
void view_vars(void (*var)(void *p, size_t n));     /* the input is the talk's own: each session has its half-typed words */
void view_switched(void);                           /* another talk is shown now: no selection, the newest messages */
extern int view_bg;                                 /* the loaded talk is not the shown one: view_say, view_over, view_bottom do nothing */
void view_theme(void);                              /* the theme file changed? */
int  view_animating(void);
void view_say(const char *text);                    /* a line above the buttons, until the next click; "" none */
void view_over(const char *title, const struct sb *text, const struct image *pic);   /* shown in place of the messages, the text below the picture; both 0: the messages again */
const void *view_over_is(void);                     /* the picture or the text that is shown, 0: the messages */
/* Two looks.  WINDOW, the default: the toolkit's proportional font (monospace only for code, diffs and output), rounded
 * cards and real buttons, light or dark as Settings says, the talk in a reading width between the program's sidebars.  TERMINAL: one monospace
 * font on a grid of cells, always dark.  Both make their colours from the owner's accent (kernel/ui_palette.h).  Kept in <P.dir>/look.conf
 * (look=window|terminal, panel=0|1), which Settings > DeviBuilder writes too. */
enum { LOOK_WINDOW, LOOK_TERMINAL };
extern int view_look;
extern int view_plain;                              /* the Help chat (dv-builder --chat): P.plain draws everything, no commands, no Build/Plan */
void view_send(void);                               /* what Enter does: the input goes out */
void view_look_set(int look);                       /* and saved */
int  view_look_read(void);                          /* look.conf again: 1 it changed */
extern int view_panel;                              /* the Window look: the panel at the right is wanted (look.conf panel=) */
extern int view_left, view_right;                   /* the program's sidebars: so many pixels left and right of the talk (set before view_draw) */
extern int view_col_x, view_col_w;                  /* the reading column inside the talk */
extern int view_mx, view_my;                        /* the pointer, in the talk's coordinates */
const struct font *view_font(int role);             /* Terminal: every UI_FONT_* is the monospace one, bold where it was bold */
extern int view_cw, view_ch;                        /* a cell; in the Window look a spacing unit and the line height */
extern int view_bh;                                 /* a real button's height */
enum { VC_BG, VC_PANEL, VC_ELEM, VC_BORDER, VC_TEXT, VC_MUTED, VC_DIM, VC_ACCENT, VC_PLAN, VC_OK, VC_BAD, VC_WARN,
       VC_FILL, VC_ONFILL, VC_HOVER, VC_YOU, VC_COUNT };          /* FILL: the accent as a button's ground, ONFILL the words on it; YOU: the owner's bubble */
ui_color view_col(int vc);
ui_color view_agent_col(void);                      /* Build's colour or Plan's */
void view_agent_toggle(void);
int  view_spin(void);                               /* the spinner's step now */
const char *view_spinner(void);                     /* its glyph (Terminal) */
void view_spinner_at(int x, int y, int size, ui_color c);          /* drawn: the glyph in the Terminal look, dots going round in the Window look */
/* chat_gui.c: the Window look's icons, drawn in an s x s box (16 is their size), original line art */
enum { VI_NONE, VI_READ, VI_EDIT, VI_SEARCH, VI_TERMINAL, VI_PLAY, VI_LIST, VI_GEAR, VI_SHIELD, VI_CHECK, VI_CROSS, VI_PLUS, VI_SCREEN, VI_FILE,
       VI_CHIP, VI_CLIP, VI_SEND, VI_STOP, VI_CHEV_R, VI_CHEV_D, VI_CHAT, VI_APP, VI_BOLT, VI_CLOCK, VI_PANEL, VI_SPARK, VI_WARN, VI_LOGO,
       VI_FOLDER, VI_COPY, VI_GLOBE, VI_UNDO, VI_REDO, VI_COUNT };
void view_icon(int icon, int x, int y, int s, ui_color c);
void gui_spinner(ui_gc *g, int x, int y, int s, ui_color c, int step);
/* a diff or a command's output in a panel of monospace lines: "+" lines green with + in the gutter, "-" red, "@@" a heading; returns its height */
int  gui_lines(ui_gc *g, int x, int y, int w, const char *p, int n, int maxl, int clip0, int clip1, int draw);
int  gui_lines_count(const char *p, int n);
/* monospace text wrapped at w, never cut: rows from `skip` on, at most maxl (0 all), lh high each (0: the font's); returns the height drawn */
int  gui_mono(ui_gc *g, int x, int y, int w, int lh, const char *p, int n, int skip, int maxl, ui_color c, int clip0, int clip1, int draw);
int  gui_mono_rows(int w, const char *p, int n);              /* how many rows that is */
void view_round(int x, int y, int w, int h, int r, ui_color fill, ui_color frame);    /* a card; frame 0: none */
/* for chatprog.draw: */
#define VIEW_PAD 18
extern ui_gc view_gc;
extern int hot_id, hot_arg;                         /* what the pointer is over */
extern int view_top;                                /* where the messages begin: below the rows at the top */
void view_hit(int x, int y, int w, int h, int id, int arg);
void view_button(int x, int y, int w, int h, const char *label, int id, int arg, int style);   /* 0 plain, 1 accent, 2 a link; the Window look: 3 plain, its words red, 4 dim: it waits */
int  view_button_w(const char *label, int style);
void view_pick(const char *title, const struct pick *items, int n, void (*chosen)(int id, int arg));      /* a list over the talk, with a filter; Esc closes it */
int  view_picking(void);
void view_pick_anchor(int x, int y, int w);         /* the next view_pick() opens below (x, y) as a drop-down, w wide */
void view_commands(void);                           /* Ctrl+P */
void view_diff(const char *title, const struct sb *text);       /* like view_over, the text drawn as a diff (gui_lines) */
void view_output(const char *title, const struct sb *text);     /* the same for a command's output: monospace lines, Copy beside Back */

extern int want_w, want_h;                          /* the window's size, kept in the state (chat_talk.c) */
#endif
