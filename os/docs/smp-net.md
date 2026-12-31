# The network without the kernel's lock

Most of DeviOS's kernel runs under one big lock ([smp-kernel.md](smp-kernel.md)). For the network that meant a frame from the card waited for the
kernel's main loop, and a program's thread in `recv` waited for a poller of that loop to say that data had come: small round trips between two
computers took a millisecond or more. This document describes how the network add-on and the Linux layer get around that: `net.ko` has a lock of its
own, one CPU takes the fast card's frames in all the time, and a program's TCP calls run on the program's own CPU. Everything else goes the old way.
Read it if you work on `net.ko`, a network driver or `linux.ko`'s lanes, or if you want to switch the fast way on or off.

Only `net.ko`, the `aqc113` driver and `linux.ko` take part; all three are add-ons that are updated without a restart ([addons.md](addons.md)).

## Switches

| What | How | Effect |
|---|---|---|
| The fast way of `net.ko` | on by default; `net.fast=0` on the kernel command line, or `echo 0 > /proc/netfast` (`1` turns it on again) | off: the network's CPU goes back to the pool, every fast call answers "the old way", and the main loop does everything as before |
| The lanes of `linux.ko` | off by default; `linux.lanes=1` on the kernel command line, or `echo 1 > /proc/lanes` (`0` off, `2` on for large fenced programs too) | off: every system call of a program goes the old way |

TCP calls on the program's own CPU need both: the fast way and the lanes.

What they say:

- `/proc/netfast`: on or off and why, the network's CPU, frames taken in (TCP, echo requests), left to the main loop, dropped, rounds, ACKs sent,
  calls (recv, send, the old way, the lock found taken, kicks), and how often the main loop entered and waited for the lock.
- `/proc/lanes`: the first line is the switch; the second counts the lanes of local sockets and eventfds; the third the TCP lanes (sent, received,
  empty, parked, kicks, the old way); then the calls that CPU 0 nearly skipped and ran again (anything but 0 means the race described below
  happened and was mended); the sixth the TCP sends over 32 KB that went in pieces (part 4), the seventh the send marks (part 6), the eighth the
  polls answered without a lock for sockets found empty (part 5).
- At the start the log says `net: CPU N takes the frames of the fast cards in`.

## How it works

### 1. The network's lock

[`kernel/addons/net/net_lock.c`](../kernel/addons/net/net_lock.c): one ticket lock guards everything of `net.ko`: interfaces, ARP, routes, sockets
and TCP, the cards' rings, the VPN's and the virtual machines' bridge's tables. It has two kinds of holder.

- **The kernel-task world:** the main loop, a kernel task, or a program's call the old way; all of them hold the kernel's lock too. Every entry into
  `net.ko` takes the network's lock with `nl_enter` and lets go with `nl_leave`: the core's table of network calls (`net_ops`, all of it wrapped in
  `net_fast.c`), the bridge's and the VPN's tables for `linux.ko`, the pollers, the device files, the `/proc` files, the module's gone hook. For this
  world the lock is **one token that all its tasks share**, each task's share counted by its id, so they interleave at their waits exactly as before.
  A task that waits gives its share back for the time of the wait (`task_wait_until` and `task_sleep_ms` are `nl_wait_until` and `nl_sleep_ms` in
  every file of `net.ko`).
- **A CPU without the kernel's lock:** the network's CPU, or a program's thread in a lane. It tries for a short while (`nf_lock`, up to 150 us; the
  main loop holds the lock for one pass of `net_poll`) and otherwise gives up, and the caller goes the old way. It never waits for anything while it
  holds the lock and never takes the kernel's lock inside.

Which CPU holds the kernel's lock is read from `task.c`'s `bkl_owner` (found with `ksym_find`). On a core where it cannot be found, everybody counts
as the kernel-task world and the fast way stays off: the network as before.

**A holder that died.** A holder without the kernel's lock that does not let go within 200 ms is taken for dead (its call crashed, and `linux.ko`'s
gate recovered the thread in the middle). The kernel-task world takes the lock back, logs `net: CPU N held the network's lock for over 200 ms`, and
the fast way stays off (`nl_broken`) until `net.ko` restarts after a crash, the computer starts again, or `1` is written to `/proc/netfast`. The
take-back exchanges the owner from that CPU to its own, and the holder lets go the same way (`nl_cpu_give`), so exactly one of the two wins: a holder
that was only slow finds the lock no longer its own and gives nothing back.

**A live update from a `net.ko` without this lock.** Tasks that waited inside the old version's code go on in that code after their wait, without the
lock. So after such an update the fast way stays off (`nf_lockful` is 0 when the version before did not have it) until the next start, a restart of
`net.ko` after a crash, or `echo 1 > /proc/netfast`; `/proc/netfast` then says "swapped live". Updates between versions that have the lock keep it on.

### 2. The network's CPU

[`kernel/addons/net/net_fast.c`](../kernel/addons/net/net_fast.c): when the fast way is on and a card of the fast list is up (today `aqc113`, with no
VPN open and no virtual machines' bridge on it), the main loop asks for an application processor (only on computers with 4 CPUs or more). That CPU
leaves the pool of program threads while the fast way is on and goes round all the time: take the lock (one try), look at the card's ring, take up to
64 frames, let go. Of each frame:

- **TCP for a socket with a connection** (established or closing; no SYN, no RST) and **an echo request to one of our addresses** are taken in at
  once, with the whole stack (`netp_rx_frame`): the socket's data, its ACK state, the echo's reply on the wire.
- **Everything else** (ARP, UDP and DNS, DHCP, new connections, broadcasts) is copied into a queue (`nf_dq`, 256 frames) that the main loop takes in
  first, the old way. The main loop also still reads the card itself, so nothing depends on the network's CPU.

At the end of a round the CPU sends the ACKs that cannot wait for the main loop: out of order, a FIN, or two full segments not yet acknowledged. A
small request's ACK rides on its answer as before. A frame is taken in at once only when its answer leaves through a card of the fast list too, so
the CPU never calls another driver.

The CPU stops by itself when the main loop has not been past it for 2 seconds (that version is not polled any more: it crashed, or a rollback
brought back one that knows nothing of the CPU). Only the CPU itself clears `nf_cpu_up`, so a second one never joins a CPU that did not stop in time.

`aqc113`'s reload closes its rings to other CPUs first (`a_saving`) and waits up to 20 ms for a call inside to end, so the ring positions it hands to
the next version are the last ones.

### 3. TCP in the lanes

`net.ko` hands `linux.ko` a table at its start ([`kernel/netfast.h`](../kernel/netfast.h): `netp_fast_tab` with ident, recv, send, poll, kick_set,
rx_now, empty, will), and `linux.ko` fetches it at its own start (`ux_set_netfast`). When `linux.ko` crashes, `net.ko`'s gone hook drops its kick;
when `net.ko` crashes, `linux.ko` drops the table and every TCP lane.

A connected TCP socket to another computer gets a lane (kind 5, `LN_TCP`, in
[`kernel/addons/linux/ux_lane.c`](../kernel/addons/linux/ux_lane.c); kinds 1 to 4 are local sockets, eventfds, pipes and epolls) after its first call
the old way, with `net.ko`'s socket and the connection's id (its initial sequence number and port, so a socket slot that later carries another
connection does not match). From then on, on the thread's own CPU and without the kernel's lock:

- **`recv`, `read`, `recvmsg`** (no name, no control data), with `MSG_DONTWAIT` and `MSG_WAITALL` (up to 32 KB): the bytes go from the socket into
  the CPU's own buffer, then to the program. When nothing is there: if the card's ring has something, it is taken in first (`rx_now`); otherwise a
  non-blocking call returns `EAGAIN`, and a blocking one parks the thread for the socket (`ln_park`) and looks once more after parking. With
  `MSG_WAITALL` only the whole amount, the end or an error wakes it. A read that took less than asked re-arms the socket's edge for epoll. A program
  that asks again and again without waiting gets its `EAGAIN` from a look without the network's lock (`empty`). This last part holds for a
  connection through any card (a USB adapter, a Realtek or Intel port ...), not only the fast list: such a connection gets its id too, and
  `empty` calls no driver. Its data, sends and polls go the old way, and for a second after a look under the lock found its route off the fast
  list, it is told so without the lock. `/proc/netfast`'s last line counts both.
- **`send`, `write`, `sendmsg`** (up to 32 KB at once; more in pieces, part 4) go onto the wire from the sender's CPU under the network's lock, as long
  as the send ring has room for all of it; a send that would have to wait for room goes the old way.
- **`poll` and `ppoll`** on lanes (up to 64 fds, of them up to 8 TCP, mixed with local sockets, eventfds and pipes): `net.ko`'s readiness for the
  TCP lanes is asked before `ln_lock` is taken, the thread parks for all of them and looks again after parking. `epoll_wait` turns TCP sockets away:
  they go the old way.
- **The kick.** When a segment comes for a socket (on the network's CPU or in the main loop), `net.ko` calls `linux.ko`'s `ln_nf_kick` with its lock
  held, which lets the threads parked for that socket run (`ln_wake`: run queue, an idle CPU woken). It takes `ln_lock` only for a socket that a
  thread went to park for in the last 200 ms, so a stream costs no lock per segment. A wake-up lost in a race costs at most `LN_LOOK_NS`, 100 ms,
  never a hang.
- **Anything else goes the old way:** a timeout set on the socket, `MSG_PEEK`, an error, a shut-down side, a kernel task that waits for the socket
  (epoll, poll the old way), or a call the table answers with `NF_BUSY`.

`net_watch`, the old way's poller that tells epoll and the old `recv` that something changed, takes `ln_lock` when it changes a socket's `ns_last`,
and leaves the socket for its next round when a lane cleared a bit meanwhile (`ln_tcp_eats`), so epoll still sees every new edge.

### A call handed to CPU 0

A thread that parks on an application processor goes back to the core's scheduler loop marked as parked, and the core then still writes "no call
pending" into the thread (`ap_run_thread` in [`kernel/uentry.c`](../kernel/uentry.c), which is not patched live). By then another CPU may already run
the thread again, since the look after parking or the network's CPU wakes it within microseconds. If that run hands a call to CPU 0 (a `recv` that
found the network's lock taken, a payload too big for a lane), the late write erased it, and CPU 0 let the program go on past the `syscall`
instruction with `rax` still the call's number: a `recv` "returned" bytes it never wrote.

`linux.ko` mends this without a core change: every park clears the pending call itself under `fw_lock` before the thread is on a list (`pk_hold`), and
a call that an application processor hands to CPU 0 is marked (`restart_nr` is set while `rax` holds the call's number; a real restart always has
`-EINTR` there). CPU 0 takes the mark off when it does the call, and `ux_check`, which runs instead when the call was erased, puts `rip` back on the
`syscall` instruction so the call runs. The last line of `/proc/lanes` counts those calls; the first one logs
`linux: pid N: call NR from an AP was nearly skipped by CPU 0, it runs again`.

### 4. Sends over 32 KB

Programs that send messages of 64 KB or more between computers sent each of them the old way under the kernel's lock (the lane's buffer is 32 KB,
`LN_TBUF`). Now a send on a TCP lane of more than 32 KB goes through the lane in pieces, in `linux.ko` alone (`ln_tsend`, `ln_tc_*` in `ux_lane.c`):

- **Pieces.** `send`, `write` and `sendmsg` (up to 8 pieces of memory, 1 GiB at most; more goes the old way) are cut into pieces of `LN_TPIECE`, 32120
  bytes (22 segments of 1460: a piece ends on a full segment). Each piece is copied into the CPU's buffer and handed to `net.ko`'s `send` as one call
  was before, in order; the network's lock is let go between pieces, so the network's CPU takes the ACKs in meanwhile. Up to 32 KB nothing changed.
- **Blocking:** each piece whole or not at all. The first piece finds no room: the old way does the whole call. A later piece finds no room, or the
  lock stays taken, a page is not in memory, the connection has an error: the lane has sent `done` bytes and **hands the rest to the old way**
  (`ln_tc_put`: an entry of `ln_tcs`, 64, by thread), and the call goes to CPU 0, which sends the rest from `done` on with the old way's `so_send`
  and answers `done` plus what went then. So a blocking send answers all of its bytes, or fewer only where Linux's would: a signal while it waits,
  an error, a time limit.
- **Non-blocking** (`O_NONBLOCK`, `MSG_DONTWAIT`): pieces until the ring is full; a part is answered with its count, `EAGAIN` only when nothing went,
  POLLOUT's edge re-armed.
- **Flags:** `MSG_DONTWAIT`, `MSG_NOSIGNAL`, `MSG_MORE` as before; any other flag, a name, control data: the old way.
- **Signals:** if a signal handler is to run before CPU 0 begins the handed-over call, the call ends with `done` (`ln_tc_sig`), as Linux's send ends
  before the handler. A thread that ends drops its entry.
- **Count:** `/proc/lanes`' sixth line: sends over 32 KB in pieces (calls, pieces, bytes), the rest by the old way, non-blocking ended short, and
  ended short with no place to hand over (expected 0).

### 5. Connections through other cards, and polls that do not wait

A connection through a card off the fast list (a USB adapter such as `cdc-ncm`, a Realtek port) sends the old way, large or small: a send without
the kernel's lock needs a card whose send may be called from any CPU under the network's lock alone, and `cdc-ncm`'s goes through usbcore's rings,
which only the kernel's lock guards. Ways to change that (a lock of the driver's own, a lock in usbcore, or `net.ko` queueing the data for the main
loop) are not done.

The same holds for every connection while a VPN or the virtual machines' bridge is in use, and for a socket with `SO_MARK`. A program that spins on
`poll(..., 0)` over such sockets with POLLIN only went the old way for each poll (about 26 us through the kernel's lock against 2.5 us on a lane). Now a
poll with timeout 0 whose events for such a TCP lane are only POLLIN, POLLRDNORM, POLLRDHUP asks `empty` (no lock) when `net.ko` says `NF_BUSY`: nothing
to read, no end, no error is an empty answer for that socket, and the poll is answered on the program's own CPU. Data, an end or an error, POLLOUT
asked, or a poll that may wait: the old way. `/proc/lanes`' eighth line counts them.

### 6. One send call at a time on a socket

Two threads that send on one stream socket at once (TCP or local) get each send whole in the stream: the bytes of one call are never cut by another's.
Linux itself promises less (a blocking send there lets go of the socket while it waits for room); here the whole call holds it.

- **The mark:** a table in `linux.ko` (`ln_sos`, 256 entries, under `ln_lock`), keyed by the socket: which thread's send call is in the middle on it.
  It is held for the whole call: the old way's write, writev, sendfile, sendto, sendmsg and sendmmsg on a stream socket take it and give it back after
  the call; a TCP lane takes it with the lane and gives it back on every way out, except a hand-over (part 4), where it stays the thread's until the
  old way's call ends the send; a local lane send only looks (its message goes in whole under `ln_lock`).
- **Another's mark:** a lane send goes the old way. An old-way send that may wait waits for it in 1 ms looks with the kernel's lock free; it is woken
  when the mark goes, which is passed on to it. A signal ends the wait with EINTR, SO_SNDTIMEO with EAGAIN, nothing sent. A non-blocking send gets
  EAGAIN at once (POLLOUT's edge comes again when the mark goes).
- **When it goes:** at the end of the call; when a signal ends a handed-over one; when the thread ends; when the socket is freed; and at the thread's
  next call if `linux.ko` started again in the middle of one.
- **Table full** (256 sends in the middle at once): the call goes on without a mark (counted).
- **Local sockets also wait for all of it:** a blocking send on a local stream socket (and on 127.0.0.1, which goes through them) now waits until all
  is in, as Linux; a part only when a signal or SO_SNDTIMEO ends the wait.
- **Count:** `/proc/lanes`' seventh line.

## Lock order

The kernel's lock, then the network's lock, then `linux.ko`'s `ln_lock`, then `fw_lock`, then the run queue's and the heap's locks.
The send marks (part 6) are under `ln_lock`; whoever gives one back wakes the socket's waiters after letting go of it.

- Nothing calls `net.ko` with `ln_lock` or `fw_lock` held: the lanes ask `net.ko` first, then take `ln_lock`, and look again after parking.
- A holder of the network's lock without the kernel's never waits and never wakes a kernel task; it only wakes threads parked in lanes, allocates
  and logs.
- The kernel-task world, holding the kernel's lock, may wait for the network's lock; that wait is bounded, because the other holders hold it for
  microseconds and a dead one is taken back.
- **`DEBUG=1` builds check it:** a card's `d_tx` or `d_rx` without the lock, a fast try from a CPU that holds the kernel's lock, and the kernel-task
  world entering on a CPU that holds the lock as a fast caller each log `net: LOCK ORDER ...` or `net: a card's call without the network's lock`.

## Live updates

All three add-ons are live and only add variables, so each takes over the running version's data, in either order:

- a new `net.ko` with an old `linux.ko`: the network's CPU takes frames in, nobody gets the table, programs wait the old way;
- a new `linux.ko` with an old `net.ko`: no table, no TCP lanes;
- when both are new, the second to start connects them.

The first update from a `net.ko` without the lock keeps the fast way off (part 1). A crash of a new `net.ko` within 60 seconds brings the old one
back; the network's CPU of the crashed one stops within 2 seconds, and in those 2 seconds both may read the card's ring.

## Limits and risks

- **A crash on the network's CPU is not guarded.** A call into an add-on from an application processor with no task is a plain call, so a fault in
  `net.ko`'s or `aqc113`'s code there is a panic, not a restart. A thread's fast call into `net.ko` runs inside `linux.ko`'s gate, so a crash there
  is charged to `linux.ko` (its restart); the network's lock is taken back after 200 ms and the fast way stays off.
- **One CPU goes round all the time** while the fast way is on; on a 4-CPU computer that is a quarter of it. It never halts. `echo 0 >
  /proc/netfast` gives it back.
- **Three core names are used without an export:** `task.c:bkl_owner`, `smp_spawn_ap` and `smp_cpus`, through `ksym_find`. A core that renames them
  turns the fast way off by itself.
- **The fast list is `aqc113` alone.** A VPN, the virtual machines' bridge, `SO_MARK` or a route out through another card sends that connection the
  old way (only a non-blocking read that finds nothing is answered without a lock). UDP, ping replies to our own requests and everything the TCP timers do (retransmission, keep-alive, a peer that goes quiet) stay in the
  main loop; an error that a timer finds wakes a parked thread only at its next look (100 ms).
- **Waits that hold the lock.** A few paths of the kernel-task world wait without `task_wait_until` while inside `net.ko` (reading files from the
  drive in the main loop, the Wi-Fi signal's call); meanwhile the network's CPU and the lanes find the lock taken and go the old way. That costs
  latency, not correctness.
- epoll still learns of TCP data from `net_watch` in the main loop.
- **Sends in pieces (part 4)** hold a sending thread's CPU for up to a send ring's worth of pieces (512 KB, about 16 pieces) before it answers or
  hands over: under a millisecond, and the lock is let go between pieces. Each piece but the last ends on a full 1460-byte segment, so a peer with
  another MSS (a VPN's, jumbo frames) sees one short segment a piece. A rollback of `linux.ko` to a version without `ln_tcs` in the microseconds
  between a hand-over and CPU 0's start of the call would send the lane's part twice.
- **One send at a time (part 6):** a thread that sends on a socket another thread is in the middle of a send on waits for that whole call, also while
  that one waits for room (Linux lets it in then). A non-blocking send meets EAGAIN where Linux would wait for the socket's lock for a moment.
- Parts 4 and 6 are new and have not been tried between two computers yet.
- Frames larger than 1500 bytes (another device's jumbo frames on the network) are dropped by `aqc113` and `rtl8127` and logged as information.
- The fast way is new and has hardly been tried on real computers yet: expect rough edges.
