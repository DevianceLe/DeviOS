# DeviOS's own source as a project

`appkit devios` treats DeviOS's own source like an app's project: you can search it, change files, see which parts of the system a change
reaches, build only those with DeviOS's own tools, try them, and take changes back or carry them to a newer DeviOS. DeviBuilder uses it when
you ask it to change DeviOS itself ([devibuilder.md](devibuilder.md), [keeper.md](keeper.md)); you can also use it in a terminal. This
document describes the commands and how they work.

It needs the source on the drive, which the package `src` brings. The image you build from this repository does not have it.

## Using it

    appkit devios WORD...

| Command | What it does |
|---|---|
| `open` | unpacks the source the first time; lists the changed files |
| `find text\|name\|defined\|used WORD [FOLDER] [MOST]` | searches the source: text, file names, where a name is defined, where it is used |
| `outline FILE`, `read FILE` | the definitions in a file; the file itself |
| `change new NAME`, `change N` | starts a change with a name, or goes back to change N: what is written from now on belongs to it |
| `write FILE FROM` | writes FILE; FROM is a file with the whole new text |
| `changes`, `diff [N]` | the list of changes; what differs from DeviOS's original, or what change N did |
| `back N [--marks]`, `again N` | takes a change out of the source, or puts it in again |
| `bring` | brings in a newer DeviOS's source and carries the changes over |
| `parts [FILE]` | which parts of DeviOS hang on what is changed (or on FILE) |
| `build [PART]...` | builds those parts, and only those, with DeviOS's own tools |
| `built` | the last good build, as the keeper puts it in |
| `verify PART...` | builds a part from the unchanged source: is it byte for byte what is installed? |
| `try PART` | checks an add-on or the core: its symbols, the ABI, whether a live patch can be made |
| `look PART [--step STEP]...` | runs a program with a window off screen and shows it |

```bash
appkit devios open
appkit devios find defined UI_TB_H         # where the taskbar's height is set
appkit devios change new "Taller taskbar"
appkit devios write kernel/ui_priv.h /tmp/ui_priv.h   # the whole new text of the file
appkit devios parts
appkit devios build
appkit devios look dv-shell
```

A change is only put into the running system by the keeper, which asks you first and can take it back ([keeper.md](keeper.md)). The kit itself
only builds.

## The folder

The project lives in `/home/user/Projects/devios` (`APPKIT_PROJECTS` names another place for `Projects`). It holds everything from
`/usr/src/devios.tar` except the ports' tarballs, what the builds make beside it, and the kit's own bookkeeping:

| | |
|---|---|
| `.kit/` | the originals of all files, the list of files, what each file includes, which files were changed, the SHA-256 of the tarball they came from (written last, so a half-unpacked folder is unpacked again), the last build |
| `.changes/N/` | change N: its name, its files, and each file as it was before the change and as the change left it |
| `.changes/order`, `.changes/open` | the changes that are in, in the order they came; the one being written now |
| `.orig/` | the original tree, as far as it was needed to compile the original of a changed object |

Files edited by hand are noticed too (by their time, then by their text) and belong to the open change. So are **new files** that came in another
way than `write` (write_file, a command, a copy, the Editor): every command but find and outline reads the folders newer than `.kit/stamp` (all of
them once, `.kit/walked`) and records each new text file with a source ending (.c .h .mk .pkg .py .desktop .json ...) as a change by hand with
nothing before it; find and outline see them without writing. New folders are kept in `.kit/dirs`. What the build writes beside the source stays out
(build/, kernel/mod/, kernel/kabi.h, panic_art.c, ksyms_data.c). Pictures and other files that are no text are not taken: an icon can come as text
instead (below).

## How it works

The code is in `apps/appkit/`: [`src.h`](../apps/appkit/src.h) describes it all.

| File | What it does |
|---|---|
| [`src_tree.c`](../apps/appkit/src_tree.c) | the files: unpacking, what is changed, the changes and their names, back, bringing them to a newer DeviOS |
| [`src_diff.c`](../apps/appkit/src_diff.c) | comparing lines: what is different, and the three-way merge |
| [`src_plan.c`](../apps/appkit/src_plan.c) | the build file read as a list: which part a file ends up in, what hangs on it |
| [`src_build.c`](../apps/appkit/src_build.c) | building only that, side by side, with DeviOS's tools behind the fence; the core; trying; a look off screen |
| [`src_find.c`](../apps/appkit/src_find.c) | search, who uses a name, an outline |

**Which part a file belongs to** comes from the build files alone. `build.dv` is read by dvmake's own code ([selfbuild.md](selfbuild.md))
with nothing run, and every statement it would carry out is written down. So when files move in the tree, nothing has to change here. A new
source file has to be in its program's list in the `.mk` file, as always.

**Only what really changed is built.** An object that a changed file goes into is compiled twice: as it is now, and in `.orig/` as DeviOS has
it. If both come out the same, nothing hangs on it any more, and a program linked only from such objects is DeviOS's own file and is not
made at all. "The same" means the same code and data: the compiler's `.note.dvlayout` (the size and hash of every struct the file saw, used or not)
may differ ([`src_obj.c`](../apps/appkit/src_obj.c)), so a field added to a struct that only a few programs use does not make the core's objects
"other ones". So a number changed in a header that many programs read costs seconds, not a rebuild of all of them. The tools are
`/usr/bin/cc`, `as`, `ld` and `ar`, each behind the fence ([fence.md](fence.md)) with nothing but the project's folder.

**The core and its add-ons fit together.** A change of the core's ABI makes the core and all add-ons one set. When the core and an add-on both
change through a header that the ABI hash does not see, the kit asks for a new `KABI_EPOCH` instead of letting an add-on go live into a core
with other structs ([addons.md](addons.md)).

**The bytes.** An unchanged source gives, byte for byte, what dvmake makes of it with DeviOS's own tools: all parts, the core too. So when the
running DeviOS was built by DeviOS's own compiler from the same source (its self-build), `verify core` says `part core same` and a change of the
core goes in as a live patch: `try core` compares with the core that runs (`core_runs()`, src_build.c; the cases are in [keeper.md](keeper.md),
"The core and live patches"). `make` on a PC uses gcc, so a DeviOS built there has other bytes for the same source: an own part is then compared
with the original as this compiler makes it, and a live patch made here does not fit a core built on a PC: `try core` says "restart".

**The protecting parts.** Some parts guard the system: the fence and the parts listed in [`apps/keeper/own.h`](../apps/keeper/own.h). While
the switch for them is off in DeviBuilder, the kit writes none of their files, does not build their programs, and refuses a build in which
one of their objects would come out different. The fence is part of an add-on, not an object of its own, so there the kit compares function
by function, as the maker of live patches does: a macro or a type changed elsewhere shows.

**A look.** `look PART --step ...` links the program's own objects with a stand-in for the toolkit's window
([`kit/app_ui.c`](../apps/appkit/kit/app_ui.c)) and plays the steps behind the fence, in an empty home folder. The taskbar, Start and the
desktop get the kernel's side from [`kit/app_shell.c`](../apps/appkit/kit/app_shell.c). DeviBuilder's own window has a small keeper of its
own for this ([`apps/builder/bld_self.c`](../apps/builder/bld_self.c)).

**Changes and a newer DeviOS.** Each change keeps every file as it was before it and as it left it. One three-way merge by lines does both
jobs: taking a change back, and bringing it to a newer original. Lines that only stand next to each other do not clash. `bring` works
everything out beside the old source first, and its last step is done again after a power cut.

**For the keeper**, the kit prints lines and a last line `result ok ...` or `result failed WHY`. `built` lists the last good build in the form
the keeper needs to put it in and to check for itself what it touches ([`apps/keeper/kit_os.h`](../apps/keeper/kit_os.h)).

## Icons as text, saved tests

Two things of the app builder in the kit ([`ak_icon.c`](../apps/appkit/ak_icon.c), [`ak_test.c`](../apps/appkit/ak_test.c)):
- **Icons the model can make.** `icon.txt` in a project, a picture as text (shapes, or rows of characters with a palette), drawn by the kit with its
  own PNG writer ([`kit/app_png.c`](../apps/appkit/kit/app_png.c)), 48 and 128 pixels (`appkit icon --text`; `appkit icon --from` takes `icon.png`,
  `icon.txt` or the letters of `app.conf`).
- **Saved tests.** `tests.txt` in a project: played after every build that works, reported, never blocking.

## Limits

- Without the package `src` there is nothing to work on.
- What needs a terminal or a device (the Terminal itself) cannot be looked at.
- A core built here cannot be patched live into a core built on a PC; it needs a restart.
- Put the project on a real drive. A system running from memory reads the compiler anew for every start and soon runs out of room.
