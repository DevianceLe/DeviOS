# Network shares and other volumes (netmount)

DeviOS can show another computer's SMB shares (Windows file sharing, Samba) as folders, read only, and can mount this
computer's other volumes by their UUID at a fixed place. Both are listed in one file, `/etc/devios/netmounts`, and the
command `netmount` mounts them. Read this if you want a share or a second drive to appear in the same folder at every start.

The SMB part has been checked against a real Samba server (SMB 3.1.1) and run on a few computers. The other way round, this computer's folders
for other computers, is **dv-smbd**, DeviOS's own read-only SMB server ([smbd.md](smbd.md)); a netmounts line `//ADDRESS/SHARE /mnt/NAME smb
guest,ro` mounts what it serves.

## Using it

### /etc/devios/netmounts

One mount per line, `#` starts a comment. No package brings this file; you write it.

```
# what                     where        type  options
//192.0.2.10/music         /mnt/music   smb   guest,ro
//nas/photos               /mnt/photos  smb   guest,ro
UUID=1A2B3C4D5E6F7A8B      /mnt/e       auto  ro
UUID=6f1c0b9e-1d2a-4c55-9a77-2b6c1e0f4d31  /mnt/data  auto  ro
```

**A share** (`//HOST/SHARE`):

- HOST is an IPv4 address or a name in `/etc/hosts`. DeviOS knows no NetBIOS names.
- Always read only, signed in as guest (anonymous NTLMSSP, what Samba's `guest ok = yes` accepts).
- The folder is there at once; the server is asked at the first use. A start never waits for a server, and a server that
  is off only makes the folder empty.
- After a restart of the server or of the network, the next use connects again. An hour without use closes the connection
  until the next use.

**A volume of this computer** (`UUID=...`):

- The UUID is NTFS's serial number (16 hex digits, as `blkid` and Windows show it), ext4's or XFS's UUID, or FAT's serial.
- `auto` takes the type found on the volume (`ntfs`, `ext4`, `xfs`, `vfat`) and mounts it like any other volume, which loads
  the add-on of that name when it is installed. A type in the third field overrides it.
- `ro` unless the line says `rw`, and even then only where the add-on and the drive's write gate allow it (for NTFS: the
  volume allowed in Settings > Storage). A refused `rw` is mounted read only. Keep `ro` for drives another system owns.

### The command

`netmount` is in the package `pkg-sys`:

```
netmount [list]          each line and its state: mounted, connected or not, the server does not answer
netmount mount -a        mount everything that is missing
netmount mount TARGET    mount one line
netmount umount TARGET   unmount one (refused while a file is open there)
```

The package `mod-smbfs` (installed by default) brings a boot job, `/usr/share/devios/boot-jobs.d/netmount`, which runs
`netmount watch` after the desktop is up: every 30 seconds it quietly mounts what is missing, so a volume whose add-on loads
later is mounted then. Without the file it ends at once.

`netmount` writes only counts to the log ("netmount: 3 of 4 mounted"): no hosts, shares or folders.

## How it works

### smbfs.ko

`../kernel/addons/net/smbfs.c`, package `mod-smbfs`. The protocol is in `../kernel/addons/net/smb2.c` and `smb2.h`, written
from Microsoft's published MS-SMB2 and MS-NLMP descriptions; no code of another project is in it.

- **Protocol:** direct TCP on port 445. NEGOTIATE offers 2.1, 3.0, 3.0.2 and 3.1.1 with LARGE_MTU (3.1.1's preauth integrity
  context is sent; its hash is needed only for signing keys, which a guest session has none of). SESSION_SETUP with raw
  NTLMSSP, anonymous. TREE_CONNECT, CREATE, READ (up to 1 MB per request, multi-credit, credits asked for in every request),
  QUERY_DIRECTORY (FileDirectoryInformation), QUERY_INFO (free space), CLOSE. Async "pending" answers and oplock breaks are
  passed over. No writing, no signing, no encryption: a share that demands encryption is refused.
- **Files and folders:** a node per name, kept until the unmount. Attributes and listings older than 5 s are asked again.
  Up to 16 files open on the server per mount (the least used one is closed first), one request at a time per mount. A
  request that finds the connection gone connects again and is sent once more. Up to 8 mounts.
- **Control:** `/proc/smbfs` (mode 0600). `netmount` writes `mount IPV4 SHARE TARGET` or `umount TARGET`; reading it gives one
  line per mount: `N TARGET up|idle|unreachable OPEN_FILES MB_READ`.
- **No block device.** The core's `vfs_mount` wants a block device for an add-on's file system, and a share has none. The
  add-on passes the name of the first block device for the call and lets go of it in its mount function (`m->dev = 0`). The
  probe never claims a disk. A later core could allow file systems without a device with one line in `vfs_mount`.
- **The log:** "smbfs: mount N: connected (dialect 311, ...)", "the server does not answer", "connected again", "unmounted (N MB
  read)". Never a host, a share or a file name.

### netmount

`../user/sys/netmount.c` reads `/etc/devios/netmounts` (up to 32 lines), finds each `UUID=` volume among the block devices,
and mounts it through the VFS; for each share it resolves HOST and writes the mount to `/proc/smbfs`.

| File | What it is |
|---|---|
| `../user/sys/netmount.c` | the command and the boot job's `watch` |
| `../kernel/addons/net/smbfs.c` | the file system add-on |
| `../kernel/addons/net/smb2.c`, `smb2.h` | the SMB2/3 protocol |
| `../pkg/mod-smbfs.pkg` | the package and its boot job |

## Limits

- Shares are read only, and only as guest: no user name and password, no Kerberos.
- No signing and no encryption; a server that requires either refuses the connection.
- IPv4 and `/etc/hosts` only; no NetBIOS or mDNS names, no browsing for shares.
- No NFS or WebDAV.
