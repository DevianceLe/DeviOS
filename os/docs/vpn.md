# VPN, WireGuard and the Windscribe apps

DeviOS can use a VPN. Linux VPN programs (wireguard-go with `wg-quick`, OpenVPN, a provider's own helper) run on the [Linux layer](linux-programs.md),
make their point-to-point interface, and set routes, rules, name servers and a kill switch; DeviOS's programs then go through the tunnel. This document is
for people who want a VPN on DeviOS and for developers who want to know how the network stack does it.

There are three ways in:

| Way | Package | For |
|---|---|---|
| WireGuard or OpenVPN by hand, in a Terminal | none (Alpine's programs: `apk add`) | any provider's configuration files |
| **Windscribe**: DeviOS's own small window | `app-windscribe` | the WireGuard or OpenVPN files that Windscribe's site makes for your account (works for any provider's files) |
| **Windscribe**: Windscribe's own Linux app | `app-windscribe-gui` (on request) | signing in to Windscribe and picking a location in Windscribe's window |

Nothing changes while no VPN is on: without a VPN interface or an added route, the network stack routes as it always did.

## WireGuard and OpenVPN by hand

```
apk add wireguard-go wireguard-tools iproute2-minimal   # app-windscribe brings them too
wg-quick up /path/to/wg0.conf     # Linux's way: the interface by wireguard-go, routes, rules, name servers
wg show ; vpn ; ip rule ; ip route show table all
wg-quick down /path/to/wg0.conf   # everything as it was

apk add openvpn
openvpn --config FILE.ovpn --mark 51821 --disable-dco --script-security 2 --up /usr/bin/vpn
```

`wg-quick` runs unchanged. `ip link add ... type wireguard` answers "Not supported", so it starts wireguard-go itself (its banner about the kernel's
WireGuard is harmless). Without `nft` it feeds `iptables-restore`, which DeviOS provides as a stand-in (below), and `resolvconf` is DeviOS's too. `wg-quick
down` deletes the interface through netlink and wireguard-go ends.

The same steps by hand, to see what each does:

```
wireguard-go wg0
wg setconf wg0 PEER.conf          # a copy without Address, DNS and MTU: those are wg-quick's lines, not wg's
wg set wg0 fwmark 51820
ip -4 address add 198.51.100.2/32 dev wg0 ; ip link set dev wg0 mtu 1420 up
ip -4 route add 0.0.0.0/0 dev wg0 table 51820
ip -4 rule add not fwmark 51820 table 51820 ; ip -4 rule add table main suppress_prefixlength 0
vpn dns wg0 198.51.100.1 ; vpn ; ip rule ; ip route show table all
```

**First checks:** `vpn: wg0 is there` in the log; `vpn` shows the interface up with its counters rising; a page loads; `host example.com` asks the VPN's
name server. Ending the VPN program brings the old routing back at once (or, with the kill switch on, holds the network cards for 60 s).

## `/proc/vpn` and the `vpn` command

`cat /proc/vpn`, or just `vpn`, shows each VPN interface (address, MTU, packets, name servers), the rules and routes added while a VPN is open (marked
"(vpn)": they go with the VPN), what is left out of the VPN, and the kill switch. Commands, written to `/proc/vpn` or given to `vpn`:

| Command | What it does |
|---|---|
| `kill on [lan] [ADDR[/BITS] ...]` | the kill switch: through the real network cards only ARP, DHCP, marked sockets and these addresses go out; with `lan` also the private networks and each card's own subnet |
| `kill off` | the kill switch off, at once |
| `dns IFNAME A [B]`, `dns IFNAME -` | the name servers of a VPN interface (`resolvconf` and OpenVPN's up script write these) |
| `direct set A[/BITS] ...`, `direct add ...`, `direct clear` | addresses and networks left out of the VPN (below; dv-netd writes them). `0.0.0.0/0` is refused; 64 at most |

**The kill switch** holds while a VPN interface is open and for **60 s after the last one closed** (time for a reconnect). Then it lets go by itself and
logs it: a VPN program that crashed must not leave the computer offline. The log names counts only, never addresses, names or files.

## What is left out of the VPN

Some traffic always goes by the network card, the way it would with no VPN, whatever rules and routes a VPN program sets; the kill switch lets it out too.

- **Always, in net.ko itself:** every multicast group and the broadcast ([`net_vpn.c`](../kernel/addons/net/net_vpn.c)). No network or address
  is built in: nothing else is left out unless your list below names it. A card's own network needs nothing: its route is the longest there is
  (`wg-quick`'s `suppress_prefixlength 0`; OpenVPN's `def1` routes are only /1). To reach the machines of your home network past the VPN, put
  that network in the list (for example `192.168.1.0/24`).
- **Your list, `/etc/devios/vpn-direct`** (`NETVPN_DIRECT_FILE` in [`kernel/netvpn.h`](../kernel/netvpn.h)): host names, addresses and networks
  (`A.B.C.D/BITS`), separated by spaces, commas or new lines; `#` starts a comment. Without the file nothing is left out (`NETVPN_DIRECT_DEFAULT` is empty).
  The Windscribe app's window shows the list under "Left out of the VPN" with **Save**; any editor works too.

**Names** are resolved by dv-netd ([`user/netd/net_direct.c`](../user/netd/net_direct.c)) while a VPN interface is up: when it comes up, when the file
changes (checked once a minute) and every 5 minutes; at most 8 addresses a name and 60 in all. It writes them to net.ko with `direct set`. The question goes to
the name servers DeviOS uses at that moment, which with the VPN up are the VPN's own. So an address that a name gets between two lookups goes through the
tunnel until the next one; a site behind a CDN may give other addresses to another resolver (a browser with its own DNS over HTTPS); and wildcards
(`*.example.com`) cannot be listed, only names. Networks in the list need no lookup. The log: `dv-netd: left out of the VPN: N names, N networks (N
addresses)`.

## How it works

| What | Where |
|---|---|
| VPN interfaces, routes in tables, rules, the kill switch, `/proc/vpn` | [`kernel/addons/net/net_vpn.c`](../kernel/addons/net/net_vpn.c) (net.ko); its interface to linux.ko is [`kernel/netvpn.h`](../kernel/netvpn.h) (`mod_symbol("netp_vpn_ops")`) |
| the routing hook, MTU, the socket mark, the kill switch's drop | `net_ip.c` (`netp_route` asks `vpn_route` first), `net_big.c`, `net_sock.c` (`sock_mark[]`), `net_if.c` (`netp_tx`, the tick), all in `kernel/addons/net/` |
| `/dev/net/tun` with `IFF_TUN` (and `IFF_NO_PI`) | [`kernel/addons/linux/net_tun.c`](../kernel/addons/linux/net_tun.c); `IFF_TAP` is the bridge for virtual machines, as before |
| netlink: `NETLINK_ROUTE`, and one question of `NETLINK_NETFILTER` | [`kernel/addons/linux/ux_netlink.c`](../kernel/addons/linux/ux_netlink.c), hooked in [`ux_sock.c`](../kernel/addons/linux/ux_sock.c) (also `SO_MARK`) |
| interface ioctls on a VPN interface (address, MTU, flags) | `kernel/addons/linux/net_linux.c` |
| `/etc/resolv.conf` with the VPN's name servers | [`kernel/addons/linux/linux_fs.c`](../kernel/addons/linux/linux_fs.c); dv-netd asks them first ([`user/netd/net_dns.c`](../user/netd/net_dns.c), flag `NCF_VPN`) |
| the commands `vpn`, `resolvconf`, `iptables-restore`; `ip` hands over to iproute2 (`/sbin`, `/usr/sbin` or `/usr/alpine/bin`) | [`user/net/dvnet.c`](../user/net/dvnet.c) (package `net-tools`) |
| a bound `AF_UNIX` socket's file is a socket to `stat` | `ux_sock_named` in `ux_sock.c`, `path_stat` in `linux_fs.c` |

### What a Linux VPN program finds

- **`/dev/net/tun`, `IFF_TUN`**: an interface named as asked (`tun%d`, `utun420`; at most 7 letters), point-to-point, no ARP, MTU 1500 until set (576 to
  1500). `IFF_VNET_HDR` is taken out of the answer, so wireguard-go reads whole packets. A zero-length write answers `EINVAL` while the interface is up
  (wireguard-go's way of asking). Two VPN interfaces at a time.
- **IPv4 only.** IPv6 packets on a VPN are dropped, and IPv6 addresses and routes are answered with success and do nothing, so nothing leaks over IPv6.
- **Netlink (`NETLINK_ROUTE`)**: links (dump, by index or name; up/down and MTU; delete of a VPN interface); addresses (dump; add and delete on a VPN
  interface, with a peer); routes (dump with tables, `ip route get` with a mark, add, replace and delete in any table); rules (dump, add, delete: priority,
  table, `fwmark`/mask, `not`, `suppress_prefixlength`; the fixed rules 0, 32766 and 32767 are there as on Linux); empty dumps of neighbours and queues;
  change messages to `RTMGRP_LINK`, `RTMGRP_IPV4_IFADDR` and `RTMGRP_IPV4_ROUTE`. New kinds of interface (`ip link add ... type wireguard`) answer
  `EOPNOTSUPP`, so `wg-quick` uses wireguard-go. The cards' own addresses stay dv-netd's and Settings' (`EOPNOTSUPP`). Deleting a card's own route answers
  success and leaves it (OpenVPN deletes the default route before it adds its own).
- **wireguard-go's control socket**: `bind` on a path leaves a plain empty file on DeviOS's file systems; while a socket is bound to it, `stat` and `lstat`
  say `S_IFSOCK`. `wg` looks for `/var/run/wireguard/NAME.sock` only that way.
- **A /32 address** (every Windscribe WireGuard file has one) has no broadcast address. (Before this was fixed, TCP to such an interface's own address was
  dropped: Connect seemed to work and no page loaded.)
- **Packets for a VPN address that arrive by a card** are dropped: an interface takes only packets for its own address. That is what `wg-quick`'s firewall
  rule asks for, so `iptables-restore` accepts `wg-quick`'s two rule sets and does nothing more; any other rule is refused.
- **`SO_MARK`**: the mark goes with the socket into net.ko. Rules see it, and the kill switch lets marked sockets out (the VPN program's own packets to its
  server).
- **Fenced programs** ([fence.md](fence.md)) get none of this: netlink answers `EAFNOSUPPORT`, `SO_MARK` does nothing, and `/dev/net/tun`, the interface
  ioctls and `/proc/vpn` are closed to them.
- **When the VPN program ends** (or closes the descriptor), its interface goes, and with the last VPN interface every route and rule added while one was
  open (the log: `vpn: N routes and M rules taken back`). Name servers go with the interface.

**Multicast:** a datagram to `224.0.0.0/4` goes to the group's own Ethernet address (`01:00:5e` plus the low 23 bits, TTL 1). Receiving a group's datagrams
depends on the card letting multicast in. `/proc/net/arp` lists net.ko's neighbour table in Linux's columns.

## The Windscribe app (`app-windscribe`)

DeviOS's own small window, `/usr/bin/dv-windscribe` ([`user/windscribe/`](../user/windscribe/): `ws_main.c` the window, `ws_vpn.c` the connection;
[`mk/windscribe.mk`](../mk/windscribe.mk), [`pkg/app-windscribe.pkg`](../pkg/app-windscribe.pkg)). It is never installed by default: Software >
Programs > **Windscribe**, or `pkg install app-windscribe`. Its Start entry is "Windscribe (config files)". wireguard-go, `wg`, `wg-quick`, OpenVPN and
iproute2 come from Alpine's catalog with it (its `apk:` dependencies). On a computer where they did not come, **Get the programs** fetches them (about 5 MB).

**Connecting:**

1. On Windscribe's site, signed in, its config generator makes a WireGuard file (`.conf`, the usual choice) or an OpenVPN file (`.ovpn`) for a location.
   Save it, for example in Downloads.
2. In the app: **Add...**, pick the file, **Connect**. A WireGuard file needs nothing more.
3. An OpenVPN file asks for the OpenVPN user name and password that the same page of Windscribe's site shows (not your account's own). They go to
   OpenVPN's management socket and are not kept; the password box starts empty and hides what you type.

The window also has **Remove**, **Disconnect**, the kill switch ("nothing goes out past the VPN") with "but the local network can be reached", the state with
time and data, and the "Left out of the VPN" list.

- The app keeps only the files' paths and the two ticks, in `~/.config/dv-windscribe/settings`. Keys stay in your file and are read where it is.
- The connection outlives the window: the VPN program runs in its own session, and a new window finds it again (`/var/run/dv-windscribe/state`).
- WireGuard goes `wg-quick`'s way: table 51820, the rules `not fwmark 51820` and `suppress_prefixlength 0`, the program's own packets marked 51820. A file
  that does not send everything (`AllowedIPs` without `0.0.0.0/0`) gets routes for its networks only.
- **It runs outside the fence**, and so do wireguard-go and OpenVPN: making an interface, changing routes and rules, marking sockets and switching the kill
  switch are exactly what the fence exists to forbid. It is DeviOS's own code, in the repository like the rest.

## Windscribe's own Linux app (`app-windscribe-gui`)

Windscribe's official Linux package, its window and its helper, runs on DeviOS as on Debian. Start menu > **Windscribe** starts it. The package is in the
section **On request**: Software lists it only where `/etc/devios/offers` has a line `app-windscribe-gui`; `pkg install app-windscribe-gui` works anywhere.

**Using it:** start it from the Start menu. The first start fetches Windscribe (a notice says so; about half a minute) and opens Windscribe's window. Sign in
there with your Windscribe account (it is Windscribe's own page; nothing of it passes through DeviOS's code or into the log), choose a location and
connect. WireGuard is the default protocol. Preferences > Connection has the firewall (kill switch) and "Allow LAN traffic" (see the table below).

| What | Where |
|---|---|
| the starter and the helper's keeper `/usr/bin/dv-windscribe-gui` | [`user/wsgui/wsg_main.c`](../user/wsgui/wsg_main.c), [`mk/wsgui.mk`](../mk/wsgui.mk) |
| `libnftables.so.1`: the helper's firewall as net.ko's kill switch | [`user/wsgui/nftstub.c`](../user/wsgui/nftstub.c), built with the build machine's gcc (`make apps`), because DeviOS's linker makes no shared libraries |
| package, Start entry, boot job | [`pkg/app-windscribe-gui.pkg`](../pkg/app-windscribe-gui.pkg), `user/wsgui/windscribe-gui.desktop`, `user/wsgui/boot-job` |
| Debian's libraries for it | 23 files in `/opt/windscribe/lib` (below) |
| Debian's loader for `/opt/windscribe/` | a line in [`/etc/devios/loaders`](../data/etc/devios/loaders) (package `lib-debian`) |

### How Windscribe is fetched

**Nothing of Windscribe's is in the package.** Windscribe's code is under the GNU GPL, version 2, with Qt and other parts inside, and the name and picture are theirs. The
starter fetches Windscribe's own package at the first start, from Windscribe's GitHub release:

| | |
|---|---|
| file | `https://github.com/Windscribe/Desktop-App/releases/download/v2.26.9/windscribe_2.26.9_amd64.deb` |
| size | 35,072,288 bytes |
| SHA-256 | `95c9c2278abcecd5dd0370a85465927a752e4c601a562e5cb1c7a9bdbbd88a37` (the same digest GitHub states for the asset) |

It refuses anything of another size or hash, takes `data.tar.xz` out of the `.deb` (its install scripts never run) and puts `opt/windscribe/` in
`/opt/windscribe`: the helper starts its other programs only from there, and finds its libraries there (RUNPATH). Windscribe's own 256x256 picture becomes
the Start entry's (`/var/lib/devios/windscribe-gui/windscribe.png`). A newer Windscribe means a new version of `dv-windscribe-gui` with new numbers
(`WS_VER`, `WS_SIZE`, `WS_SHA`). The window's own update offer cannot install anything here (there is no dpkg).

### How it runs

- **The helper** runs as root outside the fence, kept by `dv-windscribe-gui --helper` (the boot job; the window's first start starts it too), the way
  systemd's `windscribe-helper.service` does on Linux. It is started again when it ends (after 2 s, then 15 s, then 60 s if it keeps ending at once), and
  again when a new Windscribe is put in place. When the package is removed, the keeper stops Windscribe's programs and ends; the files stay in
  `/opt/windscribe`. The helper's console goes to `/var/log/windscribe/helper-console.log`; its own log is `/var/log/windscribe/helper.log`.
- **What the helper finds:** the user and group `windscribe` (uid and gid 990, added to `/etc/passwd` and `/etc/group` at each start), `/etc/windscribe/platform`
  = `linux_deb_x64`, `/var/lib/windscribe`, `/var/log/windscribe`. In its `PATH` (`/usr/sbin:/usr/bin:/sbin:/bin`), `ip` is DeviOS's, which hands over to
  Alpine's iproute2. There is no `modprobe`, so WireGuard is Windscribe's own user-space `windscribeamneziawg` on `/dev/net/tun` (`utun420`). There is no
  `systemctl`, `resolvectl` or `nmcli`, so it uses `resolvconf` (DeviOS's) for the name servers.
- **The window** runs as the signed-in account, outside the fence. It talks to the helper through `/var/run/windscribe/helper.sock`, a local socket the fence
  would never let a program reach, and the helper does what the fence forbids anyway. Qt draws through the desktop's Wayland with shared memory
  (`QT_QPA_PLATFORM=wayland`), with `lib-debian`'s fonts and keyboard data, and `LD_LIBRARY_PATH=/opt/windscribe/lib`. The display scale is passed as
  `QT_SCALE_FACTOR`. What it prints (its whole log: locations, addresses, the network's name) goes to `~/.cache/dv-windscribe-gui.log`, never to the kernel
  log; its own log is in `~/.local/share/Windscribe/`. `StartupWMClass=Windscribe` gives its window this entry's picture.

### Its kill switch

The helper writes its firewall as nftables text (`table inet windscribe`) and hands it to `nft_run_cmd_from_buffer()`. DeviOS's stand-in keeps the chains
`output` and `st_out` and turns each transaction into one line for `/proc/vpn`:

| The helper's rules | DeviOS |
|---|---|
| chain `output` with `hook output ... policy drop` (the firewall is on) | `kill on ...`; the chain deleted, or an `output`/`st_out` that accepts everything: `kill off` |
| `ip daddr S/32` with `meta skgid 0`, `skuid`, `mark 51820` or `mark 20310`, `accept` (the server it connects to) | the first address let through |
| `ip daddr A/32 accept` in `output`, `ip daddr A[/N] accept` in `st_out` (the API, its DNS, split tunnelling's exceptions) | the next addresses, 16 in all (net.ko's `VPN_ALLOW`) |
| accept rules for the private ranges, link-local and multicast ("Allow LAN traffic") | `lan` |
| `oifname "utun420" ... accept`, `oifname "lo"`, DHCP, loopback | nothing: the switch holds the cards only, and lets loopback and DHCP out anyway |
| the `input` chain, IPv6 and ICMPv6 rules, `meta cgroup`, port rules, the chains `dnsleaks`, `wg_*`, `ovpn_out`, `st_route_out` | nothing: DeviOS's switch is for what goes out; IPv6 is dropped on a VPN anyway; there are no cgroups |

A rule the stand-in does not know only lets less through, never more. While a tunnel is up the helper's list is short (the server and `127.0.0.1`). While
it connects it also holds every server's ping address, often hundreds. Then, if net.ko's switch is already on (a reconnect), it stays on with the new
server first and as many as fit; if it is off, the stand-in waits for the tunnel's short list rather than shut out the API the connection needs (one log
line says so). `kill off` is written only when this library turned the switch on, so another VPN program's switch is never touched. The helper's own
question, "is chain output there" (`NETLINK_NETFILTER`), is answered by linux.ko from net.ko's switch.

**Differences from Linux:** net.ko lets the switch go 60 s after the last tunnel closed, so "Always On" does not keep the computer offline while
disconnected; multicast, the broadcast and your list (above) pass; arriving traffic is not filtered; split tunnelling by app does not work (no cgroups;
Windscribe says so), by address and host name it does (`ip route add X via GW`, which net.ko honours).

### Debian's libraries in `/opt/windscribe/lib`

From Debian 13 (trixie), checked the same way as `lib-debian` ([discord-files.md](discord-files.md)): `dists/stable/InRelease` with Debian's archive and
release keys, `Packages.xz` by its SHA-256 there, each package by its SHA-256 in Packages; no install script run. Thirteen packages are new for this app;
the other ten files come from packages already listed in [discord-files.md](discord-files.md) (glvnd's `libEGL`, `libGL`, `libGLX`, `libGLdispatch`; GLib's
`libgthread-2.0`; `libxcb-glx`, `-randr`, `-sync`, `-xfixes`; `libzstd`).

| New Debian package | Version | Bytes of the `.deb` |
|---|---|---|
| libacl1 | 2.3.2-2+b1 | 32,860 |
| libcap-ng0 | 0.8.5-4+b1 | 17,584 |
| libnl-3-200 | 3.7.0-2 | 59,432 |
| libnl-genl-3-200 | 3.7.0-2 | 18,136 |
| libxcb-cursor0 | 0.1.5-1 | 17,128 |
| libxcb-icccm4 | 0.4.2-1 | 27,460 |
| libxcb-image0 | 0.4.0-2+b2 | 22,172 |
| libxcb-keysyms1 | 0.4.1-1 | 16,700 |
| libxcb-render-util0 | 0.3.10-1 | 18,400 |
| libxcb-shape0 | 1.17.0-2+b1 | 105,624 |
| libxcb-util1 | 0.4.1-1 | 23,520 |
| libxcb-xkb1 | 1.17.0-2+b1 | 129,972 |
| libxkbcommon-x11-0 | 1.7.0-2 | 16,184 |

The 23 files on the disk (3,140,536 bytes):

| File | Bytes | SHA-256 |
|---|---|---|
| `libacl.so.1` | 38832 | `3c03774961231d8485a4dba36ec359a95939a84719799c58cd26173e44bbde90` |
| `libcap-ng.so.0` | 30632 | `6b5be42df1bed00b8ea1f52e9412dce5ed500c29a6dd22b31e72f5dab5a3a575` |
| `libEGL.so.1` | 88544 | `f4b60a4618fbf760f395f64dfd53320446ba1011151a80e411742b3232b194e6` |
| `libGLdispatch.so.0` | 723248 | `890baeef03fd73560a2fde85ebe9fb49ca3e90686923c5ee22101b28ec8ee7aa` |
| `libGL.so.1` | 542880 | `b01915dfedf03be4710d3184bc62a3364880fc950043742fd5e07659b409ef1e` |
| `libGLX.so.0` | 141744 | `6b9525981881bb388b8726c8862d2ac5c2484e81328738d924415692d873018c` |
| `libgthread-2.0.so.0` | 14336 | `673907ae4a625ae4185c45c3ba40e363562fe94f533c3c4a1085868dbc492ec7` |
| `libnl-3.so.200` | 141360 | `11639cedd19a9072df31c3e6a7ad6ad674af8543f12202624a883244e79f99ba` |
| `libnl-genl-3.so.200` | 27328 | `bbe9e38c5121e18f9cf4573075e214d3b1f10d30af0112cd16bd4080cdfc12fb` |
| `libxcb-cursor.so.0` | 23624 | `54a692c826449c001cddb1282820ba22a44e38fb757decd3139f8944b5de787d` |
| `libxcb-glx.so.0` | 116808 | `f5e5cc234f82dde4de1d1b604edb70c4ffa2dd41ce7ec9682cd7a6c985c35bca` |
| `libxcb-icccm.so.4` | 22552 | `636df1ff99cc0cddade4966cb97044fc6b3e981373096ea93d3dd7577a4a1164` |
| `libxcb-image.so.0` | 18600 | `4cbc9f5fcf9f935c1eb83f3e9c2b45843d6b4bdc73081036ff41030397d7458a` |
| `libxcb-keysyms.so.1` | 14176 | `697a1afc7ccd64bb1165bd54bf65829c8306d99bd51dfaa27aa94b475f87eeb9` |
| `libxcb-randr.so.0` | 71960 | `aa6d39eabd9e5505bfa49e74124878cdc4d3354c816a86277c93952ffc9a1bf7` |
| `libxcb-render-util.so.0` | 22376 | `417e351039cd6701d3de6fbe6e48a505cf4e87d71733cfeb31a7cfdae98580c1` |
| `libxcb-shape.so.0` | 14376 | `bb2c3370968c2a0acdf435f19802aff9e10b1a0b8f06fbc3269ba74252d8e1be` |
| `libxcb-sync.so.1` | 34936 | `fbb0fe758e9b21d509ebe4270a6c7cba47ce41f069a1d5e3d6744e4d6db3bd9f` |
| `libxcb-util.so.1` | 30928 | `7b24e07fe033b8e6362dcb78bd632c29a437194723e9020ca3f9104cf8959e88` |
| `libxcb-xfixes.so.0` | 34856 | `6858d9cad712d1bb676e44cd9763d355ab18c0234ee8ecb6d9e2cf3cfda5069f` |
| `libxcb-xkb.so.1` | 121384 | `594cc3c2ea1d668f34d01d93c676ce0e42553110a4534eba877dd3eba27a7a0c` |
| `libxkbcommon-x11.so.0` | 39720 | `026f10295a4aa9a0a8996c2fa76bc0d4adecb8ef328db48a97ad8d72bc8345fe` |
| `libzstd.so.1` | 825336 | `27f07c9a49c2c956bcfb64cd4712976586a66facbf15fc7f09bc37413b5f2b21` |

They are listed in [`pkg/alpine-files.txt`](../pkg/alpine-files.txt) (lines that end in `debian/app-windscribe-gui`); whoever publishes the update feed
adds them ([packages.md](packages.md)).

## Limits and known problems

- **IPv4 only**, two VPN interfaces at a time.
- Arriving traffic is not filtered; the kill switch is for what goes out.
- The kill switch lets go 60 s after the last tunnel closed, on purpose.
- Names in `/etc/devios/vpn-direct` are looked up every 5 minutes; a new address in between goes through the tunnel until the next lookup.
- **Windscribe's own app:** DeviOS's title bar sits above Windscribe's own frameless window and its close and minimise buttons. "Launch on startup" does
  nothing (DeviOS reads no XDG autostart). Split tunnelling by app does not work. Harmless helper errors: "Could not open netlink socket / Failed to
  prepare monitoring" (`NETLINK_CONNECTOR`, its per-app process monitor). Signing in and connecting, and the kill switch inside the real helper, have
  not been tried yet; the stand-in was checked against the helper's own rule texts.
- wireguard-go and OpenVPN from Alpine are built for plain x86-64 and choose AVX2 at run time; whether they run on processors without AVX has not been
  checked.
