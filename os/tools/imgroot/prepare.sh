#!/bin/bash
# prepare.sh -- image-root: on the computer's own Linux, as root.  DeviOS's image file, written whole,
# on Windows' C: (NTFS) or in that Linux's own ext4 (DeviOS on top of it, which stays as it is); its map; devios.efi, the map
# and the start from memory in EFI/DeviOS/ of the EFI partition (only new files, only there); the firmware entry "DeviOS"
# (efibootmgr --create-only: BootOrder stays as it is).
#
#   prepare.sh --file /mnt/c/devios/devios.img --size 160G --esp /boot/efi --efi devios.efi --ram devios.img [--imgmap ./imgmap] [--dry-run]
#   prepare.sh --file /devios/devios.img --size 200G --esp /boot --efi devios.efi --ram devios.img        in the Linux's own ext4
#   prepare.sh --file ... --esp ... --map-only       a new map for the file there (after Windows moved it)
#
# Nothing of the other system is written but one new file through its own file system (ntfs3 or ext4), and three new files in a folder
# of DeviOS's own on the EFI partition.  In ext4 the file is made immutable (chattr +i): nothing in that Linux removes or moves it by
# mistake (chattr -i takes that back).  Every step is said before it is done; --dry-run says them and does nothing.
set -euo pipefail
FILE= SIZE= ESP= EFI= RAM= MAPONLY=0 DRY=0 IMGMAP="$(dirname "$0")/imgmap"
while [ $# -gt 0 ]; do
    case "$1" in
        --file) FILE=$2; shift ;; --size) SIZE=$2; shift ;; --esp) ESP=$2; shift ;; --efi) EFI=$2; shift ;; --ram) RAM=$2; shift ;;
        --imgmap) IMGMAP=$2; shift ;; --map-only) MAPONLY=1 ;; --dry-run) DRY=1 ;;
        *) sed -n 2,11p "$0"; exit 2 ;;
    esac
    shift
done
die() { echo "prepare: $*" >&2; exit 1; }
step() { echo "== $*"; }
do_() { if [ $DRY = 1 ]; then echo "   (dry run) $*"; else "$@"; fi; }
[ -n "$FILE" ] && [ -n "$ESP" ] || die "--file and --esp are needed"
[ $MAPONLY = 1 ] || { [ -n "$SIZE" ] && [ -n "$EFI" ] && [ -f "$EFI" ] || die "--size and --efi FILE are needed"; }
[ "$(id -u)" = 0 ] || die "run it as root: it reads the drive itself"
[ -x "$IMGMAP" ] || die "no imgmap program at $IMGMAP (--imgmap PATH; built on the PC: gcc -O1 -march=x86-64 -static -I kernel -o imgmap tools/imgroot/imgmap.c)"
for t in findmnt lsblk efibootmgr fallocate dd sha256sum; do command -v $t >/dev/null || die "$t is missing"; done

# ---- where everything is
DIR=$(dirname "$FILE")
[ -d "$DIR" ] || die "$DIR is not there"
read -r FST SRC < <(findmnt -n -o FSTYPE,SOURCE --target "$DIR")
case "$FST" in ntfs3|ext4) ;; *) die "$DIR is on $FST: the file has to be on NTFS (ntfs3: Windows' C:) or on ext4 (the Linux's own)" ;; esac
DISK=/dev/$(lsblk -no PKNAME "$SRC")
case "$DISK" in /dev/nvme*) ;; *) die "$SRC is on $DISK: DeviOS starts from an image file on an NVMe drive only" ;; esac
read -r EFST ESRC < <(findmnt -n -o FSTYPE,SOURCE --target "$ESP")
[ "$EFST" = vfat ] || die "$ESP is $EFST, not an EFI partition (vfat)"
EDISK=/dev/$(lsblk -no PKNAME "$ESRC")
EPART=$(lsblk -no PARTN "$ESRC")
[ "$EDISK" = "$DISK" ] || echo "prepare: note: the EFI partition is on $EDISK, C: on $DISK"
[ -d "$ESP/EFI/Microsoft/Boot" ] || echo "prepare: note: no EFI/Microsoft/Boot on $ESP: 'restart-to windows' will have no Windows Boot Manager to start"
SB=/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
[ -e "$SB" ] && [ "$(od -An -tu1 -j4 -N1 "$SB" | tr -d ' ')" = 1 ] && die "Secure Boot is on: devios.efi is not signed (switch it off in the firmware's setup)"
echo "the file's file system ($FST) is $SRC on $DISK; the EFI partition is $ESRC (partition $EPART); the file: $FILE"

# ---- the file, written whole
if [ $MAPONLY = 0 ]; then
    [ ! -e "$FILE" ] || die "$FILE is there already (a new map for it: --map-only; a new file: remove it first)"
    BYTES=$(numfmt --from=iec "$SIZE")
    [ $((BYTES % 1048576)) = 0 ] && [ "$BYTES" -ge $((16 << 30)) ] || die "--size: whole MiB, at least 16G"
    AVAIL=$(df -B1 --output=avail "$DIR" | tail -1)
    [ "$AVAIL" -ge $((BYTES + (32 << 30))) ] || die "$DIR has $((AVAIL >> 30)) GiB free: $SIZE and 32 GiB for the other system do not fit"
    step "allocating $SIZE (fallocate: in as few pieces as $FST has room for)"
    do_ fallocate -l "$BYTES" "$FILE" || echo "prepare: fallocate did not work here: dd allocates as it writes"
    step "writing it whole with zeros, so that $FST takes all of it as written (minutes)"
    do_ dd if=/dev/zero of="$FILE" bs=16M count=$((BYTES / 16777216)) conv=notrunc,fsync iflag=fullblock status=progress
    do_ sync -f "$FILE"
fi

# ---- the map, devios.efi, the start from memory
step "the map: $ESP/EFI/DeviOS/devios.map"
do_ mkdir -p "$ESP/EFI/DeviOS"
do_ "$IMGMAP" make "$FILE" "$ESP/EFI/DeviOS/devios.map"
do_ "$IMGMAP" check "$ESP/EFI/DeviOS/devios.map"
if [ "$FST" = ext4 ] && [ $MAPONLY = 0 ]; then
    step "the file immutable in the Linux (chattr +i): not removed or moved by mistake"
    do_ chattr +i "$FILE"
fi
put() {                                                     # a file of ours into EFI/DeviOS/, compared afterwards
    [ -n "$1" ] || return 0
    step "copying $1 to $ESP/EFI/DeviOS/$2"
    do_ cp "$1" "$ESP/EFI/DeviOS/$2.new"
    do_ sync -f "$ESP/EFI/DeviOS/$2.new"
    do_ mv -f "$ESP/EFI/DeviOS/$2.new" "$ESP/EFI/DeviOS/$2"
    [ $DRY = 1 ] || [ "$(sha256sum < "$1")" = "$(sha256sum < "$ESP/EFI/DeviOS/$2")" ] || die "$2 on the EFI partition is not the same as $1"
}
if [ $MAPONLY = 0 ]; then
    RAMSZ=0
    [ -z "$RAM" ] || RAMSZ=$(stat -c %s "$RAM")
    NEED=$(( $(stat -c %s "$EFI") + RAMSZ + (1 << 20) ))
    [ "$(df -B1 --output=avail "$ESP" | tail -1)" -ge "$NEED" ] || die "the EFI partition has no room for $((NEED >> 20)) MiB"
    put "$EFI" devios.efi
    put "$RAM" devios.img
fi

# ---- the firmware entry
ENTRY=$(efibootmgr | sed -n 's/^Boot\([0-9A-Fa-f]\{4\}\)\*\{0,1\} DeviOS[[:space:]].*/\1/p' | head -1)
if [ -n "$ENTRY" ]; then
    echo "the firmware entry DeviOS is there: Boot$ENTRY (left as it is)"
elif [ $MAPONLY = 0 ]; then
    step "the firmware entry DeviOS (not in BootOrder: that stays as it is)"
    do_ efibootmgr --create-only --disk "$EDISK" --part "$EPART" --label DeviOS --loader '\EFI\DeviOS\devios.efi' \
        --unicode 'image=\EFI\DeviOS\devios.map else-ram=\EFI\DeviOS\devios.img'
    ENTRY=$(efibootmgr | sed -n 's/^Boot\([0-9A-Fa-f]\{4\}\)\*\{0,1\} DeviOS[[:space:]].*/\1/p' | head -1)
fi
echo "BootOrder: $(efibootmgr | sed -n 's/^BootOrder: //p')"
[ $MAPONLY = 1 ] || cat <<EOF
Next: efibootmgr --bootnext ${ENTRY:-XXXX}, restart.  devios.efi finds no DeviOS in the file yet and starts from memory; there, as root:
  dvsys modload /usr/share/devios/installer/lib/modules/*/install.ko
  dv-install --hand                      (lists the image as 'DeviOS image|img-...'; Windows' drive is not offered)
  dv-install --hand --also /usr/share/devios/installer --drive 'DeviOS image|img-...'   then ERASE
Restart, again with --bootnext: DeviOS starts from its file.
EOF
