# The Wayland server

DeviOS's compositor, `dv-compositor`, is also a Wayland server. Linux programs (GTK, Qt, Firefox, Electron programs, games with SDL or GLFW) and DeviOS's own
toolkit programs open their windows through it, and each window becomes an ordinary DeviOS window with its frame, its place in the taskbar and Alt+Tab.
There is no X server. This document is for developers: what the server offers, what the Linux layer gives the programs for it (sockets, events, shared
memory), and where the code is.

## Using it

The server listens on two sockets, `/run/user/1000/wayland-0` and `/run/user/0/wayland-0`. Programs started from the desktop, the Start menu or a Terminal
get `XDG_RUNTIME_DIR` and `WAYLAND_DISPLAY=wayland-0` and find it by themselves. A program started some other way needs those two variables.

| Switch (in `/etc/devios/cmdline`) | What it does |
|---|---|
| `wl.debug=1` | logs every request of every client |
| `wl.csd=0` | every window gets the DeviOS frame, also those that draw their own title bar |
| `wl.csd=2` | only windows without any decoration object go without the frame |
| `wl.log_titles=1` | window titles in the log (they are left out by default) |

The log has a line for each client and window: `wl: client N pid P`, `wl: toplevel "<title>" app <id> map WxH`, `wl: client N gone (...)`, and
`wl: error client N object ID code C: <message>` when a client breaks the protocol.

## What a client gets

| Global | Version | What it does here |
|---|---|---|
| `wl_compositor` | 5 | surfaces: attach, damage, frame, commit, buffer scale, offset; regions |
| `wl_subcompositor` | 1 | subsurfaces drawn over their parent at their place, in the order they were made; their commits apply at once |
| `wl_shm` | 1 | ARGB8888 (premultiplied) and XRGB8888 in memfds or `/dev/shm` objects |
| `zwp_linux_dmabuf_v1` | 4 | buffers of `/dev/dri` (one plane, linear, XRGB8888 or ARGB8888), offered only while `/dev/dri/renderD128` exists ([opengl.md](opengl.md)) |
| `wl_output` | 4 | one for each monitor in use, with its size, refresh and scale |
| `wl_seat` | 7 | pointer and keyboard (touch objects are accepted but get no events) |
| `xdg_wm_base` | 5 | toplevels and popups, below |
| `zxdg_decoration_manager_v1` | 1 | server-side frames; client-side when a client asks for it |
| `org_kde_kwin_server_decoration_manager` | 1 | always server-side (GTK 3 then draws no frame of its own) |
| `wl_data_device_manager` | 3 | the clipboard between Wayland clients and DeviOS's own programs; drag and drop between Wayland clients and within one, with actions, an icon and Esc (`user/comp/wl_dnd.h`) |
| `wp_viewporter` | 1 | a surface's size on screen, and the part of its buffer shown |
| `wp_fractional_scale_manager_v1` | 1 | announced only while the display scale is not 100 % |
| `wp_cursor_shape_manager_v1` | 1 | the pointer shapes DeviOS has a picture for |
| `zwp_relative_pointer_manager_v1`, `zwp_pointer_constraints_v1` | 1 | for games: the pointer's own movement, locked and confined pointers |
| `zwp_idle_inhibit_manager_v1` | 1 | while a visible window asks, the screen does not dim |
| `dv_session_v1` | 3 | DeviOS's own: an app's key, its windows kept across a restart, notices, opening files and addresses ([session.md](session.md)). Version 3 adds request 7 `show_fence`, no arguments, for a package's starter only: its fence's window comes to the front (a minimised one too), and one that the program shows within 10 s may come to the front once; it counts as no click ([discord.md](discord.md), "One Discord at a time") |
| `dv_shell_v1` | 1 | DeviOS's own, for Settings and Software only: wallpaper and theme |
| `dv_tasks_v1` | 1 | DeviOS's own, for the Task Manager only: the open windows, and whether their programs still answer ([task-manager.md](task-manager.md)) |
| `dv_cast_v1` | 1 | DeviOS's own, for fenced programs only: sharing a screen that you picked in a window of the compositor's ([screen-sharing.md](screen-sharing.md)) |
| `dv_tray_v1` | 1 | DeviOS's own, for a package's own program: its icon, tooltip and menu in the taskbar's tray (`user/comp/wl_tray.h`, `user/include/dvtray.h`; [discord.md](discord.md), "The tray icon") |

DeviOS's own protocols are described in [`user/libdvwl/protocols/devios-v1.xml`](../user/libdvwl/protocols/devios-v1.xml).

**Windows.** Each `xdg_toplevel` is a window with the DeviOS frame: title, minimum and maximum size, maximize, minimize, full screen; a dialog with
`set_parent` is centred over its parent. The window's size follows the client's buffer (or its window geometry); a resize by the user, maximize or full
screen sends `configure`. Focus sends `activated` and keyboard enter and leave; the close button sends `xdg_toplevel.close`.

**Title bars.** A program that draws its own title bar gets no DeviOS frame: one that makes no decoration object at all (Qt's frameless windows), or one
whose `zxdg_toplevel_decoration` asks for `client_side` (Electron programs with their own bar). Its edges still resize, and `xdg_toplevel.move` and `resize`
drag the window as the frame would, while the button that pressed on it is held. Programs that ask for server-side frames, and every client of the KDE
decoration protocol (GTK, Firefox), keep the frame.

**Popups.** `xdg_popup` with the positioner (anchor, gravity, offset, flip and slide, `reposition`) is a menu layer above the windows. With a grab the pointer
goes to the popup, and a press outside closes every grabbing popup of that client.

**Input.** `wl_pointer` with motion, buttons, axis, axis source, discrete steps and frames. `wl_keyboard` gets a complete US XKB keymap in a sealed memfd,
the standard modifier masks, and repeat information (30 a second after 500 ms; clients repeat themselves). The keys a client believes held are tracked, so a
release that the desktop took (Alt+Tab) still reaches it. A pointer image of a client's own shows as the arrow; hidden pointers and the standard shapes work.

**Scaling.** The compositor works in screen pixels and tells clients logical sizes (screen pixels times 100 divided by the display scale). A buffer of the
exact size on screen is copied 1:1 (Firefox, GTK 4, Qt 6 with fractional scale and the viewporter, `buffer_scale 2` at 200 %); any other is scaled.

**Buffers and frames.** At each commit the damaged rows of the buffer are copied into the surface's own pixels and the buffer is released at once, so two
buffers per window are plenty. Frame callbacks are answered at most once per display frame (60 Hz) after the window drew the commit, at once when nothing
shows the surface. A client that sends without pause gets 10 ms at a time, then the others, the pointer and the picture have their turn. A client that does
not read its events is disconnected.

**Fenced programs** (the apps that DeviBuilder makes, and some packages' programs; [fence.md](fence.md)) see only the globals a window needs, and their menus,
clipboard reads, full-screen requests and new windows are limited ([`wl_fence.h`](../user/comp/wl_fence.h) lists the rules).

## What the Linux layer gives for it

Wayland programs need more of Linux than files. These calls are in the add-on `linux.ko` ([linux-programs.md](linux-programs.md)):

| File in `kernel/addons/linux/` | What it gives |
|---|---|
| [`ux_sock.c`](../kernel/addons/linux/ux_sock.c) | `AF_UNIX` sockets (stream, seqpacket, datagram), `socketpair`, file system and abstract names; `AF_INET` and `AF_INET6` for TCP and UDP |
| [`ux_event.c`](../kernel/addons/linux/ux_event.c) | `poll`, `select`, `epoll`, `eventfd`, `timerfd`, `signalfd` |
| [`ux_memfd.c`](../kernel/addons/linux/ux_memfd.c) | `memfd_create`, seals, `/dev/shm` |
| [`ux_netlink.c`](../kernel/addons/linux/ux_netlink.c) | `AF_NETLINK`: the route family, for `ip`, VPN programs and browsers ([vpn.md](vpn.md)) |

**`AF_UNIX`:** `bind`, `listen`, `accept4`, `connect` (nonblocking too), `shutdown`, `getsockname`, `getpeername`. `sendmsg` and `recvmsg` carry file
descriptors (`SCM_RIGHTS`, up to 253, with the first byte of their message as on Linux) and credentials (`SCM_CREDENTIALS`, `SO_PASSCRED`, `SO_PEERCRED`).
`MSG_DONTWAIT`, `PEEK`, `WAITALL`, `TRUNC`, `NOSIGNAL`, `CMSG_CLOEXEC` work; seqpacket keeps record boundaries; `FIONREAD` and the usual socket options answer.

**`AF_INET`, `AF_INET6`:** traffic to the computer itself (127.0.0.0/8, `::1`, its own addresses) never reaches the IP stack: it uses the same in-memory
connections as `AF_UNIX`. Everything else goes through DeviOS's own network stack ([sockets.md](sockets.md)). IPv6 addresses are accepted only as `::1` and
IPv4-mapped addresses: DeviOS has no IPv6 on the wire.

**Events:** `poll` and `select` (with their signal-mask forms) work on every kind of descriptor. `epoll` is level-triggered by default (items move to the back
after a report, so a small `maxevents` still sees all), with `EPOLLET`, `EPOLLONESHOT` and `EPOLLRDHUP`; an item goes away with its open file, as on Linux.
`eventfd` with `EFD_SEMAPHORE`; `timerfd` on the realtime, monotonic and boot clocks, relative, absolute and periodic; `signalfd` with Linux's 128-byte records.

**Shared memory:** a memfd grows and shrinks with `ftruncate`; seals (`SEAL`, `SHRINK`, `GROW`, `WRITE`, `FUTURE_WRITE`) work as on Linux. `mmap(MAP_SHARED)` maps
the very same pages into every process; a shrink takes the pages past the end out of every mapping, and a touch there is `SIGBUS`. A memfd sized at once up to
64 MiB gets one physically contiguous run, so the compositor reads a client's buffer as one plain block. A futex word in shared memory is keyed by its page,
so waits and wakes work between processes. `/dev/shm/NAME` is a memfd with a name.

## How it works

| File in `user/comp/` | What is in it |
|---|---|
| [`wl_server.c`](../user/comp/wl_server.c) | the server: sockets, message tables, surfaces, toplevels, popups, outputs, the seat, DeviOS's protocols |
| [`wl_input.h`](../user/comp/wl_input.h) | regions, relative and constrained pointers, pointer shapes, idle inhibit |
| [`wl_clip.h`](../user/comp/wl_clip.h) | the clipboard |
| [`wl_dmabuf.c`](../user/comp/wl_dmabuf.c) | `zwp_linux_dmabuf_v1` |
| [`wl_keymap.c`](../user/comp/wl_keymap.c) | the US XKB keymap and HID to evdev key codes |
| [`wl_fence.h`](../user/comp/wl_fence.h), [`wl_tasks.h`](../user/comp/wl_tasks.h) | fenced clients; the Task Manager's protocol |
| [`comp_main.c`](../user/comp/comp_main.c), [`comp_sys.c`](../user/comp/comp_sys.c) | the compositor's one loop; its sockets and the kernel's devices |
| [`wm.c`](../user/comp/wm.c) | the windows, composing, presenting |

The server runs in the compositor's one loop. Each pass accepts clients, reads their requests, dispatches them and flushes the events; between passes the loop
sleeps in `poll()` on the sockets. Nothing in it blocks. The message signatures are written by hand from the protocols' XML: one string per request, one
character per argument (`i` int, `u` uint, `f` fixed, `s` string, `o` object, `n` new id, `a` array, `h` file descriptor, `?` before a nullable one). There
is no libwayland on the server side. On the client side, DeviOS's own toolkit uses its small `libdvwl`, whose protocol tables `tools/dvwl_scan.py` writes from the XML.

The session manager, which restarts apps and keeps their windows in the meantime, is the kernel's: `dv_session_v1` requests go there through `/dev/wm`, and its
answers come back as events ([session.md](session.md)).

## Limits

- No X server and no XWayland: X11-only programs do not run.
- Subsurfaces: no synchronized mode and no reordering; their commits apply at once.
- Drag and drop works between Wayland clients only: DeviOS's own toolkit apps neither start nor take drags yet. No input methods (`zwp_text_input_v3`), no `xdg_activation_v1`, no presentation timing.
- Programs keep the outputs they saw when they connected: a monitor added later is not announced to them.
- Touch objects get no touch events.
