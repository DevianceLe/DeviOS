# DeviOS's own source as a project

`appkit devios WORD ...` (`apps/appkit/src*.c`; `src.h` has the files and the folder, `appkit devios help` the words). DeviBuilder's keeper runs it
(`apps/keeper/kit_os.h`), never the window. The project is `/home/user/Projects/devios`, unpacked once from `/usr/src/devios.tar` (package src).

**Which part a file belongs to** comes from the build files alone: `build.dv` is read by dvmake's own code with nothing run, and every statement is
written down (`dvm_set_watch`, `src_plan.c`). So a refactor that moves files changes nothing here; it was tried tree. A new source has to be in its program's
list in the .mk file, as always.

**What is built:** an object that something changed goes into is compiled twice, as it is now and as DeviOS has it (`.orig/`). Are both the same, nothing hangs on it any more. So
"taskbar 20 pixels taller", a number in a header that 23 parts read, makes 8 other files and not 23. An ABI change makes the core and all add-ons one set; when the core and an add-on both change
by a header that the ABI's hash does not see, the kit asks for another `KABI_EPOCH` instead of letting an add-on go live into a core with other structs.

**The parts that protect** (own.h's lists): while the switch is off nothing of them is written, their two programs are not built, and a build in which the object of one is another one is refused. The fence is
no object of its own but a part of linux.ko: there the kit compares function by function, as the maker of live patches does, so a macro or a type changed elsewhere shows; one that is left out shows too. Files that
were edited by hand are seen (by their time, then by their text) and belong to the open change.

## The bytes
An unchanged source gives, byte for byte, what dvmake makes of it with DeviOS's own tools: all parts, the core too. `make` on a PC uses gcc, so a DeviOS
built there has other bytes for the same source. An own part is therefore compared with the original as this compiler makes it, and a live patch made here
does not fit a core built on a PC: `try core` says "restart".

## A look
`look PART --step ..` links the program's own objects with the kit's window in place of the toolkit's (`kit/app_ui.c`) and plays the steps behind the fence, in an empty home. The taskbar, Start and the
desktop (dv-shell) get the kernel's side from `kit/app_shell.c`; the clock's text comes from devshell.c's own lines. DeviBuilder's window has a small keeper of its own for this (`apps/builder/bld_self.c`). What needs a terminal
or a device (dv-term) cannot be looked at.

## Changes and a newer DeviOS
Each change keeps every file as it was before it and as it left it. One three-way merge by lines (`src_diff.c`) does both: taking a change back and bringing it to a newer original; lines that only stand beside each other
do not clash. `bring` works everything out beside the old source first; its last step is done again after a power cut.
