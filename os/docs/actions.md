# Actions: what DeviBuilder may ask to do, and how a click approves it

DeviBuilder's model may **ask** for an action that changes the computer (install a program, write a file, run a command); only your click runs it.
[`apps/actions/`](../apps/actions/actions.h) holds everything of that but the window: the typed actions, the checks, the words on the card, the
approval, the run, the copies and the history. This page is for developers who change DeviBuilder or add an action. For users,
[devibuilder.md](devibuilder.md) says what needs a click.

## The actions

| Action | |
|---|---|
| `install_program`, `remove_program` | a package |
| `check_updates`, `update` | DeviOS's newest build, or the newest versions of the programs from Alpine |
| `start_program`, `close_program`, `end_program` | a program by name; `end_program` by its number, `force` only when ending it did not help |
| `power_plan`, `brightness`, `volume`, `text_size` | |
| `put_on_desktop`, `take_off_desktop` | an icon for a website or a program on this account's desktop |
| `clean_up` | old temporary files, or old copies DeviBuilder kept |
| `write_file`, `delete_file`, `restore_file` | one file outside the project; a copy of the old one is kept and can be put back |
| `restart` | restart or shut down |
| `compile` | builds a file or a folder with `dv-build`, and runs it when you asked ([compile-on-devios.md](compile-on-devios.md)) |
| `run_command` | one shell command, only when no other action does it |

The Help chat uses the same code with a short list (volume, brightness, text size, desktop icons, starting and closing a program) and declines the rest.

### Work on the running system

In the project DeviOS the model gets these too (`ship[]` in [`apps/builder/bld_spec.c`](../apps/builder/bld_spec.c)). All are typed: a name from a list
or a file of DeviOS's, never a command line of the model's.

| Action | What runs | Card |
|---|---|---|
| `try_program` {source or file, seconds 1-120 (20), args} | the C text is compiled by DeviOS's `cc -O1 -pthread` and run, both **behind the fence** (`do_try` in act_run.c): two steps, each a process that walks in with its own folder. Output, the fence's refusals and the exit status go back; the time is up: 124. The folder is deleted after | **none, in any mode** ([keeper.md](keeper.md), "A card that needs no click"). History: "(behind the fence)" with the command line |
| `reload_addon` {name, how reload/load} | `dvsys modreload NAME /lib/modules/<ABI>/NAME.ko` or `dvsys modload NAME`; the ABI from `/proc/modset`, the file must be there (no link). Never linux, update, livepatch, selfbuild, install | strong |
| `restart_service` {name} | `sound`, `power`: `kill -TERM` of dv-sound/dv-power, the kernel starts it again. Else a boot job `/usr/share/devios/boot-jobs.d/NAME`: its processes (by the program's name) get SIGTERM, 6 s later SIGKILL, then its line starts again as dv-session starts it. Never devibuilder or recovery | strong for a boot job; the job's file checked again before |
| `switch_check` {check, to on/off} | a fixed list: `gfxaccel_check` (`dvsys gfxaccel check on/off`), `gfxaccel` (`dvsys gfxaccel on/off`); none lasts past a restart | yes |
| `end_program` | as before (by pid, its name on the card); never init, dv-session, dv-compositor, dv-shell, DeviBuilder itself ... | strong |

A boot job restarted this way is a child of the keeper's action until the next start: whether a sign-out ends it was not tried.

## The files

| File | |
|---|---|
| [`actions.h`](../apps/actions/actions.h), [`act_click.h`](../apps/actions/act_click.h) | the interface; `act_click.h` is the approval alone, and **only the file with the window's click handler may include it** |
| [`act_table.c`](../apps/actions/act_table.c) | the actions, the strict reading of what the model sends, the words on the cards |
| [`act_never.c`](../apps/actions/act_never.c) | places and programs that are never touched; invisible characters; private things in a folder |
| [`act_shell.c`](../apps/actions/act_shell.c) | reads the one shell command as `sh` would, and refuses what it cannot read |
| [`act_card.c`](../apps/actions/act_card.c) | cards, tickets, approval, history, what the model is told |
| [`act_run.c`](../apps/actions/act_run.c) | the run in its own process, output, Stop, copies, cleaning up |
| [`act_full.c`](../apps/actions/act_full.c) | Full mode's short list of what stays shut ([keeper.md](keeper.md)) |
| [`dv-actions.c`](../apps/actions/dv-actions.c) | a command line for tests. **It approves by itself: never put it into a package** |

`mk/chat.mk` has the lists (`ACT_OBJS`).

## The way of one action

1. At start: `act_init()` once. It writes into the history when an action was cut off by a restart.
2. The request's `"tools"`: `act_spec()` gives the entries without the outer `[ ]`; put them after the look-ups, with a comma.
3. A tool call comes. If `act_known(name)`, call `act_propose(name, args, n, &why)`.
   - `<= 0`: refused. `why` is the answer to the model (what and why). You see a small line, no card.
   - `> 0`: the card's id. **Hold the tool's answer back** and show the card. Up to 4 cards may wait.
4. When the card is drawn for the first time **and is really visible** (the panel open, scrolled into view): `act_show(id, &ticket)`, kept in a variable
   of the click handler. Never in the talk, a log, the saved state or anywhere else.
5. The card shows `act_card(id, &c)`: `title`, `what`, `exact` in the fixed font, `undo`, and two buttons (`yes` and "No"). `exact` is shown whole: let it
   scroll, never cut it with "..." without a way to see the rest. A command's scripts stand behind it with their whole text. A card that does not fit
   into the window takes no yes. `strong`: the warning colour. Draw all of it as plain text, no Markdown, no links. Put "No" where the keyboard focus
   starts; Enter in the input line must not press a card's button.
6. A real mouse click, down **and** up on the button (no key counts for a yes): `act_yes(&ticket)`. `-EAGAIN` (the card was up for less than half a
   second) and `-EBUSY` (another one runs): keep the card and say so. Any other error ends the card. The other button: `act_no(id)`.
7. While `act_waiting() || act_running()`: a timer of 200 ms with `act_tick()`. `act_output(id)` is the output so far, for "Show output"; the Stop button
   is `act_stop(id)`.
8. When `act_state(id) > ACT_RUN`: `act_result(id, &o)` is the tool's answer to the model (private things taken out, at most 6000 bytes, marked as
   information), `act_line(id, &o)` the line that stays in the talk. Then go on with the model.
9. New chat, Stop, closing the window: `act_drop_all()`. What waits is not done.
10. "What DeviBuilder did": open `act_history()` in the Editor.

Never call `act_yes()` from the network code, a tool handler, a timer, the saved state or a restore. After a restart no card comes back: the ticket is
gone, and the model has to ask again.

**In Full mode** there is no card: `act_go(id)` runs a proposed action at once, the checks of `act_never.c` and `act_shell.c` give way to the short list
in `act_full.c`, and the history has the command's text and "(Full mode)".

`start_program` reads the kernel log for up to 10 seconds after it starts the program and says what became of it: a window opened, it crashed or ended
with an error (with its own lines), it was running already, or no window came. Window titles are never passed on.

## How an approval holds together

- **The card's text is ours.** The model gives values only. They stand in the exact part (names also in quotes in the sentence), and nothing invisible
  or direction-changing gets in. Unknown, doubled or wrongly typed members refuse the call.
- **The ticket.** `act_show` gives the window, once, 16 random bytes and a SHA-256 over everything the card shows and everything that will run. `act_yes`
  wants both back, at least 0.5 seconds and at most 10 minutes after showing, once; a wrong ticket ends the card. The new process works out the seal
  again right before it starts anything.
- **What starts by itself is no place for the model.** Files that DeviOS starts or loads without anybody opening them (the Terminal's start files in
  `/etc`, the desktop's start list, add-ons, library paths), who may sign in, and all of `/usr` are never written, also not with a yes. Of other places
  the card says in one sentence what they are and turns red: your own start files (`~/.bashrc`, `~/.config/autostart`), a program's settings (hidden
  files), a file outside your own, and `/etc/devios/chat.conf`. Into your start files a command may only put what stands in it (`echo` or `printf` with
  `>`, `sed -i`): `cp`, `curl -o` or unpacking there would hide the text.
- **What was made here runs behind its fence only.** `run_command` starts no program that no package brought, hands none to a program that could start
  it, and takes no script that the model or an app wrote.
- **You read what runs:** a script (64 KB at most) stands on the card with its whole text, taken from the same bytes as its SHA-256.
- **What the card speaks of must be unchanged** when it runs: the file (inode, size, times), a script (SHA-256), a process (its start time), the folder.
  Otherwise nothing is done and the model is told.
- The program gets `/dev/null` to read, a fixed environment, and its output goes into a file, so an update that replaces DeviBuilder does not end it.

## Where things are

`/var/lib/devios/devibuilder/`: `history.txt` (over 512 KB it becomes `history-older.txt`), `copies/` with `copies.txt` (what belongs where), and
`output-*` and `running` while an action runs. The actions themselves cannot write there.

## What it does not promise

- The ticket keeps text from approving. It is no wall against a program: every DeviOS program runs with full rights and could do all this without
  asking. The apps the model writes cannot: they are behind the fence ([fence.md](fence.md)).
- `run_command` is a second lock behind your reading. It refuses variables, `$(...)`, loops, `cd`, `&`, code in arguments, disks, boot files, keys, private
  paths, options that start another program, and folders to run in that must not be written. It cannot know what a script puts together while it runs or
  loads from other files, nor what a git repository starts by its own settings; the card says that the text does not tell all.
- A list of places is never whole. A new program that starts something by itself needs its place in `act_never.c`.
- Stop in the middle of an install or update ends the program at once; the package manager goes on from there at its next run as far as it can.
- Folders are neither made nor deleted by a typed action (only `mkdir` or `rm -r` through `run_command`).
