# Virtual machines

You pick a drive's image, presses Start and has that system in a window. QEMU is Alpine's (11.1.4, fetched by the app the first time: `qemu-system-x86_64 qemu-img
qemu-ui-gtk qemu-audio-alsa qemu-hw-display-virtio-vga`), nothing of it is compiled by us.

| Part | Where | Package |
|---|---|---|
| The app **Virtual Machines**, `/usr/bin/dv-vm` | `user/vm/`: `vm.c` window, `vm_run.c` start, monitor, command, `vm_off.c` DeviOS turns off, `vm_conf.c` a machine's file and QEMU's command line | app-vm (chosen in Software) |
| `/dev/kvm`: the processor's own speed, Intel and AMD | `kernel/addons/kvm/`, docs/kvm.md. The app loads it (`modload kvm`) | mod-kvm (default) |
| Locks on images, `/dev/net/tun`, eventfds | `kernel/addons/linux/` (`ux_lock.c`, `net_tun.c`) | sys-linux |
| A guest's own address on the network | `kernel/addons/net/net_bridge.c` and the card's driver | mod-net, mod-e1000, mod-i219, mod-aqc113, mod-rtl8127, mod-rtl81xx |
| The drive with the images | nvme.ko (docs/nvme.md), ext4.ko: shown read-only at `/media/nvme0n1p2` | mod-nvme (chosen); ext4 is in the start image |

Beside it: `NAME.changes.qcow2`, `NAME.efi`, `NAME.vncpass`.

- **"Leave the image as it is"** (on for a new machine): QEMU opens the image read-only and writes into the changes file. That file fits only this image: when the image was changed elsewhere, the machine starts with a new changes file without a question, and
  the old one stays as `NAME.changes.merged.qcow2`, the last one only (`changes_merged()` in vm_run.c). Without the tick QEMU writes into the image; on a drive
  that is read-only here the app says that this cannot be.
- **One image runs once:** a second machine of the same image is refused. Nothing here sees *another* computer or system that uses it.
- **Network:** behind this computer (QEMU's router), or `NET=lan`: an address of its own. `/proc/vmnet` says whether the card can do that.
- **Without a window:** `dv-vm list | start NAME | shutdown NAME | poweroff NAME`. `VNC=5901` and a password in `NAME.vncpass`: its screen on 127.0.0.1.
- "Running" means that QEMU runs, not that the system in it is well. One that has crashed is ended with More, Pull the plug.

## Updates, restarts, power
- An update goes in while a machine works: linux.ko is exchanged, kvm.ko gets a live patch or waits until no machine runs. A restart that an update wants waits
by itself.
- **Turning DeviOS off or restarting it shuts running machines down first**, whoever asks: they all end in `pw_run` (`kernel/addons/power/power.c`, "virtual machines first"). While a QEMU runs, that puts the request off and starts
  `dv-vm before-off off|restart` (`vm_off.c`): it presses each machine's power button (again after 20 and 45 s, for a system that was still starting), says in
  a window what DeviOS waits for, and ends when all are off; then the request comes again and goes through. "Turn off anyway", or 90 s: it pulls the plug (QEMU
  is told to quit, so what the guest had written is in the image). The desktop and the programs stay as they are until then. A second request while it waits
  changes only what comes: off or restart.
- Not waited for: a QEMU started by hand (dv-vm does not know its monitor), and a computer at 95 degrees and more.
- acpi.ko is not replaced while it waits. The log says how it went: `power: the virtual machines had N ms: they shut down`.
