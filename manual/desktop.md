# The desktop from the inside

[using.md](using.md) explains how to use the desktop. This page explains how it works.

- [Three programs](#three-programs)
- [Compositor](#compositor)
- [Wayland protocols](#wayland-protocols)
- [Shell](#shell)
- [Session](#session)
- [.desktop files](#desktop-files)
- [Settings files](#settings-files)
- [UI toolkit](#ui-toolkit)
- [Fonts](#fonts)
- [Icons](#icons)
- [On a real PC](#on-a-real-pc)

The sources linked here are the web version's. The full system's desktop is the same three programs with more in them; the last section
says what, and links to [`os/`](../os/README.md).

## Three programs

| Program | Draws | Talks to |
|---|---|---|
| `dv-compositor` | Windows, frames, wallpaper, the final picture | Apps by Wayland. The kernel by `/dev/fb`, `/dev/input`, `/dev/wm` |
| `dv-shell` | Icons, taskbar, start menu, Alt+Tab, messages, menus | The kernel by `/dev/shell`, which passes it on to the compositor |
| `dv-session` | Nothing | The kernel by `/dev/dvsessctl`. Apps by the socket `/run/dv-session.sock` |

Each can crash without taking the others with it. The kernel starts it again.

## Compositor

Source: [user/comp/](../system/user/comp/).

| File | Content |
|---|---|
| [comp_main.c](../system/user/comp/comp_main.c) | The main loop |
| [wl_server.c](../system/user/comp/wl_server.c) | The Wayland server |
| [wm.c](../system/user/comp/wm.c) | Windows: order, focus, moving, frames, drawing |
| [comp_shell.c](../system/user/comp/comp_shell.c) | The link to dv-shell |
| [comp_sys.c](../system/user/comp/comp_sys.c) | Screen, sockets, helper threads |
| [wl_keymap.c](../system/user/comp/wl_keymap.c) | The keyboard map for apps (US) |

How a picture reaches the screen:

1. An app draws into shared memory and sends `wl_surface.commit` with the changed area.
2. The compositor copies that area. The app can use its buffer again at once.
3. It draws only the changed parts of the screen, from back to front, into a second screen buffer.
4. It tells `/dev/fb` which parts to show. The kernel draws the mouse pointer on top.
5. The app gets a frame callback, at most 60 times a second.

Limits: 32 programs, 32 windows, no scaling for screens with small pixels.

## Wayland protocols

The socket is `/run/user/1000/wayland-0`. `WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR` are set for every app. This is what the server
offers:

| Interface | Version | Use |
|---|---|---|
| `wl_compositor` | 5 | Surfaces |
| `wl_subcompositor` | 1 | Surfaces inside surfaces |
| `wl_shm` | 1 | Pictures in shared memory |
| `wl_output` | 4 | The screen |
| `wl_seat` | 7 | Keyboard and mouse |
| `wl_data_device_manager` | 3 | Clipboard |
| `xdg_wm_base` | 5 | Windows and popups |
| `zxdg_decoration_manager_v1` | 1 | Who draws the window frame |
| `org_kde_kwin_server_decoration_manager` | 1 | The same, for older programs |
| `wp_viewporter` | 1 | Scaling and cutting a picture |
| `wp_cursor_shape_manager_v1` | 1 | Mouse pointer shapes |
| `zwp_relative_pointer_manager_v1` | 1 | Mouse movement for games |
| `zwp_pointer_constraints_v1` | 1 | Holding the mouse, for games |
| `zwp_idle_inhibit_manager_v1` | 1 | Keeps the screen on |
| `dv_session_v1` | 1 | DeviOS's own: gives a window a name that lasts over a restart |
| `dv_shell_v1` | 1 | DeviOS's own: messages and opening files |

Three more are in the source, but an ordinary program doesn't see them here: `zwp_linux_dmabuf_v1` needs a graphics driver, and
`ext_data_control_manager_v1` and `dv_chat_v1` are only for one trusted system program.

To see them yourself: `DVWL_DEBUG=1 dv-about 2>&1 | grep global`.

## Shell

Source: [user/shell/](../system/user/shell/).

| File | Content |
|---|---|
| [dv_shell.c](../system/user/shell/dv_shell.c) | Main loop, reading `.desktop` files |
| [sh_desktop.c](../system/user/shell/sh_desktop.c) | Desktop icons, right-click menu |
| [sh_taskbar.c](../system/user/shell/sh_taskbar.c) | Taskbar, start menu, clock |
| [sh_quick.c](../system/user/shell/sh_quick.c) | Volume popup |
| [sh_wm.c](../system/user/shell/sh_wm.c) | The shell's own surfaces |

The shell is no Wayland program. It has a protocol of its own over `/dev/shell`, described in
[devshell.h](../system/kernel/devshell.h).

## Session

Source: [user/session/dv_session.c](../system/user/session/dv_session.c).

- It starts every app and knows which process belongs to which app.
- It writes the open apps and windows to `/var/lib/devios/session.json`.
- **Restarting an app** (`app restart ID`): the last picture of its window stays on the screen. The app gets 2 seconds to save its state,
  then it is ended. The new process gets the names of its old windows in the variable `DV_RESTORE` and puts them back.
- **After a crash** the app is started again in the same way. After 3 crashes in 10 minutes it stays closed.

Programs in `/usr/share/devios/boot-jobs.d/` run once at every start. There are none on this disk; on a real PC the packages put theirs
there.

## .desktop files

Each app has a file in `/usr/share/applications`. Its name without the ending is the app's id. After a change, `app rescan` reads them again.

| Key | Meaning |
|---|---|
| `Type` | Must be `Application` |
| `Name`, `Comment` | Shown in the start menu |
| `Exec` | The program. `%U`, `%u`, `%F` or `%f` stands for the file or address to open |
| `Icon` | A built-in icon, such as `browser`, `editor`, `files`, `settings`, `terminal`, or a picture from the icon theme folder |
| `Categories` | Group in the start menu |
| `NoDisplay`, `Hidden` | `true` hides it |
| `MimeType` | Kinds of files, and addresses as `x-scheme-handler/http` |
| `StartupWMClass` | The window name of programs that use another one than their id |
| `X-DeviOS-Extensions` | File endings it opens, for example `.txt .md` |
| `X-DeviOS-Instance` | `single`: one process, one window. `window`: one process, more windows. `multi`: a new process each time |
| `X-DeviOS-Restore` | `state`: comes back with its state. `relaunch`: is only started again. `none` |
| `X-DeviOS-Pinned` | `true` puts it in the **Pinned** part of the start menu. The icons on the desktop are a fixed list in [sh_desktop.c](../system/user/shell/sh_desktop.c) |
| `X-DeviOS-Autostart` | Starts it with the desktop |
| `X-DeviOS-Builtin` | Links it to one of the system's fixed apps |

Theme icons are PNG files: `/usr/share/icons/hicolor/48x48/apps/NAME.png`, and the same with `128x128`.
[doom/files.sh](../doom/files.sh) shows it.

## Settings files

They are plain text in `/etc/devios`, one `name=value` on each line. A file appears when a setting is changed.

| File | Content |
|---|---|
| `ui.conf` | `theme` (`dusk` is dark, `lilac` is light), `accent`, `wallpaper`, `animations` |
| `desktop.conf` | `stats`: the text at the top right |
| `sensors.conf` | `show`: temperature and fans |
| `clock.conf` | `tz`, `tzset`, `hour12`, `rtc`, `ntp`, `ntpsync` (Internet Time) |
| `input.conf` | `repeat_delay`, `repeat_rate` |

## UI toolkit

The toolkit is `libdvui`. The header [ui.h](../system/kernel/ui.h) describes every function. A small example is in
[programs.md](programs.md#a-first-window).

A program calls `ui_init`, opens windows with `ui_window_open`, and gives control to `ui_run`. Everything that happens comes to the window's
`on_event` function.

| Group | Functions |
|---|---|
| Windows | `ui_window_open`, `ui_window_close`, `ui_window_set_title`, `ui_window_resize`, `ui_window_invalidate` |
| Widgets | `ui_label`, `ui_button`, `ui_icon_button`, `ui_textfield`, `ui_checkbox`, `ui_slider`, `ui_dropdown`, `ui_list`, `ui_progress`, `ui_tabs`, `ui_group`, `ui_image_view`, `ui_canvas` |
| Any widget | `ui_widget_set_text`, `ui_widget_text`, `ui_widget_set_value`, `ui_widget_value`, `ui_widget_enable`, `ui_widget_show`, `ui_widget_move`, `ui_widget_set_anchor`, `ui_widget_focus` |
| Menus | `ui_window_set_menubar`, `ui_menu_set_flags`, `ui_popup_menu` |
| Dialogs | `ui_message_box`, `ui_file_dialog`, `ui_input_dialog`, `ui_notify` |
| Drawing | `ui_fill`, `ui_fill_round`, `ui_frame`, `ui_gradient`, `ui_line`, `ui_text`, `ui_text_box`, `ui_image`, `ui_icon` |
| Look | `ui_color_of`, `ui_font`, `ui_theme_get`, `ui_theme_set` |
| Clipboard | `ui_clipboard_set`, `ui_clipboard_get` |
| Time, files, threads | `ui_timer_start`, `ui_watch_fd`, `ui_task_spawn`, `ui_post` |
| Saving state | `ui_state_changed`, and the events `UI_EV_SAVE_STATE` and `UI_EV_RESTORE_STATE` |

Things to know:

- Coordinates are pixels, from the top left of the window's content. Text is UTF-8.
- Take colours from `ui_color_of`, so that the theme works. Redraw at `UI_EV_THEME`.
- Return 1 from `on_event` for what you handled, 0 for everything else. Returning 1 for `UI_EV_CLOSE` keeps the window open.
- Only one thread may use the toolkit. Others pass work to it with `ui_post`, or take `ui_lock`.
- The program can't choose where its window appears. The compositor does.
- The toolkit writes the place of every window and button to the log. Tests can find them there.

## Fonts

All text uses one file, `/usr/share/fonts/devios-ui.dvf`. It holds pictures of the letters, not outlines, so each face has one size.

| Number | Name in ui.h | Use |
|---|---|---|
| 0 | `UI_FONT_BODY` | Normal text |
| 1 | `UI_FONT_BOLD` | Titles |
| 2 | `UI_FONT_SMALL` | Status bars |
| 3 | `UI_FONT_MONO` | Terminal, Editor |
| 4 | `UI_FONT_MONO_BOLD` | Bold in Terminal |
| 5 | `UI_FONT_HEADING` | Headings |
| 6 | `UI_FONT_TITLE` | The large "DeviOS" |

The letters come from Fira Sans and Noto Sans Mono. Characters that a face doesn't have appear as a box.

**Format** (all numbers little-endian; the reader is [font_pack.c](../system/lib/ui/font_pack.c)):

| Part | Content |
|---|---|
| Header | `DVFN`, u32 version 1, u32 number of faces |
| Face, 16 bytes | u32 number (see above), u16 size, u8 line height, u8 height above the baseline, u8 flags, u8 ranges, u16 glyphs, u32 bytes of pixels |
| Ranges, 8 bytes each | u32 first character, u16 count, u16 its first glyph |
| Glyphs, 12 bytes each | u32 place of its pixels, u8 width, u8 height, i8 left edge, i8 top edge, u8 step to the next letter, 3 unused bytes |
| Pixels | How much of each pixel is covered |
| Padding | Up to a multiple of 4 bytes, then the next face |

The kernel has one small face inside, for the rescue screen and for the time before the file is loaded.

## Icons

The built-in icons are in `/usr/share/icons/devios-ui.dvi`. The reader is `gfx_icons_init` in
[ui_gfx.c](../system/lib/ui/ui_gfx.c).

| Part | Content |
|---|---|
| Header | `DVIC`, u32 version 1, u32 number of icons, u32 bytes of pictures |
| Colours | 256 colours, u32 each |
| Table | For each icon two u32: where its 48-pixel and its 16-pixel picture starts |
| Pictures | Pairs of bytes: how many pixels, which colour |

The sizes 24 and 32 are made from the 48-pixel picture. The names are the `UI_ICON_` lines in [ui.h](../system/kernel/ui.h).

## On a real PC

**The compositor** ([os/user/comp/](../os/user/comp/)):

- Several monitors as one desktop, on NVIDIA's RTX 4060 and 5060 cards; the layout is `/etc/devios/outputs.conf`, set in Settings > Displays
  ([multi-monitor.md](../os/docs/multi-monitor.md)).
- A display scale from 100 to 200 %, for every account on its own.
- With a Radeon or Intel driver the graphics chip does the copying ([gfxaccel.md](../os/docs/gfxaccel.md)). Where there is a render device
  (`/dev/dri/renderD128`, the Radeon's), `zwp_linux_dmabuf_v1` is offered, so programs can hand over pictures in the chip's memory. OpenGL
  windows draw on the Radeon ([opengl.md](../os/docs/opengl.md));
  Vulkan programs draw on NVIDIA's cards and show their windows through a Vulkan layer of DeviOS's ([vulkan.md](../os/docs/vulkan.md)).
- Linux programs with Wayland (GTK, Qt, Firefox, Chrome, Electron apps) are ordinary clients. What they need from the server is in
  [wayland.md](../os/docs/wayland.md). There is no X server.

**The shell** ([os/user/shell/](../os/user/shell/)):

- The taskbar's tray (network, temperature and fans, power plan, updates, microphone, brightness, volume, clock), docking, tiling and tabs
  for windows, the Simple desktop with big buttons, and the lock and account switch through the sign-in screen
  ([desktop.md](../os/docs/desktop.md), [accounts.md](../os/docs/accounts.md)).
- **Notifications** ([sh_note.c](../os/user/shell/sh_note.c)) at the lower right: a level (information, warning, error), a time of their own or
  until closed, up to two buttons, and the list of the last 50 behind a click on the clock. Any program may send them on the socket
  `/run/dv-notify.sock`: records of a 4-byte length and NUL-ended words, `show KEY LEVEL SECONDS TITLE BODY [BUTTON [BUTTON]]` and
  `close KEY`; the shell answers `ok`, `click KEY N` and `closed KEY WHY`. A second `show` with the same key changes the notification where
  it is (that is how `devios-restart` counts down). The format is in [dvnotify.h](../os/user/include/dvnotify.h); `dv-notify` sends one from
  a shell.

**The session** ([os/user/session/](../os/user/session/), [session.md](../os/docs/session.md)): an update restarts the programs it changed and
their windows come back; a program with unsaved work waits. Each account has its own session.

**Settings files:** many more than the table above, one for each part of the system. Settings writes them;
[settings-list.md](../os/docs/settings-list.md) lists every one with its keys.

**Fonts:** besides `devios-ui.dvf`, DeviOS's programs draw Greek, Cyrillic, Chinese, Japanese, Korean, Arabic, symbols and colour emoji from
the Noto fonts, installed by default ([fonts.md](../os/docs/fonts.md)).

**The toolkit** is the same, with more widgets and a gallery that shows them (Start > Development > Widget Gallery,
[toolkit.md](../os/docs/toolkit.md)).
