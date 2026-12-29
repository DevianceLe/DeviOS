# Virtual machines

The app **Virtual Machines** runs another system in a window: you pick an image of its drive, press Start, and that system runs at the
processor's own speed on Intel VT-x or AMD-V. QEMU does the work; it is Alpine Linux's QEMU, fetched by the app the first time, and nothing of it
is compiled by DeviOS. This file is for people who use the app and for developers of it.

## Getting it

The app is in the package app-vm; install it in Software. The first time it starts it fetches QEMU from Alpine's catalog:

```
apk add qemu-system-x86_64 qemu-img qemu-ui-gtk qemu-audio-alsa qemu-hw-display-virtio-vga
```

It needs the add-on kvm.ko (package mod-kvm, installed by default), which the app loads itself (`modload kvm`). Without VT-x or AMD-V the
machines run emulated, which is many times slower.

| Part | Where | Package |
|---|---|---|
| The app, `/usr/bin/dv-vm` | `user/vm/`: `vm.c` the window, `vm_run.c` starting QEMU, its monitors and the command, `vm_off.c` when DeviOS turns off, `vm_conf.c` a machine's file and QEMU's command line | app-vm |
| `/dev/kvm` | `kernel/addons/kvm/` ([kvm](kvm.md)) | mod-kvm |
| Locks on images, `/dev/net/tun`, eventfds | `kernel/addons/linux/` (`ux_lock.c`, `net_tun.c`) | sys-linux |
| A guest's own address on your network | `kernel/addons/net/net_bridge.c` and the network card's driver | mod-net and the card's |
| Images on an NVMe drive | nvme.ko and ext4.ko: such a drive is read-only here ([nvme](nvme.md)) | mod-nvme |

## A machine

A machine is a file `NAME.conf` in the folder "Virtual Machines" in your home folder: `KEY=VALUE` lines. The top of `user/vm/vm_conf.c` lists
the keys: the image (`DISK`, its bus, model and serial), `FIRMWARE` (BIOS or UEFI), `MACHINE`, `RAM_MB`, `CPUS`, the network card, the screen,
and DeviOS's own: `FORMAT` (qcow2, raw, vmdk, vdi, vpc, vhdx), `CHANGES`, `STAMP`, `SOUND`, `RNG`, `DISCARD`, `NET`, `WINDOW`, `VNC`. Everything
that goes into QEMU's command line is checked there: a file from another system is not trusted.

Beside it may lie `NAME.changes.qcow2` (what the machine wrote), `NAME.efi` (its UEFI variables) and `NAME.vncpass`.

- **"Leave the image as it is"** (on for a new machine): QEMU opens the image read-only and writes into the changes file. That file fits only this
  image: when the image's size or time has changed since, the app asks. When another system on the same computer has merged the changes into the
  image and noted it in `IMAGE.merged` (one line `SIZE:MTIME` for each changes file it took), the machine starts with a new changes file without
  a question, and the old one stays as `NAME.changes.merged.qcow2` (`changes_merged()` in `vm_run.c`). Without the tick QEMU writes into the image;
  on a drive that is read-only here the app says that this cannot be.
- **One image runs once:** a second machine of the same image is refused. Nothing here sees another computer or system that uses the image.
- **Network:** behind this computer (QEMU's own router), or `NET=lan`: an address of its own on your network. `/proc/vmnet` says whether the card
  can do that (`card eth0`, or why not).
- **Without a window:** `WINDOW=no`. `VNC=5901` with a password of at most 8 characters in `NAME.vncpass` shows its screen on 127.0.0.1 at that
  port.
- "Running" means that QEMU runs, not that the system in it is well. One that has crashed is ended with More, Pull the plug.

### The command

```
dv-vm list             a line for each machine: NAME STATE SECONDS (off, starting, running, stopping, paused)
dv-vm start NAME       ends when QEMU is up, or says in one sentence why not
dv-vm shutdown NAME    presses its power button
dv-vm poweroff NAME    pulls the plug
```

It needs no window and no desktop. QEMU has two monitors: `NAME.qmp` for the window, `NAME.ctl` for the command, one call at a time. In the run
folder (`XDG_RUNTIME_DIR`) beside them: `vm-NAME.log` (what QEMU says), `.pid`, `.stop` (once the power button was pressed).

## Updates, restarts, power

- **An update goes in while a machine works:** linux.ko is swapped, kvm.ko gets a live patch or waits until no machine runs. A restart that an
  update wants waits by itself while a QEMU runs (`user/software/sw_hold.c`).
- **Turning DeviOS off or restarting it shuts the running machines down first**, whoever asks: the Start menu, `poweroff`, `reboot`, the power
  button, "Restart now" in Software. All of them end in `pw_run` (`kernel/addons/power/power.c`, "virtual machines first"). While a QEMU runs, that
  puts the request off and starts `dv-vm before-off off|restart` (`vm_off.c`):
  1. it presses each machine's power button, and again after 20 and 45 seconds for a system that was still starting;
  2. it says in a window what DeviOS waits for, and ends when all are off; then the request comes again and goes through;
  3. "Turn off anyway", or 90 seconds: it pulls the plug. QEMU is told to quit, so what the guest had written is in the image.

  The desktop and the programs stay as they are until then. A second request while it waits changes only what comes: off or restart.
- **Not waited for:** a QEMU you started by hand (dv-vm does not know its monitor), and a computer at 95 degrees or more.
- acpi.ko is not replaced while it waits. The log says how it went: `power: the virtual machines had N ms: they shut down`.

## How the network goes fast

With `NET=lan`, QEMU reads the guest's frames from `/dev/net/tun`. Frames of one TCP connection that wait together are read as one piece of up to
64 KB (`br_recv_big` in `net_bridge.c`; `net_tun.c` puts the virtio header in front), so a large download costs QEMU a few trips into the kernel
instead of one per frame, and the guest one interrupt. A single frame goes as it came, at once. The guest must take such pieces; virtio-net in
Linux does. QEMU's interrupts for the guest (`KVM_SIGNAL_MSI`) are done on the processor they come in on, not on CPU 0 ([kvm](kvm.md)).

## Limits

- Guests with several processors were tried with Linux on Intel and AMD. Windows guests have not been tried.
- An image on an NVMe drive can only be run with "Leave the image as it is": the drive is read-only.
- DeviOS's own network answers more slowly while programs keep the kernel busy, since CPU 0 polls the network and waits for the kernel lock
  ([smp-kernel](smp-kernel.md)).
- A guest's queue of frames cannot grow while a machine started by an older version runs.
