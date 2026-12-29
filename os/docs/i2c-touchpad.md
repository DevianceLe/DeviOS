# Laptop keyboards on USB and touchpads on I2C

Some laptops, among them a few ASUS ROG models with AMD processors, have no PS/2 keyboard and no PS/2 touchpad: the built-in
keyboard is a USB device inside the case, and the touchpad hangs on an I2C bus of the chipset. This page explains how DeviOS
drives both: the keyboard through `usb-hid`, the touchpad through three small add-ons, `i2c-dw`, `gpio-amd` and `i2c-hid`.
Read it if your laptop's keyboard or touchpad does nothing in DeviOS, or if you want to add another I2C device.

Both were written from the public specifications and checked against models of the hardware and against real ACPI tables.
They have run on very few laptops.

## Using it

Nothing to do: the add-ons are installed by default and load by themselves.

- **The keyboard** is driven by `usb-hid` like any USB keyboard. Volume, media and brightness keys work; of ASUS's Fn
  hotkeys, brightness for now.
- **The touchpad** is driven by `i2c-hid`, which the autoload loads on every AMD computer. If it finds no touchpad it lets go
  and unloads.

### Gestures

| You do | You get |
|---|---|
| Move one finger | the pointer moves (about 7 pixels per mm at 1920 pixels across when slow, up to four times that when fast) |
| Tap with one finger | left click |
| Tap, then touch again and move | drag (the tap's button is held 180 ms) |
| Tap with two fingers | right click |
| Tap with three fingers | middle click |
| Move two fingers | scroll; the page follows the fingers, one wheel step per 2 mm |
| Press the pad (a clickpad) | left click; right click with two fingers down, or in the bottom right corner |
| Rest your palm | nothing (contacts the pad marks as a palm are ignored) |

A pad that refuses to report fingers runs in its own mouse emulation instead: pointing and its buttons work, the gestures
above do not.

### Settings

In `/etc/devios/cmdline`:

| Setting | What it does |
|---|---|
| `i2chid=0` | the touchpad is not driven |
| `i2chid.speed=PERCENT` | pointer speed, 100 by default |
| `usbhid.mode=boot` | every USB boot keyboard in the old boot protocol (fixed 8-byte reports), as before the report protocol was added |

### Looking at it

```
dmesg | grep -E "i2c-dw|i2c-hid"     # what was found, at what address, which pin
cat /proc/i2c-hid                    # each device: state, reports, taps, scrolls; the bus's transfers, NACKs, timeouts; the pin's level
dmesg | grep "usb:"                  # the keyboard's interfaces and how each is driven
```

Good lines look like this:

```
i2c-dw: I2CA at fedc2000: DesignWare I2C <version>, FIFOs <tx>/<rx>, 400 kHz (SCL counts 132/239, clock 150 MHz)
i2c-hid: \_SB_.I2CA.TPD0 (ASUF1416) at 38 on \_SB.I2CA, 400 kHz, HID descriptor at register 0001; interrupt: GPIO pin 8, level, active low
i2c-hid: \_SB_.I2CA.TPD0: vvvv:pppp version ..., precision touchpad (N fingers, N.N units/mm, a clickpad)
```

Lines that point to trouble: `does not answer (...): its _PS0 ran` (the controller was switched off and has been switched
on), `reading its HID descriptor: no such device; again in 2 s` (nothing answers at that address), `Input Mode 3 was not
taken` (mouse emulation), `its interrupt stays asserted with no report` (reset and tried again), `given up after 3 tries`.

## How it works

### The keyboard

Such a keyboard (on the laptops this was written for, ASUS's "N-KEY Device", `0b05:19b6`) has two HID interfaces:

- interface 0, a boot keyboard: the keys and ASUS's Fn hotkeys;
- interface 1, which calls itself a boot mouse, but whose report descriptor is a LampArray (the keyboard's lights) with
  feature reports only, and no input report at all.

The firmware's PS/2 keyboard node is always absent on these machines, and the 8042 that answers is the embedded
controller's empty port. Treating the USB interfaces as plain boot devices gave no keys, so `usb-hid` (version 1.1,
`../kernel/addons/usb/usb_hid.c`) now:

- reads every HID interface's report descriptor and drives keyboards in the report protocol from it: report IDs, the
  modifier bits, 6-key arrays and N-key bitmaps, consumer keys (volume, media, brightness), ASUS's page 0xFF31 hotkeys,
  and the LED output report wherever the descriptor puts it;
- leaves alone an interface with no input report (`no input reports (lighting or settings only): left alone`);
- sends ASUS keyboards (vendor `0b05`) ASUS's greeting on the feature reports 5a, 5d and 5e their descriptor has, as
  Linux's hid-asus does: it switches the Fn hotkeys on;
- logs a failed transfer with the interface, the endpoint and the xHCI completion code, and falls back to the boot protocol
  once for a boot keyboard that keeps failing in the report protocol;
- logs only that reports arrive (their report ID and length), never what they hold.

Mice, tablets and touchscreens are parsed as before.

### The touchpad

On these laptops the ACPI tables describe the touchpad as a HID-over-I2C device (compatible id `PNP0C50`). Its `_INI` picks
the model and address from a byte of the firmware's; `_DSM` function 1 gives the HID descriptor's register. Its interrupt is
a GpioInt on AMD's GPIO block (`AMDI0030`), level-triggered and active low; its bus is a Synopsys DesignWare I2C controller
(`AMDI0010`) at 400 kHz, which the firmware may leave switched off (its `_PS0` switches it on).

| Add-on | Package | What it does |
|---|---|---|
| `i2c-dw` | `mod-i2c-dw` | DesignWare I2C as bus master. Timing from the I2C specification's minimums at 150 MHz (AMD's clock); the firmware's SSCN/FMCN values win when present. Polled: its interrupt mask stays 0. Never more reads in flight than its receive FIFO holds; the target address is set while the controller is disabled. NACK, lost arbitration and timeout are told apart. |
| `gpio-amd` | `mod-gpio-amd` | AMD's GPIO block, read only: a pin's level (bit 16 of its register). Nothing is written. |
| `i2c-hid` | `mod-i2c-hid` | Finds HID-over-I2C devices in the ACPI tables, then speaks HID over I2C with them; `hid_tp.c` turns fingers into DeviOS's pointer. |

**Finding a device.** `i2c-hid` compiles in the same AML interpreter that `acpi.ko` uses ([acpi-aml](acpi-aml.md)), builds its
own namespace once at the start and frees it afterwards. It looks for every device whose `_HID` or `_CID` is `PNP0C50` or
`ACPI0C50`, runs its `_INI`, checks `_STA`, reads `_CRS` (I2cSerialBus: the controller, the address, the speed; GpioInt: the
pin, level or edge, polarity) and `_DSM`. The controller must be one of AMD's (`AMDI0010`, `AMDI0019`, `AMDI0510`,
`AMD0010`), the GPIO block likewise (`AMDI0030`, `AMDI0031`, `AMD0030`). Everything except a controller's `_PS0` runs in
probe mode: nothing written, no port read, no device memory read. `_PS0` runs only when the controller does not answer, and
only after the AML checker found nothing in it that DeviOS cannot run.

**When it loads.** Its PCI table names AMD's SMBus controller (vendor 1022, class 0C/05), which every AMD chipset has
beside its I2C and GPIO blocks. On a computer with no such touchpad it binds nothing and is unloaded; `i2c-dw` and
`gpio-amd`, loaded first as its dependencies, stay (a few KB).

**HID over I2C.** The HID descriptor (30 bytes at its register), SET_POWER(ON), RESET and its answer (within 1 s), the
report descriptor; for a touchpad then Input Mode 3 (report fingers) and the surface and button switches on. After that an
input report is read each time the interrupt pin is asserted. The pin is polled at every round of the main loop, at least
1000 times a second: DeviOS has no interrupt for it. A device that does not answer is tried again after 2 s, three times.
`modreload i2c-hid` starts cold: every device is found and reset again.

**The gestures** (`hid_tp.c`) work on the fingers whose tip is down and whose confidence is not 0. The constants
(`TP_TAP_MS`, `TP_DRAG_MS`, `TP_TAP_UM`, `TP_SCROLL_UM`, `TP_PX_PER_MM`) are at the top of the file. The pad's physical size
comes from its descriptor, so a millimetre on the pad is a millimetre whatever its resolution.

### Files

| File | What it is |
|---|---|
| `../kernel/addons/i2c/i2c.h` | the interface between the bus, the pins and the device drivers |
| `../kernel/addons/i2c/i2c_dw.c` | the DesignWare controller |
| `../kernel/addons/i2c/gpio_amd.c` | AMD's GPIO pins |
| `../kernel/addons/i2c/i2c_hid_mod.c` | finding devices, HID over I2C, the poller, `/proc/i2c-hid` |
| `../kernel/addons/i2c/acpi_res.c` | what is asked of the tables: devices, `_CRS`, `_DSM`, `_STA`, `_INI`, `_PS0` |
| `../kernel/addons/i2c/hid_tp.c` | the touchpad's report descriptor and the gestures |
| `../kernel/addons/usb/usb_hid.c` | USB keyboards, mice, tablets and touchscreens |

Everything was written from public descriptions: the DesignWare register map, AMD's GPIO register layout, Microsoft's HID
over I2C 1.0 and Precision Touchpad descriptions, and the HID usage tables. No code of another project is in it.

## Limits

- Only AMD's I2C controllers. Intel's I2C controllers (LPSS) would need another `_HID` and clock.
- Reading a report busy-waits on the main loop: about 1 ms per report at 400 kHz, up to roughly 15 % of the main loop
  while a finger moves.
- A pin declared edge-triggered is still polled by its level.
- No keyboard backlight, and no Fn keys beyond brightness yet. The extra start-up command that Linux sends to some ASUS
  ProArt keyboards is not sent.
- Only touchpads and mice. A HID-over-I2C device whose report descriptor has neither (a touchscreen, a sensor) is found
  but not driven; the log says so.
