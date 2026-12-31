# Serving shares: dv-smbd (package smb-share)

DeviOS can mount other computers' SMB shares ([netmount.md](netmount.md): smbfs.ko, `/etc/devios/netmounts`). **dv-smbd** is the
other way round: DeviOS's own SMB2/3 server, so that other computers can read this computer's folders. Read only, guests only,
no password stored anywhere. Written from Microsoft's open specifications MS-SMB2, MS-NLMP and MS-SPNG; no code of another
project is in it. A ring-3 program in C; nothing in the kernel is needed for it.

| What | Where |
|---|---|
| The program | `/usr/bin/dv-smbd` (`user/smbd/`: `smbd_main.c` the command, the file, the listener and its workers; `smbd_proto.c` the SMB2 messages; `smbd_auth.c` the sign-in; `smbd_fs.c` paths, attributes, listings; `smbd.h` says which is which); `mk/smbd.mk`, build.dv's step `smbd` |
| The package | `smb-share` (section "On request": only where `/etc/devios/offers` names it), depends on core and mod-net |
| The boot job | `/usr/share/devios/boot-jobs.d/smbd`: `dv-smbd boot` |
| The settings | `/etc/devios/shares` (no package brings it, like netmounts); without it nothing is served and nothing listens |
| Its state | `/run/dv-smbd.state` (the server, every 2 s), `/run/dv-smbd.pid` (the boot job) |

## /etc/devios/shares

One share per line, `#` for comments:

```
# who may connect at all (addresses, or a.b.c.0/24 ...); without this line: 10/8, 172.16/12, 192.168/16, 169.254/16 and 127/8
ALLOW=192.0.2.0/24
music        /mnt/data/music
photos       /mnt/data/photos
private      /srv/shared ALLOW=192.0.2.55,192.0.2.60
```

- **NAME** letters, digits, `- _ . $`, up to 80, each once, not `IPC$`; clients find it case-insensitively (`\\HOST\Music` is `music`).
- **The folder**: an absolute path; symlinks in it are resolved once (the share's root is the real path). Refused (`dv-smbd check` says
  why): `/` and the system's own folders (`/etc /root /proc /sys /dev /run /boot /usr /var /bin /sbin /lib /lib64 /home /tmp /mnt /media`
  themselves, anything inside `/etc /root /proc /sys /dev /run /boot /var/lib/devios /usr/lib /usr/bin /usr/sbin /usr/share/devios`), and
  a whole home folder (`/home/NAME`: share a folder inside it). A folder that is **not there yet** (a drive mounted later) is served as
  soon as it is: the server looks again every 2 seconds.
- **ALLOW=** on its own line: a client whose address is not on it is refused at the connection (closed at once, counted). After a
  share: only those addresses may use that share (the others get "access denied" at TREE_CONNECT).
- A change of the file is read within 2 seconds: new connections get the new list, open ones keep theirs. The file gone: the server
  ends; the boot job waits for the file.

## The command

```
dv-smbd boot | serve | status | check   [-p PORT] [-b IPV4] [-c SHARES-FILE] [-s STATE-FILE]
```

- `boot` (the boot job): leaves the session, keeps `serve` running while the shares file is there; after an end it starts it again in 5 s
  (10, 20, 40, 60 s while it keeps falling quickly); a server with nothing to serve waits until the file changes. A new
  `/usr/bin/dv-smbd` (an update) takes over at once; when the package goes, the server stops. A second `boot` says "already running".
- `serve`: the server in the foreground; listens on port 445 of every address (`-p`, `-b` for tests: never 445 on a machine that has its
  own server), a worker thread per connection (64 at once; workers are kept for the next connection).
- `status`: `dv-smbd: listening on port 445, 2 connections, 2 sessions, 51234 MB served, 0 refused connections, 0 writes refused`, then a
  line per share (MB served, files opened, connects; "its folder is not there yet"). Status 0 when it listens.
- `check`: reads the file and says what is wrong, line by line; status 1 with a bad line.
- `-c` and `-s` are for tests (another shares file, another state file; the boot job's pid file then goes beside the state file).

## What it serves

- **Direct TCP 445**, SMB2 dialects 2.0.2, 2.1, 3.0, 3.0.2 and 3.1.1 (the highest the client offers; 3.1.1 answers with its preauth
  integrity context, SHA-512; the hash itself is only needed for keys, and a guest session has none). SMB1's multi-protocol NEGOTIATE
  (Windows', old smbclient's first word) is answered with SMB2 "2.??" so the client goes on in SMB2; SMB1 itself is not served.
- **Sign-in**: NTLMSSP raw (Linux's cifs, DeviOS's smbfs) or inside SPNEGO (smbclient, Windows); anonymous (no user name: the session is
  marked IS_NULL) or any user name with any password (marked IS_GUEST). Nothing is checked, nothing kept, nothing logged; no session
  has a key, so nothing is signed or sealed and no client expects it. A Kerberos-first SPNEGO is asked for NTLMSSP instead.
- **TREE_CONNECT** to a share of the file, and `IPC$` (accepted, but it has no pipes: share listing over srvsvc is not served).
- **CREATE** of what exists, for reading: dispositions OPEN, and OPEN_IF when the name is there. CREATE's contexts (durable handles,
  leases, maximal access) are passed over; no oplocks are given.
- **READ** up to 4 MB per request (MaxReadSize 4 MB, Linux's cifs asks 4 MB, Windows 1 MB, DeviOS's smbfs 1 MB), multi-credit, credits
  granted as asked up to 2048 outstanding. A READ alone in its frame goes out by `sendfile` straight from the file to the socket.
- **QUERY_DIRECTORY**: FileDirectoryInformation, FileFullDirectoryInformation, FileBothDirectoryInformation, FileNamesInformation,
  FileIdBothDirectoryInformation, FileIdFullDirectoryInformation; patterns with `*` `?` and DOS's `<` `>` `"`; RESTART, REOPEN, single
  entry; `.` and `..` first. Hidden files (dot files) are shown as they are.
- **QUERY_INFO**: files Basic, Standard, Internal, Ea, Access, Name, Position, Mode, Alignment, All, AlternateName (the name itself),
  Stream (`::$DATA`), Compression, NetworkOpen, AttributeTag, NormalizedName; the volume Volume (the share's name as its label), Size,
  Device (a read-only disk), Attribute ("NTFS", case-sensitive, read-only volume), FullSize, SectorSize; a security descriptor (Everyone
  may read) for Windows' Properties and smbclient's allinfo.
- **CLOSE** (with its attributes when asked), **ECHO**, **LOGOFF**, **TREE_DISCONNECT**, **CANCEL** (no answer, nothing waits),
  **IOCTL** FSCTL_VALIDATE_NEGOTIATE_INFO for 3.0 and 3.0.2 (a NEGOTIATE that was changed on the way ends the connection); DFS
  referrals: "no DFS here".
- **Compounds** (Linux's cifs sends CREATE + QUERY_INFO + CLOSE as one): related requests take the file id of the CREATE before them, a
  failed one makes the rest fail with its status; answers 8-aligned in one frame.
- **Files**: times from the file (creation time: the older of change and modification time, Linux keeps none here), sizes, the file's
  inode as its id; a file has the attribute READONLY, a folder DIRECTORY.

## What it refuses

- **Every change**: WRITE, SET_INFO (rename, delete, attributes, times, size), FLUSH, an FSCTL that writes, and CREATE with any write
  or delete access, DELETE_ON_CLOSE, or a disposition that would make or replace something: `STATUS_ACCESS_DENIED`, counted ("writes
  refused").
- **Paths**: every name is resolved by the server's own walk under the share's root, symlinks included: a `.` or `..` part is refused
  (`OBJECT_NAME_INVALID`); a symlink is followed only when the real path stays inside the share (a link out of it, absolute or relative,
  at the end or in the middle: `ACCESS_DENIED`, and listings leave it out); what is opened is the real path with O_NOFOLLOW; only plain
  files and folders (a fifo or a device is never opened, listings leave them out). Streams other than the file's own data
  (`name::$DATA`) are not there.
- LOCK, CHANGE_NOTIFY, OPLOCK_BREAK and whatever else comes: `STATUS_NOT_SUPPORTED`; an encrypted (0xFD) or broken frame ends the
  connection. Never a crash: thousands of half-right requests were sent to it in a test.
- An address the ALLOW= line leaves out: the connection is closed at once.

## The log

Counts only, as smbfs.ko's: "smbd: listening on port 445, 2 shares (2 there now)", "smbd: a guest session (dialect 311), 3 at once",
"smbd: a connection ended (51234 MB read)", "smbd: refused a connection from an address that is not allowed (4 so far)", "smbd: the shares
file was read again: 2 shares, 0 bad lines", "smbd: share 2 of 2 is there now". Never a share's name, a path, a file name, a user name or
an address. The state file and `dv-smbd status` name the shares (they stay on this computer).

## Clients

- **DeviOS** (smbfs.ko, [netmount.md](netmount.md)): `//ADDRESS/music  /mnt/music  smb  guest,ro` in `/etc/devios/netmounts`
  (ADDRESS: the computer that serves). Tested.
- **Samba's smbclient** (Alpine's 4.23): tested, every dialect, anonymous (`-N`) and a named user as guest.
- **Linux's cifs**: `mount -t cifs //ADDRESS/music /mnt/music -o guest,ro` should work (raw NTLMSSP, compounds, 4 MB reads are
  what it sends); not tried yet.
- **Windows 10/11**: Windows 11 (and Windows 10 Enterprise/Education, Server 2019 on) **refuse guest sign-ins by default** ("You can't
  access this shared folder because your organization's security policies block unauthenticated guest access"), and Windows 11 24H2
  also requires signing, which a guest session cannot do. Only with "Enable insecure guest logons" (Group Policy, Lanman Workstation) and
  signing not required would Windows read these shares; not tried. Browsing `\\HOST` lists no shares (no srvsvc): open `\\HOST\music`.

## Throughput

A 3 GiB file of a share, server and client on the same computer (loopback): Alpine's smbclient to /dev/null 480 to 610 MB/s over several
runs (SMB 3.1.1, 4 MB reads by sendfile; 330 MB/s with pread and send before sendfile went in); three smbclients at once 780 to 830 MB/s
together. For comparison on the same computer: `dd` of the file 1.4 GB/s, one TCP stream over loopback 1.1 GB/s, sendfile into loopback
740 MB/s. Between computers the network and the other side's client decide. Over a home network, DeviOS's smbfs read a 2 GB file from
dv-smbd at 135 MB/s.

## Not done

- No users, passwords, signing, encryption, Kerberos; no writing of any kind. No oplocks, leases, durable handles, change notification,
  byte-range locks, DFS, multichannel, RDMA, compression, SMB1, NetBIOS (port 139, names, browsing), share listing (srvsvc over IPC$).
- Names are case-sensitive, as on the disk (Linux and smbclient ask the exact name; Windows may not find a file it asks in another case).
  No 8.3 short names.
- Not tried with Linux's cifs or with Windows.
