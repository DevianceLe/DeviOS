# apps/actions: how DeviBuilder's window calls the administrative actions

The model may **ask** for an action; only the owner's click runs it. `apps/actions/` holds everything but the window: the
typed actions, the checks, the words on the card, the approval, the run, the copies, the history. Interface: `actions.h`
(anybody) and `act_click.h` (**only the file with the window's click handler may include it**).

## The way of one action
1. Start: `act_init()` once. (It writes into the history when an action was cut off by a restart.)
2. The request's `"tools"`: `act_spec()` gives the entries without the outer `[ ]`; put them after the lookups with a comma.
3. A tool call comes: if `act_known(name)`, call `act_propose(name, args, n, &why)`.
   - `<= 0`: refused. `why` is the answer to the model (it says what and why). The owner sees a small line, no card.
   - `> 0`: the card's id. **Hold the tool's answer back** and show the card. Several cards may wait (4 at most).
4. When the card is drawn for the first time **and is really visible** (panel open, scrolled into view):
   `act_show(id, &ticket)`, kept in a variable of the click handler. Never in the talk, a log, the state or a chip.
5. The card shows `act_card(id, &c)`: `title`, `what`, `exact` in the fixed font, `undo`, two buttons (`yes` and "No").
   `exact` is shown whole: let it scroll, never cut it with "..." without a way to see the rest. A command's scripts stand
   behind it with their whole text. `what` can be long too (a sentence for each place and script): when it does not fit, it
   scrolls with the rest, and a card that does not fit into the window takes no yes. `strong`: warning colour.
   Draw all of it as plain text: no Markdown, no links. Put "No" where the keyboard focus starts; Enter in the
   input line must not press a card's button.
6. A real mouse click (down **and** up on the button; DeviBuilder takes no key for a yes): `act_yes(&ticket)`.
   `-EAGAIN` (the card was up for less than half a second) and `-EBUSY` (another one runs): keep the card, say it. Any other
   error ends the card. The other button: `act_no(id)`.
7. While `act_waiting() || act_running()`: a timer of 200 ms with `act_tick()`. `act_output(id)` is the output so far, for a
   "Show output" line. The Stop button: `act_stop(id)`.
8. `act_state(id) > ACT_RUN`: `act_result(id, &o)` is the tool's answer to the model (private things taken out, 6000 bytes at
   most, marked as information), `act_line(id, &o)` the line that stays in the talk. Go on with the model.
9. New, Stop of the answer, closing the window: `act_drop_all()`. What waits is not done.
10. "What DeviBuilder did": open `act_history()` with the Editor or viewer (`app launch editor PATH`).

**In Full mode** (docs/keeper.md; `act_full`, which the keeper sets from the file its own window has written) there is no card: `act_go(id)` runs a proposed action at once, the
checks of `act_never.c` and `act_shell.c` give way to the short list in `act_full.c`, and the history has the command's text and "(Full mode)".

Never call `act_yes()` from the network code, a tool handler, a timer, the saved state or a restore. After a restart no card
comes back: the ticket is gone, and the model has to ask again.

**start_program** (`K_START`, act_run.c): after `app launch NAME` it reads `/proc/kmsg` for 10 s at most and says what became of the program: a window opened, it
crashed or ended with an error (status 1, with the program's own lines and the crash's from the log), it was running already, or no window came. Titles of windows are never passed on.

## Where things are on the computer
`/var/lib/devios/devibuilder/`: `history.txt` (over 512 KB it becomes `history-older.txt`), `copies/` with `copies.txt` (what
belongs where), `output-*` and `running` while an action runs. The actions themselves cannot write there.
