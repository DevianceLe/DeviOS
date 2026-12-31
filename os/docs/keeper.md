# DeviBuilder in two programs, and how it changes DeviOS

DeviBuilder can change everything in DeviOS, itself and the kernel too. So that a changed DeviBuilder can never do more than ask, the part that
asks (the window) and the part that does (the keeper) are two programs with a pipe each way between them. This page is for developers: who holds
what, how a change of DeviOS goes in and comes back, and Full mode. Users find DeviBuilder itself in [devibuilder.md](devibuilder.md).

**The contract is [`apps/keeper/keeper.h`](../apps/keeper/keeper.h):** its first comment says who holds which file, which function goes where, how a
version starts, is confirmed, given up and gone back from, and how a change of DeviOS goes from the wish to "Keep it?"; its tables are the messages
with their fields and limits. **What happens on the disk and in the kernel is [`apps/keeper/own.h`](../apps/keeper/own.h):** the record, the
originals, the states, the order in which a set goes in and comes back, an update, Recovery, the kernel's second list. This page is the way in.

| | keeper | window |
|---|---|---|
| Source | [`apps/keeper/`](../apps/keeper/kp_int.h) (`kp_int.h` says which file does what), `apps/actions/`, the network part of `apps/chat/` | the rest of `apps/builder/`, the talk and its view |
| File | **`/usr/bin/dv-builder`** | `/usr/lib/devibuilder/dv-builder`, or a changed version in `/var/lib/devios/devibuilder/versions/N/dv-builder` |
| Changed by DeviBuilder | never | yes |
| Runs | as an ordinary program | behind the fence ([fence.md](fence.md)): its window, sound, and the folder with the talks |
| Its own windows | the cards, "Keep this DeviBuilder?", the file window, the name of a new app, the history | the talk |

**Why the keeper keeps the old file name:** the compositor answers "was this card in plain sight?" and "which window is in front?" only to a program at
`/usr/bin/dv-builder`. Under another name no click on a card would count. It also lets the Start menu and a restore after an update find the right program.

The keeper alone reaches the model, with the settings of `/etc/devios/chat.conf` ([devibuilder.md](devibuilder.md#connect-your-own-language-model)).

## Using the pipe

[`kp_pipe.c`](../apps/keeper/kp_pipe.c), `$(KP_OBJS)` in `mk/keeper.mk`:

- After every event: `kp_run()`, then `kp_next()` until it gives 0, then look at what `kp_poll()` says (it changes: look again each time).
- Sending never waits. `-ENOBUFS`: 48 MB are waiting already; the window says that it is busy, the keeper looks at `kp_stuck()`.
- `k->err` is the end of this window: kill it, `waitpid`, `kp_close()`, start the one that is due.
- While much is queued for the window (over 1 MB), the keeper stops reading from the model.
- `kp_gt()` and `kp_gu()` check lengths only. **What a name, a number or a text means, the keeper checks again**, whatever the window checked: `proj_file`
  for files, `id_ok` for projects, the steps of a look, `act_propose` for actions ([actions.md](actions.md)), `plain_text` for everything on a card.

## The keeper as it runs

- **Starts:** the session manager has one process of the app `devibuilder` and passes each further start on. A start in a terminal goes to
  `app launch devibuilder ARG` by itself. ARG: `--original` (the unchanged window), `--protect` (the switch for the protecting parts), `--full` (Full
  mode), `--changes`, `--versions`, `--undo-all`, `--undo-back`. The keeper listens to the session on a connection of its own, because the toolkit passes
  "started once more" and "save, an update comes" to windows only, and it mostly has none.
- **Cards** ([`kp_card.c`](../apps/keeper/kp_card.c)): a new window each, so it lies on top. A fenced window may be put over it, but then no click on the card
  counts. A click counts when the button went down half a second after the card came, and the compositor says that all of it was in plain sight for that
  time. At most 12 cards and 20 other windows a minute. Under "DeviBuilder says" stand the window's words, each line marked; everything else is the
  keeper's own.
- **An offer of a change** ([`kp_os.c`](../apps/keeper/kp_os.c)): the kit's record of the build (`appkit devios built`) is read, the kind of each part
  follows from its path, and the bytes are copied to `own/sets/G` before the card is drawn; exactly those go in.
- **A changed window** asks for a file, a folder, the screen's picture and what was copied with a card each time; the original window does not.
- **The desktop ends** (a crash, or a changed compositor): the keeper starts itself anew as soon as there is one, with the same talk, and asks.
- For a short while after a new `linux.ko` replaced the running one, or after a crash of it, nothing can get behind the fence; the keeper says so in a
  small window and tries again every 3 seconds.
- `/usr/bin/appkit` is one of the protecting parts too: it puts the fence around apps, and the keeper learns from it what a build is made of.
- **An update of DeviOS while it is open:** a new keeper or window starts anew with the same talk and the half-typed wish. When the update leaves both
  alone, the keeper sees that the record changed and tells the window that your changes wait to be brought over.

## A change of DeviOS

| It ends up in | How it goes in | How it comes back by itself |
|---|---|---|
| a program | a new file; the program starts anew | the file before, from `own/sets` or `own/orig` |
| an add-on | live, like an update's; the kernel asks its second list | the crash fall-back that is there, then the file before |
| the core | a live patch when one can be made, else the other kernel slot and one try | the patch is taken out again, or the slot before at the next start |
| a protecting part | only with the switch on, and a card that looks different | as above |
| the boot sector, stage 2 | never | |

- A **change** is what was wished; a **set** is what goes in at once. Two changes can be in one program, so one is taken back by a new set without it.
- [`own_rec.c`](../apps/keeper/own_rec.c) reads and writes the record, [`own.c`](../apps/keeper/own.c) does the rest (`$(OWN_OBJS)`; the second half of
  `own.h` says what each call gives back). The record is whole or refused; when it is refused, "start without my changes" goes by DeviOS's signed list.
- **Every way in and out ends in `go_to(set)`:** every file any set names becomes what that set has, or DeviOS's original. The record says first where it
  goes, so a power cut anywhere is mended by doing it again. What neither DeviOS nor the record put there is left alone.
- **`dv-recovery` is the guard**, not the keeper: `own-watch N` waits for the answer (with no window, since the compositor or the keeper may be what
  broke), `own-start` gives up a trial that a restart ended. `linux.ko` starts it before the first daemon, and the desktop waits for it (15 seconds at
  most, and only when there is a record).
- **An add-on on trial counts only in the start it was tried in** (the kernel's second list, [`kernel/modtrust.c`](../kernel/modtrust.c)). One that hangs
  the computer is refused by the next start, which takes Recovery's kept copy until `own-start` has put the file back.
- **An add-on that keeps its data while it is replaced:** your own build and DeviOS's can follow each other because DeviOS's compiler lays out static data as
  `gcc` does. Check that again after a change of the compiler.
- **One of several changes is taken back:** what stays is built anew, tried, and asked about like something new ("Keep DeviOS without ...?").
- **The core and live patches:** a patch fits only the core that runs. A core that DeviOS's own compiler built from the same source (DeviOS's
  self-build, `devios-rebuild`) is, byte for byte, what the kit builds of that source here, so a change of the core goes in as a live patch, as an
  update's does. A core that `gcc` built on a PC gives other bytes, and the first changed core takes a restart ([self-kit.md](self-kit.md)).
  `try core` compares with the core that runs, not with `/boot/kernel.bin` (`core_runs()` in [`src_build.c`](../apps/appkit/src_build.c)):
  `/proc/modset`'s id as loaded, or, when updates patched it, `/proc/livepatch`'s release against the installed one. **A restart only** when a new
  core waits for its restart, the core runs patched to another release, an own patch is in already, the ABI changed, or no patch can be made
  (assembly, the linker script, `KABI_HASH`, a changed form of running data: [small-core.md](small-core.md)); `try core restart WHY` says which.
- **A set where a program breaks after it was kept** goes back by itself only through the session's "Use the previous version"; else Recovery.
- **Protecting sources** are named in `own.h` by file name without folder. While the switch is off, the object made of each must be DeviOS's, byte for
  byte, so a changed header does not change them either. **The switch** is turned on in the keeper's own window; Settings cannot do it, since Settings can
  be changed too.

## Undo all DeviBuilder changes to DeviOS

In DeviBuilder's side panel ("DeviOS itself"), in Settings > Recovery, and on Recovery's screen ([recovery.md](recovery.md)). `dv-builder --undo-all`
shows the keeper's own card. The list and the doing are [`user/recovery/rec_undo.c`](../user/recovery/rec_undo.c): programs, add-ons, the core,
DeviBuilder's window, and the settings files below `/etc/devios` that DeviBuilder itself wrote. One question, never a restart. A copy goes to
`own/undone`, and `dv-builder --undo-back` ("Take the last undo back") puts it in again as a change on trial. The apps you made stay.

**Only what DeviBuilder wrote.** [`own_conf.c`](../apps/keeper/own_conf.c) keeps a copy of each settings file before DeviBuilder's first change, and
also `OWN_CONF/wrote`: around each action and command (`act_run.c`: `own_conf_mark(0)` before, `own_conf_mark(1)` after) each settings file that
changed in between gets `w SHA PATH` (DeviBuilder's); one that changed before it since the last look is someone else's: the copy takes its bytes and it
gets `o - PATH`. The undo takes back a file only when its content now is the SHA DeviBuilder wrote (made: removed; deleted: back; changed: the content
right before DeviBuilder's action). Every other file that differs is "changed by someone else, left as it is" in the list and on the card. What a
changed program of a set writes by itself while it runs counts as someone else's.

In a terminal: `dv-recovery own` lists the changes, `dv-recovery own-back --list` shows what the undo puts back, `--yes` does it (without a flag it asks
on the terminal).

## Full mode

Off after every install. While it is on, nothing asks you any more: not before an action, a command, a file of a changed window or a change of DeviOS,
and not "Keep it?".

- **On:** one click in the keeper's window (`dv-builder --full` opens it; DeviBuilder's panel only opens it too). The state is `own/full`, beside the
  switch for the protecting parts and guarded as well. No message, action or file of the window turns it on. **Off:** one click in the red row over every
  talk, or in the panel's foot.
- **Where it is decided:** `req_ask()` ([`kp_ask.c`](../apps/keeper/kp_ask.c)) for every request, `trial_tick()` and `trial_begin()` (`kp_os.c`) for a change
  on trial, `ver_up()` ([`kp_ver.c`](../apps/keeper/kp_ver.c)) for a new window. A change stays by itself 5 seconds after `dv-recovery` said that all of it
  runs, one with a new core after 20 seconds.
- **A changed core** is restarted into with the updater's own rules: nobody there for two minutes, nothing it would cut off, a minute's notice, and not at all
  when restarts are set to be only offered ([updater.md](updater.md)). DeviBuilder says that it waits.
- **What goes on as before:** `dv-recovery` takes back what breaks, a new core has one try, Recovery can undo the changes, every change can be taken back, and
  the boot sector and stage 2 are never touched.
- **The record** (`history.txt`, "What DeviBuilder did") gets a line marked "(Full mode)" for each thing, with the command's text, before it starts. The
  actions refuse to touch it.
- **Three things stay shut, and the record with them:** drives (erase, format, partition), the keys for updates and packages, saved passwords and sign-ins.
  All of it is in [`apps/actions/act_full.c`](../apps/actions/act_full.c), with a switch for each at the top. The model gets the refusal as a sentence.

**What this holds, and what not.** A command runs as the administrator with no fence around it. `full_text()` reads its words, the paths in them and the
scripts it names. That stops mistakes and plain requests. It does not stop a command that hides what it does (a name put together from pieces, a program
made a moment ago), and such a command can also write to the record or to `own/full`. The switch's window says so.

- The red row is drawn by DeviBuilder's window, which DeviBuilder may change. When in doubt, open the keeper's own window: it says what is so.
- The kernel's write gate holds for every command: fixed drives other than the one DeviOS runs from stay read-only. The one it runs from is not held by it.
- What a command changed is not undone by turning Full mode off. Only changes of DeviOS can be taken back, and the files that `write_file` and `delete_file`
  kept a copy of.

## Apps outside the fence

Each app DeviBuilder makes has its own switch "Run NAME outside the fence", off by default: the app runs behind the fence ([fence.md](fence.md)), as
before. For an app that has to change the system, you can let it out.
- **On:** only a click on the keeper's card "Run NAME outside the fence?" (Allow, Not now). The card says that outside the fence the app can do whatever
  your account can, that it holds for this app only, from its next start, in DeviBuilder and from Start, for its later versions too, that its build
  and DeviBuilder's looks stay fenced, that a shared or exported copy is fenced elsewhere, and that changes of DeviOS and the kernel go the own way as
  before. The card is `owner_only` (`kp_int.h`): `req_ask()` shows it in Full mode too and never offers "Always" for it.
- **Who opens the card:** the model with `ask_outside_fence` (its reason stands under "DeviBuilder says"), your link at the app ("Fence: on · run it
  outside"), and the keeper itself at the first `fence refused` line of a trial run (once per app while the keeper runs). "Not now" holds until the
  keeper ends: the model's next ask is refused without a card.
- **The state** is `own/unfenced-apps/ID` (own.h), beside `own/unfenced`, written only when the card's yes comes. It is read with more checks than the
  keeper's own switch: a plain file of the reader's own that others may not write, in folders that are no links and that others may not write, and a
  good id; anything else counts as the fence. It is by the app's id, so later builds keep it; a new app with the same id starts fenced.
- **Off:** "Put the fence back": at the app in DeviBuilder (no click needed: the safe way), on the same card when it is out, and in Settings >
  DeviBuilder > Apps outside the fence (`dv-builder --app-fences`).
- **What it does:** `appkit open` and `appkit run` skip `DVF_ENTER` for that app ([`ak_fence.c`](../apps/appkit/ak_fence.c), `ak_run.c`). Logs name no
  app; the history ("What DeviBuilder did") names it.
- **What this holds, and what not:** like the keeper's own switch, any program that runs outside the fence (also such an app) could write the file.

## A card that needs no click: try_program

`try_program` compiles and runs a small C test behind the fence ([actions.md](actions.md)): it reads what any app may and writes only its own folder,
so the keeper asks nobody, in any mode. The card's `fenced` (made only by act_table.c's `m_try`) lets `req_ask()` take it as Full mode takes a card;
the history writes "(behind the fence)". A test the fence would refuse says so in its output ("refused open /etc/passwd").

## Several sessions side by side

Up to eight talks run at once, like several helpers working side by side. Each has its own project (an app, DeviOS itself or none), its own
answer, calls, card, to-do list, `/undo` and app. All of it is in `apps/builder/bld_sess.c`:

- **Each session's variables.** The window was written for one talk, so its variables stayed. Each file names the ones that belong to a talk, the
  session that is loaded has them, every other session keeps a copy, and `sess_use()` swaps them (tens of KB; a session's messages are an array
  of its own, and only the pointer moves). Every answer from the keeper remembers its session and is handled with that session loaded; the
  window's events, the picture and the timer go to the session on screen. A session that is not shown draws nothing.
- **Opening one.** **New session** (the button at the left, `+ new session` in the Terminal look, `/new`, or the `+` in the row of sessions;
  Ctrl+P lists it) opens a session beside the others when the open one has something in it; an old session from the list opens beside the others
  too. The row of sessions over the talk (from two sessions on) shows each one's state: at work, waiting for your click, waiting for its turn at
  the model, or done (a tick until you look). Its `×` closes one; the talk goes into the list of old sessions.
- **A new session is clean:** no project ("Just talk"), an empty talk, every variable as at the start. It works on a project only when you pick one
  (at the left, `/sessions`) or name it to the model (`new_project`, `change_devios`). When the open session has nothing in it, or eight are open,
  New session does not open a tab: that session begins again in its place: its talk goes into the list of old sessions, it leaves its project, its
  app ends, its card, undo, to-do, claims and wish are dropped. Closing the last one does the same. The tabs that come back at the next start and an
  old session opened from the list keep what they had. The wish behind "Change DeviOS" is each session's own, and a closed session's claims on
  files go when it closes.
- **`/fork`:** a new session beside the open one, on the same project, with a copy of the talk so far (its state file is copied to the new
  session's talk and read there). Messages, summary, to-do, model and Build or Plan come along; its `/undo`, the files it holds, its card and its
  app stay with the original, which goes on as it was. The fork's tab says "(fork)". Not while the session answers or a card waits (Esc twice
  first), and not with eight open.
- **Talk files.** A project's first talk stays `project-ID.state` (`main.state`); another one is `project-ID~N.state`. Clicking a project whose
  talk is open in another session shows that session. `TALKS/tabs` lists the open talks, the shown one first, and the next start opens them
  all again.
- **The model.** Each session asks its own questions. The keeper sends at most `parallel` of them at once (`/etc/devios/chat.conf`, 1 to 8,
  default 4) and lets the others wait in the order they came. The model server has to take that many requests at once, or
  they wait there in turn.
- **The project.** The keeper has one open project; `W_USE` (the project and the session's name) goes before a question about another project
  than the one it heard last.
- **One file, one session.** A session that writes a file of an app holds it until its answer has ended; for DeviOS's own source it holds the
  whole project, since one change of DeviOS is open at a time. Another session's write is refused with the holder's name ("Waits: session 1:
  Egg Timer is changing main.c"), and the model waits or asks.
- **Cards.** The keeper shows one card at a time, so a question that may bring a card waits while another session's card waits for your
  answer. The talk says "Permission required, session 2: Egg Timer", and the keeper's card says which session asks. Full mode and Always work as
  before, for each session.

## Deleting a project

`/delete-project` (a list of the projects) or "Delete this project" at the open app (the Window look's panel at the right, the Terminal look's sidebar).
Only yours: the model has no tool for it.

- **Never:** DeviOS itself and Just talk. Not while another session has the project open (the window names that session), while its app runs here
  (close it first), or while this session answers.
- **The card:** the keeper's card ("Delete NAME?", a warning, Full mode too, never Always) says what goes: the folder with the source and every kept
  version, the talks about it, its Start menu entry and copy when it has one; what the app saved for itself stays.
- **Yes:** the folder moves to `/home/user/Projects/.trash/ID-TIME`; then the app is taken out of Start (`appkit remove ID`), its internet and its place
  outside the fence are forgotten, the history says so. Every session that has the project begins again as a new one, and the project's talks go to
  `TALKS/.trash/ID-TIME` ([`bld_proj.c`](../apps/builder/bld_proj.c)).
- **The way back:** both trashes keep a deleted project 7 days; moved back by hand, it is there again. After that each program erases its own.
- **Not yet:** a button that brings a deleted project back.

## Where things are looked for

- **New files are source.** The kit ([`src_tree.c`](../apps/appkit/src_tree.c), [self-kit.md](self-kit.md)) records a file made with write_file or a
  command like an edit by hand, so it is in the build and in search_source.
- **A path in the project.** list_folder, read_text_file and largest_files take `user/myapp` as a path in the open project of the session that
  asks; with no project they say that a full path is needed.
- **run_command** runs in the open project's folder when no folder is named (Just talk: the home folder), and a folder like `user/myapp` is one in it.
  The window says which session asks before every action and lookup, so each session's own project counts, in Full mode as well.
- **No walks over the whole drive.** run_command refuses `find /`, `du /`, `ls -R /`, `grep -r .. /` and the like with a sentence (`whole_disk`,
  act_table.c), and is ended after 2 minutes, 5 in Full mode. The model is taught the same, and that "write it again" or "start fresh" is done at once.

## A new ABI, and a keep that fails

- **The kit** ([`src_obj.c`](../apps/appkit/src_obj.c)): an object is DeviOS's when only `.note.dvlayout` differs, so a field added to a struct that
  only a few programs use no longer makes the core's objects "other ones". Its error about a shared header says that a new `KABI_EPOCH` is refused
  on a computer with a driver that is not built from the source.
- **The guard** (`own_abi_lost()`, [`own_rec.c`](../apps/keeper/own_rec.c)): a set with a new ABI is refused when an add-on that the running core loads
  would not come along: one of a package below `/usr/share/devios/*/` (for example the NVIDIA add-ons, [nvidia.md](nvidia.md)), one that
  `installed.json` names outside `/lib/modules`, one in the running core's folder that the set does not bring. The keeper says so instead of the card
  ("The NVIDIA card's driver (nvidia.ko, ...) would not start with this change ...").
- **Keep by itself:** only while a change of the set is "asking" and none is "given-up"; a failed keep waits 5 s, then 10 s, after the third the
  window hears why once and nothing is tried by itself any more. A set dv-recovery gave up is said once.
- **A set that replaces the keeper AND has an add-on or a core** could be put in but never kept: the kernel takes the keeper's entries from the signed
  keeper only. Such a set leaves `/usr/bin/dv-builder` out, so the rest goes in and the signed keeper keeps it; the window and the card say that the
  keeper keeps its old look until the next release.

## diagnose and watch_log: finding the cause

`read_text_file` refuses everything under /proc, /sys and /run (`secret_name`, kp_facts.c), so the figures that show where time goes were out of the
model's reach. Two lookups (`lookups` in bld_spec.c: everywhere, the project DeviOS too, Plan mode too, no Full mode needed; they only read):

- **diagnose** `what` [`pid`] ([`kp_diag.c`](../apps/keeper/kp_diag.c)): one of a FIXED list, nothing else: `cpustat`, `livepatch`, `modules`, `modset`,
  `recovery`, `bootslot`, `coreswap`, `lanes`, `dvlinux`, `gfxaccel`, `hda`, `irqs`, `cpupstate`, `powerplan`, `sensors`, `meminfo`, `memstat` (the
  /proc files of those names), `log` (the newest 200 lines, as system_log gives them), `status` and `stat` (`/proc/PID/...` of a running pid),
  `calltrace` (`/proc/calltrace`: "on PID", 1.5 s, "off", the summary; refused while another recording runs; the calls' numbers get their names).
  Not on it, on purpose: `/proc/procs` and every command line, `/proc/N/fd` and maps (file names a program opened), `/proc/net`, `/proc/vpn`,
  `/proc/wifi`. Every answer goes through `redact()` with keys on (network names, hardware addresses, "password = ..." out), 24 KB at most.
- **watch_log** `word` [`minutes`]: waits up to `minutes` (1-30, 5) for a word or a small pattern ([`kp_match.h`](../apps/keeper/kp_match.h):
  `. * + ? ^ $ [a-z] [^..] \d \w \s a|b`, no groups, any case, 120 characters, six quantifiers, a step limit per line) in NEW lines of the log
  (`/proc/kmsg` every 0.5 s), and gives each matching line with up to 3 lines before and after, 12 at most, redacted. DeviBuilder's own lines never
  count. Two waits at once at most.
- **How they run:** the keeper starts each in a copy of itself (`req_fork`, kp_ask.c), so its loop never waits; the Stop of the answer ends it.
  `dv-builder --diag NAME [PID]` and `dv-builder --watch MINUTES PATTERN` print the same in a terminal.
- **What the model is told:** find the cause first (make it happen, fix, check before and after), the core last and as a live patch, nothing secret in
  the log; the guide [`apps/appkit/devios.md`](../apps/appkit/devios.md) says where each figure is made.

## Limits

- An own core is confirmed by "Keep it", not by time and not by a clean restart. Without an answer nobody is restarted by force: the next start is
  DeviOS's core.
- With a changed keeper (the switch on) no own add-on and no own core can go in any more: the kernel takes entries only from the shipped keeper.
- **How far the second list holds:** it keeps out mistakes and fenced programs. A program running with full rights that means harm has ways round it that were
  there before: it can replace `/etc/devios/update-key.pem`, write `module.unsigned=1` into the command line, or write a core into a kernel slot. The actions
  refuse those paths.
- Code in the core or in `linux.ko` can go round the fence, and a changed compositor can lie about what is in plain sight. That cannot be closed while they
  may be changed; the cards say it.
