# devios.efi: DeviOS on a computer with UEFI firmware

`make efi` builds `boot/efi/devios.efi` (with gcc, ld and nasm; not part of the self-build, not in any
package). It does the work of stage 2 (`anim.asm -DDISKBOOT`) for a drive DeviOS is installed on; `main.c` says how.

On the EFI partition of the system that starts the computer (here Linux with systemd-boot):

    EFI/DeviOS/devios.efi            the program
    loader/entries/devios.conf       the menu entry (boot/efi/devios.conf)

- Linux stays the default only if `loader/loader.conf` names it (`default linux.conf`). Without a `default` line
  systemd-boot takes the first entry of its list, and by its sorting that can be `devios.conf`: look before copying.
  The menu needs a `timeout` above 0 (or the space bar held at the start). Nothing else on that partition changes.
- With two DeviOS drives in the computer the entry has to name one: `options disk=1a2b3c4d` (the MBR signature).
- A restart from DeviOS goes to the menu's default. For DeviOS again: choose it, or from Linux
  `bootctl set-oneshot devios.conf` before the restart; `default devios.conf` in `loader.conf` makes it the default.
- A new kernel's one try (`kernel/bootslot.h`) waits until DeviOS is chosen again.
- Secure Boot has to be off: the program is not signed.

- DeviOS on a drive that it shares with another system: [docs/shared-drive.md](../../docs/shared-drive.md). On an NVMe drive: [docs/nvme-root.md](../../docs/nvme-root.md). The program finds
  all kinds by the drive's own table, and says why when it is not certain.

## Without a drive: everything from one file in memory

    make image
    tools/mkmemdiskimg.sh devios.img devios-ram.img

`devios-ram.img` goes to `EFI/DeviOS/devios.img` on the same partition, and the menu entry gets `options ram=\EFI\DeviOS\devios.img` (`ram.c`). The whole
system then lives in memory: what is written there is gone after a restart, and the kernel refuses to write to any fixed drive. Never use an image made with
`--install` for this: that one erases a drive.

`options else-ram=\EFI\DeviOS\devios.img` starts DeviOS from its drive as usual, and that file only when no drive has a DeviOS that can start.
