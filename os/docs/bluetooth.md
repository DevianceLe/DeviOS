# Bluetooth Low Energy

DeviOS can talk to Bluetooth Low Energy devices (lamps, sensors, small gadgets) as a central: it scans, connects, finds the
GATT services and reads, writes and listens to characteristics. It has a command line tool, `dvbt`, and a Python module
with the same names as the popular `bleak` library, so many Python programs written for bleak run unchanged. Read this if
you want to use a Bluetooth LE device from DeviOS, or work on the Bluetooth code.

On real hardware only scanning has been tried so far, with an Intel AX210. Connecting, reading, writing and notifications
have been checked against a software stand-in for a controller and a peripheral.

## Using it

Install the two packages (they are not installed by default), and for an Intel controller its firmware:

```
pkg install mod-btusb pkg-bluetooth
pkg install firmware-intel-bt          # Intel AX210
```

The daemon starts by itself once the desktop is up (and whenever a client finds it not running). Then:

```
dvbt [info]                        the controller: state, USB ids, firmware, LE buffers, links
dvbt scan [SECONDS] [--active]     devices nearby: address, address type, signal, name (10 s)
dvbt devices                       what was seen lately
dvbt services ADDR                 connect, list services and characteristics, let go
dvbt read ADDR CHAR                CHAR: a handle (0x0012) or a UUID (fff1, or the whole one)
dvbt write ADDR CHAR HEX [--no-response]
dvbt listen ADDR CHAR [SECONDS]    notifications or indications (30 s)
```

### From Python

`pkg-bluetooth` puts a module `bleak` into `/usr/lib/dvbt/python`, and a `.pth` file makes Python find it. It has
`BleakClient`, `BleakScanner`, `BLEDevice`, the GATT service, characteristic and descriptor objects and `bleak.exc`, all
going through dvbt instead of BlueZ:

```python
import asyncio
from bleak import BleakScanner, BleakClient

async def main():
    found = await BleakScanner.discover(timeout=5)
    for d in found:
        print(d.address, d.name)
    async with BleakClient(found[0].address) as c:
        print(await c.read_gatt_char("0000fff1-0000-1000-8000-00805f9b34fb"))

asyncio.run(main())
```

What is there: `connect()`, `disconnect()`, `is_connected`, `disconnected_callback`, `services.get_service()` and
`get_characteristic()`, `.properties`, `read_gatt_char`, `write_gatt_char(..., response=...)`, `start_notify` and
`stop_notify`. Errors use bleak's class names and message texts: `BleakDeviceNotFoundError` ("Device with address X was not
found."), `BleakBluetoothNotAvailableError`, `TimeoutError` for a connect that gets no answer, "failed to discover services"
for a link lost during discovery, "Operation already in progress" for a device that is already connecting.

Do not install bleak from pip as well: whichever comes first in `sys.path` wins.

## How it works

| Part | Where | What it does |
|---|---|---|
| `btusb` add-on | `../kernel/addons/usb/btusb.c`, interface `../kernel/btctl.h`, package `mod-btusb` | every USB Bluetooth controller (class E0/01/01) as `/dev/hci0` to `hci3`: only the transport, HCI packets in H4 framing |
| `dvbt` | `../user/bt/`, package `pkg-bluetooth` | the Bluetooth host in ring 3: Intel's firmware download, HCI, LE scanning and connections, L2CAP, the GATT client; a daemon and its command line tool in one program |
| `bleak` | `../user/bt/python/bleak/` | the Python module, a client of the daemon |
| Intel firmware | `../data/firmware/intel/`, package `firmware-intel-bt` | `ibt-0041-0041.sfi` and `.ddc` for the AX210 (8087:0032), from linux-firmware, with Intel's licence beside them |

### The add-on

- **Probe:** an interface of class E0/01/01 with an interrupt IN, a bulk IN and a bulk OUT endpoint. The isochronous (SCO)
  interface is left alone, so there is no Bluetooth audio.
- **Sending:** a command is a class request on endpoint 0; ACL data goes on bulk OUT. Both are synchronous inside `write()`.
- **Receiving:** three transfers wait on each IN endpoint, each one USB packet long. Events and ACL packets are put back
  together from their headers. Up to 64 KiB wait for the reader; past that, packets are dropped and counted. Nothing is
  kept while the node is closed.
- **Intel's bootloader:** `BTCTL_MODE` makes events arrive on bulk IN as well and sends command FC09 on bulk OUT, as Linux's
  btusb does for Intel's bootloader.
- A stalled endpoint is reset in the USB task, at most 20 times in a row.
- **Unplugged:** the node goes away and an open file gets `-ENODEV`. dvbt tries to reopen every 2 s.
- `cat /proc/btusb` shows counters for events, ACL in and out, commands, dropped packets and errors.

### The daemon

- `dvbt --daemon` holds the first controller that opens (`--dev` names one) and serves `/run/dv-bt.sock` (`--sock` or
  `DVBT_SOCK` for another).
- The boot job `/usr/share/devios/boot-jobs.d/bluetooth` starts it once the desktop is up; otherwise the first client starts
  it. With no controller and no client for a minute it stops. Only one runs at a time (an OFD lock on
  `/run/dv-bt.sock.lock`).
- Its log goes to the kernel log (`dvbt: ...`) and names no device and no address.
- **Connections:** interval 30 to 50 ms, latency 0, supervision timeout 6 s. A peripheral that asks over L2CAP for a
  supervision timeout under 2 s, or an interval under 15 ms, is refused: such links drop easily.
- **No pairing:** a Security Request or Pairing Request is answered with "pairing not supported".

**Inside:** one `poll()` loop. HCI commands go one at a time from a queue. ACL data respects the controller's LE buffers
(Number Of Completed Packets) and is cut to its LE data length. L2CAP frames are put back together. ATT requests go one at
a time per link; one with no answer in 10 s drops the link. Our own GATT database is empty: a peer's discovery finds nothing,
its MTU exchange is answered, everything else is refused properly. Up to 8 links; LE Create Connection runs for one at a
time, with scanning off while it runs.

### The protocol

One text line per request on the socket, `TAG COMMAND ARGS`. The answer is `TAG ok ...` or `TAG err CODE text`; lists come as
`TAG ...` lines before the answer. Lines that start with `* ` come by themselves:

- `* adv ADDR TYPE RSSI EVTYPE NAMEHEX DATAHEX` (each device at most once a second)
- `* ntf ID HANDLE HEX`
- `* gone ID REASON`

| Command | Answer |
|---|---|
| `info` | `ok state=up dev= usb=VID:PID addr= hci= maker= le_mtu= le_bufs= conns= fw=`, or `state=down why=` |
| `scan on [active]` / `scan off` | advertisements come to this client while it is on; passive unless `active` |
| `devices` | a `dev ...` line for each device seen, with its age in seconds |
| `connect ADDR [MS] [public\|random]` | scans for the address (unless it was seen in the last 5 s), connects, asks for a 247-byte MTU, finds every service, characteristic and the CCCD of each notifying one; then `svc START END UUID` and `chr DECL VALUE PROPS CCCD UUID` lines, and `ok ID MTU` |
| `services ID` | the same list again |
| `read ID HANDLE` | `ok HEX`; a value that fills a whole PDU is followed with Read Blob, up to 512 bytes |
| `write ID HANDLE HEX` / `writecmd ID HANDLE HEX` | Write Request (waits for the answer) / Write Command (does not) |
| `notify ID HANDLE 0\|1\|2` | writes the CCCD: off, notifications, indications |
| `disconnect ID` | `ok` once the link is down |

A connection belongs to the client that made it and ends when that client's socket closes, so a program that dies leaves
no link behind. Error codes: `noadapter notfound timeout dropped busy disconnected att hci invalid cancelled nomem`.

### Intel's firmware download

`../user/bt/bt_intel.c` follows the steps of Linux's btintel driver for hardware variants 0x17 and later (the TLV path):

1. **Read Version** (FC05 FF) answers with TLV fields.
2. Image type 03 means the firmware runs already (a warm restart): nothing more is done.
3. Image type 01 is the bootloader, after a cold start. `intel/ibt-<cnvi>-<cnvr>.sfi` goes in with Secure Send (FC09): first
   the RSA or ECDSA header (the CSS header, the key, the signature), then the commands after offset 964, in fragments that
   end on a 4-byte boundary. A Write Boot Params command (FC0E) inside the file gives the boot address.
4. The bootloader reports its check (event FF 06).
5. Intel Reset (FC01 00 01 00 01 plus the address) boots the image; event FF 02 says it is up. Intel Reset itself gets no
   answer.
6. The `.ddc` settings go in (FC8B), then Intel's event mask (FC52).

For the AX210 the download takes about three seconds. Other Intel controllers need their own `ibt-<cnvi>-<cnvr>` files;
dvbt's log names the one it looked for. The newer loader for variant 0x1E and later (the `-iml` files) is written but has
never run. Controllers older than variant 0x17 are used without firmware.

## Limits

- Only Intel's controllers get their firmware. Qualcomm, Realtek and MediaTek controllers need a vendor set-up first
  (Qualcomm's rampatch and NVM, Realtek's firmware and config, MediaTek's WMT download), and none is written. Some Realtek
  and Qualcomm controllers answer basic HCI and scan from their ROM without it; MediaTek's do not answer at all before their
  firmware.
- Only the central role over LE: no advertising, no peripheral role, no extended advertising (Bluetooth 5 long range), no
  classic Bluetooth (BR/EDR), no audio.
- No pairing, encryption or bonding; resolvable private addresses are not resolved.
- Long writes (more than the MTU less 3 bytes) are refused.
- bleak's `BleakClient(..., services=[...])` filter and `use_cached_services` are accepted and ignored: the whole database is
  always discovered.
- Built-in controllers that are not on USB (UART or SDIO) are not supported.
