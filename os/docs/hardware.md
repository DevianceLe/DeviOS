# Hardware

What DeviOS has a driver for, what each driver can and cannot do, the driver settings in `/etc/devios/cmdline`, and what to
try when something does not work. Read this before you put DeviOS on a PC, and when a part of yours stays silent.

DeviOS is a hobby system. **It has run on a few real PCs** (some desktops and laptops from Dell and ASUS, a few self-built
boards) **and in QEMU.** Everything below says what the driver does; a part that is listed may still behave differently on
your computer, and a part that is not listed has no driver. Other computers may start, may lack the network or the sound,
or may not start at all.

Almost every driver is an add-on (a `.ko` file in `/lib/modules/...`) in a package of its own, named `mod-...`. Most are
installed by default and load by themselves when their hardware is there. A few are not installed by default; the tables
say which. Install one with `pkg install NAME`.

## The short list

| | What has a driver |
|---|---|
| Start | BIOS; UEFI with `devios.efi`; from memory |
| Processor | 64-bit x86 (no AVX needed), several cores; Intel VT-x and AMD-V for virtual machines |
| Drives | SATA (AHCI), old IDE, USB sticks and card readers, NVMe |
| File systems | ext4 and XFS; FAT, read; NTFS, read, written where you allow it; other computers' SMB shares, read |
| Wired network | Intel e1000 and I219; Realtek RTL8101 to RTL8169, RTL8127A (10 Gbit/s); Aquantia AQC113 (10 Gbit/s); USB: Realtek RTL8152, adapters that speak NCM or ECM (RTL8157, RTL8156, RTL8153) |
| Wi-Fi | Qualcomm Atheros QCA9377; Realtek RTL8851BE (scans only) |
| Graphics | any screen the firmware sets up; Intel Gen9; Radeon Vega (Raven) with 3D; Radeon HD 6000 (Caicos); NVIDIA RTX 4060 and 5060 with Vulkan |
| Sound | Intel HD Audio; USB headsets, speakers and microphones |
| Input | PS/2 keyboard and mouse; USB keyboards, mice, tablets and touchscreens; I2C touchpads on AMD laptops |
| Other USB | xHCI controllers and hubs; webcams; Bluetooth LE controllers |
| Temperatures and fans | AMD Zen and Intel processors; Dell computers; boards with Nuvoton or ITE chips; some ASUS laptops |
| Power | switching off and restarting through ACPI; wake-on-LAN by magic packet |

## Start

| | |
|---|---|
| **BIOS** | the classic start from a drive's MBR (`boot.asm`). Starts from SATA and IDE drives. |
| **UEFI** | `devios.efi` (`../boot/efi/`) starts an installed drive, including DeviOS on an NVMe drive ([nvme-root](nvme-root.md)), or the whole system from memory without touching a drive. See [installing](installing.md). |
| **From memory** | the small form of the image can run entirely from RAM, started by UEFI or over a network with PXELINUX and MEMDISK. |

Starting from a USB stick has not been tried. Secure Boot has to be off: `devios.efi` is not signed.

## Drives

| Driver | Package | What it does |
|---|---|---|
| `ahci` | in the core's start image | SATA drives and SSDs, with interrupts (MSI) or polled |
| `ata` | in the core's start image | old IDE drives and QEMU's IDE disks |
| `usb-storage` | `mod-usb-storage` | USB sticks and card readers, mounted at `/media/<name>` when plugged in |
| `nvme` | `mod-nvme` (not default) | NVMe drives; read only unless DeviOS lives on the drive or you allow it ([nvme](nvme.md)) |

**DeviOS writes only where it may.** Every disk starts read only. DeviOS writes to the drive it was installed on (on a drive
it shares, only to its own partitions), to USB sticks, to a whole internal drive you gave it in Settings > Storage, and to an
NTFS partition you allowed there. All other fixed drives stay read only, whatever a program asks.

## File systems

| File system | Package | What it does |
|---|---|---|
| ext4 | in the core's start image | read and write; DeviOS's own root |
| XFS | in the core's start image | read and write |
| FAT12/16/32 | `mod-vfat` | read only; USB sticks and SD cards |
| NTFS | `mod-ntfs` | read; written only on a volume you allow in Settings > Storage. A removable drive's volumes are mounted at `/media/<device>`, an internal drive's with `storage mount` |
| SMB2/3 shares | `mod-smbfs` | another computer's shares as folders, read only, as guest ([netmount](netmount.md)) |
| Swap | `mod-swap` | paging programs' memory out to a swap file |

`/etc/devios/netmounts` mounts shares and volumes at fixed places at every start ([netmount](netmount.md)).

## Wired network

| Chip | Driver | Package | Notes |
|---|---|---|---|
| Intel 8254x (e1000) | `e1000` | `mod-e1000` | QEMU's usual card |
| Intel I219 (the port built into Intel's 100 to 400 series chipsets) | `i219` | `mod-i219` (not default) | 1 Gbit/s; parts from Linux's e1000e; wake-on-LAN |
| Realtek RTL8101, RTL8102, RTL8111/8168, RTL8169 | `rtl81xx` | `mod-rtl81xx` | wake-on-LAN on the 8168/8169 family |
| Realtek RTL8127A | `rtl8127` | `mod-rtl8127` and `firmware-rtl8127` (not default) | 10 Gbit/s; parts from Linux's r8169; wake-on-LAN |
| Aquantia/Marvell AQC113 family (AQC113, 113C, 113CS, 113CA, 114CS) | `aqc113` | `mod-aqc113` (not default) | 10 Gbit/s; parts from Linux's atlantic; wake-on-LAN |
| Realtek RTL8152 on USB | `r8152` | `mod-r8152` | 100 Mbit/s |
| USB adapters that speak CDC-NCM or CDC-ECM, among them Realtek's RTL8157 (5 Gbit/s), RTL8156 (2.5 Gbit/s) and RTL8153 | `cdc-ncm` | `mod-cdc-ncm` | Realtek's adapters are switched to NCM; at most two adapters ([usb-net](usb-net.md)) |

Each card becomes `eth0`, `eth1` and so on, and gets its address by DHCP through dv-netd. `ifconfig` and Settings > Network say
what each card waits for. The Aquantia card holds arriving data back for a moment so the processor is not called for every
packet: `aqc113.usecs=N` (2 to 510) makes that a fixed time, as `ethtool -C rx-usecs N` does on Linux.

## Wi-Fi

| Card | Driver | Package | What works |
|---|---|---|---|
| Qualcomm Atheros QCA9377 (PCI `168c:0042`) | `ath10k` | `mod-ath10k` | scanning, joining open and WPA2-Personal networks; the sign-in is done by the program `dv-wifi` |
| Realtek RTL8851BE (PCI `10ec:b851`) | `rtw89` | `mod-rtw89` and `firmware-rtw89` (not default) | the chip comes up and scans passively on 2.4 and 5 GHz (`wifi scan`); **joining a network is not written yet** |

Settings > Network shows the networks and saved passwords live in `/etc/devios/wifi.conf`. `wifi scan` lists networks in the
Terminal. The RTL8851BE driver is a port of Linux's rtw89 driver.

## Graphics

Every computer gets a picture: DeviOS draws into the memory the firmware set up (VESA under BIOS, GOP under UEFI), copied by
the processor. The drivers below do more on their chips. The whole story is in [graphics](graphics.md).

| Chip | Package | What you get |
|---|---|---|
| Intel Gen9 (Skylake to Comet Lake, such as UHD Graphics 630) | `mod-intelgfx` | no tearing, the chip copies the desktop's windows; no 3D ([intel-driver](intel-driver.md)) |
| AMD Radeon Vega (Raven, such as the Vega 8 in Ryzen 2000U processors) | `mod-amdgpu`, `firmware-amdgpu` | page flips, the cursor plane, backlight, the chip's copy engines, 3D for programs through Mesa's RADV ([radeon-driver](radeon-driver.md)) |
| AMD Radeon HD 6000 "Caicos" (such as the HD 6450) | `mod-radeonhd` | the card's DMA engine copies the desktop; the mode stays the firmware's ([radeonhd](radeonhd.md)) |
| AMD Ryzen 7000 and 9000 integrated graphics | `mod-amdigpu` | a first look at the chip, for later work; it changes nothing and the picture stays the firmware's ([amdigpu](amdigpu.md)) |
| NVIDIA GeForce RTX 4060, RTX 5060 Ti, RTX 5060 Laptop | the NVIDIA add-on | NVIDIA's open kernel driver with DeviOS's layer: CUDA and Vulkan programs, the desktop's picture through the card, several monitors. NVIDIA's own firmware and libraries are not in this repository ([nvidia](nvidia.md), [vulkan](vulkan.md)) |

Other NVIDIA and AMD cards are found and left alone: the firmware's picture stays.

## Sound

| Device | Driver | Package | Notes |
|---|---|---|---|
| HD Audio controllers (PCI class 04/03) | `snd-hda` | `mod-snd-hda` | playback and recording; tried with Realtek codecs. Speaker and headphones switch by the jack. An NVIDIA card's HDMI sound is left alone (`snd-hda.nvidia=1` tries it) |
| USB Audio Class 1 and 2 (headsets, speakers, microphones) | `snd-usb-audio` | `mod-snd-usb-audio` | 48 kHz; every output and input of a device on its own; starts once the start has settled |

The Mixer, Settings > Sound and `mixer` set every device's volume, the default output and input, and a program's own devices
([sound-control](sound-control.md), [sound-routes](sound-routes.md)). Recording: [sound-capture](sound-capture.md),
[microphone](microphone.md). Not supported: AMD's audio coprocessor (the microphone of many AMD laptops) and Bluetooth
audio. Sound over HDMI or DisplayPort has not been looked after.

## USB and input

| Device | Driver | Package | Notes |
|---|---|---|---|
| xHCI controllers (USB 3, also driving USB 2 and 1 devices), hubs | `usbcore` | `mod-usbcore` | hot-plug; `lsusb` |
| PS/2 keyboard and mouse | `ps2` | in the core's start image | works without any other add-on |
| USB keyboards | `usb-hid` | `mod-usb-hid` | report protocol from the descriptor: N-key, media and volume keys, ASUS's Fn hotkeys (brightness) |
| USB mice, tablets, touchscreens | `usb-hid` | `mod-usb-hid` | buttons, wheel, horizontal scroll; absolute pointers such as QEMU's tablet |
| I2C touchpads (HID over I2C) on AMD laptops | `i2c-hid`, `i2c-dw`, `gpio-amd` | `mod-i2c-hid` and its two helpers | pointing, taps, two-finger scrolling ([i2c-touchpad](i2c-touchpad.md)) |
| USB webcams (USB Video Class, isochronous) | `uvcvideo` | `mod-uvcvideo` | `/dev/video` for Camera and Linux programs |
| Bluetooth controllers on USB | `btusb` | `mod-btusb`, `pkg-bluetooth` (not default) | Bluetooth Low Energy only ([bluetooth](bluetooth.md)) |

Only xHCI: computers with only older USB controllers (EHCI, OHCI, UHCI) have no USB in DeviOS. Webcams that stream by bulk
transfers are not handled.

**USB settles first.** At a start the desktop waits (a few seconds at most) until usbcore has seen every device that is
plugged in, so your keyboard, mouse and headset work when the desktop appears ([session](session.md)).

## Bluetooth

Bluetooth Low Energy as a central: scanning, connecting, reading, writing and notifications, from the `dvbt` command or from
Python through a module with bleak's names. Intel's controllers get their firmware (the AX210's is included); other makers'
controllers need a set-up that is not written. No audio, no classic Bluetooth, no pairing. See [bluetooth](bluetooth.md).

## Temperatures and fans

| | |
|---|---|
| Processor temperature | AMD Zen (Tctl) and Intel (package and each core); older AMD through the board's ITE chip |
| Dell desktops and laptops | fans read and set (low or high, never stopped), Dell's sensors, a laptop's keyboard light |
| Boards with a Nuvoton NCT6791D to NCT6799D | fans and temperatures read; low (the board's curve lowered) or full speed |
| Boards with an ITE IT8721F or IT8728F | fans and temperatures read; 40 % or 100 % |
| Some ASUS laptops | fans read from the controller; custom fan curves through ASUS's firmware interface |
| Graphics cards | NVIDIA and Radeon Vega temperatures, NVIDIA fan speeds; read only |

The taskbar, Settings > Power and the Task Manager show them; `sensors fan auto|quiet|normal|max|manual` chooses a mode. Auto
leaves the fans to the BIOS, which is all most computers need. Whatever happens, the core slows the processor at 95 °C and
switches the computer off at 105 °C. See [fans](fans.md).

## Switching off

DeviOS switches off through ACPI (S5). Before that it runs the firmware's `_TTS(5)` and `_PTS(5)` with its own AML
interpreter, as Linux does, and prepares the network cards that may wake the computer. Then it tries two ways: the chipset
alone, and the firmware's sleep handler; on Intel computers with Dell firmware and a network card in a slot the firmware goes
first, everywhere else the chipset. A computer that is still on after both restarts instead of hanging. The power button
starts a safe shutdown. There is no sleep or hibernation. See [acpi-aml](acpi-aml.md).

## Wake-on-LAN

At every power-off the I219, the Realtek RTL8168/8169 family, the RTL8127A and the AQC113 are armed to wake the computer by a
magic packet. The computer's setup must allow waking from the network (often called "Wake on LAN", with "Deep Sleep" off).
Whether a card in a slot can wake the board from S5 depends on the board's firmware; [acpi-aml](acpi-aml.md) explains what
DeviOS does about it, and `power.s5smi=` changes the order of the tries.

## Virtual machines

The add-on `kvm` (package `mod-kvm`) gives Linux programs such as QEMU `/dev/kvm`, on Intel VT-x and AMD-V (SVM). Virtual
Machines loads it when it starts a machine; on a processor without either it says so and stays out. See [kvm](kvm.md) and
[virtual-machines](virtual-machines.md).

## Driver settings: /etc/devios/cmdline

Driver settings go into `/etc/devios/cmdline`: one line, words separated by spaces, each `key=value` or a bare `key`. They
count from the next start on. The file is read once the root drive is mounted, so it reaches every add-on; in QEMU the same
words can come from `-fw_cfg name=opt/devios/cmdline,string="..."` instead, which wins.

**Add-ons**

| Setting | What it does |
|---|---|
| `modules.blacklist=a,b` | these add-ons are not loaded |
| `modules.load=a,b` | load these add-ons as well |

**Drives and file systems**

| Setting | What it does |
|---|---|
| `nvme.mount=0` | no ext4 partition of an NVMe drive is mounted by itself |
| `nvme.timeout_ms=N` | how long an NVMe command may take before a reset (default 30000) |
| `nvme.irq=0` | NVMe without interrupts, polled |
| `ahci.irq=0` | SATA without interrupts, polled |
| `ntfs.auto=0` | NTFS volumes are not mounted by themselves |

**Network**

| Setting | What it does |
|---|---|
| `aqc113.usecs=N` | the AQC113's interrupt delay at 10 Gbit/s, 2 to 510 µs |
| `aqc113.noirq`, `rtl8127.noirq`, `i219.noirq`, `e1000.noirq`, `net.noirq` | that driver polls instead of using interrupts (`net.noirq`: the RTL81xx) |
| `aqc113.msi`, `rtl8127.msi` | MSI instead of MSI-X |
| `rtl8127.maxspeed=N` | the RTL8127A offers N Mbit/s at most |
| `i219.k1=off` | ends the I219's low-power state between its MAC and PHY |
| `net.aneg10` | the RTL81xx makes no second attempt at a link when it comes up at 10 Mbit/s |
| `ath10k=0`, `rtw89=0` | that Wi-Fi driver keeps off the card |

**Graphics**

| Setting | What it does |
|---|---|
| `intel=off` | the Intel driver stays off (also `touch /etc/devios/intel.off`); more in [intel-driver](intel-driver.md) |
| `amdigpu=off` | the Ryzen 7000/9000 look stays off (also `/etc/devios/amdigpu.off`) |
| `nvidia.accel=0` | the desktop does not use the NVIDIA card's copy engine |

`/etc/devios/radeonhd.off` switches the Radeon HD 6000 driver off.

**Input and USB**

| Setting | What it does |
|---|---|
| `usbhid.mode=boot` | USB boot keyboards in the simple boot protocol |
| `i2chid=0` | the I2C touchpad is not driven |
| `i2chid.speed=PERCENT` | touchpad pointer speed (default 100) |

**Sound**

| Setting | What it does |
|---|---|
| `snd-usb-audio=0` | USB sound devices are left alone |
| `snd-usb-audio.start_s=N` | the latest start of a USB sound device found at boot (default 90 s; 0: at once) |
| `snd-hda.nvidia=1` | also drive an NVIDIA card's HDMI sound function |
| `sound.startup=0` | no startup sound |

**Power, temperatures and fans**

| Setting | What it does |
|---|---|
| `power.aml=0` | no AML at power-off |
| `power.s5smi=bios` or `chipset` | which of the two power-off tries goes first |
| `sensors.smm=0` | never call Dell's firmware for fans and sensors |
| `sensors.sio=0` | leave the board's Super I/O chip and an ASUS laptop's controller alone |
| `sensors.itefan=0`, `sensors.asusfan=0` | read those fans, set nothing |
| `sensors.crit=N`, `sensors.poweroff=N` | the core's throttle and power-off temperatures (95 and 105 °C) |

**Logging**

| Setting | What it does |
|---|---|
| `loglevel=N` | how much goes to the kernel log (7: everything) |

## If something doesn't work

1. **Look at the log.** `dmesg | grep NAME` with the driver's name (`nvme`, `cdc-ncm`, `ath10k`, `hda`, `usb`, `sensors` ...).
   Every driver says what it found, what it chose, and why it gave up.
2. **Is the driver there?** `pkg list` shows the installed packages; some drivers are not installed by default
   (`pkg install mod-i219`, for example). `lspci` and `lsusb` show the hardware with its ids; compare them with the tables
   above.
3. **No network?** `ifconfig` and Settings > Network say what each card waits for (no link, no DHCP answer). Try another port
   or cable; for a USB adapter, see whether it was switched to NCM (`dmesg | grep cdc-ncm`).
4. **No sound?** `cat /proc/hda` shows the codec's pins; `mixer devices` shows which output is the default and which is in use.
   USB sound starts only once the start has settled.
5. **No picture after a driver update, or a frozen screen?** Switch that graphics driver off (`intel=off`, `amdigpu=off`,
   `/etc/devios/radeonhd.off`) and the firmware's picture comes back at the next start. If DeviOS does not start at all, the
   Recovery screen helps ([recovery](recovery.md)).
6. **The computer hangs at power-off?** Hold the power button, then put `power.s5smi=chipset` into `/etc/devios/cmdline`.
7. **A driver misbehaves?** `modules.blacklist=NAME` keeps it out from the next start on; `modreload NAME` starts a loaded
   one again without a restart.

When you report a problem, include the lines of `dmesg` that name the driver and the ids from `lspci -nn` or `lsusb`.
