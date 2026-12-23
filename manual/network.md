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

This page is about DeviOS's side of the cable. What is at the other end is in
[emulator.md](emulator.md#the-network-inside-the-page).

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

[e1000.c](../system/kernel/e1000.c) drives Intel's 8254x gigabit cards. The emulator has one of them.

| | |
|---|---|
| Name | `eth0` |
| Buffers | 512 for receiving, 64 for sending, 2 KiB each |
| Interrupts | Line 11 here |

`modreload e1000` replaces the running driver, and connections stay open. Interfaces and their state are handled in
[net_if.c](../system/kernel/net_if.c).

## IP, TCP and UDP

[net_ip.c](../system/kernel/net_ip.c) and [net_sock.c](../system/kernel/net_sock.c):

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

Setting the clock from the network is a program of its own, `dv-ntp` ([dv_ntp.c](../system/user/net/dv_ntp.c)). Nothing else in the system
asks a time server.

It is on the disk but not installed: the files are in `/usr/share/optional/net-time/usr/bin/`. `internet-time install`
copies `dv-ntp` and `ntpdate` to `/usr/bin`, and `internet-time remove` deletes them there.

`dv-netd` looks for `/usr/bin/dv-ntp`. If it is there, `dv-netd` runs it once the network is up, and then every hour. It notices a new
installation within about 5 seconds. After a failure it tries again after a minute, and after 5 failures in a row only every hour. The server is the
`ntp=` line in `clock.conf`, or `pool.ntp.org`.

## HTTPS

Encryption is part of Browser, not of the kernel. The sources are [tls.c](../system/kernel/tls.c), [x509.c](../system/kernel/x509.c) and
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
