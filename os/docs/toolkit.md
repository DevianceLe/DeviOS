# The toolkit: DeviOS's programs with windows

DeviOS's programs with windows (Files, the Editor, Settings, the Terminal, Software and the rest) are ordinary programs on one toolkit: the same
buttons, menus, lists and dialogs everywhere. Each draws its windows itself and hands them to the compositor over Wayland, so a program can be
updated, crash, be ended and start again while the desktop goes on. This page is for developers who write such a program or change the toolkit.
For a small app the kit is easier ([appkit.md](appkit.md)); its apps use the same toolkit underneath.

## What a program is made of

| Piece | Sources | What it does |
|---|---|---|
| the toolkit | [`lib/ui/`](../lib/ui/ui_widgets.c) (`ui_gfx.c`, `ui_widgets.c`, `ui_menu.c`, `ui_dialog.c`, fonts, pictures, inflate), `kernel/ui_app.c`, `kernel/font_data.c`, `kernel/klib.c`, `kernel/clock.c` | drawing, widgets, menus, dialogs, the font engine, PNG, JPEG, GIF and BMP. The interface is [`kernel/ui.h`](../kernel/ui.h). The kernel's rescue screens use the same files, built without Wayland |
| libdvui | [`user/libdvui/ui_backend_wl.c`](../user/libdvui/ui_backend_wl.c), `ui_ring3.c`, `ui_clip.c` | the windows: each is an `xdg_toplevel` with a frame drawn by the compositor; menus and tooltips are `xdg_popup`s; pixels go out in `wl_shm` buffers, paced by frame callbacks. Pointer and keyboard, the cursor, timers, the event loop, saving and restoring state, the clipboard |
| libdvwl | [`user/libdvwl/dvwl.c`](../user/libdvwl/dvwl.c), `dvwl_protocols.c`, `protocols/devios-v1.xml` | DeviOS's own Wayland client library: the wire format, the object map, passing file descriptors. Its tables cover core Wayland, xdg-shell, xdg-decoration and DeviOS's two protocols. No libwayland, no libffi. `tools/dvwl_scan.py` makes the tables from protocol XML on the PC; the generated `.c` is in the tree, so DeviOS needs no Python for it |
| libdvsys | [`user/libdvsys/`](../user/libdvsys/dvsys_linux.c) (`dvsys_linux.c`, `dvsys_heap.c`, `dvsys_kapi.c`, `dvsys_net.c`) | the kernel-style calls programs use (`kmalloc`, `ksnprintf`, `klog`, `clock_*`, `vfs_*`, `task_*`, `sound_*`) made of Linux system calls; also the C runtime: `_start`, the heap, threads on clone and futex, memfd |

A program is a static ELF64 file (`ld -static -e _start`) on Linux's system-call numbers, with no C library and in DeviOS's C dialect
([c-dialect.md](c-dialect.md)), so DeviOS's own compiler builds it. The same file also runs on a Linux PC under a Wayland compositor, which is handy for
trying it.

`mk/lib.mk` has the lists: `TOOLKIT_SRCS`, `WINDOW_SRCS`, `DVSYS_SRCS`, and `DVUI_OBJS`, the objects most programs link, compiled with
`-DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED`.

## A program of your own

```c
#include "ui.h"

static int on_event(const struct ui_event *ev)   /* a ui_handler: 1 when it handled the event */
{
    return 0;
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "hello")) return 1;   /* connects to $WAYLAND_DISPLAY */
    /* ui_window_open() with a struct ui_window_desc that names on_event, then the widgets */
    return ui_run();                              /* until the last window closes */
}
```

1. **The build:** for a program of one source file, add its name to `DVUI_APPS` in `mk/apps.mk` with `DVUI_SRC_<name>` (its source). Objects only that
   program links go into `DVUI_XSRCS` and `DVUI_X_<name>`, as the Camera's do. `make apps` builds `build/apps/dv-<name>`, and build.dv's step `apps`
   does the same inside DeviOS. A bigger program gets a fragment of its own, `mk/<name>.mk`, named in the Makefile's `MK_PROGRAMS` and in a step of
   `build.dv`.
2. **The Start menu:** `/usr/share/applications/<name>.desktop` in `data/`, with `Exec=/usr/bin/dv-<name> %U`, `X-DeviOS-Instance=` (`single`, `window` or
   `multi`) and `X-DeviOS-Restore=` (`state`, `relaunch` or `none`) for the session manager ([session.md](session.md)).
3. **A package** that owns the files ([packages.md](packages.md)).
4. **State:** answer `UI_EV_SAVE_STATE` and `UI_EV_RESTORE_STATE` (write and read a small format of your own on `ev->state.fd`), call
   `ui_state_changed(win)` when something worth keeping changes, and handle `UI_EV_OPEN` if the program is `single` or `window`.
5. **Threads:** long work goes on a thread (`ui_task_spawn`). Anything that touches widgets from a thread goes through `ui_post`, or holds `ui_lock()`
   around the calls.

The calls for programs, all in `ui.h`:

| Call | |
|---|---|
| `ui_init`, `ui_run`, `ui_quit` | set up and run the loop; `ui_run` returns 0 when the last window closed, 1 when the compositor went away |
| `ui_watch_fd`, `ui_unwatch_fd` | a callback on the UI thread when a file descriptor is ready |
| `ui_task_spawn` | a thread |
| `ui_post` | run a function on the UI thread, from any thread |
| `ui_lock`, `ui_unlock` | a worker thread holds the UI lock around toolkit calls; `ui_unlock` wakes the UI thread to paint |
| `ui_state_changed` | the window's state changed: it is saved within a second |
| `ui_restore_pending`, `ui_restore_peek`, `ui_restore_skip` | how many windows to open again; the next window's saved state before it is opened; drop a key whose window cannot come back |
| `ui_app_set_unsaved` | there is work that is not saved (1) or none any more (0): an update restarts the program only once it is saved or closed ([updater.md](updater.md)) |

Events for programs: `UI_EV_SAVE_STATE`, `UI_EV_RESTORE_STATE` (with `ev->state.fd` and `ev->state.key`) and `UI_EV_OPEN` (`ev->open.arg`).

## How it differs from the kernel's screens

- **Places:** a window's surface starts at (0,0), and the compositor places it; `ui_window_move` does nothing. The compositor keeps menus on the screen.
  The log's `ui: widget ...` lines give surface coordinates.
- **Notices** (`ui_notify`) go to the desktop through `dv_session_v1.notify`; **starting another app** (`ui_app_launch`, `ui_open_path`) through
  `dv_session_v1.launch`.
- **The theme:** a change made in a program goes out through `dv_shell_v1.set_theme` (Settings only); one made elsewhere comes in as
  `dv_session_v1.theme`.
- **The clipboard** works between all windows, Firefox and the Terminal included: the copying program keeps the text, and others read it through a pipe.
  Text only, at most 4 MB; what was copied is gone when the program that copied it ends.
- **Sounds** (`sound_play_event`) go to the sound daemon through `/dev/snd/dvsnd`.
- **Window animations** belong to the compositor.

## DeviOS's protocols

[`devios-v1.xml`](../user/libdvwl/protocols/devios-v1.xml) has two interfaces besides the standard ones:

- `dv_session_v1`, between a program and the session manager: `identify(app id)` right after binding; `toplevel_key` for a restored window and the event
  `assign_key` for a new one (`<app id>/<n>`); the event `prepare(serial, reason)` makes every keyed window save its state, then `ready(serial)`;
  `keep_fd`/`kept_fd` hand a file descriptor over a restart; the event `open(arg)` becomes `UI_EV_OPEN` to the first window; `theme(dark, accent,
  animations)`; `notify(title, body, icon)` and `launch(app id, arg)`.
- `dv_shell_v1`, for the few programs that change the desktop: `set_wallpaper`, `set_theme`, `app_list_changed`, `restart_app`.

## State: saving and coming back

- **File:** `/var/lib/devios/session/<app id>/<n>.state` for the key `<app id>/<n>`. libdvui makes the folder, writes `<n>.state.tmp` and renames it.
- A window that does not handle `UI_EV_SAVE_STATE` (a dialog, say) leaves no file.
- **When:** on `prepare`, and at most once a second after `ui_state_changed(win)`, so a restart after a crash finds fresh state.
- **Restoring:** the session manager starts the program with `DV_RESTORE=<key>,<key>`. The n-th window opened takes the n-th key and gets
  `UI_EV_RESTORE_STATE` before its first paint.

Environment variables:

| Variable | |
|---|---|
| `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR` | where the compositor is |
| `DV_APP_ID` | the app id; wins over `ui_init`'s |
| `DV_RESTORE=<key>,<key>` | the windows to restore |
| `DV_STATE_DIR` | moves `/var/lib/devios/session` (for trying a program on a PC) |
| `DVUI_LOG=<file>` | copies the log to a file |
| `DVUI_UNPACED=1` | ignores frame callbacks (for measuring) |
| `DVWL_DEBUG=1` | logs every Wayland message |
| `DV_CMDLINE` | stands in for `/proc/cmdline` |

## The programs on it

`mk/apps.mk` builds the programs of one source file: the Widget Gallery (`dv-gallery`, a tour of every widget), the Editor (`dv-editor`), Files
(`dv-files`), the Image Viewer and About (`dv-viewer`, `dv-about`: one source, it picks by its name), the Camera (`dv-camera`), Virtual Machines
(`dv-vm`), Screenshot (`dv-screenshot`) and Disk Usage (`dv-diskuse`). The Terminal, Settings, Software, the Task Manager, the Mixer, Solitaire,
DeviBuilder and others have fragments of their own in `mk/`.

**The Editor is the text viewer too.** A file it cannot write (a read-only drive, no permission, not a regular file) opens read-only, with a note across
the top, "(read-only)" in the title, and Save becoming "Save a Copy As". `textview FILE`, or `dv-editor --read-only FILE`, opens a file read-only on
purpose; the note then has an **Edit** button when the file can be written. It opens files up to 16 MiB and draws only the visible lines.

**The Camera** reads the webcam through `/dev/video0`, the Linux V4L2 interface of the add-on `uvcvideo`
([`kernel/addons/usb/uvc_v4l2.c`](../kernel/addons/usb/uvc_v4l2.c)), which browsers use too:

- MJPEG and YUYV, the camera's sizes and frame rates; `read()` gives the next whole frame, and `REQBUFS` (memory-mapped, up to 32 buffers), `QBUF`,
  `DQBUF`, `poll()` and `STREAMON`/`STREAMOFF` stream into the program's memory. There are no controls (brightness ...) yet: those calls give `EINVAL`.
- One program has the camera at a time: the first that sets a format, asks for buffers or reads. Others can ask what it can do and get `EBUSY` for the rest.
- A camera that is pulled out makes every call say `ENODEV`. A mapped buffer stays valid until the program unmaps it.
- `/sys/class/video4linux/video<k>/` has `name`, `dev`, `index` and the USB ids, for programs that look there.
- Photos go to `/home/user/Pictures`.

## Limits

- The toolkit is DeviOS's own: programs written for GTK or Qt run through the Linux layer instead ([linux-programs.md](linux-programs.md)).
- A program's window positions belong to the compositor.
- Text copied in a program is gone when that program ends.
