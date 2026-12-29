# USB network adapters (cdc-ncm)

The add-on `cdc-ncm` drives wired network adapters on USB that speak the USB standard's own network protocols: **CDC-NCM**
(many frames in one transfer) and **CDC-ECM** (one frame a transfer). It was written for Realtek's RTL8157 (5 Gbit/s),
and it also takes the RTL8156 (2.5 Gbit/s), the RTL8153 (1 Gbit/s) and any other adapter that shows an NCM or ECM
interface. Read this if you plug a USB network adapter into a DeviOS computer, or want to change the driver.

It has been written and checked against models of the adapter; real adapters have been tried on very few computers.

## Using it

Plug the adapter in. The USB autoload loads `cdc-ncm` (package `mod-cdc-ncm`, installed by default), the adapter becomes
an interface like any card (`eth0`, `eth1` ...), and DHCP runs through dv-netd as it does for a built-in port.

```
ifconfig                 # link 5000 Mb/s full duplex, driver cdc_ncm (0bda:8157)
cat /proc/cdc-ncm        # each adapter: place, protocol, link, block sizes, counters
dmesg | grep cdc-ncm     # what the driver found and chose
```

A good start in the log looks like this (the numbers are the adapter's):

```
cdc-ncm: 2-3 0bda:8157 has 3 configurations: 1 vendor, 2 NCM, 3 ECM
cdc-ncm: 2-3 now in configuration 2 (NCM)
cdc-ncm: eth0 0bda:8157 "USB 10/100/1G/2.5G/5G LAN" 2-3: NCM over super-speed-plus, data interface 1 setting 1, endpoints 81/02
cdc-ncm: eth0: link speed 5000 Mb/s (the adapter says 705032704 bit/s down, 705032704 up)
net: eth0 link up 5000 Mb/s
```

If the second line says `no NCM or ECM configuration`, this adapter only speaks Realtek's own protocol, and DeviOS has no
driver for that (see Limits).

`/proc/cdc-ncm` counts blocks and frames in and out, damaged blocks, skipped entries, frames too large, no room to send,
errors, endpoint resets and how often the adapter was plugged in.

## How it works

### Why NCM and not Realtek's protocol

Realtek's 2.5G and 5G adapters start in Realtek's own protocol: configuration 1, one interface of class `ff`. Linux
drives that with its `r8152` driver: long register tables, PHY set-up and a firmware file, different for each chip
revision. The same adapters also offer NCM and/or ECM in their other configurations. There the adapter's own firmware
runs the PHY and the link at full speed, and the host only moves frames. So `cdc-ncm` reads every configuration, takes
**NCM, else ECM**, and switches the adapter over with `SET_CONFIGURATION`. Linux does the same when `r8152` is not there.

DeviOS's older `r8152` add-on (`../kernel/addons/net/r8152.c`) is a separate driver for the RTL8152 (`0bda:8152`,
`0bda:b720`) in Realtek's protocol.

### Steps

- **Loading.** The USB autoload loads it for `0bda:8157`, `0bda:8156` and `0bda:8153`, and for any device with a
  communications interface (class `02`) that no other driver took.
- **The switch** (only for those three Realtek ids, while their first interface is class `ff`): every configuration is
  read and named in the log, NCM is taken (else ECM), `SET_CONFIGURATION`, then the device's interfaces are rebuilt as
  usbcore would have made them for that configuration. An adapter with neither stays unused, and the log says so.
- **Set-up.** The descriptors give the control interface, the data interface and its setting with the bulk pair, the
  notification endpoint and the hardware address (the `iMACAddress` string). For NCM: `GET_NTB_PARAMETERS`, no CRC,
  16-bit blocks, blocks from the adapter of at most 64 KiB (`SET_NTB_INPUT_SIZE` if it offers more). Then the data
  setting, the packet filter (own address, broadcast, all multicast) and an interface in DeviOS's network (`netp_attach`).
- **Receiving.** Four transfers always wait on the adapter. Each NCM block is handed to the network one frame at a time,
  then its buffer goes back on the endpoint.
- **Sending.** Frames go into a block that leaves as soon as the endpoint has room. While four blocks are on their way,
  the next one fills (up to 32 frames, 16 KiB), so a burst travels many frames to a transfer. On links of 2500 Mb/s and
  more, net.ko tells the driver when a burst starts and ends (`cdc_ncm_more`). A transfer that is a whole number of USB
  packets gets one byte more, so that the adapter sees its end.
- **The link** comes from the adapter's notifications. The speed field has 32 bits, so 5 Gbit/s arrives as 705032704
  bit/s: a value that is a standard Ethernet speed less a multiple of 2^32 is read as that speed. The log shows both. An
  adapter that says nothing about its link within 5 s is taken as up.
- **Errors.** A stalled endpoint is reset in the USB task (never inside a transfer's callback), then everything goes back
  on. At most one reset every 100 ms or so.
- **Unplugged.** The interface (its name, address, routes and sockets) stays, with its link down. The same adapter plugged
  in again comes back to it, and DHCP checks the lease. Another adapter gets an interface of its own.
- **Replaced or restarted** (an update, `modreload cdc-ncm`, a crash): the adapter's endpoints are dropped and its data
  setting put back to 0, so the new instance starts clean, and it takes the same interface back (found by the hardware
  address).

### Files

| File | What it is |
|---|---|
| `../kernel/addons/net/cdc_ncm.c` | the add-on: probe, set-up, receiving, sending, link, errors, `/proc/cdc-ncm` |
| `../kernel/addons/net/cdc_ncm_fmt.c` | the formats in plain C: descriptors, NCM blocks, notifications |
| `../kernel/addons/net/cdc_switch.c` | moving an adapter from its vendor's protocol to NCM or ECM |
| `../pkg/mod-cdc-ncm.pkg` | the package (installed by default) |

## Limits

- **Realtek's own protocol is not written.** An adapter that offers neither NCM nor ECM does not work.
- MTU 1500 (frames up to 1514 bytes, 1518 with a VLAN tag). No large frames.
- At most two adapters at once.
- Speed: the USB and network layers are polled and move one block per pass of the main loop. Nobody has measured what
  that gives on a 5 Gbit/s link.
- QEMU has no NCM adapter, so this driver cannot be tried in a virtual machine.
- **Recovery** may come up without a USB network adapter: Recovery keeps the add-on, but the core's own list of add-ons
  for Recovery does not name it yet.
