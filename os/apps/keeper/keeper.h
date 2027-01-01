/* keeper.h -- what DeviBuilder's two programs say to each other (one page: docs/keeper.md).
 *
 *   the keeper   may do things on this computer; DeviBuilder never changes it.  Source apps/keeper/, FILE /usr/bin/dv-builder: dv-compositor
 *                gives dv_screen_v1 ("was this card in plain sight?") to a program of that path only, and Start and a running Build 259
 *                start that path too.
 *   the window   can be changed; behind the fence, the original too.  Source apps/builder/ + the shared files of apps/chat/, FILE
 *                /usr/lib/devibuilder/dv-builder; a version of the owner's: VERSIONS/N/dv-builder.
 *
 * THE FOUR OPEN FILES OF THE WINDOW
 *   0  messages from the keeper (a pipe)       3  messages to the keeper (a pipe; close-on-exec taken off after DVF_ENTER)
 *   1, 2  what it prints, klog too: one pipe, lines for the log, never messages.  So a stray print breaks nothing.  The keeper passes
 *      them on to its own fd 2 as they are (the tests read "dv-builder: at ..." there): KP_LOG_* at most.
 *   Environment, nothing else: WAYLAND_DISPLAY, XDG_RUNTIME_DIR, PATH, HOME=TALKS, TMPDIR=/tmp, DV_STATE_DIR=TALKS/window, DV_KEEPER=1 and
 *   DV_CMDLINE="chat.marks=1" when the kernel's command line has it (/proc/cmdline is closed behind the fence; kcmdline_has reads this).
 *   Without DV_KEEPER the window says so and ends.  It calls ui_init(.., "my-devibuilder"): a fenced program has no other kind of name;
 *   the package brings my-devibuilder.desktop (Name=DeviBuilder, NoDisplay=true), else the title bar and the taskbar say "my-devibuilder".
 * THE FENCE: DVFP_WAYLAND | DVFP_SOUND | DVFP_RO_PROJECT, no DVFP_NET.  project: the folder of the version (the original: "", and its file in
 *   exec[0]); data: TALKS; tmp: a new empty folder below KP_DIR; report_fd: a pipe of the keeper's.
 *
 * WHO HOLDS WHAT ("-": the other one never sees it)
 *   path                                              keeper                          window
 *   TALKS/{main,project-ID}.state, open, started-ID   copies before a trial           reads and writes, the formats of today
 *   /home/user/Projects/ID                            all of it, through appkit       W_READ, W_WRITE in the open project
 *   /home/user/Projects/devios                        all of it, through the kit      the same, and W_SEARCH
 *   OWN_DIR (own.h)                                   own.c; the window's part too    K_CHANGES, K_STATE
 *   KP_DIR/which, versions/, talks-N/                 writes                          -
 *   KP_DIR/history.txt, copies/, output-*, running    writes (apps/actions)           - (W_SHOW: the keeper shows it)
 *   KP_DIR/internet/ID                                writes after a click            a number in K_PROJECTS
 *   /etc/devios/chat.conf (the model's address)       reads                           - (the model's name: K_HELLO, K_MODEL)
 *   /dev/fb, /proc, the log, every other file         reads, keeps back, redacts      K_TEXT, K_ATTACH
 *   /etc/devios/ui.conf, fonts, time zone             reads                           reads (the fence lets it)
 *
 * WHICH FUNCTIONS GO WHERE  (the names of Build 259's files; the keeper's own are apps/keeper/kp_*.c now, kp_int.h lists them, the window's stand in builder.h)
 *   bld_about.c   window.        bld_calls.c   window.        bld_view.c   window; the clipboard button asks W_CLIP
 *   bld_tools.c   window: the list, the words.  facts_* become W_FACT, act_known: a name in the list of W_ACTS, act_propose: W_ACT
 *   bld_facts.c   keeper, all of it (secret_path, secret_text, redact, path_real, file_*).  What leaves the keeper is redacted already.
 *   bld_find.c    keeper: the two walks (W_FACT KF_FIND, KF_LARGEST; `/usr/bin/dv-builder --largest` stays).  Window: find_doing, the words
 *   bld_job.c     keeper.  In the window job_start is W_KIT and kit() is kp_wait() on one (at most 10 s, as today)
 *   bld_proj.c    window: the panel, proj_open, _start, _press, proj_id.  Keeper: proj_file (checks each name again), kit projects, builds,
 *                 new; hist_show.  "New app" typed by the owner: the keeper's own small window asks (W_NEW with no name)
 *   bld_build.c   window: the words, the rounds, files_left, mend, edit_file (W_READ, then W_WRITE), all "doing".  Keeper: put_file, the runs,
 *                 fenced() (DVF_ASK about "started pid="), redacting said()
 *   bld_look.c    window: steps, rounds, letters(), look_end.  Keeper: picture() (its checks, packed anew) as K_PIC, a step's form again
 *   bld_card.c    keeper, all of it, in a window of its own; card_on(), card_runs() in the window come from K_CARD
 *   bld_pic.c     keeper: pic_screen, pic_use, pic_file, pic_forget.  Window: image_decode for the chip; base64
 *   dv-builder.c  window: the window.  Keeper: the session's place as "devibuilder", shot_*, win_clear, pick_start, picked, ask_name
 *   chat_net.c    keeper, as it is.  Window: net_start, net_stop, net_run, net_fd with the same arguments on W_MODEL and W_DROP
 *   chat_talk.c   window, state files too; conf_load: keeper.     chat_view.c, chat_util.c   window
 *   Ctrl+C, X, V  window: the toolkit's own clipboard works behind the fence (what others copied: only after Ctrl+V)
 *   dv-actions.c  the actions' test program, as today
 *   apps/actions  keeper, all of it.   Sounds: none today, dvsnd is open to the window.   Dictation: none today; no microphone in the fence
 *   Chat (dv-chat) is gone; what the window needs instead of chat_net.c is a file of apps/builder.
 *
 * FOLDERS AS PROJECTS (kp_folders.c; docs/keeper.md): besides the apps in /home/user/Projects and DeviOS's source, a project can be any folder of the
 *   owner's that the owner opened: in the keeper's folder window (W_FOLDER KD_PICK) or on its card (KD_PATH, the path the owner named in the talk).  Its id is
 *   "dir-NAME"; K_PROJECTS ends with them.  W_OPEN of one: "file NAME SIZE" and "folder NAME" lines of its top.  W_READ, W_WRITE, W_DELETE, W_SEARCH (KG_TEXT,
 *   KG_NAME; KG_DEFINED and KG_USED look for the word anywhere): a name below the folder, "src/main.c": no "..", no hidden folder, no link out, nothing
 *   private, text only (2 MB).  The actions (run_command, compile) run in it.  No kit: no build, Start, internet or fence cards for it.
 * SEVERAL SESSIONS: the window runs up to 8 talks side by side.  W_MODEL: each has its own question; the keeper sends at most
 *   `parallel` (chat.conf) at once and lets the others wait in turn (K_LINE "queued N", then "asking").  W_USE before a question about
 *   another project than the last one: `cur` and the session's name for the cards, nothing else.  A card at a time: the window holds the next
 *   one back until the one before has its answer.
 * HOW A REQUEST GOES: the window gives each a number (kp_ask), always higher than the last.  The keeper answers with that number: any
 *   K_TEXT, K_LINE, K_PIC, K_ATTACH, K_PROJECTS, K_CARD, K_DATA, K_PARTS, K_CHANGES, and always one K_END, the last one.  -ENOSYS: this keeper
 *   does not know it.  At most KP_OPEN_MAX are open (-EBUSY).  W_DROP ends one early: K_END with -ECANCELED follows.  Numbers the window has forgotten it
 *   skips. Requests marked C need the owner's click in the keeper's window; c: only when the version is a changed one (KH_CHANGED).
 *   HOW A CARD ENDS: K_CARD 1, K_CARD 2 after the yes, then K_END 0 done; -EACCES the owner said no; -ETIMEDOUT nobody answered; -ECANCELED W_DROP, or
 *   another card took its place; -EPERM it was not offered at all; anything else: it was tried and did not work.  `why`: the sentence for the owner.
 *
 * THE NUMBER OF THE CONTRACT: KP_CONTRACT.  The header, K_HELLO and W_HELLO never change.  A new message or a new field at the end of one is no
 *   new number (kp_g*: a field that is missing is 0 or "", more than one knows is skipped).  Another meaning or a field taken away is.
 *   The keeper speaks every number from KP_OLDEST on.  A version outside: it is never started when its folder says so (`contract`), else
 *   ended after W_HELLO; the original starts, and K_HELLO's `say` has the sentence kp_too_old() makes.  Nothing of it is deleted.
 *
 * CHANGING DeviOS (own.h has the words change, part, set, and what happens once the owner said yes)
 *   The project "devios" (KP_DEVIOS), one, always in K_PROJECTS once its source is there: DeviOS's source as this computer has it, DeviBuilder's own in it.
 *   W_OPEN unpacks /usr/src/devios.tar the first time (K_LINE says how far); its "file" lines are the changed files only (all of them: W_SEARCH
 *   KG_NAME), and names have folders there: "user/shell/sh_taskbar.c".  Its changes: .changes/N/{name,before/FILE,after/FILE}: each file as it was
 *   before change N and as N left it.  With that one three-way merge does both: taking N back (base after, theirs before) and bringing
 *   it over to a newer DeviOS (base before, theirs after).  What the owner edits by hand belongs to the open change.
 *   1 find      W_SEARCH, W_READ.  The window makes parts by line numbers and the outline from the whole text
 *   2 change    W_CHANGE opens one (new or old), then W_WRITE.  A source that protects, the switch off: K_END -EPERM and one plain sentence
 *   3 parts     W_PARTS: which parts hang on what is changed, from the build files; the kind and the flags of each (OWN_*, OWN_F_*)
 *   4 build     W_KIT KK_BUILD: only those parts, with DeviOS's own compiler in the fence.  K_LINE "part PATH same|new|failed WHY"
 *   5 try       W_KIT KK_LOOK with a program's PATH as the word: off screen, as an app.  KK_TRY for what has no window: an add-on's or a core's symbols
 *               and ABI against the running core, both patches of dvpatch; K_LINE "try PATH ok|no|live|restart WHY".  It loads nothing
 *   6 offer     W_OFFER.  The keeper builds the card from its own build's record: the change's name, each part in plain words, restart or not, what can
 *               go wrong; the window's text stands there as "DeviBuilder says".  OWN_F_DISK: a second click.  OWN_F_PROTECTS: the other card, and
 *               only with the switch on.  OWN_BOOT: refused with a sentence.  Yes: own_put()
 *   7 keep      the keeper asks "Keep it?" in its window.  K_STATE says each step to the window; after a restart, or when the window itself
 *               was the change, K_CHANGES has it
 *   back        W_BACK N: the source without N; nothing clashes: built, and a card.  W_BACK 0: a card, then own_all_back(); the source of the changes stays
 *   update      K_HELLO has KH_BEHIND, changes are "behind".  W_BRING N (0: all that are behind): the new original comes into the project, each change is
 *               merged: K_TEXT "FILE same|merged|clash" lines, K_END's `more` is how many clash.  Those have the marks <<<<<<< ======= >>>>>>>;
 *               the model mends them (W_READ, W_WRITE), then 4 to 7 as for any change.  KK_BUILD refuses a file with marks
 *   the switch  "DeviBuilder may change the parts that protect this computer": Settings starts `dv-builder --protect`, the keeper's window asks.  The
 *               window only hears of it: KH_PROTECT, K_NEWS.  There is no message that turns it on, and there must never be one
 *   unfenced    "Run DeviBuilder outside the fence" (off by default): the same kind of switch, OWN_UNFENCED.  `dv-builder --fence` and W_SHOW KS_FENCE open
 *               the keeper's card; only a click there writes it.  On: the window's next start skips dv_fence(DVF_ENTER).  K_NEWS 6 on, 7 off; KH_UNFENCED
 *   an app out  "Run NAME outside the fence" (off by default), one for each app the window makes, by its id: OWN_APPS_OUT/ID.  W_CARD KC_OUT (the
 *               model's ask_outside_fence, the owner's link) and the first "fence refused" of a trial run open the keeper's card; only a click there
 *               writes it, in Full mode too.  W_INFENCE and `dv-builder --app-fences` put the fence back.  K_PROJECTS ends with the list
 *
 * FULL MODE (docs/keeper.md): the owner has clicked once in the keeper's window that nothing asks them any more.  What is marked C and c above goes on at
 *   once then: K_CARD 2 comes without a K_CARD 1, "Keep it?" is not asked, a trial that runs is kept by itself.  W_FULL 1 only opens that window, as
 *   `dv-builder --full` does; W_FULL 0 turns it off at once.  There is no message that turns it on, and there must never be one.
 *
 * WHICH VERSION RUNS: KP_DIR/which, three lines "run=N", "before=N", "trying=N" (0: the original), written whole (.new, rename).
 *   start     trying != 0 when the keeper starts: that trial never ended (a crash, a power cut): given up.  Then `run` starts.
 *   switch    W_OFFER with a part OWN_F_WINDOW and the owner's yes: other parts first (own_put), then the keeper copies program and source to
 *             VERSIONS/N (with `contract`, `sha256`, `words`, `set`: own.h's), the talks to KP_DIR/talks-N, writes trying=N; K_BYE; W_SAVED or KP_BYE_MS; the
 *             process is ended; N starts with KH_TRIAL.
 *   up        W_HELLO within KP_HELLO_MS, W_UP within KP_UP_MS of the start.
 *   confirm   after W_UP the KEEPER's window asks "Keep this DeviBuilder?" KP_KEEP_MS long.  Keep: before=run, run=N, trying=0.
 *   given up  Go back, no answer, its end, k->err, no W_ALIVE: trying=0, `run` starts with `say`.  Its talks go to KP_DIR/talks-N-given-up and
 *             the copies come back.  VERSIONS/N stays: it can be tried again.
 *   later     a kept version that ends badly starts again once; twice within KP_BAD_MS: `before` runs (then the original), `say` says so.
 *   original  "DeviBuilder (original)" in Start: `/usr/bin/dv-builder --original` runs the original this once; `which` stays.
 *   an update of DeviOS: the sha256 of the original differs from `original` in VERSIONS/N: K_HELLO has KH_NEWER, the window offers to bring the
 *   changes over (W_BRING).  The version runs on as long as its contract is spoken.
 *   The window closes: it ends with 0 after W_BYE; the keeper ends too when no card, action or app of its is left. */
#ifndef KEEPER_H
#define KEEPER_H
#include <stdint.h>
#include <stddef.h>
#include "dvsys.h"
#include "own.h"

#define KP_CONTRACT 1
#define KP_OLDEST   1

#define KP_DIR      "/var/lib/devios/devibuilder"
#define KP_WHICH    KP_DIR "/which"
#define KP_VERSIONS KP_DIR "/versions"
#define KP_TALKS    "/var/lib/devios/session/devibuilder"
#define KP_CHAT_DIR ".local/share/devios/helpchat"         /* the Help chat's talk, below the account's own home: it stays hers */
#define KP_ORIGINAL "/usr/lib/devibuilder/dv-builder"
#define KP_DEVIOS   "devios"             /* the project's id, below /home/user/Projects */
#define KP_FD_IN    0
#define KP_FD_OUT   3
#define KP_HELLO_MS 10000
#define KP_UP_MS    20000
#define KP_KEEP_MS  60000
#define KP_BYE_MS   3000
#define KP_ALIVE_MS 5000                 /* K_ALIVE so often, */
#define KP_DEAD_MS  15000                /* and no W_ALIVE for so long: it hangs */
#define KP_BAD_MS   60000
#define KP_OPEN_MAX 48                   /* requests at once: up to 8 sessions of the window, each with its model, a tool and an app */
#define KP_LOG_BURST 65536               /* bytes of the window's prints for the log, and so many a second after that */
#define KP_LOG_RATE  8192

/* ------------------------------------------------------------ on the wire: 16 bytes, then len bytes of fields; all numbers little-endian */
#define KP_MAGIC 0x314B5644u             /* "DVK1" */
struct kp_head { uint32_t magic; uint16_t type, zero; uint32_t id, len; };
/* a number: 4 bytes.  A text: its length (4 bytes), its bytes, a 0 byte that does not count. */

#define KP_KB 1024u
#define KP_MB (1024u * 1024u)
/* X(name, number, most bytes, fields): u number, t text.  Window to keeper; R: a request */
#define KP_FROM_WINDOW(X, R) \
    X(W_HELLO,    1,  1 * KP_KB)  /* u contract, t its own name for itself */ \
    X(W_UP,       2,       64)  /* its window is there and was painted */ \
    X(W_ALIVE,    3,       64)  /* the answer to K_ALIVE */ \
    X(W_SAVED,    4,       64)  /* after K_BYE: the talk is on the disk */ \
    X(W_BYE,      5,       64)  /* the owner closed the window: cards that wait are not done */ \
    X(W_HIDDEN,   6,       64)  /* after K_HIDE: its window is gone from the screen */ \
    X(W_DROP,     7,       64)  /* u the request that is not wanted any more (Stop, New, Close the app) */ \
    R(W_MODEL,   16, 32 * KP_MB)  /* u KM_*, t the body -> K_DATA each "data:" line or the whole answer, K_END (NE_*, HTTP's number) */ \
    R(W_PROJECTS,17,       64)  /* -> K_PROJECTS */ \
    R(W_OPEN,    18,  1 * KP_KB)  /* t project, "" none: the one that all below is about -> K_TEXT "file NAME SIZE", "build N" lines */ \
    R(W_READ,    19,  1 * KP_KB)  /* t file -> K_TEXT, whole; parts, search and outline are the window's */ \
    R(W_WRITE,   20, 300 * KP_KB) /* t file, t text: whole or not at all */ \
    R(W_KIT,     21, 16 * KP_KB)  /* u KK_*, t word or build, u n, n times t step -> K_LINE, K_PIC; KK_RUN goes on until the app ends */ \
    R(W_NEW,     22,  1 * KP_KB)  /* C  t name ("": the keeper asks the owner), u python -> K_CARD, K_TEXT its id */ \
    R(W_CARD,    23,  1 * KP_KB)  /* C  u KC_*, t project, (KC_OUT: t why, the model's words, may be "") -> K_CARD; KC_DELETE: K_TEXT ID-TIME */ \
    R(W_NONET,   24,  1 * KP_KB)  /* t project: the internet is taken back, no click */ \
    R(W_ACTS,    25,       64)  /* -> K_TEXT, act_spec() */ \
    R(W_ACT,     26, 300 * KP_KB) /* C  t name, t arguments -> K_CARD, K_TEXT the line, K_TEXT for the model, K_TEXT what it wrote; refused: K_TEXT why */ \
    R(W_FACT,    27,  8 * KP_KB)  /* (c: KF_FILE, KF_FOLDER)  u KF_*, t path or word, u lines, u only problems -> K_TEXT */ \
    R(W_SCREEN,  28,       64)  /* c  u 0 take it, 1 the whole of the last one again, 2 its front window -> K_ATTACH */ \
    R(W_FORGET,  29,       64)  /* the picture was sent or taken away */ \
    R(W_PICK,    30,       64)  /* the keeper's file window -> K_ATTACH */ \
    R(W_CLIP,    31,       64)  /* c  -> K_ATTACH */ \
    R(W_SHOW,    32,       64)  /* u KS_*: the keeper shows it in its own window */ \
    R(W_OFFER,   33,  8 * KP_KB)  /* C  devios: u build, t what changes and what can go wrong, the model's words -> K_LINE, K_CARD; 0: it is in, "Keep it?" is asked */ \
    R(W_PARTS,   34,  1 * KP_KB)  /* devios: t file, "" all that is changed -> K_PARTS */ \
    R(W_CHANGE,  35,  1 * KP_KB)  /* devios: u change, 0 a new one, t its name -> K_TEXT its number: W_WRITE belongs to it from now on */ \
    R(W_CHANGES, 36,       64)  /* -> K_CHANGES */ \
    R(W_BACK,    37,       64)  /* C  devios: u change, 0 all -> K_TEXT as W_BRING, K_LINE, K_CARD */ \
    R(W_BRING,   38,       64)  /* devios: u change, 0 all that are behind -> K_TEXT "FILE same|merged|clash" lines; more: how many clash */ \
    R(W_SEARCH,  39,  1 * KP_KB)  /* the open project: u KG_*, t word, t below this folder ("" all), u lines at most -> K_TEXT "FILE:LINE: text" */ \
    R(W_FULL,    40,       64)  /* u 0 turn Full mode off, 1 show the keeper's window for it */ \
    R(W_DELETE,  41,  1 * KP_KB)  /* t file of the open app's project: it is taken away (/undo of a file the model made); not in the project DeviOS */ \
    R(W_USE,     42,  1 * KP_KB)  /* t project, "" none; t the session's name, "" one only: what follows is about it, as after W_OPEN, but nothing is read or run */ \
    R(W_INFENCE, 43,  1 * KP_KB)  /* t project: "Put the fence back" for this app, no click (as W_NONET); the way out is only KC_OUT's card */ \
    R(W_FOLDER,  44,  2 * KP_KB)  /* u KD_*, t a path (KD_PATH) or a project (KD_FORGET) -> K_TEXT the folder project's id */
/* Keeper to window; id 0: not an answer */
#define KP_FROM_KEEPER(X, R) \
    X(K_HELLO,   64,  8 * KP_KB)  /* u KP_CONTRACT, u KP_OLDEST, u KH_*, u its version, t DeviOS's release, t the model's name or "", t say */ \
    X(K_ALIVE,   65,       64)  /* answer W_ALIVE */ \
    X(K_BYE,     66,  1 * KP_KB)  /* save, W_SAVED, end; t why, for the log */ \
    X(K_HIDE,    67,       64)  /* for the picture of the screen: close the window (the toolkit cannot hide one), W_HIDDEN */ \
    X(K_SHOW,    68,       64)  /* open it (again): after K_HIDE, and when the owner starts DeviBuilder once more */ \
    X(K_SAY,     69,  4 * KP_KB)  /* t a line for the owner: view_say */ \
    X(K_NEWS,    70,       64)  /* u 1: the clipboard has text (ui_clip_has_text); 2, 3: the switch for the protecting parts is on, off; 4, 5: Full mode is on, off */ \
    X(K_MODEL,   71,  1 * KP_KB)  /* t the model's name in the settings has changed */ \
    X(K_END,     80,  8 * KP_KB)  /* u 0 or -errno (NE_* for W_MODEL), u more (HTTP's number, an exit code, a build), t why, a sentence for the owner */ \
    X(K_TEXT,    81,  2 * KP_MB)  /* t */ \
    X(K_LINE,    82,  8 * KP_KB)  /* t one line of the kit's */ \
    X(K_PIC,     83,  6 * KP_MB)  /* t name (the file's, of the line "shot PATH WxH" before it), t PNG: a picture of a look, checked and packed anew */ \
    X(K_ATTACH,  84, 12 * KP_MB)  /* u 1 text 2 PNG 3 JPEG, u screen (struct att), t name, t about, t the bytes, t the front window's title or "" */ \
    X(K_PROJECTS,85, 64 * KP_KB)  /* u n, n times: t id, t name, u python, u build, u in Start, u internet; then u m, m times t id: the apps outside the fence; then u k, k times: t id, t name, t path ("~/Documents/myproject"): the folders the owner opened, the newest first */ \
    X(K_CARD,    86,  1 * KP_KB)  /* u 1 waits for the click, 2 the owner said yes and it runs, t title, u KCF_* */ \
    X(K_DATA,    87,  4 * KP_MB)  /* t */ \
    X(K_PARTS,   88, 64 * KP_KB)  /* u n, n times: t PATH ("core"), t plain words ("the taskbar and Start"), u OWN_PROGRAM.., u OWN_F_*, u KB_* */ \
    X(K_CHANGES, 89, 64 * KP_KB)  /* u the open one, u n, n times: u change, t name, u OWN_MADE.., u its parts' kinds (bits 1 << OWN_*), u their OWN_F_*, u DeviOS build */ \
    X(K_STATE,   90,  1 * KP_KB)  /* u change, u OWN_*, t a sentence for the owner */
#define KP_ENUM(n, v, m) n = v,
enum { KP_FROM_WINDOW(KP_ENUM, KP_ENUM) KP_FROM_KEEPER(KP_ENUM, KP_ENUM) };
enum { KH_CHANGED = 1, KH_TRIAL = 2, KH_NEWER = 4, KH_BEHIND = 8, KH_PROTECT = 16, KH_FULL = 32, KH_UNFENCED = 64 };     /* .., .., .., changes wait for W_BRING, the switch is on, Full mode is on, the window runs outside the fence */
enum { KM_PROPS = 1, KM_MODELS, KM_CHAT };
enum { KK_BUILD = 1, KK_LOOK, KK_RUN, KK_LOOKUP, KK_BACK, KK_TRY, KK_GUIDE };      /* KK_GUIDE: K_TEXT, the word "" how apps are written, "devios" the guide to DeviOS's source */
enum { KC_ADD = 1, KC_REMOVE, KC_NET, KC_OUT, KC_DELETE };  /* KC_OUT: "Run NAME outside the fence?" (own.h, OWN_APPS_OUT); for one that is out already: "Put the fence back".
                                                 * KC_DELETE: "Delete NAME?", always a card (Full mode too); yes: K_TEXT the trash folder's name, ID-TIME (kp_ask.c) */
enum { KF_COMPUTER = 1, KF_LOG, KF_NUMBERS, KF_PROGRAMS, KF_DISKS, KF_FILE, KF_FOLDER, KF_PACKAGES, KF_FIND, KF_LARGEST,
       KF_DIAG, KF_WATCH };     /* KF_DIAG: t "NAME" or "NAME PID" of kp_diag.c's fixed list; KF_WATCH: t the pattern, u lines = minutes (1-30) */
enum { KS_HISTORY = 1, KS_VERSIONS, KS_CHANGES, KS_FENCE, KS_CARD };     /* KS_FENCE: the card for "Run DeviBuilder outside the fence"; it only opens it.  KS_CARD: the card that waits, once more on top */
enum { KCF_ALWAYS = 1, KCF_AGAIN = 2 };         /* K_CARD: the card offers "Always"; it went without a card, "Always" was clicked on the same one before */
enum { KG_TEXT = 1, KG_NAME, KG_DEFINED, KG_USED, KG_DIFF };  /* W_SEARCH: in the text, in file names, where it is defined, who uses it; devios: what a change did, the word is its number, "0" all */
enum { KB_NOT, KB_SAME, KB_NEW, KB_FAILED };                 /* K_PARTS: not built yet, byte for byte DeviOS's, another one, it does not build */
enum { KD_PICK = 1, KD_PATH, KD_FORGET };                   /* W_FOLDER: the owner chooses a folder in the keeper's window; the keeper's card "Open FOLDER as a project?" (in Full mode too,
                                                 * never "Always"; a folder that is open already, or an app's, needs none); out of the list, its files stay.  -ECANCELED: none was chosen */

/* ------------------------------------------------------------ kp_pipe.c, the same file in both programs.  One thread; only kp_wait waits.
 * The other side is not believed: a wrong header, a length over the table's, a type that is not its to send, a request number that does
 * not rise: k->err, and nothing more is read.  The keeper then ends the window. */
enum { KP_OK, KP_E_GONE, KP_E_BAD, KP_E_LONG, KP_E_ORDER, KP_E_FLOOD, KP_E_MEM };
#define KP_QUEUE   (48 * KP_MB)             /* waits to be written: more is -ENOBUFS */
#define KP_PARKED  (48 * KP_MB)             /* read and not taken yet: then no more is read */
#define KP_NPARKED 4096
/* the keeper's patience: so much at once, and so much more each second.  Then it reads slower; KP_FLOOD_MS of that is KP_E_FLOOD */
#define KP_BURST_MSG  1000
#define KP_RATE_MSG   200
#define KP_BURST_BYTE (96 * KP_MB)
#define KP_RATE_BYTE  (16 * KP_MB)
#define KP_FLOOD_MS   5000

struct kp_msg { struct kp_msg *next; uint32_t type, id, len; char *d; };   /* d[len] is 0 */
struct kp_out { struct kp_out *next; uint32_t n, at; char d[]; };
struct kp {
    int rfd, wfd, keeper, err;
    struct kp_head h; uint32_t hn;       /* the header that is being read */
    struct kp_msg *cur; uint32_t got, cap;
    struct kp_msg *in, **in_end; uint32_t nin, bin;
    struct kp_out *out, **out_end; uint32_t bout;
    uint32_t last_id;                    /* the window: given out; the keeper: seen */
    uint64_t moved;                      /* when something of ours was last taken */
    int64_t tm, tb; uint64_t t_fill, t_low;
};
void kp_open(struct kp *k, int rfd, int wfd, int keeper);   /* both ends become non-blocking; SIGPIPE is ignored from now on */
void kp_close(struct kp *k);
int  kp_run(struct kp *k);                                  /* reads and writes what goes now; k->err */
int  kp_poll(const struct kp *k, struct dv_pollfd p[2]);    /* what to wait for (fd -1: not that one); returns ms to wait at most, -1: any time */
int  kp_stuck(const struct kp *k);                          /* ms since the other side last took something, 0 when nothing waits */
struct kp_msg *kp_next(struct kp *k);                       /* the next message or 0; kp_free() it */
struct kp_msg *kp_wait(struct kp *k, uint32_t id, int ms);  /* the window, for quick things: the next message with this number; others stay for kp_next */
void kp_free(struct kp_msg *m);

/* sending: struct kp_w w = { 0 }; kp_u(&w, 1); kp_t(&w, "x", -1); kp_send(&k, K_END, id, &w);   w is empty again afterwards.
 * 0, -ENOBUFS (the queue is full: nothing was sent), -EMSGSIZE, -EPIPE, -ENOMEM */
struct kp_w { char *p; uint32_t n, cap; int bad; };
void kp_u(struct kp_w *w, uint32_t v);
void kp_t(struct kp_w *w, const char *s, long n);           /* n < 0: up to the 0 */
int  kp_send(struct kp *k, int type, uint32_t id, struct kp_w *w);     /* w 0: no fields */
long kp_ask(struct kp *k, int type, struct kp_w *w);        /* the window's request: its number, or -errno */
int  kp_end(struct kp *k, uint32_t id, int rc, uint32_t more, const char *why);     /* K_END */

/* reading: struct kp_r r = kp_fields(m); uint32_t n = kp_gu(&r); const char *s = kp_gt(&r, 64, &len); if (r.bad) ... */
struct kp_r { const char *p, *e; int bad; };
struct kp_r kp_fields(const struct kp_msg *m);
uint32_t    kp_gu(struct kp_r *r);
const char *kp_gt(struct kp_r *r, uint32_t max, uint32_t *len);        /* never 0; longer than max: bad.  len 0: bad when a 0 byte is in it */

int  kp_speaks(uint32_t contract);                          /* 1: this keeper speaks with it */
const char *kp_too_old(uint32_t contract);                  /* else what the owner is told */
const char *kp_err(int err);                                /* for the log */
#endif
