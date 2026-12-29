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
- **The core and live patches:** a patch fits only a core that was built on this computer. DeviOS's releases are compiled with `gcc`, and the same source
  gives other bytes here, so the first changed core takes a restart ([self-kit.md](self-kit.md)).
- **A set where a program breaks after it was kept** goes back by itself only through the session's "Use the previous version"; else Recovery.
- **Protecting sources** are named in `own.h` by file name without folder. While the switch is off, the object made of each must be DeviOS's, byte for
  byte, so a changed header does not change them either. **The switch** is turned on in the keeper's own window; Settings cannot do it, since Settings can
  be changed too.

## Undo all DeviBuilder changes to DeviOS

In DeviBuilder's side panel ("DeviOS itself"), in Settings > Recovery, and on Recovery's screen ([recovery.md](recovery.md)). `dv-builder --undo-all`
shows the keeper's own card. The list and the doing are [`user/recovery/rec_undo.c`](../user/recovery/rec_undo.c): programs, add-ons, the core,
DeviBuilder's window, and the settings files below `/etc/devios` that differ from the copy [`own_conf.c`](../apps/keeper/own_conf.c) keeps before
DeviBuilder's first change. One question, never a restart. A copy goes to `own/undone`, and `dv-builder --undo-back` ("Take the last undo back") puts it
in again as a change on trial. The apps you made stay.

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

## Several sessions side by side

Up to eight talks run at once, like several helpers working side by side. Each has its own project (an app, DeviOS itself or none), its own
answer, calls, card, to-do list, `/undo` and app. All of it is in `apps/builder/bld_sess.c`:

- **Each session's variables.** The window was written for one talk, so its variables stayed. Each file names the ones that belong to a talk, the
  session that is loaded has them, every other session keeps a copy, and `sess_use()` swaps them (tens of KB; a session's messages are an array
  of its own, and only the pointer moves). Every answer from the keeper remembers its session and is handled with that session loaded; the
  window's events, the picture and the timer go to the session on screen. A session that is not shown draws nothing.
- **Opening one.** **New session** (the button, `/new`, or the `+` in the row of sessions) opens a session beside the others when the open one
  has something in it; an old session from the list opens beside the others too. With eight open, New session puts the talk aside as before.
  The row of sessions over the talk (from two sessions on) shows each one's state: at work, waiting for your click, waiting for its turn at the
  model, or done (a tick until you look). Its `×` closes one; the talk goes into the list of old sessions.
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

## Limits

- An own core is confirmed by "Keep it", not by time and not by a clean restart. Without an answer nobody is restarted by force: the next start is
  DeviOS's core.
- With a changed keeper (the switch on) no own add-on and no own core can go in any more: the kernel takes entries only from the shipped keeper.
- **How far the second list holds:** it keeps out mistakes and fenced programs. A program running with full rights that means harm has ways round it that were
  there before: it can replace `/etc/devios/update-key.pem`, write `module.unsigned=1` into the command line, or write a core into a kernel slot. The actions
  refuse those paths.
- Code in the core or in `linux.ko` can go round the fence, and a changed compositor can lie about what is in plain sight. That cannot be closed while they
  may be changed; the cards say it.
