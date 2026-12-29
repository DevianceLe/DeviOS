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
errors, waits for room (`stalled`), endpoint resets and how often the adapter was plugged in. It also shows how full the
queues are now, and the most transfers that were on the adapter at once each way: `deepest out 16 of 16, in 8 of 8`. A `4`
there means that the USB core running is older and takes only four transfers an endpoint.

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
- **Receiving.** 16 buffers, 8 of them always waiting on the adapter. A block that comes in puts the next free buffer on
  at once, so the adapter is never left without one while the network reads the full ones. Each NCM block is handed to the
  network one frame at a time, in the order they came, then its buffer goes back.
- **Sending.** Frames go into a block (up to 32 frames, and as many bytes as the adapter takes: its `dwNtbOutMaxSize`,
  17404 on the RTL8157) that leaves as soon as the endpoint has room. While 16 blocks are on their way the next ones fill,
  32 blocks in all, so a burst travels many frames to a transfer. The frames of one pass of the main loop collect in one
  block that leaves at the end of the pass. On links of 2500 Mb/s and more, net.ko tells the driver when a burst starts and
  ends (`cdc_ncm_more`). A transfer that is a whole number of USB packets gets one byte more, so that the adapter sees its
  end.
- **A full queue.** When all 32 blocks are taken, a frame from the main loop waits while the USB core is polled and the
  adapter takes blocks: at most 4 ms, and at most 8 ms in any 20 ms (the main loop holds the kernel lock meanwhile). Only
  then is it dropped (`no room`, an error in `ifconfig`). An adapter that took nothing during a wait gets no further waits
  until it takes a block again. A frame from a task is not held: TCP sends it again in net.ko's next round. Bulk senders,
  such as the log, hold back once half the blocks are taken.
- **Polling.** The USB core has no interrupt; its poller runs once a pass of the main loop, which sleeps to the next tick
  (about 1 ms) when nothing is busy. This driver keeps the main loop going round while blocks wait or travel (until the
  adapter has taken none for 20 ms) and for 2 ms after a block came in, so the adapter's answers are taken at once.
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
- Speed: the USB core takes 16 transfers an endpoint (`USB_EP_MAXPEND` in `../kernel/usb.h`), and keeps the transfers in
  flight within the ring's room (119 of a bulk ring's 127). The driver keeps 16 blocks going out and 8 buffers coming in.
  Nobody has measured the adapter's top speed yet.
- QEMU has no NCM adapter, so this driver cannot be tried in a virtual machine.
- **Recovery** may come up without a USB network adapter: Recovery keeps the add-on, but the core's own list of add-ons
  for Recovery does not name it yet.
