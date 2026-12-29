# appkit: the kit that builds and tries apps

`appkit` builds small apps inside DeviOS with DeviOS's own compiler, tries them out of sight, and puts them into the Start menu. DeviBuilder's window
calls it and reads its lines ([devibuilder.md](devibuilder.md)), but it needs nothing of DeviBuilder: you can use it in the Terminal. This page is for
people who write apps by hand, and for developers who change the kit. What an app looks like is in the kit's own guide,
[`apps/appkit/guide.md`](../apps/appkit/guide.md).

Everything the kit starts, the compiler too, runs behind the fence of `linux.ko` ([fence.md](fence.md)).

## Quick start

```
appkit new egg-timer                  a project from the example "counter" (--example NAME, --python, --name "Egg Timer")
appkit build egg-timer                compile and link it; a build that works is kept
appkit run egg-timer                  start it, pass on what it prints, say how it ended
appkit look egg-timer --step 'click Start' --step 'wait 60000' --step shot
appkit add egg-timer                  into the Start menu
```

`appkit` alone lists every command:

| Command | |
|---|---|
| `new PROJECT [--name NAME] [--example NAME] [--python]` | a new project folder |
| `build PROJECT` | compile and link; a build that works is kept |
| `run PROJECT [--build N] [--ms N] [--net]` | start it (an older build with `--build`, for at most N ms with `--ms`) |
| `look PROJECT [--step STEP]...` | start it out of sight, play the steps, say and show what is in its window |
| `open my-NAME` | what the Start menu does: start an app that was added |
| `builds PROJECT` | the kept builds |
| `back PROJECT [N]` | the sources and the program of the build before, or of build N |
| `add PROJECT`, `remove NAME [--data]` | into the Start menu, and out (`--data`: its saved files too) |
| `made`, `projects` | the apps added here; the projects |
| `guide` | the text for the model: the guide, with the example timer behind it |
| `lookup WORD` | what the kit has with that word in its name: functions, an example (`calculator`, `notes`, `paint`, `snake`, `weather`), the internet (`lookup http`) |
| `devios WORD...` | DeviOS's own source as a project ([self-kit.md](self-kit.md)) |

## Projects

A project is a folder `/home/user/Projects/NAME` (small letters, digits and `-`, at most 24, not `src`), or another folder below `/home` or `/tmp`. It
holds `main.c` and other `.c` and `.h` files, or `main.py`, and `app.conf`:

```
name=Egg Timer
comment=Counts down
icon=E
color=#149C98
category=Utility
```

`name` is the window's title too; `icon` is one to three letters drawn on the colour. An `icon.png` in the folder is used instead.

| In the project | |
|---|---|
| `.builds/N/` | the program and the sources of the last 10 builds that worked |
| `.builds/last` | the current build's number |
| `.builds/undo/` | the sources that `back` replaced |
| `.builds/look/` | the pictures of the last look |

## The lines it prints

Every line starts with a key word, so a program can read it. The last line is `result ok ...` or `result failed ...` (exit status 0 or not); for `run` it
is `ended ...`.

- `step TEXT`: what it is doing. `result ok build=3 ms=120 bytes=327440 program=PATH`.
- `error main.c:12: TEXT`, then `source` lines (`>` marks the line) and `hint` lines: the declaration, or what the kit has in place of an unknown name. Up
  to 8 errors in one go: the compiler stops at the first one, so `build` blanks the wrong line or function in a copy and compiles again.
- The compiler does not check pointer types or printf's arguments. The kit does, for simple arguments of its own functions, and for the functions given
  to `app_window` and `ui_canvas`: they return 1 or 0, and only `UI_EV_PAINT` has a `paint.gc`.
- `note main.py:16: ...`: behind the fence a program's own folder can only be read; its files lie in its data folder, where it starts.
- `run`: `started pid=`, `window "TITLE"`, `out TEXT` (what the app prints), `warning no window after 5 s`, `warning busy ...`,
  `crash signal=11 WHY: in FUNCTION (main.c:LINE), called from ...`, and `ended ok`, `ended failed code=N`, `ended crash signal=N` or `ended stopped`.
  SIGTERM to `appkit run` ends the app and everything it started.
- What the fence refused comes as `fence refused open /etc/passwd`, each thing once.

A trial run has the id `my-NAME-trial`, so the session manager does not restart it after a crash. It shares its data folder with the installed app.

## `appkit look`

The app starts out of sight, plays the steps on itself and shows itself; no mouse, no key and no picture of the real desktop is touched. Its clock
jumps, so `wait 60000` takes no time: a look takes 20 to 60 ms of work and 20 seconds at most.

| Step | |
|---|---|
| `click LABEL`, `click X Y`, `doubleclick ...` | a click on a widget by its text, or at a place |
| `drag X Y X2 Y2` | |
| `type TEXT`, `key NAME [MS]` | text; a key, held for MS |
| `wait MS` | milliseconds, or a time: `10 minutes`, `1 day` |
| `shot` | a picture now (PNG in `.builds/look/`, at most 1000 wide); one always comes at the end |
| `size W H` | resize the window |
| `restart` | close it and start it again with what it saved; its time goes on, so `wait 1 day` and `restart` is tomorrow |
| `file NAME [TEXT]` | put a file of the app's own there |

After each step it says what changed: `step 4 click =: label "8" is now "56"`, `the drawing has changed at 14 44, 116x5`, `a menu is open now: ...`,
`nothing changed`. After `restart`: what is not as it was before, or `all is as it was before`. Then `window`, `widget KIND "LABEL" X Y W H [value]`,
`row`, `menu`, `entry`, and `text` for what a canvas draws in letters. `sound`, `notify`, `out`, `crash` and `fence refused` come where they happen.
A `warning` is a fault of the layout: outside the window, over each other, a text that does not fit.

`app_random` gives the same numbers in every look. A Python program gets `type TEXT` as a line of its input.

## The internet

`app_fetch(win, "https://...", ID)` returns at once. Later the window gets `UI_EV_COMMAND` with that id: value 0, and `app_fetched()` is the text, or a
negative value (`-404`: what the server said) and `app_fetch_why()` is a sentence for the user. `app_url` makes typed text ready for an address.
`app_json(text, "results[0].name", out, cap)`, `app_json_num` and `app_json_count` read one value.

- Only with the user's yes: the window writes `/var/lib/devios/devibuilder/internet/NAME` after a click, and `run --net` and the Start menu pass it on.
  Without it the fence refuses the socket and the app gets "The internet is not allowed for this app".
- GET only, http and https, public addresses only; certificates are always checked against `/etc/ssl/certs`. 5 redirects at most, never from https to
  http; 2 MB, 15 seconds and 60 requests a minute at most; three at once. The request names no computer and no system.
- In a look a line `out app_fetch ADDRESS: 354 bytes: {"results":[...` tells how the answer begins, and `out app_json: there is no "a.x"; a has: b` what
  stands there instead of a wrong path. A look asks a server once for the same address, and for 12 addresses at most.

## What the kit does by itself

Small models write the same few lines wrong again and again, and people expect some things nobody asks for. So the kit has them:

- `app_keep_list(list, "todo.txt")` right after `ui_list`: the rows of the last time are there, and every change of rows and ticks is kept.
- Enter in a field presses the window's `UI_BUTTON_DEFAULT` button when the app does not handle it. Typed letters go into the first field when nothing
  else takes them.
- `app_ms()` and `time()` tick together; `localtime(0)` is now; `snprintf` past the end writes nothing.
- `app_text_in(g, x, y, w, h, "7", 28, colour)`: a text in the middle of a box, for cards and boards.

## The Start menu

`add` copies the current build to `/var/lib/appkit/apps/my-NAME/`, draws the icons, writes `/usr/share/applications/my-NAME.desktop`
(`Exec=/usr/bin/appkit open my-NAME`), keeps a record in `/var/lib/appkit/made/`, and tells the desktop, so the menu has it at once. A later `add`
replaces it with the newer build. It refuses when a package owns one of the files, or when one is there without the kit's record. `remove` takes away
what `add` wrote; the app's data stays unless `--data` is given. A Python program opens in a Terminal window with the app's name as its title.

An app sees its build (read only) and its data folder `~/.local/share/my-NAME/`, nothing else of yours. There is no `/tmp` for it.

## How it is built

| What | Where |
|---|---|
| `/usr/bin/appkit` | [`apps/appkit/`](../apps/appkit/appkit.c): `appkit.c` commands and projects, `ak_build.c`, `ak_check.c` (declarations, hints, checks), `ak_run.c`, `ak_look.c`, `ak_start.c` (Start menu, icons), `ak_fence.c` (the fence, `open`), `ak_util.c` |
| `/usr/lib/appkit/libapp.a` | the toolkit's objects and the kit's own: [`kit/app_rt.c`](../apps/appkit/kit/app_rt.c) (start, crash report, C functions), `app_kit.c` (window, games, keys, sounds, pictures, what is kept), `app_png.c`, `app_ui.c` (the window backend with the look in it), `app_gfx.c` (text in any size), `app_net.c` and `app_json.c`. The linker takes what an app needs, about 350 KB |
| `/usr/lib/appkit/include/` | [`kit/app.h`](../apps/appkit/kit/app.h), the one header of an app; small `stdio.h`, `math.h` ... that only include it; the toolkit's `ui.h`, `input.h`, `image.h`, `klib.h` |
| `/usr/lib/appkit/guide.md`, `examples/` | the guide (at most 14 KB, the model reads all of it) and the examples |
| The build | `mk/appkit.mk` (`make appkit`), step `appkit` in `build.dv`, package `appkit` (needs `devtools`) |

The fence is put up by the child process right before it becomes the program: the compiler, the assembler and the linker, a trial run, a look, and the app
from the Start menu. If the fence cannot be put up, nothing is started and one sentence says so. **There is no switch for it.** A build may write in
the project only.

After a change of `guide.md` or of `ui.h`, try every code block of the guide: a block that no longer compiles teaches the model a mistake.

## Limits

- A project lies below `/home` or `/tmp`. What a look empties, `add` copies and `back` puts back has to lie in the project itself: links are not followed
  there, and a link in Projects is no project.
- A crash names the function and the line it starts at, not the exact line: the compiler writes no line table.
- The compiler takes `int a[n]` without an error although it does not support it; the guide says so.
- The session manager starts an app of the Start menu again after a crash (three times in ten minutes), as it does every program.
- Timers run at most 100 times a second, `app_game` 60. A loop without end holds one processor and only its own window; memory, processes and disk have
  the fence's limits.
