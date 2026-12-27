# DeviBuilder in two programs, and how it changes DeviOS

DeviBuilder can change everything in DeviOS, itself and the kernel too. So that a changed one can never do more than ask, the part that asks (the window) and the part
that does (the keeper) are two programs with a pipe each way between them. **The contract is `apps/keeper/keeper.h`**: its first
comment says who holds which file, which function of `bld_*.c`, `chat_*.c` and `act_*.c` goes where, how a version starts, is confirmed,
given up and gone back from, how a change of DeviOS goes from the wish to "Keep it?"; its tables are the messages with their fields and
limits. **What happens on the disk and in the kernel is `apps/keeper/own.h`**: the record, the originals, the states, the order in which a set
goes in and comes back, an update, Recovery, the kernel's second list. This page is only the way in.

| | keeper | window |
|---|---|---|
| Source | `apps/keeper/` (`kp_int.h` says which file does what), `apps/actions/`, `chat_net`, `chat_util` | the rest of `apps/builder/`, `chat_talk`, `chat_view`, `chat_util` |
| File | **`/usr/bin/dv-builder`** | `/usr/lib/devibuilder/dv-builder`, or `/var/lib/devios/devibuilder/versions/N/dv-builder` |
| Changed by DeviBuilder | never | yes |
| Runs | as an ordinary program | behind the fence (its window, sound, the folder with the talks), unless the owner switched "Run DeviBuilder outside the fence" on |
| Its own window | cards, "Keep this DeviBuilder?", the file window, the name of a new app, the history | the talk |

**Why the keeper's file keeps the old name:** `dv-compositor` answers "was this card in plain sight?" and "which window is in front?"
(`dv_screen_v1`) only to a program at `/usr/bin/dv-builder` (`wl_server.c`, `client_is`). Under another name no click on a card would count, and the
compositor would have to change. It also makes Start and a restore after an update find the right program.

## Using the pipe (`kp_pipe.c`, `$(KP_OBJS)` in `mk/keeper.mk`)
- After every event: `kp_run()`, then `kp_next()` until it gives 0, then watch what `kp_poll()` says (it changes: look again each time).
- Sending never waits. `-ENOBUFS`: 48 MB are waiting already; the window says that it is busy, the keeper looks at `kp_stuck()`.
- `k->err` is the end of this window: kill it, `waitpid`, `kp_close()`, start the one that is due.
- While much is queued for the window, the keeper stops reading from the model (`k->bout` over 1 MB).
- `kp_gt()` and `kp_gu()` check lengths only. **What a name, a number or a text means the keeper checks again**, whatever the window checked:
  `proj_file` for files, `id_ok` for projects, the steps of a look, `act_propose` for actions, `plain_text` for everything on a card.

## The keeper as it runs
- **Starts:** dv-session has one process of the app `devibuilder` and passes each further start on (`X-DeviOS-Instance=window`); a start in a terminal, from
  Settings or from "DeviBuilder (original)" goes to `app launch devibuilder ARG` by itself. ARG: `--original`, `--protect`, `--full`, `--changes`, `--versions`,
  `--own-ask` (boot job, and after a change went in: is somebody to be asked "Keep it?"). The keeper listens to dv-session on a second connection,
  because the toolkit passes "started once more" and "save, an update comes" to windows only, and it mostly has none.
- **Cards** (`kp_card.c`): a new window each, so it lies on top. A fenced window may be put over it, but then no click on the card counts. A click counts when the button went
  down half a second after the card came and the compositor says that all of it was in plain sight for that time. 12 cards and 20 other windows
  a minute at most. Under "DeviBuilder says" stand the window's words, each line marked; everything else is made here.
- **An offer** (`kp_os.c`): the kit's record of the build (`appkit devios built`) is read, the kind of each part follows from its path, the bytes are copied to
  `own/sets/G` before the card is drawn and exactly those go in. dv-recovery holds the guard; the keeper asks, and says what the record says.
- **A changed window** asks for a file, a folder, the screen's picture and what was copied with a card each time; the original does not.
- **The desktop ends** (a crash, or a changed dv-compositor): the keeper starts itself anew as soon as there is one, with the same talk, and asks.
- **Up to 90 s after a new linux.ko** with a fence replaced one without, and 3.5 minutes after a crash of it, nothing gets behind the fence (-EAGAIN): the
  keeper says so in a small window and tries every 3 s.
- `/usr/bin/appkit` is one of the protecting parts too: it puts the fence around apps, and the keeper learns from it what a build is made of.
- **An update of DeviOS while it is open:** a new keeper or window starts anew with the same talk and the half-typed wish. When the update leaves both alone, the
  keeper sees that the record changed and tells the open window that the owner's changes wait to be brought over.
- dv-session does not miss a window of `devibuilder` while `my-devibuilder`, the fenced half, runs.

## A change of DeviOS (own.h)
| It ends up in | How it goes in | How it comes back by itself |
|---|---|---|
| a program | new file, the program starts anew | the file before, from `own/sets` or `own/orig` |
| an add-on | live, like an update's; the kernel asks the second list | the crash fall-back that is there, then the file before |
| the core | a live patch when dvpatch can make one, else the other slot and one try | the patch is taken out again, or the slot before at the next start |
| what protects (a flag on one of those) | only with the switch on, a card that looks different | as above |
| boot sector, stage 2 | never | - |

- A change is what was wished; a **set** is what goes in at once. Two changes can be in one program, so one is taken back by a new set without it.
- `own_rec.c` reads and writes the record, `own.c` does the rest (`$(OWN_OBJS)`; own.h's second half says what each call gives back). The record is
  whole or refused; when it is refused, "Start without my own changes" goes by DeviOS's signed list.
- **All ways in and out end in `go_to(set)`**: every file any set names becomes what that set has, or DeviOS's original. The record says first where it
  goes, so a power cut anywhere is mended by doing it again. What neither DeviOS nor the record put there is left alone.
- **`dv-recovery` is the guard**, not the keeper: `own-watch N` waits for the answer (no window; the compositor or the keeper may be what broke),
  `own-start` gives up a trial that a restart ended. linux.ko (`svc.c`) starts that one before the first daemon, and `kdisp.c` waits for it, 15 s at
  most, and only when there is a record.
- **An add-on on trial counts only in the start it was tried in** (`start` in the second list). One that hangs the computer is refused by the next start,
  which takes Recovery's kept copy until `own-start` has put the file back.
- **An add-on that keeps its data (`MOD_F_LIVE`)** and is replaced while it runs: an own one and DeviOS's follow each other because DeviOS's compiler lays
static data out as
  gcc does and does not make `.modinfo` writable. Run it after a change of the compiler.
- **One of several changes is taken back:** what stays is built anew, tried and asked about like something new ("Keep DeviOS without ...?").
- **The core and live patches:** a patch fits only a core that was built on this computer: DeviOS's releases are compiled on the PC, and the same source
  gives other bytes here. So the first own core takes a restart. The way in for a patch (`to.dvlp`, `dvpatch --from` what `/proc/livepatch` says runs,
  `--to own<G>`) works and is tested.
- **A set where a program breaks after it was kept** goes back by itself only through the session's "Use the previous version"; else Recovery's entry.
- **Undo all DeviBuilder changes to DeviOS** (undo-all): in DeviBuilder's "DeviOS itself" (side panel), Settings > Recovery and Settings > DeviBuilder
  (`dv-builder --undo-all`: the keeper's own card), and Recovery's screen. The list and the doing are `user/recovery/rec_undo.c`: programs, add-ons, the core,
  DeviBuilder's window, and the settings files below /etc/devios that differ from the baseline `own_conf.c` keeps before DeviBuilder's first change (own_put,
  act_run.c). One question; Never a restart. A copy in `own/undone`; `dv-builder --undo-back` ("Take the last undo back") puts it in again as a change on
  trial. Apps the owner made stay.
- In a terminal: `dv-recovery own` lists them, `dv-recovery own-back --list` shows what the undo puts back, `--yes` does it (`--end-model` too when it ends the
model;
  no flag: it asks on the terminal). The settings part on the PC.
- **Protecting sources** are named in own.h by file name without folder (a refactor moves files). While the switch
  is off the object made of each must be DeviOS's, byte for byte, so a changed header does not do it either.
- **The switch** is turned on in the keeper's window. Settings only opens that: Settings can be changed too.

## Full mode
Off after every install. While it is on nothing asks the owner any more: not before an action, a command, a file of a changed window or a change of DeviOS, and
not "Keep it?".
- **On:** one click in the keeper's window (`dv-builder --full`; Settings and DeviBuilder only open it). The state is `own/full`, beside the switch for the
protecting parts and as well
  guarded; it has that switch in it. No message, action or file of the window turns it on. **Off:** one click, in the red row over every talk (`W_FULL 0`), in
  the panel's foot or in Settings.
- **Where it is decided:** `req_ask()` (`kp_ask.c`) for every request, `trial_tick()` and `trial_begin()` (`kp_os.c`) for a change on trial, `ver_up()`
(`kp_ver.c`) for a new window.
  A change stays by itself 5 s after dv-recovery said that all of it runs (`OWN_ASKING`), one with a new core after 20 s. Turned off in between, "Keep it?" is
  asked after all.
- **A changed core** is restarted into by dv-software with the updater's own rules (`sw_hold.c`, `own_waits`): nobody there for two minutes, nothing that it
would cut off, a minute's
  notice, and not at all when Settings says that restarts are only offered. DeviBuilder says that it waits.
- **What goes on as before:** dv-recovery takes back what breaks, a new core has one try, Recovery has "Start without my own changes", every change can be
taken back, and the boot
  sector and stage 2 are never put in.
- **The record** (`history.txt`, "What DeviBuilder did") gets a line marked "(Full mode)" for each thing, with the command's text, before it starts. The
actions refuse to touch it.
- **Three things stay shut, and the record with them:** drives (erase, format, partition), the keys for updates and packages, saved passwords and sign-ins.

**What this holds, and what not.** A command runs as the administrator with no fence around it. `full_text()` reads its words, the paths in them, and scripts
it names. That stops mistakes and plain requests. It does not stop a command that hides what it does (a name put together from pieces, a program made a moment
ago), and such a command can also write to the record or to `own/full`. The switch's window tells the owner so.
- The red row is drawn by DeviBuilder's window, which DeviBuilder may change. When in doubt, Settings > DeviBuilder > Full mode opens the keeper's own window,
and that one says what is so.
- The kernel's write gate (`kernel/blk.h`) holds for every command: fixed drives other than the one DeviOS runs from stay read-only. The one it runs from is
not held by it.
- What a command changed is not undone by turning Full mode off. Only changes of DeviOS can be taken back, and files that `write_file` and `delete_file` kept a
copy of.
- To hold the three for hidden commands too, linux.ko would need a fence that leaves everything else open. That is not made.

## Outside the fence, as a switch
"Run DeviBuilder outside the fence": off by default, so the window starts behind the fence as above.
- **On:** one click on the keeper's card (`dv-builder --fence`; Settings > DeviBuilder and the window's own link only open it, with `W_SHOW KS_FENCE`). The
state is
  `own/unfenced`, written like `own/protect` and as well guarded. The model has no tool for it, and no message of the window writes it. **Off:** the same card,
  "Put the fence back".
- **What it does:** `child()` in `kp_main.c` skips `dv_fence(DVF_ENTER)` when it is on; the window is then an ordinary program of the session (network, files,
the graphics card).
  Everything else stays: the pipe to the keeper, the cards with their yes (unless Full mode), the fence around the apps it makes, linux.ko's fence code. With
  it off, the window enters the fence and does not start without it, exactly as before.
- **When:** from the window's next start. After the click the keeper offers "Restart DeviBuilder now?"; yes ends the window (`window_end`) and starts it again
with the talk.
- **What this holds, and what not:** outside the fence the window could write `own/unfenced`, `own/full` or the record itself, as any program of the owner's
could. The card says that
  nothing stands between it then and the system.

## Allow once, Always, Reject
A card asks as a terminal agent does. The window shows the question inline with the same three words; the yes stays a click on the keeper's card.
- **The keeper's card** (`kp_card.c`): a card that warns of nothing (`strong` 0), needs one click and is no "Keep it?" has the buttons Allow once, Always,
Reject
  (`req_ask()` sets `kcard.always`). Others keep their own words. "Always" is a yes with every check of the other one (half a second, in plain sight, read to
  the end).
- **What Always holds:** the card's key, a SHA-256 over its words (`act_key()` for an action: the words, the command, its files and text, not the moment), in
the
  keeper's memory, 32 at most. A later card with the same key goes without a card (`card_known()`, `card_again()`, `act_again()`), until the keeper ends. Never
  for a strong card: what cannot be undone or what protects is asked each time. The history writes "(Always)" for such an action. Nothing of it is on the disk,
  and nothing the window sends puts a key there.
- **The window:** `K_CARD` has a last field `KCF_*` (`KCF_ALWAYS` the card offers it, `KCF_AGAIN` it went without one). Allow once and Always in the window send
  `W_SHOW KS_CARD`: the keeper opens the card once more on top (a new window; the half second starts again), and the click there counts. Reject is `W_DROP`
  (a no needs no click on the card). Enter in an empty input does the same as Allow once.
- **`W_DELETE`** (for `/undo`): takes a file of the open app's project away, checked as `W_WRITE` (`proj_file()`). In the project DeviOS it is refused: those
files go
  back with their change. Overwriting a file was possible before, so it opens nothing new.

- An own core is confirmed by "Keep it", not after 60 s and not at a clean restart. Without an answer nobody is restarted by force: the next start is DeviOS's
core.
- With a **changed keeper** (the switch) no own add-on and no own core can go in any more: the kernel takes entries only from the shipped one.
- `/dev/dvupdate` believes "this live patch is checked" (`LP_TRUSTED`) from dv-software and dv-recovery only; every other patch has to be on the second list.
- **How far the second list holds:** it keeps out mistakes and fenced programs. A root program that means harm has ways round it that were there before: it can
  replace `/etc/devios/update-key.pem`, write `module.unsigned=1` into the command line, or write a core through `DVU_SLOT_WRITE`. The actions refuse those
  paths.
- Any code in the core or linux.ko can go round the fence, and a changed dv-compositor can lie about what is in plain sight. That cannot be closed
  while they may be changed; the cards say it.
