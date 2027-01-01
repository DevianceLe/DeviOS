/* kp_int.h -- between the files of DeviBuilder's keeper.  What it is and what it says to the window: keeper.h.
 *   kp_main.c    the start, the loop, the window's process: started behind the fence (or outside it, when the owner switched that on), watched, ended; one
 *   DeviBuilder at a time
 *   kp_ver.c     which DeviBuilder runs: KP_DIR/which, versions/, the copies of the talks, "Keep this DeviBuilder?"
 *   kp_ask.c     what the window asks for: every request, checked here, answered or refused
 *   kp_os.c      changes of DeviOS: the kit's `os` commands, what an offer really touches, putting in, the wait for "Keep it?", the switch
 *   kp_card.c    the cards, each in a window of its own, and the only way to a yes
 *   kp_facts.c   what may be said about this computer, and what is kept back
 *   kp_find.c    two lookups that take their time      kp_pic.c  pictures      kp_job.c  programs that run for it
 *   kp_diag.c    diagnose and watch_log: a fixed list of DeviOS's own figures, a wait for the log (kp_match.h); dv-builder --diag, --watch
 *   kp_folders.c folders the owner opened as projects (W_FOLDER): the list, which name is a file of one, the search in one
 * The rule for all of it: what comes through the pipe is a stranger's text.  A name, a number, an order that the keeper has not looked at itself
 * does nothing. */
#ifndef KP_INT_H
#define KP_INT_H
#include "chat.h"
#include "keeper.h"
#include "kit_os.h"
#include "actions.h"
#include "fence.h"
#include "clock.h"
#include "debug.h"
#include "vfs.h"

#define TAG      "dv-keeper"                                 /* our lines in the log; those of the window begin with "dv-builder" */
#define PROJECTS "/home/user/Projects"
#define DEVIOS_TAR "/usr/src/devios.tar"
extern int ui_watch_fd(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg);
extern void ui_unwatch_fd(int fd);

/* ------------------------------------------------------------- kp_pic.c */
int  pic_file(struct att *a, const uint8_t *d, int n);       /* a picture file's bytes; 0 or -errno */
int  pic_screen(struct att *a);                              /* takes the picture of the screen */
int  pic_use(struct att *a, int only_front);                 /* the taken picture once more, or its front window only */
void pic_front_is(int x, int y, int w, int h, const char *title);
const char *pic_front(void);                                 /* the front window's title, 0: none */
void pic_forget(void);
int  pic_bytes(const struct att *a, struct sb *o);           /* the picture itself, out of its data: URL; 2 PNG, 3 JPEG, 0 none */

/* ----------------------------------------------------------- kp_facts.c */
int  secret_path(const char *path);                          /* 1: holds or may hold passwords, keys, private data (0 while private files are open: private_shut) */
int  secret_path_any(const char *path);                      /* the same, whatever the switch says */
int  private_shut(void);                                     /* 1: devibuilder.conf private=shut (open by default) */
int  secret_below(const char *base, const char *rel);        /* the same for a file of a folder the owner opened as a project: a source file's name may say token or mail */
int  path_real(const char *path, char *out, int cap);        /* every link followed (vfs_realpath follows none in a program); 0 or -errno */
int  secret_text(const char *p, int n);                      /* 1: a private key or the like is in it (0 while private files are open) */
int  secret_text_any(const char *p, int n);                  /* the same, whatever the switch says: for what a window shows */
void redact(struct sb *out, const char *p, int n, int keys); /* Wi-Fi names and addresses out; keys: "password = x" too */
int  file_open_read(const char *path, struct sb *bytes, int max, char *why, int cap);
int  file_attach(struct att *a, const char *path, char *why, int cap);
void facts_computer(struct sb *o);                           /* "This computer" */
void facts_log(struct sb *o, int lines, const char *word, int bad_only);
void facts_numbers(struct sb *o);
void facts_programs(struct sb *o, int max);
void facts_disks(struct sb *o);
int  facts_file(struct sb *o, const char *path);             /* 0, -EACCES private, other -errno: o says why */
int  facts_folder(struct sb *o, const char *path);
void facts_packages(struct sb *o, const char *word);
int  window_mark(const char *t, const char *e);              /* a window's mark for tests ("ui: ..."): it may have a title in it */

/* ------------------------------------------------------------- kp_diag.c: diagnose and watch_log, read-only */
int  diag_check(struct sb *o, const char *name, int pid);    /* 0: one of the fixed list (and a running pid where it needs one); else why not */
int  diag_text(struct sb *o, const char *name, int pid);     /* its text, redacted; 0 or -errno */
void diag_list(struct sb *o);
int  watch_run(const char *pattern, int minutes);            /* waits, then says on stdout: 0 found, 1 nothing, 2 a wrong pattern */
int  diag_main(int argc, char **argv);                       /* dv-builder --diag NAME [PID] | --watch MINUTES PATTERN */

/* ------------------------------------------------------------- kp_job.c */
struct job {
    int pid, fd;                                             /* pid 0: nothing runs */
    void (*line)(struct job *j, char *l);                    /* each line it writes */
    void (*end)(struct job *j, int rc);                      /* the exit code, 128 + a signal */
    void *arg;
    uint64_t t0, killed;
    int limit_ms;                                            /* 0: as long as it likes */
    char l[1100];
    int ln;
};
int  job_start(struct job *j, char *const *av);              /* 0 or -errno */
int  job_fork(struct job *j, int (*fn)(void *arg), void *arg);      /* the same with a function of ours: a copy of this process, without its windows and files */
void job_stop(struct job *j);
void job_tick(struct job *j);
int  jobs_on(void);                                          /* how many run */
int  job_quick(char *const *av, struct sb *out, int ms);     /* waits: the exit code or -errno */
int  kit(struct sb *out, const char *a, const char *b, const char *c, const char *d);     /* appkit, a quick command; 1: "result ok" */
const char *kit_why(const struct sb *out);                   /* else why not */

/* ------------------------------------------------------------ kp_find.c */
int  find_start(struct sb *why, int largest, const char *word, void (*done)(struct sb *res, int vain));        /* 0, or -errno with why */
int  find_on(void);
void find_stop(void);
void find_tick(void);
int  find_main(const char *dir);                             /* dv-builder --largest DIR: the walk, a process of its own */

/* ------------------------------------------------------------ kp_card.c */
struct kcard {                                               /* what a card says; made by the keeper, no word of the window's but in `says` */
    const char *title, *what, *exact, *undo, *yes, *no;
    const char *says;                                        /* the model's own words, shown as such under the rest; 0 none */
    const char *twice;                                       /* a second click is needed, and this is what stands there then; 0: one is enough */
    int strong;                                              /* 1 a warning; 2 it touches what protects the owner: it looks different */
    const char *band;                                        /* what stands over a card of that kind, 0: "This changes a part that protects you" */
    int act;                                                 /* a card of apps/actions: all of the above comes from there */
    int keep;                                                /* "Keep it?": seconds to answer; it may stand beside another card */
    int always;                                              /* req_ask() sets it: the card offers "Always", the same card again goes without one until the keeper ends */
    int owner_only;                                          /* a switch of the owner's ("Run NAME outside the fence"): a card in Full mode too, never "Always" */
    void (*done)(int how, void *arg);                        /* once */
    void *arg;
    const char *who;                                         /* the window's session that asks (W_USE), in the card's title; 0 or "": one only */
};
enum { CARD_YES = 1, CARD_NO, CARD_LATE, CARD_GONE };        /* GONE: dropped, or another one took its place */
int  card_open(const struct kcard *c);                       /* its texts are copied.  0, -EAGAIN: too many of them lately, or one that is hardly read yet */
int  card_none(int act);                                     /* Full mode: this action runs now, without a card.  0, or -errno: act_result() says why; -EBUSY: another one runs, nothing came of it */
void card_drop(void *arg);                                   /* the one with this arg; 0: every one that is no "Keep it?" */
int  card_known(const struct kcard *k);
int  card_again(int act);                                    /* such an action runs now without a card: 0, -EBUSY another runs (it is ended), -EPERM a card after all, -errno */                      /* 1: "Always" was clicked on a card that does exactly this, in this run */
int  card_front(void);                                       /* the card that waits once more on top (a new window: a program cannot raise one); 0, -ENOENT none */
int  card_up(int keep);                                      /* one stands there */
void card_tick(void);
int  often(void);                                            /* 1: the window has made us open too many windows lately */
int  act_net_may(const char *id);                            /* the owner lets this app use the internet */
void act_net_never(const char *id);
int  act_net_allow(const char *id);
void hist_own(const char *word, const char *title, const char *exact);       /* a card of our own in the history, or what went in without one */
void show_text(const char *title, const char *text);         /* a window with a text to read */
void act_start(void);                                        /* once at the start */
void app_fences(void);                                       /* `dv-builder --app-fences`: the apps outside the fence, each with "Put the fence back" */
void app_out_offer(const char *id);                          /* the fence held back something a trial run of this app asked for: "Run NAME outside the fence?", once */
struct dvwl_conn; struct dvwl_obj;
struct dvwl_obj *screen_bind(struct dvwl_conn *c);           /* dv_screen_v1 on this connection: requests 0 front, 1 away, 2 back; 0: the compositor has none */

/* ------------------------------------------------------------ kp_main.c */
extern struct kp K;                                          /* the pipe to the window */
struct win {
    int pid, ver;                                            /* pid 0: none runs; ver 0: the original */
    int hello, up, changed, trial, bye, asked;               /* bye: the owner closed it; asked: we said K_BYE */
    uint64_t t0, t_alive, t_seen, t_bye;
};
extern struct win V;
void kp_wake(void);                                          /* something changed: another turn of the loop soon */
void say(const char *fmt, ...);                              /* K_SAY */
void window_end(const char *why);                            /* K_BYE, then the due one starts */
void window_hide(int on);
int  window_hidden(void);                                    /* it has said that it is gone from the screen */
void kp_start(void);                                         /* the due one starts, as soon as none runs */
int  watch_net(void);
extern int view_dirty;                                       /* chat_net.c and kp_job.c set it; nobody reads it here */

/* ------------------------------------------------------------- kp_ver.c */
struct which { int run, before, trying; };
void which_read(struct which *w);
int  which_write(const struct which *w);
int  ver_due(char *prog, int cap, char *dir, int dcap);      /* which one starts now, checked: its number, its file and its folder ("" the original's) */
int  ver_new(const char *prog, const char *words, int set);  /* a changed window becomes VERSIONS/N: its number or -errno */
int  ver_try(int n);                                         /* the talks are copied, N is on trial, the window ends */
void ver_up(void);                                           /* the one on trial has shown its window */
void ver_ended(const char *why, int bad);                    /* the window's process has ended: who is next */
void ver_keep(void);
void ver_give_up(const char *why);
void ver_back(const char *why);                              /* the one on trial ends and is given up */
void ver_tick(void);                                         /* Full mode: the one on trial stays by itself after a moment */
void ver_asks(void);                                         /* Full mode is off again: then it is asked after all */
void ver_none(void);                                         /* the change of the window was taken back */
void ver_original(void);                                     /* this once */
int  ver_newer(int n);                                       /* DeviOS's own one is another now than when N was made */
extern char ver_say[400];                                    /* for K_HELLO */
void ver_list(void);                                         /* W_SHOW KS_VERSIONS: all of them, to go back to any */

/* ------------------------------------------------------------- kp_ask.c */
struct req {                                                 /* a request of the window's that is not ended yet */
    uint32_t id;                                             /* 0: free, or nobody waits any more and only its program still ends */
    int type, op, busy;                                      /* W_*, KK_* or what the file that serves it likes; busy: the slot is taken */
    struct job j;
    struct sb out;                                           /* what its program said, when it is read at the end */
    char proj[40], s[1024];                                  /* the project it is about; its text */
    int n, act, dropped, by_hand;
    int net;                                                 /* W_MODEL: its connection + 1, 0 none (it waits for its turn, or has ended) */
    char who[60];                                            /* the window's session that asked (W_USE), "" one only: its cards name it */
    uint64_t t;
    void (*fin)(struct req *r, int rc);                      /* its program has ended */
};
void ask(struct kp_msg *m);                                  /* a message of the window's, after its W_UP */
void ask_tick(void);
void ask_drop_all(void);                                     /* the window is gone: nobody waits any more */
int  ask_busy(void);                                         /* an app, an action or a build still runs */
struct req *req_new(uint32_t id, int type);                  /* 0: too many, and it was said */
void req_end(struct req *r, int rc, uint32_t more, const char *why);         /* K_END, once; the slot is free when its program is gone */
void req_text(struct req *r, const char *t, int n);
void req_line(struct req *r, const char *l);
void req_card(struct req *r, int state, const char *title, int flags);       /* flags: KCF_* */
int  req_job(struct req *r, char *const *av, int ms, void (*fin)(struct req *r, int rc));       /* its lines go to r->out; 0, or it is ended */
int  req_fork(struct req *r, int (*fn)(void *arg), int ms, void (*fin)(struct req *r, int rc));  /* the same with a function of ours in a copy of this process (arg: r) */
void req_ask(struct req *r, struct kcard *k, void (*done)(struct req *r, int how));             /* a card; no: it is ended, done is not called */
int  kit_num(const struct sb *o, const char *key);           /* a number of the line "result ok ..", -1 */
int  kit_ok(const struct sb *o);
int  name_plain(const char *t, int max);                     /* 1: only what can be seen, one line, not too long, not empty */
int  id_ok(const char *id);
static inline int number(struct kp_r *f, uint32_t most) { uint32_t v = kp_gu(f); return (int)(v < most ? v : most); }       /* not KMIN(kp_gu(f), ..): that reads two */
void model_name(char *o, int cap);
const char *proj_name(const char *id);                       /* 0: there is no such project */
void trash_sweep(void);                                      /* deleted projects (KC_DELETE) older than 7 days go for good: at the start, after a delete */

/* -------------------------------------------------------------- kp_folders.c: folders the owner opened as projects */
const char *folder_path(const char *id);                     /* the folder of project id, 0: it is none of the opened folders */
int  folder_check(const char *path, char *real, int cap, char *app, const char **why);    /* 0: it may be opened (app: it is that project already); else why */
int  folder_add(const char *real, char id[40]);              /* the owner opened it: its id */
int  folder_forget(const char *id);                          /* out of the list; its files stay */
void folder_used(const char *id);                            /* the newest first in the list */
void folders_reload(void);
int  folder_count(void);                                     /* the newest first: */
const char *folder_id_at(int i);
const char *folder_name_at(int i);
void folder_shown_at(int i, char *o, int cap);               /* "~/Documents/myproject" */
int  folder_file(const char *id, const char *name, char *path, int cap, const char **why, int write);     /* "src/main.c" below it: 0 and the path */
void folder_files(const char *id, struct sb *o);             /* W_OPEN's lines */
int  folder_search_set(const char *id, int op, const char *word, const char *sub, int most, const char **why);
int  folder_search_fn(void *arg);                            /* in a copy of the keeper (req_fork) */

/* -------------------------------------------------------------- kp_os.c */
int  os_there(void);
void os_refused(struct req *r);                              /* the owner said no to its card, or nothing */
int  os_flags(void);                                         /* KH_BEHIND, KH_PROTECT, KH_FULL */
int  os_file(const char *name, const char **why);            /* 1: a name in DeviOS's source, below the project, nothing that leads elsewhere */
int  os_protects(void);                                      /* the switch is on, or Full mode */
int  os_full(void);                                          /* Full mode is on: nothing asks (never for the Help chat) */
void talks_in(void);                                         /* kp_talks.c: the account's talks into KP_TALKS, before the window starts */
void talks_out(int now);                                     /* ... and back to the account's copy: now, or every two minutes */
extern int kp_chat;                                          /* dv-builder --chat: the Help chat of an account with assistant=chat (docs/keeper.md) */
extern int kp_account;                                       /* its number in the accounts file, for the log ("chat: account N") */
void os_full_switch(void);                                   /* the keeper's window for it: the only way to turn it on */
void os_full_off(void);                                      /* at once, no question */
void look_line(struct job *j, char *l);                      /* a line of the kit's look, with its picture */
void os_gone(struct req *r);                                 /* this request is over */
int  os_keep_left(void);                                     /* seconds that "Keep it?" may wait still */
int  os_begin_needed(void);
int  os_ask(struct req *r, struct kp_r *f);                  /* a request about the project "devios"; 0: it is none of these */
int  os_kit(struct req *r, int op, const char *word, char **step, int n);
int  os_write(struct req *r, const char *name, const char *text, uint32_t n);
int  os_open(struct req *r);
void os_tick(void);
void os_begin(void);                                         /* at the start: a trial that waits for its answer */
int  os_busy(void);
void os_switch(void);                                        /* the keeper's window for the switch */
int  os_unfenced(void);                                      /* "Run DeviBuilder outside the fence" is on */
void os_fence_switch(void);                                  /* the keeper's window for it: the only way to turn it on */
void os_window_kept(int kept);                               /* kp_ver.c: the part of a set that is the window was answered */
void os_list(void);                                          /* W_SHOW KS_CHANGES */
void os_undo_all(void);                                      /* "Undo all DeviBuilder changes to DeviOS": the list, one question (dv-builder --undo-all) */
void os_undo_back(void);                                     /* that undo taken back (dv-builder --undo-back) */

#endif
