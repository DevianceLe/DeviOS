/* builder.h -- DeviBuilder's window: which file does what.
 *
 * DeviBuilder is two programs (docs/keeper.md).  This one is the WINDOW: the talk, the projects at the left, what the model is told and which
 * tools it has.  It runs behind the fence (unless the owner switched "Run DeviBuilder outside the fence" on, docs/keeper.md) and does nothing to the computer by itself.  Everything that needs a right it asks of the other
 * program, the KEEPER, with a message (apps/keeper/keeper.h): files of a project, building, starting, looking things up, the cards with Yes and No.
 * Nothing here waits: ask_keeper() sends the question and names the function that gets the answer later.
 *
 *   the window       dv-builder.c    the window itself, mouse and keys, the timer; hides and ends when the keeper says so
 *                    bld_looks.c     HOW IT LOOKS AND WHAT IT SAYS: the colours of the buttons, the greeting, the words in the empty window
 *                    bld_view.c      what stands above the input: the buttons, the chips, "waiting for your click"; the ideas of the empty window
 *                    bld_side.c      the Terminal look's sidebar at the right (title, context, files, sessions), and the row of buttons over the talk
 *                    bld_gui.c       the Window look's: the sidebar at the left (projects, sessions, Full mode, fence), the bar at the top (title,
 *                                    model, Build|Plan), the panel at the right (context, to-do, changes with their diffs, files)
 *                    bld_steps.c     how a call's one line looks: "-> Read main.c", "<- Changed main.c +3 -1"
 *                    bld_cmds.c      the commands of "/" and Ctrl+P, the sessions, the models, help
 *                    bld_undo.c      /undo and /redo: the last request and the files it wrote
 *                    bld_todo.c      the model's to-do list (the tool todo_write), shown in the sidebar
 *                    bld_chview.c    the same two for the project DeviOS: the owner's changes and their states
 *   the keeper       bld_link.c      questions to the keeper and their answers
 *                    bld_model.c     the language model, through the keeper
 *                    bld_self.c      a stand-in for the keeper when this window is looked at off screen
 *                    bld_ask.c       everything the owner has to click for: a new app, Start, the internet, actions
 *                    bld_attach.c    what goes along with a question: the screen, a file, this computer, the clipboard
 *   what the model   bld_about.c     what it is told: how to make apps
 *   gets             bld_aboutos.c   what it is told in the project DeviOS: how to change DeviOS
 *                    bld_spec.c      the list of its tools, with their arguments
 *                    bld_tools.c     a tool's name -> the function that does it
 *                    bld_calls.c     every call goes through here: is something missing, was it asked already, does it search in vain
 *   its tools        bld_lookup.c    lookups about the computer: they only read
 *                    bld_files.c     write_source, edit_source, read_source, search_source
 *                    bld_build.c     build, go_back, kit_lookup, and what is told after a build
 *                    bld_run.c       start_app, stop_app, app_output: the running app
 *                    bld_look.c      look_at_app: the steps, and what the model reads afterwards;  bld_letters.c  a picture as letters
 *                    bld_fence.c     what "the fence refused" means, in words
 *   the sessions     bld_sess.c      several talks side by side: each one's variables, the row of tabs, who may write which file
 *   the projects     bld_proj.c      which there are, which one is open
 *                    bld_osbuild.c   building DeviOS's parts, and how far it is
 *                    bld_changes.c   the project DeviOS: the changes, offering one, taking one back, bringing them over after an update
 *
 * HOW TO ADD A TOOL: its description in bld_spec.c, a line in the table of bld_tools.c, the function in the file it fits in.
 * HOW TO ADD A BUTTON: a new B_ name below, view_button(...) where it is drawn, what it does in side_press() or tools_press(). */
#ifndef BUILDER_H
#define BUILDER_H
#include "chat.h"
#include "keeper.h"

/* ------------------------------------------------------------ bld_sess.c: several sessions side by side, each with its own talk and project */
#define SESS_OPEN 8
typedef void (*varfn)(void *p, size_t n);
#define SV(x) v(&(x), sizeof (x))                       /* in a file's X_vars(v): this variable is each session's own */
extern int sess_now, sess_shown;                        /* the session whose variables are loaded; the one on the screen */
void sess_init(void);                                   /* before anything else */
void sess_use(int i);                                   /* its variables are loaded now */
void sess_show(int i);
int  sess_add(const char *id, const char *talk);        /* a new one for project id, shown; talk 0: a new talk file.  -1: eight are open */
void sess_close(int i);
int  sess_on(int i);
int  sess_busy(int i);
int  sess_count_open(void);
int  sess_working(void);                                /* sessions that work or wait for a card */
int  sess_with_talk(const char *talk);                  /* another open session that has this talk, -1 none */
int  talk_proj(const char *talk, char id[40]);          /* "project-ID~2": ID; "main": "".  0: no talk file of ours */
const char *sess_label(int i);                          /* "session 2: Egg Timer"; "" while only one is open */
const char *sess_tip(int i);
const char *sess_claim(const char *file);               /* 0: this session holds it now and may write; else who holds it */
const char *sess_claims_of(int i);
int  sess_first(char *talk, int cap);                   /* the start: the talk that was shown last (TALKS/tabs) */
void sess_restore(void);                                /* ... and the others */
void sess_save_all(void);
void sess_tick(void);
int  sess_tabs(int y);                                  /* the row of sessions over the talk; returns its bottom */
int  sess_press(int id, int arg);
void ask_vars(varfn v); void attach_vars(varfn v); void build_vars(varfn v); void calls_vars(varfn v); void files_vars(varfn v); void look_vars(varfn v);
void model_vars(varfn v); void osbuild_vars(varfn v); void proj_vars(varfn v); void run_vars(varfn v); void todo_vars(varfn v); void undo_vars(varfn v);
void changes_vars(varfn v);
void sess_renew(int keep);                              /* the loaded session begins again as a new one: Just talk, empty; keep: its talk among the old ones */
void sess_renew_in(const char *id, int keep);           /* ... in project id */
int  sess_empty_of(const char *id);                     /* an open session of project id with nothing in it and nothing at work, -1 none */
void sess_talk_name(const char *id, char *o, int cap);  /* a talk file for one more session of project id, there on no disk yet */
int  sess_tab_info(int i, const char **proj, const char **talk, const char **title);       /* 0: tab i is not open */
void sess_close_drop(int i);                            /* tab i closes and its talk is not kept here (it is deleted) */
const char *sess_others_os(void);                       /* the other sessions in the project DeviOS, with their changes, in words; "" none */
void sess_rename(const char *t, int n);                 /* the owner's /rename */
extern char sess_name[90];
extern int sess_armed;                                  /* the sidebar's session whose \xC3\x97 waits for the second click, -1 none (bld_gui.c) */                              /* the loaded session's title: the owner's /rename, or the first words asked; kept in its state (title=) */
int  sess_proj_open_in(const char *id);                 /* another open session that has this project, -1 none */
void sess_fork_mark(void);                              /* the loaded session is a fork (/fork) */
void sess_state_save(struct sb *o);                     /* chatprog.save: the to-do, the fork's mark */
int  sess_state_load(const char *l, int n);             /* chatprog.load */


/* ------------------------------------------------------------ bld_self.c: this window looked at off screen, with a small keeper of its own */
int  self_look(int *rfd, int *wfd);
void self_run(void);

/* ------------------------------------------------------------ bld_link.c: a question to the keeper */
struct answer {
    uint32_t id;
    int tool;                                   /* a call of the model's waits for it: Stop drops it */
    struct answer **mine;                       /* the asker's pointer to it: becomes 0 when it has ended or was dropped */
    /* what the keeper says, as it comes.  0: kept here for end() */
    void (*line)(struct answer *a, const char *l);          /* K_LINE */
    void (*part)(struct answer *a, struct kp_msg *m);       /* everything with fields of its own: K_PIC, K_ATTACH, K_PROJECTS ... */
    void (*end)(struct answer *a);              /* the last word; afterwards the answer is gone */
    /* at the end */
    struct sb text[3];                          /* the first K_TEXTs, one each; what comes after the third is behind it */
    int ntext;
    struct sb lines;                            /* its K_LINEs, each with a \n, when line is 0 */
    int rc;                                     /* 0, or -errno */
    uint32_t more;                              /* HTTP's number, an exit code, a build */
    char why[500];                              /* a sentence for the owner */
    int card;                                   /* 0 no card, 1 it waits for the click, 2 the owner said yes */
    char title[100];                            /* the card's */
    int card_flags;                             /* KCF_*: it offers "Always"; it went without a card ("Always" before) */
    int sess;                                   /* the session that asked: its answers are handled with it loaded */
    int cardy;                                  /* it may bring a card: one session's at a time goes to the keeper */
    int held;                                   /* ... and waits here until the card of another session has its answer (id 0 till then) */
    int held_type;
    struct kp_w held_w;
    /* the asker's own */
    long n;
    char name[200];
    struct sb keep;
};
int  link_start(void);                          /* 0; -1: nobody started us as DeviBuilder's window */
struct answer *ask_keeper(int type, struct kp_w *w, void (*end)(struct answer *a));      /* 0: it could not be asked */
struct answer *ask_tool(int type, struct kp_w *w, void (*end)(struct answer *a));        /* the same for the model's call that goes on now */
void drop_answer(struct answer *a);             /* not wanted any more: the keeper ends it, end() is not called */
void end_answer(struct answer *a);              /* the keeper ends it; end() still comes, with -ECANCELED */
void drop_tools(void);                          /* Stop: all that the model's call asked for */
int  link_run(void);                            /* reads, answers, writes; 0: the keeper is gone */
void link_watch(void);                          /* after every event: the window's loop waits for the keeper too */
void link_wait(int ms);                         /* while there is no window */
void link_hello(struct kp_w *w);                /* W_HELLO */
int  link_full(void);                           /* 1: something has not gone out yet */
int  link_say(int type, const char *t);         /* W_UP, W_BYE ...: no answer comes.  t: its one text, 0 none */
int  link_held(int sess);                       /* 1: a question of this session waits for its turn to bring a card */
void link_drop_session(int sess);               /* all that this session asked: it closes */
#define TEXT(a, i) ((a)->text[i].p ? (a)->text[i].p : "")

/* ------------------------------------------------------------ dv-builder.c */
extern char win_model[96];                      /* the model's name in the settings, "" none */
extern int win_flags;                           /* KH_*: changed, on trial, a newer DeviOS ... */
#define FULL ((win_flags & KH_FULL) != 0)       /* Full mode: the keeper asks the owner nothing, what is called is done at once.  Only the keeper turns it on */
extern int win_clip;                            /* the clipboard has text */
void win_after(void);                           /* after every event: what the keeper has said, the timer, the picture */
void win_keeper(struct kp_msg *m);              /* a message that answers no question */

/* ------------------------------------------------------------ bld_model.c */
const char *model_name(void);                   /* struct chatprog's model and net_why (apps/chat/chat.h) */
const char *model_why(int err);
int  model_queued(void);                        /* the question waits for its turn at the model (the keeper answers a few sessions at once) */

/* ------------------------------------------------------------ bld_attach.c */
void attach_ask(int button);                    /* B_SCREEN, B_FILE, B_COMPUTER, B_CLIP */
void attach_front(int i);                       /* chip i: only the front window, or all of it again */
const char *attach_front_title(void);
void attach_forget(void);
int  attach_pic(struct att *a, const char *d, uint32_t n);       /* a PNG or JPEG: its data URL, and its pixels for the window */

/* ------------------------------------------------------------ bld_looks.c */
#define LOOKS_W 1200                            /* the window, the first time it is opened */
#define LOOKS_H 800
uint32_t looks_colour(int id);                  /* a button's own colour, 0: the desktop's */
const char *looks_words(int which);             /* WD_* (apps/chat/chat.h) */
struct idea { const char *t, *say; };
extern const struct idea idea[];                /* the last one has no t */

/* ------------------------------------------------------------ bld_view.c */
int  attach_list(int i);                        /* chatprog.attach: the composer's attach buttons */
int  tools_draw(int bottom);
int  tools_press(int id, int arg);
int  ideas(int y, int w, int draw);
const char *tools_question(const struct att *a);

/* ------------------------------------------------------------ bld_ask.c */
int  ask_new(struct msg *m, const char *name, int python);       /* the model's: 1, it waits for the owner's click */
int  ask_card(int kc, const char *id, const char *name, int model);      /* KC_ADD, KC_REMOVE, KC_NET */
int  ask_out(const char *id, const char *name, int model, const char *why);      /* KC_OUT: the keeper's card "Run NAME outside the fence?" */
int  ask_action(struct msg *m);                 /* the administrative actions (apps/actions) */
void ask_change(struct answer *a, const char *title);               /* this answer has a card too (bld_changes.c) */
void new_owner(void);                           /* "New app": the keeper asks for the name */
int  card_on(void);                             /* one waits for the click */
int  card_always(void);                         /* the card that waits offers "Always" */
const char *card_title(void);
int  card_runs(char *out, int cap);             /* 1: the owner said yes, and it is at work */
void card_moved(struct answer *a);              /* K_CARD came */
void card_gone(struct answer *a);               /* its answer has ended */
void card_drop(void);                           /* not done */
const char *card_ended(const struct answer *a); /* "You said no", "No answer, not done" ...; 0: done */

/* ------------------------------------------------------------ bld_about.c, bld_aboutos.c, bld_spec.c, bld_tools.c, bld_calls.c */
void about(struct sb *o);                       /* the system message */
void about_devios(struct sb *o);
void about_full(struct sb *o);                  /* in Full mode, before all else */
int  bld_private_shut(void);                     /* devibuilder.conf private=shut (the keeper's private_shut; owner open by default) */
void about_load(void);                          /* asks for the guides once */
const char *tools_spec(void);                   /* the request's "tools" */
int  act_known(const char *name);               /* one of the administrative actions */
void spec_load(void);
const char *spec_acts(void);                    /* the keeper's list of actions as it came, "" not yet */
/* bld_chat.c: the Help chat (dv-builder --chat, an account with assistant=chat): its words, its log, its plain look */
extern int win_chat;                            /* the account's number, 0: DeviBuilder as always */
void chat_about(struct sb *o);
const char *chat_tools(void);
void chat_sent(void);
void chat_action_ended(int rc, int asked);
void chat_draw(ui_gc *g);
void chat_mouse(int kind, int x, int y);
void chat_wheel(int dy);
void spec_again(void);                          /* Full mode was turned on or off: the list says other things now */
int  tools_run(struct msg *m);
int  tools_most(void);
int  tools_fold(const char *line);
void tools_stop(void);
int  tools_doing(const char *name, const char *args, int n, char *out, int cap);
void tools_now(struct sb *o);
void call_no(struct look *k, const char *why);  /* the answer of a call that brought nothing */
int  call_unclear(struct msg *m);               /* 1: an argument is missing or cannot be read, and res says so */
int  call_again(struct msg *m);                 /* 1: it was made already, and res has what it gave */
void calls_end(struct look *k, int row);
void calls_new_question(void);
int call_barred(const char *name);              /* 1: this tool is not offered just now: it was called the same way again and again, or it only looks and nothing was done for long */
int calls_barred(void);                         /* 1: there are such */
/* small things for the tools */
struct msg *line_add(const char *title, const char *fmt, ...);   /* a small line of our own; title: of what a click shows */
void set_text(struct msg *m, const char *fmt, ...);              /* the call's small line, for the owner */
void show(struct look *k, const char *title, const char *p, int n);      /* what a click on it shows */
void arg_text(const struct look *k, const char *key, struct sb *o);      /* an argument of the call; o is freed by the caller */
long arg_num(const struct look *k, const char *key, long dflt);
int  tool_no(struct msg *m, const char *line, const char *why);  /* nothing done: returns 0 */

/* ------------------------------------------------------------ the tools: 1 it goes on, talk_tool_done() ends it; 0 res has its answer */
int  tool_lookup(struct msg *m);                /* bld_lookup.c */
int  tool_write(struct msg *m);                 /* bld_files.c */
int  tool_edit(struct msg *m);
int  tool_read(struct msg *m);
int  tool_search(struct msg *m);
int  tool_diff(struct msg *m);
void files_left(const char *file, int from);    /* older texts of a file leave the talk */
void outline(struct sb *o, const char *file, const char *text);          /* its functions, with the line each begins in */
int  tool_build(struct msg *m);                 /* bld_build.c */
int  tool_back(struct msg *m);
int  tool_kit(struct msg *m);
void build_owner(void);                         /* the owner's button */
void back_owner(int build);
void build_new_question(void);
const char *build_waits(void);                  /* the fence was just renewed: a sentence, or 0 */
int  os_build(struct msg *m);                   /* bld_osbuild.c: building DeviOS's parts */
void os_build_owner(void);
void os_build_stop(void);
int  os_build_at(char *o, int cap);             /* 1: it goes on, in words how far; 0: o has how the last one went, or "" */
int  os_build_no(void);                         /* the last build that worked and has all that was written since; 0 none */
void os_source_changed(void);
void os_other(const char *what, const char *l); /* something else that builds says a line; 0: it has ended */
int  os_look(struct msg *m);                    /* look_at_program: 0 it can be looked at; 1: not, and the call says why */
void os_parts(struct sb *o);                    /* the parts that hang on the changes, a line each */
int  tool_start(struct msg *m);                 /* bld_run.c */
int  tool_stop(struct msg *m);
int  tool_output(struct msg *m);
void start_owner(void);
void stop_app(void);
int  app_runs(void);                            /* the open project's */
int  run_any(void);                             /* the session's, whichever project */
void run_tick(void);
void run_stop(void);                            /* Stop: the model does not wait for the start any more; the app stays */
int  mend_ready(void);                          /* something can be mended */
void mend(void);
void mend_later(const char *question, const char *name, const struct sb *text);    /* the button "Let it be mended"; question 0: nothing any more */
int  tool_look(struct msg *m);                  /* bld_look.c */
int  look_doing(char *o, int cap);
void round_new(void);                           /* a new question */
void round_built(void);
void round_tried(void);
int  round_over(void);                          /* it has mended three times by itself: that is enough */
void round_word(struct sb *o, int bad);         /* what the model should do now */
struct seen { struct ui_rect win, can; int nwin, other, top; };          /* bld_letters.c: what stands in a window */
void seen_scan(const char *p, struct seen *s);
void letters_add(struct sb *o, const struct image *im, const struct seen *s);
const char *fence_none(const char *t);          /* bld_fence.c: nothing was started, because there is no fence: a sentence for the owner, or 0 */
void fence_none_words(struct sb *o);            /* the same for the model */
void fence_words(struct sb *o, const char *t, int build);        /* what the refusals in t mean, for the model */
void kit_lines(struct sb *o, const char *t);    /* the kit's lines as the model gets them */

/* ------------------------------------------------------------ bld_cmds.c, bld_undo.c, bld_todo.c */
int  cmds_take(const char *t, int n);                   /* chatprog.take: the owner's words name the session (/rename) */
void talk_gone(const char *file);                       /* a file of the talks (TALK.state, .older) was renamed or deleted: the keeper's copy of the account's talks lets it go (kp_talks.c) */
void talk_moved(const char *from, const char *to);      /* talk from's files are talk to's now (.state, .older) */
int  cmds_list(struct pick *out, int max);      /* chatprog.cmds */
void cmds_run(int id, int arg);                 /* chatprog.cmd, and what the lists it opens give back */
int  cmds_enter(void);                          /* chatprog.enter */
void cmds_new(void);                            /* /new and "+ new session": a clean session, Just talk and empty (bld_sess.c) */
void cmds_do(const char *key);                  /* the command /key, as if picked */
void cmds_aside(void);                          /* the loaded talk goes into the list of old sessions */
void cmds_put_aside(const char *talk);          /* TALK.state goes there, whatever is in it */
int  sess_count(void);                          /* the sessions of the shown session's project, open or not, newest first (the sidebars) */
const char *sess_title(int i);
const char *sess_when(int i);
int  sess_tab(int i);                           /* the tab it is open in, -1 none */
void sess_open(int i);                          /* shown: its tab, or it is opened again (in place of an empty one, else in a tab of its own) */
void sess_del(int i);                           /* to DeviBuilder's trash (7 days); its tab closes */
void sess_refresh(void);                        /* the folder again: after /new, a resume, another project */
void sess_stale(void);                          /* ... at the next drawing */
void ask_show(int what);                        /* W_SHOW KS_*: the keeper shows it in its own window */
void undo_before(const char *file, const char *was, int wn, int there, const char *is, int in);      /* a write is asked for; there: the file was there */
void undo_after(int ok);                        /* ... and has ended */
void undo_last(void);                           /* /undo */
void undo_redo(void);                           /* /redo */
void undo_forget(void);                         /* another talk: nothing of this one can be undone any more */
void undo_new_question(void);                   /* what /undo took is gone for good once something new is asked */
#define TODO_MAX 24
struct todo { char text[160]; int st; };        /* st: 0 to do, 1 at work, 2 done */
extern struct todo todos[TODO_MAX];
extern int ntodo;
int  tool_todo(struct msg *m);
void todo_clear(void);
void todo_save(struct sb *o);                   /* chatprog.save */
int  todo_load(const char *l, int n);           /* chatprog.load */

/* ------------------------------------------------------------ bld_steps.c */
int  steps_look(const struct msg *m, struct steplook *o);       /* chatprog.step */
int  steps_readonly(const char *tool);                          /* 1: Plan may call it: it only reads */
void steps_count(struct look *k, const char *was, int wn, const char *is, int in);       /* lines in and out of a file it wrote */
/* what a step runs, shown whole on it (struct msg's cmd, tail, t0, ms, code); the log never gets it */
void steps_cmd(struct msg *m, const char *fmt, ...);            /* passwords and tokens in it as dots */
void steps_cmd_text(struct msg *m, const char *p, int n);
void steps_mask(struct sb *o, const char *p, int n);           /* the same dots in any text: the line of an action that names its command */
void steps_arg(struct sb *o, const char *a);                    /* " ARG", in '...' when a shell needs it */
void steps_compose(struct msg *m);                              /* a tool of the window's own, before it runs: its command from its arguments */
void steps_tail(const char *l);                                 /* a line of what the step that goes on writes */
void steps_said(struct answer *a, const char *l);               /* an action's lines from the keeper: cmd, tail, ran */
void steps_end(struct msg *m);                                  /* it has its answer: its time; the log hears its kind, exit and time */

/* ------------------------------------------------------------ bld_proj.c */
#define DEVIOS KP_DEVIOS                        /* the project that is DeviOS's own source */
struct proj { char id[40], name[64]; int python, build, start, net, out, folder; char path[160]; };   /* out: the owner let it out of the fence (keeper.h, KC_OUT); folder: a folder the owner opened (path "~/Documents/myproject") */
extern struct proj proj[100];
extern int nproj;
extern char proj_open_id[40];                   /* "" none */
struct pfile { char name[120]; int size; };
extern struct pfile files[64];                  /* of the open project; of DeviOS only the changed ones */
extern int nfiles;
extern int prev_build, last_build;              /* what "go back" goes to, and the newest one; 0: nothing */
const struct proj *proj_cur(void);
const struct proj *proj_find(const char *id);
int  proj_os(void);                             /* the project DeviOS is open */
int  proj_folder(void);                         /* a folder the owner opened is (W_FOLDER): its files have folders, no kit */
void proj_pick(const char *id);                 /* the owner's click on a project: a clean session in it */
void proj_new_session(void);                    /* "+ New session" at the shown project's sessions: a clean one in this project */
void proj_known(const char *id);                /* in the list until the keeper's list comes */
void proj_open_folder(void);                    /* "Open folder": the keeper's window, then a clean session in it */
void proj_forget(const char *id);               /* "Forget this folder": out of the list, its files stay */
int  tool_open_folder(struct msg *m);           /* the model's: the folder the owner named, on the keeper's card */
int  proj_id(const char *name, char id[40]);    /* "Egg Timer": egg-timer; 0: nothing left of it */
void proj_refresh(void (*then)(void));          /* asks for the list and the files; then: when they are here (may be 0) */
void proj_open(const char *id, int take);       /* the loaded session goes to project id; take: its talk goes along, else it begins clean there */
void proj_start(void);                          /* at the start: the one that was open */
void proj_remember(void);                       /* which is shown, for the next start */
void proj_delete(const char *id);               /* the owner's: the keeper's card, then the project and its talks go to the trash */
void proj_trash_sweep(void);                    /* talks of projects deleted more than 7 days ago go for good */
const char *proj_loading(void);                 /* what it waits for, in words; 0 nothing */

/* ------------------------------------------------------------ bld_side.c, bld_chview.c, bld_gui.c */
#define SIDE_W 308                              /* the Terminal look's sidebar at the right */
#define SIDE_MIN 940                            /* a window narrower than this has none */
#define LEFT_W 264                              /* the Window look's sidebar at the left, */
#define LEFT_MIN 860                            /* from this width of the window on */
#define RIGHT_W 300                             /* its panel at the right, when the talk keeps this much: */
#define TALK_MIN 600
extern int side_on;                             /* it is shown now */
void side_layout(int w);                        /* the window is w wide: where the talk and the sidebars go (win_w, view_left, view_right) */
struct tal { char name[120]; int add, del; };   /* the files this talk wrote: lines in and out, from the calls still in memory */
extern struct tal tal[48];
extern int ntal;
void tally(void);
void thousands(char *o, int cap, int n);        /* 12345 -> "12,345" */
void gui_side(void);                            /* the Window look's sidebars */
int  gui_top(int y);                            /* ... its bar at the top and the rows under it; returns their bottom */
int  todo_words(ui_gc *g, const struct font *f, int x, int y, int w, const char *s, ui_color c, int strike);   /* a to-do's lines; returns their height */
int  gui_wheel(int dy);
int  gui_press(int id, int arg);
void gui_diff(const char *file);                /* what this talk did to the file, as a diff */
void side_draw(void);
int  side_bar(int y);                           /* the open project's buttons, over its talk; returns their bottom */
int  side_press(int id, int arg);
int  side_wheel(int dy);
int  side_row(int y, const char *t, int id, int arg, int on);
int  side_link(int y, const char *t, int id, int arg);
int  side_text(int y, const char *t, int font, int color);
int  side_note(int y, const char *t, int font, int color);   /* the same, under the words of the row above it */
int  os_side(int y);                           /* the changes, below "DeviOS" */
int  os_bar(int y);
struct tbtn { const char *t; int id, arg, style; };     /* a button of the bar at the top (the Window look) */
int  os_buttons(struct tbtn *b);                /* DeviOS's: Bring my changes over, Build it, Put it in; at most 3 */
int  os_press(int id, int arg);
void view_source(const char *file);             /* shows a file of the open project */

/* ------------------------------------------------------------ bld_changes.c: the project DeviOS */
struct change { int id, state, kinds, flags, base; char name[80]; };     /* state: OWN_MADE ..; kinds: bits 1 << OWN_* */
extern struct change changes[OWN_MAXCHANGE];
extern int nchanges, change_open;               /* change_open: what is written now belongs to this one, 0 none */
const char *change_state(const struct change *c);                /* in words: "kept", "DeviOS got an update" */
const struct change *change_find(int id);
void os_refresh(void);
void os_said(struct kp_msg *m);                /* K_STATE */
void os_back(int id);                          /* the owner's buttons; 0: all */
void os_bring(int id);
void os_offer(void);
void os_session_ends(void);                    /* the loaded session closes or begins again: the change it worked on is not its any more */
int  os_my_change(void);                       /* the change this session named in the project DeviOS, 0 none */
int  tool_devios(struct msg *m);                /* the model's */
int  tool_name_change(struct msg *m);
int  tool_offer(struct msg *m);
int  tool_take_back(struct msg *m);
int  tool_bring(struct msg *m);
void os_now(struct sb *o);

/* the buttons (B_OWN and before: apps/chat/chat.h).  New ones at the end: the tests know the numbers */
enum { B_PROJ = B_OWN, B_TALK, B_NEWAPP, B_START, B_STOPAPP, B_BUILD, B_BACKTO, B_ADD, B_REMOVE, B_NET, B_SRC, B_YES, B_NO, B_EXACT, B_MEND, B_HIST, B_IDEA,
       B_CARDNO, B_CHANGE, B_TAKEBACK, B_ALLBACK, B_BRING, B_BRINGALL, B_OFFER, B_VERSIONS, B_WHAT, B_WISH, B_FULL, B_FULLOFF, B_FENCE,
       B_ALLOW, B_ALWAYS,                       /* the inline question: its card on top (the click there is the yes) */
       B_OLD, B_DIFF, B_SIDEBG,                 /* the Window look: a session put aside, a changed file's diff, the ground of a sidebar */
       B_TAB, B_TABX,                           /* an open session: shown; closed (bld_sess.c) */
       B_OUT,                                   /* the app's fence: the keeper's card to let it out, or the fence back (bld_side.c) */
       B_DELPROJ,                               /* "Delete this project": the keeper's card (bld_proj.c) */
       B_NEWIN, B_OPENDIR, B_FORGET, B_SESSDEL };    /* a new session in the shown project; "Open folder"; "Forget this folder"; a session to the trash */
#endif
