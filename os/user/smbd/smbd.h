/* smbd.h -- dv-smbd, DeviOS's own SMB2/3 file server: guest only, read only (docs/smbd.md).
 * Written here from Microsoft's open specifications MS-SMB2, MS-NLMP and MS-SPNG; no code of another project is in it.
 *
 *   smbd_main.c   the command (serve, boot, status, check), the configuration (/etc/devios/shares), the listener and its workers
 *   smbd_proto.c  one connection: the SMB2 messages, compounds, credits, sessions, trees, open files
 *   smbd_auth.c   the sign-in: NTLMSSP as anonymous or guest, with or without SPNEGO around it
 *   smbd_fs.c     the files: every path resolved under the share's root (no "..", no symlink out of it), stat, listings
 *
 * The kernel log gets counts only: never a share's name, a path, a file name or an address (it goes to the PC). */
#ifndef SMBD_H
#define SMBD_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"

#define SMBD_CONF     "/etc/devios/shares"
#define SMBD_STATE    "/run/dv-smbd.state"
#define SMBD_PIDFILE  "/run/dv-smbd.pid"
#define SMBD_EXE      "/usr/bin/dv-smbd"
#define SMBD_PORT     445
#define SMBD_SHARES   32
#define SMBD_ALLOWS   32
#define SMBD_CONNS    64                             /* connections at once; one more is closed at once */
#define SMBD_MAXREAD  (4u << 20)                     /* the largest READ (Linux's cifs asks 4 MB, Windows 1 MB, ours 1 MB) */
#define SMBD_MAXTRANS (1u << 20)                     /* the largest listing or information answer */
#define SMBD_MAXWRITE 65536                          /* said in NEGOTIATE; every WRITE is refused anyway */
#define SMBD_INBUF    (128u << 10)                   /* one request (or compound); longer ones are read past */
#define SMBD_OUTBUF   (SMBD_MAXREAD + 65536)
#define SMBD_FILES    1024                           /* open files and folders per connection */
#define SMBD_SESSIONS 16
#define SMBD_TREES    64
#define SMBD_IDLE_MS  (2u * 3600 * 1000)             /* a connection with nothing for two hours goes */

/* ------------------------------------------------------------ Linux system calls (DeviOS's Linux layer) */
#define NR_pread64     17
#define NR_open        2
#define NR_stat        4
#define NR_fstat       5
#define NR_lstat       6
#define NR_dup2        33
#define NR_socket      41
#define NR_accept      43
#define NR_shutdown    48
#define NR_bind        49
#define NR_listen      50
#define NR_getsockname 51
#define NR_setsockopt  54
#define NR_fork        57
#define NR_execve      59
#define NR_wait4       61
#define NR_kill        62
#define NR_readlink    89
#define NR_getppid     110
#define NR_setsid      112
#define NR_statfs      137
#define NR_getdents64  217
#define O_RDONLY_      0
#define O_DIRECTORY_   0200000
#define O_NOFOLLOW_    0400000
#define O_CLOEXEC_     02000000

struct lstat_ {                                      /* Linux's struct stat on x86-64 */
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks, atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns, spare[3];
};
struct lstatfs_ { int64_t type, bsize, blocks, bfree, bavail, files, ffree, fsid, namelen, frsize, flags, spare[4]; };

/* ------------------------------------------------------------ the configuration */
struct allow { uint32_t net, mask; };                /* a.b.c.d as a << 24 | ... */
struct share {
    char name[81];
    char root[VFS_PATH_MAX];                         /* the real path: no symlink in it, no trailing '/' (but "/" itself is refused) */
    char conf[VFS_PATH_MAX];                         /* as the file says it: a folder that is not there yet is looked at again */
    volatile int ready;                              /* root is set: the folder was there */
    struct allow allow[SMBD_ALLOWS];
    int nallow;
    uint32_t serial;                                 /* the volume's serial number: from the name */
    volatile uint64_t bytes;                         /* served, for `dv-smbd status` */
    volatile uint32_t opens, trees;
};
struct config {
    struct share sh[SMBD_SHARES];
    int nsh;
    struct allow allow[SMBD_ALLOWS];
    int nallow;                                      /* 0: the private ranges and loopback (10/8, 172.16/12, 192.168/16, 169.254/16, 127/8) */
};
/* parse FILE into c: 0, or the number of bad lines (each told on fd err when err >= 0) */
int  smbd_conf_load(const char *file, struct config *c, int err);
int  smbd_allowed(const struct allow *a, int n, uint32_t ip);    /* n == 0: the private ranges */

/* ------------------------------------------------------------ the counters (smbd_main.c) */
struct counters { volatile uint32_t conns, sessions, refused, denied, total_conns, total_sessions; volatile uint64_t bytes; };
extern struct counters smbd_cnt;
#define CNT_ADD(x, n) __atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED)

/* ------------------------------------------------------------ a connection (smbd_proto.c) */
void smbd_proto_init(void);
void smbd_serve_conn(int fd, uint32_t ip, struct config *cfg);

/* ------------------------------------------------------------ the sign-in (smbd_auth.c) */
/* the security buffer of NEGOTIATE's answer (SPNEGO's NegTokenInit naming NTLMSSP): its length */
size_t smbd_spnego_hint(uint8_t *out);
/* one SESSION_SETUP's security buffer: 1 more to come (the answer in out, *olen), 0 done (*anon: no user name), -1 refused */
int smbd_auth_step(const uint8_t *in, size_t ilen, uint8_t *out, size_t cap, size_t *olen, int *spnego, int *anon, const uint8_t challenge[8]);

/* ------------------------------------------------------------ the files (smbd_fs.c) */
struct fsinfo {                                      /* what the answers need of a file or a folder */
    uint64_t ino, size, alloc, nlink;
    uint64_t ctime, atime, mtime, chtime;            /* FILETIME: 100 ns since 1601 */
    uint32_t attrs;                                  /* FILE_ATTRIBUTE_* */
    int dir;
};
#define FA_READONLY  0x01u
#define FA_DIRECTORY 0x10u
/* an SMB path (UTF-16LE, '\' between the parts, n bytes) as UTF-8 with '/' : 0, or an NT status */
uint32_t smbd_path_utf8(const uint8_t *p, size_t n, char *out, size_t cap);
/* the real path of REL (UTF-8, '/' between) under the share's root, symlinks resolved and kept inside it: 0 or an NT status */
uint32_t smbd_resolve(const struct share *s, const char *rel, char *real);
int  smbd_stat_fd(int fd, struct fsinfo *fi);                   /* 0 or -errno; a file that is neither plain nor a folder: -EPERM */
int  smbd_stat_path(const char *real, struct fsinfo *fi);
uint32_t smbd_status_of(long err);                              /* -errno as an NT status */
size_t smbd_utf16(uint8_t *o, size_t cap, const char *s);       /* UTF-8 as UTF-16LE: the bytes (0 when it does not fit or is not UTF-8) */
int  smbd_match(const char *pat, const char *name);             /* '*', '?' and DOS's '<' '>' '"'; ASCII case ignored */
/* a folder's names, read at once (open, then every QUERY_DIRECTORY with RESTART reads them again) */
struct dirlist { char *buf; uint32_t *off; uint32_t n, cap, bytes, bcap, pos; };
int  smbd_dir_read(int fd, struct dirlist *d);                  /* 0 or -errno; "." and ".." first */
void smbd_dir_free(struct dirlist *d);
/* the entry NAME of the folder REAL (a real path under s): 0 and its info, or nonzero to leave it out (escapes, dangles, not plain) */
int  smbd_dir_entry(const struct share *s, const char *real, const char *name, struct fsinfo *fi);

static inline uint64_t ft_of(int64_t sec, int64_t ns) { return sec > -11644473600LL ? (uint64_t)(sec + 11644473600LL) * 10000000u + (uint64_t)ns / 100 : 0; }
#endif
