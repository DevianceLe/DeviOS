# the kit that builds and tries apps inside DeviOS

For DeviBuilder (its window calls the command below and reads its lines), but it needs nothing of it. Package `appkit`
(kind program, on by default, needs core and devtools), 1.3 MB. Everything it starts, the compiler too, runs behind the
fence of linux.ko (`docs/fence.md`).

| What | Where |
|---|---|
| The command `/usr/bin/appkit` | `apps/appkit/*.c`: `appkit.c` commands and projects, `ak_build.c`, `ak_check.c` (declarations, hints, checks), `ak_run.c`, `ak_look.c`, `ak_start.c` (Start menu, icon), `ak_fence.c` (the fence, `open`), `ak_util.c` |
| `/usr/lib/appkit/libapp.a` | the toolkit's objects (`DVUI_OBJS` of step `apps`) and the kit's own: `kit/app_rt.c` (start, crash report, C functions), `app_kit.c` (window, games, keys, sounds, pictures, what is kept), `app_png.c`, `app_ui.c` (the toolkit's window backend with `look` in it), `app_gfx.c` (notes the texts a canvas draws; text in any size: `app_text_size`, `app_font`), `app_net.c` and `app_json.c` (the internet, below). The linker takes what an app needs: about 350 KB |
| `/usr/lib/appkit/include/` | `kit/app.h` (the one header of an app), small `stdio.h`, `math.h` ... that only include it, and the tree's `ui.h`, `input.h`, `image.h`, `klib.h` |
| `/usr/lib/appkit/guide.md`, `examples/` | the text for the model. `appkit guide` prints it with the timer behind it: 13.8 KB, at most 14 KB. The other examples (counter, notes, paint, snake, calculator, weather) come with `appkit lookup NAME` |
| Build | `mk/appkit.mk` (`make appkit`), step `appkit` in `build.dv`, `pkg/appkit.pkg` |

## Projects
A project is a folder `/home/user/Projects/NAME` (small letters, digits, `-`; at most 24; not `src`) with `main.c` and other
`.c` and `.h` files, or `main.py`, and `app.conf` (`name=`, `comment=`, `icon=` letters, `color=#hex`, `category=`). An
`icon.png` in the folder is used in place of the drawn icon. `.builds/N/` keeps the program and the sources of the
last 10 builds that worked, `.builds/last` the current number, `.builds/undo/` the sources that `back` replaced, `.builds/look/` the
pictures of the last look.

## What the kit does by itself
Small models write the same few lines wrong again and again, and an owner expects some things nobody asks for. So the kit has them:
- `app_keep_list(list, "todo.txt")` right after `ui_list`: the rows of the last time are there, and every change of rows and ticks is kept (one line for
  each row, `[x] ` or `[ ] ` before one with a box). It looks after every event whether something is different.
- Enter in a field presses the window's `UI_BUTTON_DEFAULT` button when the app does not handle it. The first letters go into the first field when nobody
  takes them, later into the only field; a number in it is replaced.
- `app_ms()` and `time()` tick together, so a second hand made of both does not jump. `localtime(0)` is now. `snprintf` past the end writes nothing.
- `app_text_in(g, x, y, w, h, "7", 28, colour)`: a text in the middle of a box, for cards and boards.

## The internet
`app_fetch(win, "https://...", ID)` returns at once. Later the window gets `UI_EV_COMMAND` with that id: value 0 and `app_fetched()` is the text (UTF-8), or
negative (`-404`: what the server said) and `app_fetch_why()` is a sentence for the owner. `app_url` makes typed text ready for an address; spaces and
accents in an address are escaped anyway. `app_json(text, "results[0].name", out, cap)`, `app_json_num`, `app_json_count` read one value.
- **How:** each fetch is a thread (three at once, the others wait), with the browser's `http.c`, `tls.c` ... and `dvsys_net.c` in libapp.a (`APPNET_SRCS`).
Only `app_net.c`
  names them, so an app that does not fetch gets none: calculator 420 KB, weather 555 KB. No file of kernel/ was changed.
- **Limits:** GET only, http and https, public addresses only (the fence says so too), certificates always checked against `/etc/ssl/certs`, which the fence
lets every app read;
  5 redirects, never from https to http and never to a file; 2 MB, 15 s, 60 requests a minute. A new fetch with the same id takes the place of the one before.
  The request names no computer and no system (`User-Agent: Mozilla/5.0 (compatible)`).
- **Without the owner's yes** the fence refuses the socket, and the app gets "The internet is not allowed for this app", in a look too. The fence is as it was.
- **In a trial and a look** a line `out app_fetch ADDRESS: 354 bytes: {"results":[...` tells how the answer begins, or why there is none; `out app_json: there
is no "a.x"; a has: b`
  what stands there instead of a wrong path. A started app writes nothing of that. A look waits for answers in real time (9 s for a step, 14 s in all), then
  its clock jumps on; it asks a server once for the same address and for 12 addresses at most.
- `appkit lookup http` (internet, url, json, api ...) tells all of it. A lookup that finds nothing says what the kit has.

## What DeviBuilder does with the calls (`apps/builder/bld_calls.c`)
- A call that lacks an argument is told what is missing and how the whole call looks, out of the list of the tools.
- The same call again gets what it gave before. After three calls in a row that brought nothing the model is told that it is not there, and what to do instead.
- 100 calls in a project, 20 without one; those that brought nothing do not count, but 12 of them in a row or 40 in all end the answer. Then the owner reads so and has "Go on".
- `new_project` with a name that is taken makes "Weather 2"; the owner sees the name on the card. The open project is not made a second time.
- `ask_internet` comes right after `new_project`. After a no nothing is built in its place: the model says what the app can do without it, and asks.

## The fence
- The child process walks in (`DVF_ENTER`) right before it becomes the program: cc, as and ld, a trial run, a look, and the app
  in the Start menu (`appkit open my-NAME`, same pid). If the fence cannot be put up, nothing is started and one sentence says so, for
  `open` in a small window. **There is no switch for it**, no variable and no file.
- A build may write in the project only. An app sees its build (`.builds/N`, read only) and its data folder
  `~/.local/share/my-NAME/`, nothing else of the owner's; a look has an empty data folder of its own. There is no `/tmp`.
- Internet: only with `--net`, and only when `/var/lib/devios/devibuilder/internet/NAME` is there, which the window writes after the owner's click.
- What was refused comes as `fence refused open /etc/passwd`, each thing once, and at the end a `note` that an app's own files have plain names.

## Commands and lines
`appkit help` lists them: `new build run look open builds back add remove made projects guide lookup`. Every line of output starts
with a key word; the last line is `result ok ...` or `result failed ...` (exit status 0 or not), for `run` it is `ended ...`:

- `step TEXT`: what it is doing. `result ok build=3 ms=120 bytes=327440 program=PATH`
- `error main.c:12: TEXT`, then `source` lines (`>` marks the line) and `hint` (the declaration, or what the kit has
  in place of an unknown name). Up to 8 errors in one go: the compiler stops at the first one, so `build` blanks the
  wrong line (or function) in a copy and compiles again.
- The compiler does not check pointer types or printf's values. `ak_check.c` does, for simple arguments of the kit's functions, and for the functions given to
  `app_window` and `ui_canvas`: they give back 1 or 0, and only `UI_EV_PAINT` has a `paint.gc`. A crash because of that says so too.
- `note main.py:16: the folder of __file__ ...`: behind the fence a program's own folder can only be read; its files lie where it starts.
- `run`: `started pid=`, `window "TITLE"`, `out TEXT` (what the app prints), `warning no window after 5 s`,
  `warning busy ...`, `crash signal=11 WHY: in FUNCTION (main.c:LINE), called from ...`, and `ended ok`, `ended failed
  code=N`, `ended crash signal=N` or `ended stopped`. End `appkit run` with SIGTERM and it ends the app and all it started.
- A trial run has the id `my-NAME-trial`, so the session manager does not restart it after a crash. It shares its data
  folder with the installed app. A Python program is started in that folder, in a trial run and from Start.

### `appkit look NAME [--step STEP]...`
The app starts out of sight, plays the steps on itself and shows itself; no mouse, no key and no picture of the real desktop is
touched. Its clock jumps, so `wait 60000` takes no time; a look takes 20 to 60 ms and 20 s at most. `wait` takes milliseconds or a time (`10 minutes`,
`1 day`). A long one is played until it has cost 2 s of work, the rest passes at one stroke, as for a computer that slept.
- Steps: `click LABEL`, `click X Y`, `doubleclick ...`, `drag X Y X2 Y2`, `type TEXT`, `key NAME [MS]` (held so long),
  `wait MS`, `shot`, `size W H`, `restart` (closed and started again with what it saved; its time goes on, so `wait 1 day` and `restart` is tomorrow), `file NAME [TEXT]` (puts a file of the app's own there).
- After each step what it changed: `step 4 click =: label "8" is now "56"`, `the drawing has changed at 14 44, 116x5`, `a menu is open now: ...`, `nothing changed`.
  After `restart`: what is not as it was before it, or `all is as it was before` (`k_leave`, `k_return` in `app_ui.c`; the first window, up to 32 KB).
- `app_random` gives the same numbers in every look: a card lies where it lay in the look before.
- `shot PATH WxH` (PNG in `.builds/look/`, at most 1000 wide; one always comes at the end), then `window`, `widget KIND "LABEL" X Y W H [value]`,
  `row`, `menu`, `entry`, and `text` for what a canvas draws in letters. `sound`, `notify`, `out`, `crash` and `fence refused` come where they happen.
- `warning` is a fault of the layout (outside the window, over each other, a text that does not fit): the window sends the model back to mend it.
- A Python program gets `type TEXT` as a line of its input and shows its output; `wait`, `file` and `restart` work too.

## Start menu
`add` copies the current build to `/var/lib/appkit/apps/my-NAME/`, draws the icons, writes
`/usr/share/applications/my-NAME.desktop` (`Exec=/usr/bin/appkit open my-NAME`, marked `X-DeviOS-MadeHere=NAME`) and a record in
`/var/lib/appkit/made/`, and tells the kernel (`DVU_APPS_CHANGED` on `/dev/dvupdate`), so the menu has it at once. A later `add` replaces it with
the newer build. It refuses when a package lists one of the files, or when one is there without our record. `remove`
takes away what `add` wrote; the app's data stays unless `--data` is given. It takes NAME or my-NAME, and asks which when both are
apps. A Python program opens in a Terminal window with the app's name as its title.

## What an app can do to the desktop
Timers run at most 100 times a second, `app_game` 60; a window is painted again only when the compositor has shown the picture before. A loop without
end holds one CPU and only its own window. Memory, processes, threads and disk have the fence's caps.

## Limits
- A project lies in /home or /tmp, links followed (`real_dir` in `ak_util.c`: a program's `vfs_realpath` does not follow them).
- What a look empties, `add` copies, `back` puts back and an app gets as its own build has to lie in the project itself (`no_link`). A project that came
  from elsewhere can bring links among its builds, and `.builds/look` as a link once had a look empty the folder it led to. A link in Projects is no project.
- A crash names the function and the line the function starts at, not the exact line (the compiler writes no line table).
- The compiler accepts `int a[n]` without an error although it does not support it; the guide says so.
- The session manager starts an app of the Start menu again after a crash (three times in ten minutes), as it does every program.
