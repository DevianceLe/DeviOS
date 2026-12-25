# The session manager: apps restart in place

## What you see

- Apps installed as packages show up in the Start menu from their `.desktop` file, with their name, icon and
  category, and open files of their types.
- When an app is updated while it is open, its windows stay where they are, dimmed, with a spinner and
  "Updating...". The taskbar button spins too. A moment later the new version fades into the same windows
  with everything as it was: the same numbers, the same colours, the same files open. Nothing else on the
  screen restarts.
- When an app crashes, the same thing happens with "Restarting...", and it comes back with its last saved
  state.
- If a new version crashes 3 times within 10 minutes, the session stops restarting it. Its windows show
  "Tally stopped after a problem" with two buttons: **Reopen** and **Use the previous version**, plus a
  notification. "Use the previous version" puts the version before the update back and starts it in the
  same windows.
- If an app does not come back within 10 seconds, its window says "Tally did not come back" with **Reopen**.

## The pieces

`user/session/` is the session manager (dv-session): the running apps, the windows it knows by key, restart groups, crash history, kept file descriptors
and the session record (`/var/lib/devios/session.json`). `user/comp/` keeps the windows of an app that restarts. The app list comes from
`/usr/share/applications/*.desktop`.

## How a restart works

1. `session_app_restart(id, old, new)` (after the package's files changed), `app update`, `app
   restart`, a crash, Reopen or "Use the previous version" starts a **restart group** for the app.
2. Each of the app's windows becomes a ghost (`app: ghost "<key>" updating`). The old process gets
   `prepare(serial, "update")`, saves its state to `/var/lib/devios/session/<app id>/<n>.state`, parks fds
   with `keep_fd`, and answers `ready(serial)`. Then SIGTERM; SIGKILL 2 s later; no answer in 2 s counts as
   ready.
3. When the old process has ended, the new one starts with `DV_RESTORE=<key>,<key>` (in window order), also an app with
   `X-DeviOS-Restore=relaunch`: it has no state to bring back, but its windows take their places over by these keys.
   It gets the parked fds right after `identify`; each toplevel it creates with one of the keys takes over
   that ghost's window (`app: claim`), and its first frame crossfades in (`app: restored`).
4. When every ghost is claimed: `app: restart <id> <old> -> <new> windows <n> restored <k> in <ms> ms`.
   Ghosts not claimed within 10 s of the launch become "X did not come back" placeholders with Reopen.

Crashes: a process that ends by a signal the session did not send is a crash (`app: crash <id> status
128+sig`). Its windows are ghosted ("Restarting...") and it is relaunched 1 s later with its keys. The 3rd
crash within 10 minutes (`session.crash_max`, `session.crash_window_s`) shows the offer instead
(`app: crash-loop <id> 3 crashes in <s> s: offering the previous version`). `X-DeviOS-Restore=none` apps are
not relaunched (a notification says it quit).

Instance rules (3.5): `single` raises the running window; `window` (the default) sends `open(arg)` to the
running process; `multi` starts another process. A program app with no window after 10 s gets a "Not
responding" notification. Launches asked for from a process (`app launch`, `dv-open`) are carried out by the
main loop, so every app is the session's own child and its exit status is never lost.

## /dev/dvsession

One connection per process. Little-endian records `{u32 op; u32 len; payload}` both ways; `write` takes any
number of requests split anywhere (COMMIT pixels stream straight into the surface); `read` returns whole
events, blocks up to 250 ms (O_NONBLOCK: not at all), then -EAGAIN; `poll` says POLLIN while events wait.

| Request | Payload | Event | Payload |
|---|---|---|---|
| 1 IDENTIFY | app id | 101 ASSIGN_KEY | u32 id, key[64], u32 restored |
| 2 TOPLEVEL | u32 id, i32 w, h, u32 flags (1 resizable), key[64], title[64] | 102 CONFIGURE | u32 id, i32 w, h |
| 3 COMMIT | u32 id, i32 x, y, w, h, then w*h pixels 0x00RRGGBB | 103 MOUSE | u32 id, i32 x, y, kind (1 down 2 up 3 move 4 leave), button, buttons, mods, clicks |
| 4 TITLE | u32 id, title[64] | 104 KEY | u32 id, code, down, mods, ch |
| 5 DESTROY | u32 id | 105 CLOSE | u32 id |
| 6 READY | u32 serial | 106 PREPARE | u32 serial, reason[16] |
| 7 KEEP_FD | i32 fd (-1 forgets), name[32] | 107 OPEN | arg[256] |
| 8 NOTIFY | title[64], body[160], icon[16] | 108 KEPT_FD | i32 fd, name[32] |
| 9 LOG | text | 109 FOCUS / 110 WHEEL | u32 id, on / u32 id, i32 x, y, dy, dx, u32 mods |
