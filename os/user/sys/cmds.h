/* cmds.h -- the commands of /usr/bin/dvsys.  Included twice by main.c, so no guard.
 *
 *   SYS_CMD("name", its main, "one line about it", "usage: the text of --help" or 0)
 *
 * Every builder adds lines in the own block below, a file user/sys/<area>.c with the mains (it is compiled by
 * itself) and the names to SYS_CMDS in mk/sys.mk.  Name, options, output and exit status stay what they
 * were in the kernel. */

/* devices, disks, modules, symbols, the start area */
SYS_CMD("irqstat", irqstat_main, "list device interrupts and their counts", 0)
SYS_CMD("lspci", lspci_main, "list PCI devices",
    "Usage: lspci [-n|-nn] [-v]\n"
    "List all PCI devices.\n"
    "  -n   show numeric class and vendor/device codes\n"
    "  -nn  show both names and numbers\n"
    "  -v   verbose: subsystem, IRQ, BARs and capabilities\n")
SYS_CMD("lsblk", lsblk_main, "list block devices", "Usage: lsblk\n")
SYS_CMD("blkid", blkid_main, "show file system types, labels and UUIDs", "Usage: blkid [/dev/NAME]\n")
SYS_CMD("blkfault", blkfault_main, "test faults for the update check (QEMU only)",
    "Usage: blkfault status | DISK reset N [MIN] | DISK lose N [MIN] | DISK off\n"
    "reset N: the Nth write command from now fails once; the driver resets the port.\n"
    "lose N:  the Nth write command is acknowledged but never written, then the next\n"
    "         one fails once (a drive that lost its write cache in a reset).\n"
    "MIN:     count only write commands of at least MIN sectors (file data).\n"
    "Only with blk.faults=1 on QEMU's fw_cfg command line, on a QEMU disk.\n")
SYS_CMD("modload", modload_main, "load a kernel module",
    "usage: modload NAME | FILE.ko\n"
    "Load a driver module: NAME from /lib/modules/<core ABI>/, or a .ko file.  Its dependencies load first;\n"
    "it binds the PCI devices it drives that no other module has.\n")
SYS_CMD("modunload", modunload_main, "unload a kernel module",
    "usage: modunload NAME\nUnload a module.  Refused while another module uses it or a task is inside it.\n")
SYS_CMD("modreload", modreload_main, "reload a kernel module, keeping its state",
    "usage: modreload [-c] NAME [FILE.ko]\n"
    "Load the module's file again (or FILE.ko) and switch to it without a restart.  The old instance saves\n"
    "its state (save_state) and hands its running hardware to the new one.  If the new version fails to\n"
    "start, or crashes within 60 s, the previous one comes back.  -c: cold (no state; the device is reset).\n")
SYS_CMD("modlist", modlist_main, "list the loaded kernel modules",
    "usage: modlist [-m]\nThe loaded modules, their devices and users.  -m: memory use too (leak checks).\n")
SYS_CMD("modinfo", modinfo_main, "show a kernel module's metadata", "usage: modinfo NAME | FILE.ko\n")
SYS_CMD("ksym", ksym_main, "look up the running kernel's symbols",
    "usage: ksym NAME|FILE.c:NAME|0xADDRESS...\n"
    "Looks NAME up in the kernel's symbol table (ksyms v2): its address, size\n"
    "and kind.  A global is found by its name (kern_main), a static by\n"
    "FILE.c:NAME (net_ip.c:arp_age; a function's static as the compiler names\n"
    "it, wm.c:counter.0).  0xADDRESS names the function or data object there.\n"
    "Exit status 1 when something was not found.\n")
SYS_CMD("debug", debug_main, "crash the kernel on purpose (DEBUG builds only)",
    "usage: debug panic|pagefault|gpf|divzero|overflow|hang|assert\n"
    "Crashes the kernel the named way, to test the panic screen\n"
    "and the watchdog.  Only in kernels built with make DEBUG=1.\n")
SYS_CMD("bootinstall", bootinstall_main, "write boot code and a kernel to this installed drive",
    "Usage: bootinstall MBR STAGE2 KERNEL\n"
    "Writes the MBR's boot code, stage 2 and the kernel (LBA 17) to the drive this\n"
    "system started from (devios-rebuild --install uses it).\n")

/* power, swap and memory */
SYS_CMD("poweroff", poweroff_main, "save the files and turn the computer off",
    "Usage: poweroff\nThe safe shutdown: the apps save and close, the disks are synced, flushed\nand left clean, with the shutdown screen and sound; then ACPI S5.\n")
SYS_CMD("swapon", swapon_main, "use a file or disk as swap",
    "usage: swapon [-s] [PATH]\n  PATH: a file (e.g. /swapfile) or a disk (/dev/sdb). With no PATH or -s: list.\n")
SYS_CMD("swapoff", swapoff_main, "stop using swap", "usage: swapoff PATH | -a\n")
SYS_CMD("memstat", memstat_main, "memory per program and app, shared vs private",
    "usage: memstat [-a]\n  -a: apps only. RSS mapped, PRIV this program's only, SHARED with others, PSS its share, SWAP.\n")
SYS_CMD("memfg", memfg_main, "show or set the foreground process for memory reclaim",
    "usage: memfg [PID | NAME]\n  NAME: the topmost program of that name (an app).\n")

/* the start slots and the core swap */
SYS_CMD("bootslot", bootslot_main, "the two kernel slots of this drive",
        "Usage: bootslot [status] | confirm | write FILE [--id ID]\n"
        "The installed drive holds two kernels: slot A (LBA 17) and slot B (LBA 30737).\n"
        "status   which slot this start came from, and the drive's slots block.\n"
        "confirm  make the running slot the confirmed one (a try confirms itself 60 s\n"
        "         after the desktop is up).\n"
        "write    put the kernel FILE into the slot that is not confirmed and start it\n"
        "         once at the next start; if that start resets before it confirms,\n"
        "         the start after it is the confirmed slot's again.\n")
SYS_CMD("coreswap", coreswap_main, "swap to a new core without the BIOS",
        "coreswap [status] | swap [FILE] [ID] | dvci FILE\n")
/* image-root: the next start in Windows, once (kernel/bootonce.h) */
SYS_CMD("restart-to", restart_to_main, "restart into Windows Boot Manager once",
        "Usage: restart-to windows [--no-restart] | status | cancel\n"
        "windows  devios.efi starts Windows Boot Manager at the next start, once, then this\n"
        "         computer restarts (files are saved first).  The start after Windows is the\n"
        "         firmware's own choice again.  devios.efi says no, and DeviOS starts, when\n"
        "         DeviOS was chosen for that start (BootNext, the firmware's menu), when the\n"
        "         request is older than 30 minutes, or when there is no Windows Boot Manager.\n"
        "status   what the last request became.\n"
        "cancel   take a request back.\n"
        "Only where devios.efi started DeviOS from a boot partition or an image file.\n")

/* live patches */
SYS_CMD("livepatch", livepatch_main, "apply, revert or list live patches of the core and of loaded add-ons",
    "livepatch                  the running core and the patches (status -v: every function)\n"
    "livepatch apply FILE.dvlp  patch the running core or add-on (needs livepatch.unsigned=1 unless the package manager does it)\n"
    "livepatch force FILE.dvlp  the same, also when some of the changed code only runs at the add-on's start\n"
    "livepatch revert [ADD-ON]  take the newest patch of the core, or of an add-on, back out\n"
    "livepatch stacks [N]       what is on a stack at N stops of all CPUs (such a function is busy for a patch)\n")

/* the add-ons' commands: what they do is in the add-on (addon.c, kernel/modcmd.h) */
SYS_CMD("gpuinfo", gpuinfo_main, "show the Radeon driver's state (VBIOS, panel, display, engines)",
    "Usage: gpuinfo [gl [software|auto|radeon|stats [on|off]]]\n"
    "Show what the native AMD GPU driver found: the VBIOS and its ATOM tables, the\n"
    "panel (EDID), the display pipe and timing, page flips, the cursor plane, the\n"
    "backlight and the engines, then the live display registers.\n"
    "gpuinfo gl shows which driver OpenGL and Vulkan programs get; with a word after it\n"
    "it sets that (/etc/devios/gl.conf): software = the CPU, radeon = the graphics engine,\n"
    "auto = the engine unless its last start froze the machine.\n"
    "gpuinfo gl stats shows how long programs waited for the engine since the last time\n"
    "(on, off: also when each job starts and ends).\n")
SYS_CMD("gpu", gpu_main, "which programs draw with the graphics card, on every card, and the switch for it",
    "Usage: gpu [status] | gpu use auto|software|gpu|radeon|nvidia|intel | gpu cpu NAME...|none | gpu for PROGRAM\n"
    "Shows each graphics card that offers programs Linux's /dev/dri (Mesa draws with it inside the\n"
    "program: OpenGL, Vulkan, Firefox, games), whether its engine runs, and the system's switch\n"
    "(/etc/devios/gl.conf), one for all cards.\n"
    "gpu use auto      the cards, unless a card's last start went wrong (the default)\n"
    "gpu use software  no card: every program draws with the CPU (llvmpipe)\n"
    "gpu use gpu       every card, also after a start that went wrong\n"
    "gpu use radeon    (nvidia, intel) that card only, also after a start that went wrong\n"
    "gpu cpu NAME ...  these programs stay on the CPU (names as ps shows them); gpu cpu none: no exceptions\n"
    "gpu for PROGRAM   whether a program of that name gets the card now (exit status 0)\n")
SYS_CMD("gfxaccel", gfxaccel_main, "switch the desktop's copies on the graphics engine off, on, or checked",
    "Usage: gfxaccel [off|on|check on|check off]\n"
    "dv-compositor copies windows, the wallpaper and the desktop into the screen with the\n"
    "graphics engine (Radeon SDMA, Intel blitter) and draws the rest with the CPU.\n"
    "Without words: the engine, its pool and its counters.  off: the CPU draws everything\n"
    "from the next frame; on: the engine again (within 2 seconds).  check on: every\n"
    "rectangle the engine draws is drawn again by the CPU and the log says how many pixels\n"
    "differ (gxa: check: ...); check off stops it.  None of it lasts past a restart:\n"
    "gpu.accel=0, intel.accel=0 or comp.gxa=0 on the command line do.\n")
SYS_CMD("intelinfo", intelinfo_main, "show the Intel graphics driver's state (display, EDID, page flips, blitter)",
    "Usage: intelinfo [check|fallback|test]\n"
    "Show what the Intel Gen9 graphics add-on (intelgfx) found and does: the display the\n"
    "firmware left on, the monitor's EDID, page flips, the cursor plane, the blitter.\n"
    "check: 2 seconds of evidence without touching the desktop (frames by page flip, the\n"
    "screen against the composed scene).  fallback: the next frame fails on purpose, so the\n"
    "firmware's framebuffer comes back.  test: the self-test (it drags the Settings window).\n"
    "The add-on drives nothing when /etc/devios/intel.off exists.\n")
SYS_CMD("sensors", sensors_main, "show the CPU temperature and the fan speeds",
    "Usage: sensors [fan auto|quiet|normal|max]\n"
    "Show what the sensors module reads every 2 s: an AMD Zen CPU's Tctl (and Tdie\n"
    "where the part has an offset), and on a Dell, the fans and the temperature\n"
    "sensors of its SMM interface.  The same in /proc/sensors and\n"
    "/sys/class/hwmon/hwmon0.  `sensors fan MODE` sets the fans: auto (the BIOS,\n"
    "the default), quiet, normal or max (the power daemon dv-power runs the modes);\n"
    "at 90 C any of them runs at max, and at 95 C the core's failsafe does.\n")
SYS_CMD("lights", lights_main, "desktop RGB and keyboard backlight",
    "Usage: lights [rgb RRGGBB|off [effect] | fx EFFECT | kbd LEVEL | timeout SECONDS]\n"
    "Native USB lighting for ASUS Aura, Razer and SEMICO devices.  Dell laptop\n"
    "keyboards use SMBIOS class 4 select 11; the screen brightness is in Settings.\n")
SYS_CMD("wifi", wifi_main, "Wi-Fi: turn it on, find networks, join one",
    "usage: wifi [command]\n"
    "  status                     the card, the network, wlan0's address (default)\n"
    "  start | stop               turn Wi-Fi on (it joins a saved network in range) or off\n"
    "  scan                       look for networks and list them, strongest first\n"
    "  list                       the networks the last scan found\n"
    "  connect <name> [password]  join a network (open, or WPA2 with its password)\n"
    "  disconnect                 leave the network\n"
    "  forget <name>              forget a saved network\n"
    "  autoconnect on|off         turn Wi-Fi on at start-up when a saved network exists\n"
    "  restart                    reset the card and start its firmware again\n"
    "  selftest                   (dv-wifi --selftest checks the WPA2 cryptography)\n"
    "Settings > Network does the same with buttons.  Saved networks: /etc/devios/wifi.conf.\n")
SYS_CMD("lsusb", lsusb_main, "list USB devices",
    "Usage: lsusb [-t]\nList USB devices.\n  -t  show the bus as a tree, with each interface's driver\n")
SYS_CMD("nvmeinfo", nvmeinfo_main, "show the NVMe drives and their health, or try one out",
    "Usage: nvmeinfo [test [DISK] [SECONDS]]\n"
    "Show each NVMe drive: what it is, how it is doing, what was read from it.\n"
    "nvmeinfo test reads the drive in many ways and compares: its ends, its partition\n"
    "table's checksums, 1 MB places all over it, its speed.  It writes nothing, and says\n"
    "whether the drive counted a write meanwhile.\n")
SYS_CMD("lptest", lptest_main, "live-patch test load",
    "lptest start|stop|reset|stats|probe|hold MS\n")

/* netshare: mounts of other computers' shares (smbfs.ko) and of this computer's other volumes by UUID, from /etc/devios/netmounts */
SYS_CMD("netmount", netmount_main, "mount the shares and volumes of /etc/devios/netmounts",
    "usage: netmount [list] | mount -a | mount TARGET | umount TARGET | watch\n"
    "/etc/devios/netmounts, one mount per line:\n"
    "  //HOST/SHARE           /mnt/NAME  smb   guest,ro   another computer's share (SMB2/3, read only, as guest)\n"
    "  UUID=0123456789ABCDEF  /mnt/NAME  auto  ro         a volume of this computer by its UUID (rw only where allowed)\n"
    "HOST: an IPv4 address or a name in /etc/hosts.  A share is mounted at once and reached at the first use;\n"
    "watch (the boot job) mounts what is missing every 30 seconds.\n")

/* storage: the internal data drives: mounted at /media/<label> at every start, and whole drives given to DeviOS (user/sys/storage.c) */
SYS_CMD("storage", storage_main, "the internal data drives: list, mount, erase one for storage",
    "usage: storage [list] | volumes | mount [--boot] | make 'MODEL|SERIAL' LABEL | keep 'MODEL|SERIAL' | forget 'MODEL|SERIAL'\n"
    "       | at-start UUID on|off\n"
    "list     every internal drive as MODEL|SERIAL, what is on it and where it is mounted (serial numbers: here only)\n"
    "mount    mounts each data volume at /media/<label>: ext4, XFS, FAT read-write on a storage drive, else read only;\n"
    "         NTFS read only unless Settings > Storage allows changes to it.  Never Windows' C:, EFI or recovery partitions\n"
    "make     ERASES the whole drive: a new partition table with one ext4 volume LABEL (1-16 of A-Z a-z 0-9 - _ .), mounted\n"
    "         now and at every start.  Asks for the drive's model or ERASE.  Never the system drive or one with Windows\n"
    "keep     DeviOS may write the drive as it is (its ext4, XFS, FAT volumes); forget takes that back\n"
    "at-start whether that volume is mounted at the start (/etc/devios/storage.conf)\n")

/* machine-color: this computer's own colour (user/sys/look.c, kernel/machcolor.h, docs/machine-color.md) */
SYS_CMD("machine-color", machine_color_main, "this computer's own colour: show or set it",
    "usage: machine-color [--hex] | NAME | #RRGGBB | auto | --list\n"
    "Every computer has a colour of its own: the accent and the wallpaper of an account that has not chosen\n"
    "an accent, the boot screen, a band on the sign-in screen.\n"
    "(none)   the colour, its name and where it comes from; --hex: only #RRGGBB\n"
    "NAME     teal amber purple blue green crimson lime gold magenta azure indigo, or #RRGGBB: writes\n"
    "         /etc/devios/machine-color (root); the desktop follows within a second, without a restart\n"
    "auto     the colour by the computer's name again (/etc/hostname: the table, else picked by the name)\n"
    "--list   the colours and the computers' names\n")
