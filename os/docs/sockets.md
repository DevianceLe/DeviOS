# Sockets

What a Linux program on DeviOS can do with sockets: local sockets, TCP and UDP, ICMP, and the routing part of netlink, with the options and the
waiting calls that go with them. It also says how the network add-on keeps its sockets (as many as memory holds) and how a socket behaves when one
thread closes it while another waits on it. Read it if a program's networking misbehaves, or if you work on `ux_sock.c` or `net_sock.c`.

## What programs can use

The socket calls are in `linux.ko` ([`kernel/addons/linux/ux_sock.c`](../kernel/addons/linux/ux_sock.c)); the TCP/IP stack is the add-on `net.ko`
([`kernel/addons/net/`](../kernel/addons/net/)).

| Family | Types | Notes |
|---|---|---|
| `AF_UNIX` | `SOCK_STREAM`, `SOCK_SEQPACKET`, `SOCK_DGRAM`; `socketpair` | file system paths, abstract names (`sun_path[0] == 0`), autobind |
| `AF_INET` | TCP, UDP; ICMP (`SOCK_RAW` and Linux's ping socket `SOCK_DGRAM, IPPROTO_ICMP`) | through `net.ko`; traffic to this computer stays in memory (below) |
| `AF_INET6` | TCP, UDP | `::1`, and `::ffff:a.b.c.d` mapped addresses for IPv4 peers; `IPV6_V6ONLY`. DeviOS has no IPv6 off the computer yet (`ENETUNREACH`) |
| `AF_NETLINK` | `NETLINK_ROUTE`; the first question of `NETLINK_NETFILTER` | interfaces, addresses, routes and rules, as `ip`, WireGuard tools, Go's net package and Chromium ask them ([vpn.md](vpn.md)) |

Other families (`AF_PACKET`, other netlink kinds) answer `EAFNOSUPPORT`. Behind the fence, netlink answers `EAFNOSUPPORT` too ([fence.md](fence.md)).

**Traffic to this computer** (127.0.0.0/8, `::1`, the interfaces' own addresses) never reaches the IP stack: such a connection is an in-memory pair,
like two local sockets. Everything else goes through `net.ko`.

### Local sockets

- `listen` with a backlog, `accept`, `accept4` with flags, `connect` (non-blocking: `EAGAIN` when the backlog is full), `getsockname`,
  `getpeername`, `shutdown` (`SHUT_RD`, `SHUT_WR`, `SHUT_RDWR`; `POLLHUP` when both directions are shut or the peer is gone, `POLLRDHUP`).
- Binding a path makes a file in the file system: `EADDRINUSE` if it exists, `ENOENT` for a missing folder. Connecting to a path with no listener
  gives `ECONNREFUSED`.
- `sendmsg`/`recvmsg` with `SCM_RIGHTS` (up to 253 fds a message; `MSG_CTRUNC` when the buffer is short, and the extra fds are closed) and
  `SCM_CREDENTIALS` with `SO_PASSCRED`. Fds travel with the first byte of their message, as on Linux. A seqpacket socket keeps record boundaries; a
  datagram socket's `connect` sets its peer, and a peer that went away gives `ECONNREFUSED` once.
- `sendto`, `recvfrom`, `sendmmsg`, `recvmmsg`.

### TCP and UDP

- `bind` (port 0 picks a free port; `EADDRINUSE` on a bound port without `SO_REUSEADDR`), `connect` (non-blocking: `EINPROGRESS`, then `POLLOUT`
  and `SO_ERROR`), `listen`, `accept`, `shutdown`, `sendto` and `recvfrom` for UDP with the sender's address.
- TCP options: `TCP_NODELAY`, `TCP_MAXSEG` (1460), `TCP_INFO` (the state only). `IPPROTO_IP` and `IPPROTO_UDP` options are accepted.
- `SO_MARK` sets a mark that routing rules with `fwmark` see (used by VPN programs).

### Options and flags

- `SOL_SOCKET`: `SO_TYPE`, `SO_ERROR`, `SO_DOMAIN`, `SO_PROTOCOL`, `SO_ACCEPTCONN`, `SO_PEERCRED` (the peer's pid), `SO_PASSCRED`,
  `SO_SNDBUF`/`SO_RCVBUF` (doubled when read, as on Linux), `SO_RCVTIMEO`/`SO_SNDTIMEO` (old and new numbers), `SO_REUSEADDR`, `SO_REUSEPORT`,
  `SO_KEEPALIVE`, `SO_BROADCAST`, `SO_OOBINLINE`, `SO_RCVLOWAT`, `SO_MARK`. A few more are accepted and do nothing; others give `ENOPROTOOPT`.
- Message flags: `MSG_DONTWAIT`, `MSG_NOSIGNAL` (else `SIGPIPE` and `EPIPE`), `MSG_PEEK`, `MSG_WAITALL`, `MSG_TRUNC`, `MSG_CMSG_CLOEXEC`, `MSG_EOR`.
- `ioctl`: `FIONREAD`, `TIOCOUTQ`, `SIOCATMARK`, `FIONBIO`, `FIOCLEX`/`FIONCLEX`, and the interface ioctls (`SIOCGIFCONF`, `SIOCGIFINDEX` and
  friends) in [`net_linux.c`](../kernel/addons/linux/net_linux.c).
- `fstat` of a socket gives `S_IFSOCK`. `/proc/net/tcp`, `/proc/net/udp`, `/proc/net/dev`, `/proc/net/route` and `/proc/net/arp` are there as Linux writes them.

### Waiting

`poll`, `ppoll`, `select`, `pselect6`, `epoll_*` (level-triggered, `EPOLLET`, `EPOLLONESHOT`, `EPOLLRDHUP`) work on every kind of socket, with
eventfds, timerfds, signalfds, pipes and memfds alongside. `ppoll`, `pselect6` and `epoll_pwait` apply their signal mask while they wait. A wait with a
time limit ends at the limit, not at the next tick.

With `/proc/lanes` switched on, `send`, `recv` and `poll` on local sockets, and on TCP connections to other computers, run on the program's own CPU
without the kernel's lock ([smp-net.md](smp-net.md)).

### Semantics worth knowing

- **Closing a socket in one thread while another waits on it** works as on Linux: the close takes the fd away, but the socket stays until the waiting
  call is over. That call returns when data comes, the peer ends, a signal arrives or the Linux layer is updated; then the socket closes and the
  peer reads 0. A close does **not** end the waiting `recv` by itself: a program that wants that calls `shutdown()` first. Every socket call that
  names an fd holds the open file for its whole length, and so do writes to sockets, pipes and eventfds.
- `SO_RCVTIMEO` and `SO_SNDTIMEO` limit the **whole** wait: a wake-up with nothing for the caller does not start the time again.
- After the peer closes or ends, a waiting `recv` returns 0 at once, data first; with data the peer never read, it gets `ECONNRESET` at once.
- `SIGKILL` ends a thread that waits in a socket call at once.

## How net.ko keeps its sockets

Every TCP and UDP socket of the computer lives in `net.ko` ([`net_sock.c`](../kernel/addons/net/net_sock.c)), whoever made it: a Linux program
through `linux.ko`, or DeviOS's own programs. **Memory is the only limit on how many there are.**

- Sockets come in **blocks of 64**. When every socket is taken, `sock_new()` adds a block (`sock_grow()`). A block is about 18 KB; it is aligned to
  32 KiB, so the block of a socket is its address rounded down, with no search.
- A socket that was used once keeps its buffers for the next one: a 512 KiB receive ring and a 32 KiB send ring (more for a fast connection that
  fills it). Blocks are never given back.
- **A handle is an index:** socket *i* is place *i* % 64 of block *i* / 64. `SK(i)` gives the socket, `SIX(s)` its index, and `SW(s)`, `MARK(s)`,
  `STALL(s)` and `SHIFT(s)` its companion fields. Loops run to `NSOCKS`, the number of all sockets in all blocks.
- **Block 0 is the old fixed table**, unchanged: `socks[64]` and its companions `ssw[64]`, `sock_mark[64]`, `tx_stalled[64]` and `tx_shift[64]` keep
  their names, types and sizes. A live update of `net.ko` adopts the running version's variables by name and refuses one whose size changed, so this
  layout lets a new `net.ko` take over with no restart. Blocks 1, 2, ... are `struct sock_block` entries in `sock_dir`, a directory that doubles
  when full. This is the pattern to follow when a live add-on's table has to grow ([linux-update.md](linux-update.md)).
- The TIME_WAIT table's entries are listed with handles from `0x40000000` up, past any socket.
- Past 256 sockets, the log says `net: N sockets in use` when a block is added, at most once a minute.
- `net.ko` exports `netp_sock_grows`. The fence uses it to know there is no fixed table to protect; its limits for each app stay.

## Limits

- No IPv6 traffic off the computer; IPv6 netlink requests that change something answer 0 and do nothing, and IPv6 dumps are empty.
- No packet sockets (`AF_PACKET`): no `tcpdump`.
- `/proc/net/tcp` and `/proc/net/udp` list at most 160 sockets.
- If a new `net.ko` crashes in its first minute and the version before comes back, that one knows only block 0: handles past 64 answer `EBADF`
  there, and their memory stays until the next start.
- ICMP errors do not come back to a UDP socket (so `traceroute` needs `-I`).
