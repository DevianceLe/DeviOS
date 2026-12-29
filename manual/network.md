# Network

- [The path of a packet](#the-path-of-a-packet)
- [Driver](#driver)
- [IP, TCP and UDP](#ip-tcp-and-udp)
- [Sockets](#sockets)
- [dv-netd: DHCP and DNS](#dv-netd-dhcp-and-dns)
- [Internet Time](#internet-time)
- [HTTPS](#https)
- [Tools](#tools)
- [Trying things](#trying-things)
- [On a real PC](#on-a-real-pc)

This page is about DeviOS's side of the cable. What is at the other end is in
[emulator.md](emulator.md#the-network-inside-the-page). The network code is the same in both editions; a real PC has more drivers, Wi-Fi,
VPNs and a faster path on several processors: [On a real PC](#on-a-real-pc).

## The path of a packet

```mermaid
flowchart LR
  app["Program: socket calls"] --> sock["ux_sock.c, net_linux.c (linux.ko)"]
  sock --> tcp["net_sock.c, net_ip.c (net.ko)"]
  tcp --> drv["e1000.c (e1000.ko)"]
  drv --> card["Emulated card: devices.js"]
  card --> net["net.js in the page"]
  netd["dv-netd"] -- "/dev/netctl" --> tcp
```

## Driver

[e1000.c](../system/kernel/addons/net/e1000.c) drives Intel's 8254x gigabit cards. The emulator has one of them.

| | |
|---|---|
| Name | `eth0` |
| Buffers | 512 for receiving, 64 for sending, 2 KiB each |
| Interrupts | Line 11 here |

`modreload e1000` replaces the running driver, and connections stay open. Interfaces and their state are handled in
[net_if.c](../system/kernel/addons/net/net_if.c).

## IP, TCP and UDP

[net_ip.c](../system/kernel/addons/net/net_ip.c) and [net_sock.c](../system/kernel/addons/net/net_sock.c):

| Part | Details |
|---|---|
| ARP | 64 entries, kept for 10 minutes, 3 tries |
| IP | Version 4. Sends no fragments. Time to live 64 |
| ICMP | Answers ping, sends ping |
| UDP | Yes |
| TCP | Window scaling, fast resend. Waits 200 ms to 60 s before it resends |
| Connections | 64 sockets at a time, each with 512 KiB for receiving and 32 KiB for sending |

There is no IPv6 on the network. Programs can open IPv6 sockets, for this computer itself and for IPv4 addresses in IPv6 form.
There is no firewall.

## Sockets

Programs use the normal [socket calls](programs.md#sockets). Traffic to `127.0.0.1` stays inside the kernel.

## dv-netd: DHCP and DNS

[user/netd/](../system/user/netd/) is an ordinary program. The kernel passes it the packets of these protocols through `/dev/netctl`.

| Job | Details |
|---|---|
| DHCP | Asks after 1, 2, 4, 8 and then every 16 seconds. Renews the address in time |
| DNS | UDP. Tries for 1, 2 and 4 seconds. Remembers 16 names, for at most an hour. Remembers for 10 seconds that a name doesn't exist |

It also keeps the time zone and the other clock settings, in `/etc/devios/clock.conf`. A fixed address: see
[`ip addr add`](terminal.md#commands-network), or the option [`net.static`](kernel.md#command-line-options).

## Internet Time

`dv-netd` sets the clock from a time server once the network is up, and then every hour, when `clock.conf` says `ntpsync=1`.
In the page it starts as `ntpsync=0`: nothing in the system asks a time server until you want it.

`internet-time install` switches it on, `internet-time remove` off again ([the script](../system/user/net/internet-time)). `dv-netd`
reads `clock.conf` again within a second. After a failure it tries again after a minute, up to 5 times. The server is the `ntp=` line in
`clock.conf`, or `pool.ntp.org`. `ntpdate` asks once, whatever the setting.

## HTTPS

Encryption is part of Browser, not of the kernel. The sources are [tls.c](../system/lib/net/tls.c), [x509.c](../system/lib/net/x509.c) and
`crypto_*.c`.

| Part | Supported |
|---|---|
| Versions | TLS 1.3 and 1.2 |
| Encryption | AES-128-GCM, AES-256-GCM, ChaCha20-Poly1305 |
| Key exchange | X25519, P-256, P-384 |
| Signatures | RSA, ECDSA |
| Trusted roots | `/etc/ssl/certs/ca-certificates.crt`, Mozilla's list |

It does not resume sessions and has no client certificates. A certificate may be one day too new or too old, because PC clocks are often
wrong.

This code is a hobby project. Nobody has checked its security. Don't use it for anything secret.

## Tools

`ip`, `ifconfig`, `ping`, `host`, `nslookup`, `ss`, `netstat`, and the optional `ntpdate`: see
[terminal.md](terminal.md#commands-network).

## Trying things

```sh
ip addr                      # the address: 10.0.2.15
ip route                     # the router: 10.0.2.2
ping -c 3 10.0.2.2
host devios.web              # 10.0.2.2
dv-open http://devios.web/
dmesg | grep -E 'net:|dhcp|dns'
```

## On a real PC

**Wired cards** ([hardware.md](../os/docs/hardware.md#wired-network)):

| Card | Driver |
|---|---|
| Intel 8254x (QEMU's usual card), Intel I219 | `e1000`, `i219` |
| Realtek RTL8101 to RTL8169, RTL8127A (10 Gbit/s) | `rtl81xx`, `rtl8127` |
| Aquantia AQC113 family (10 Gbit/s) | `aqc113` |
| Realtek RTL8152 on USB | `r8152` |
| USB adapters that speak CDC-NCM or CDC-ECM, such as Realtek's RTL8157 (5 Gbit/s), RTL8156 and RTL8153 | `cdc-ncm` ([usb-net.md](../os/docs/usb-net.md)) |

Each card becomes `eth0`, `eth1` and so on, and gets its address by DHCP through dv-netd, as here. `ifconfig` and Settings > Network say what
each card waits for. Some drivers are not installed by default: `pkg install mod-i219`, for example.

The USB adapters' driver keeps 16 blocks of frames on their way out and 8 buffers waiting for frames coming in, and a frame waits a few
milliseconds for room rather than being dropped.

**Wi-Fi:** Qualcomm's QCA9377 scans and joins open and WPA2-Personal networks; Realtek's RTL8851BE (a port of Linux's rtw89 driver) comes up and
finds networks, but cannot join one yet. Settings > Network shows the networks; `wifi scan` lists them in Terminal.

**On several processors.** On a real PC programs' TCP calls run on the program's own processor, under the network's own lock, without the
kernel lock; with the 10-gigabit Aquantia card one processor takes the card's frames in all the time. A non-blocking read that finds nothing
is answered without a lock for a connection through any card. [smp-net.md](../os/docs/smp-net.md) explains it, [sockets.md](../os/docs/sockets.md)
lists what sockets can do.

**More:**

- **VPN:** WireGuard or OpenVPN through Linux's VPN programs, or the Windscribe app; DeviOS's programs then go through the tunnel
  ([vpn.md](../os/docs/vpn.md)). Still no IPv6 off the computer, as here.
- **Network shares:** other computers' SMB shares, read only ([netmount.md](../os/docs/netmount.md)).
- **Wake-on-LAN** on Intel I219, Realtek RTL8168/8169 and RTL8127A, and Aquantia AQC113: woken by a magic packet after DeviOS switched off.
- **Bluetooth Low Energy** is not the network, but it is there too: scanning, connecting, reading and writing ([bluetooth.md](../os/docs/bluetooth.md)).
- HTTPS for DeviOS's own programs is the same TLS code as here, in [os/lib/net/](../os/lib/net/); Linux programs bring their own.
