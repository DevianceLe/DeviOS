/* actions.h -- DeviBuilder's administrative actions: what the language model may ASK for, never do.
 * docs/actions.md says how the window uses this.  The parts:
 *   act_table.c  the typed actions: the model's list, the checking of what it sends, the words on the card
 *   act_never.c  what is refused whatever anybody says: paths
 *   act_shell.c  the same for the shell command, the last action: only what can be read here is let through
 *   act_full.c   Full mode: the little that stays shut when the owner has said that nothing asks them any more
 *   act_card.c   the cards: their state, the ticket of each, the approval, the history file
 *   act_run.c    the run: a process of its own, its output and end, Stop, the copies of what is overwritten
 *
 * The one rule: act_propose() makes a card and nothing else happens.  A card runs only through act_yes() (in Full mode through act_go()), which
 * are declared in act_click.h;  Everything the model, a file or a program writes goes in through act_propose() as plain values.
 * One thread; nothing here waits. */
#ifndef ACTIONS_H
#define ACTIONS_H
#include "chat.h"

/* the same functions stand in chat.h or builder.h (chat_facts.c, bld_facts.c) */
int  secret_path(const char *path);
int  secret_text(const char *p, int n);
int  secret_text_any(const char *p, int n);
int  secret_path_any(const char *path);
int  private_shut(void);
void redact(struct sb *out, const char *p, int n, int keys);

enum { ACT_NONE, ACT_WAIT, ACT_RUN, ACT_DONE, ACT_FAILED, ACT_NO, ACT_LATE, ACT_STOPPED };

/* a card as the window draws it.  All of it is written here, from the checked values; no sentence of the model's is
 * on it.  `exact` is what runs or is written, byte for byte: draw it whole (scrolling), in the fixed-width font. */
struct act_card {
    int id, state;
    const char *title;                              /* "Install a program" */
    const char *what;                               /* one or two plain sentences */
    const char *exact;                              /* the command, the change, the paths, the new text */
    const char *undo;                               /* what can be taken back, and how */
    const char *yes;                                /* the button: "Install" */
    int strong;                                     /* 1: draw the card in the warning colour */
    int ask;                                        /* 1: asked with a card in Full mode too */
    int fenced;                                     /* 1: it runs behind the fence and changes nothing on the system: no card, act_free() */
};

const char *act_spec(void);                         /* the model's tools, comma separated, without the [ ] */
extern int act_chat;                                /* 1: the Help chat's few actions only (the keeper's --chat) */
extern int act_full;                                /* 1: Full mode.  Only the keeper sets it, from the file its own window has written (os_full) */
extern char act_here[256];                          /* the open project's folder of the session that asks ("" none, Just talk): where run_command runs
                                                       when no folder is named, and what a folder without its first / is in.  Only the keeper sets it */
int  act_known(const char *name);                   /* 1: act_propose() answers for this name */
int  plain_text(const char *p, int n, int lines);   /* 1: UTF-8, nothing invisible; lines: \n and \t may be in it */
int  act_foreign(const char *path);                 /* 1: a full path that is not in one of the owner's own places nor a temporary one */
/* what the model sent: a card's id (> 0), or -errno with the answer for the model in `why` */
int  act_propose(const char *name, const char *args, int n, struct sb *why);
int  act_card(int id, struct act_card *c);          /* 0, or -ENOENT */
int  act_state(int id);
int  act_waiting(void);                             /* the oldest card that waits for the owner, 0: none */
int  act_running(void);                             /* the card that runs, 0: none */
void act_tick(void);                                /* every 200 ms while one waits or runs */
const struct sb *act_output(int id);                /* what the program has written so far (control characters out) */
int  act_command(int id, struct sb *o);             /* what it runs, as the window's step shows it; 1: a command line, 0: what is done to a file */
int  act_ran(int id, int *code, int *ms);           /* 1: it ran, with this exit status, for so long */
void act_stop(int id);                              /* the Stop button; anybody may stop */
void act_drop_all(void);                            /* New, Stop of the answer, closing: what waits is not done */
void act_result(int id, struct sb *o);              /* the model's answer once act_state() is past ACT_RUN */
void act_line(int id, struct sb *o);                /* the small line in the talk: "Installed ...", "You said no: ..." */
const char *act_history(void);                      /* the path of "what DeviBuilder did" */
void act_init(void);                                /* once at the start */
#endif
