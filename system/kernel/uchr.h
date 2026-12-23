/* uchr.h -- character devices served by a ring-3
 * program (the kernel's pass-through, kernel/uchr.c).
 *
 * WHY.  A device whose logic does not need kernel space (the ALSA card Linux
 * programs play through, /dev/snd/dvsnd) is served by a daemon: the kernel
 * only carries each open, ioctl and close of the node to the daemon and its
 * answer back, maps buffers both sides share, and reports readiness the
 * daemon set.  Like Linux's CUSE, minus read/write (no user needs them).
 *
 * THE SERVER opens /dev/uchr and creates nodes (UCHR_CREATE, paths under
 * /dev/ only).  A node outlives its server: when the server's file closes,
 * the files open on its nodes fail with -ENODEV (poll: POLLERR|POLLHUP),
 * their requests in flight end with -ENODEV, and a new open is refused
 * (-ENODEV) until a server creates the same path again (a restarted daemon
 * takes its nodes back).  Nothing ever waits for a dead server.
 *
 * REQUESTS.  read() on the server's file gives whole records: struct
 * uchr_msg and `len` bytes after it (8-byte aligned in the stream).  It
 * blocks until one is there, at most UCHR_WAIT ms (default 1000; then
 * -EAGAIN), or not at all with O_NONBLOCK; poll() says POLLIN while any wait.
 *  - UCM_OPEN: a program opens a node (flags, pid).  Answer: result 0 to let
 *    it, or -errno.
 *  - UCM_IOCTL: req and arg are the program's.  The kernel copies the
 *    argument by the request's Linux encoding (_IOC: dir << 30 | size << 16):
 *    any direction: `size` bytes from arg in the record (len 0 when arg is
 *    not a readable pointer: a value, like ALSA's PAUSE); _IOC_READ: the
 *    answer's data is copied back to arg (at most size bytes); no direction:
 *    arg is a value.  At most UCHR_MAXDATA bytes.  A driver that writes an
 *    _IOW argument back (ALSA's WRITEI result) uses UCHR_WRMEM.  While a
 *    request is unanswered the
 *    server may read and write the program's memory (UCHR_RDMEM/WRMEM: a
 *    pointer inside a struct, e.g. ALSA's WRITEI buffer).  A request may be
 *    answered later (a blocking write waits for room): the program waits,
 *    signal-aware; after UCHR_TIMEOUT_S without an answer it gets -ETIMEDOUT.
 *  - UCM_CLOSE: the file closed (no answer).  UCM_CANCEL: the program gave
 *    up on request seq (a signal, the timeout): drop it, no answer.
 * The answer is UCHR_REPLY (fid, seq, result, data).  An answer to a request
 * that is gone is ignored.
 *
 * BUFFERS.  UCHR_SHBUF gives file fid a buffer of kernel pages (zeroed,
 * physically contiguous): the program maps it with mmap(fd, offset 0), the
 * server with mmap(server fd, fid << UCHR_BUF_SHIFT).  A mapping holds its
 * own reference, so either side may close first.  A new SHBUF replaces it.
 *
 * READINESS.  poll() on a program's file returns the mask the server last
 * set (UCHR_POLL; 0 at open).  Files cannot kick: pollers re-check every
 * few ms, as for any device.
 *
 * Markers: "uchr: pid P serves /dev/X", "uchr: server pid P gone (N files
 * cut off)".
 */
#ifndef UCHR_H
#define UCHR_H
#include <stdint.h>

#define UCHR_DEV        "/dev/uchr"
#define UCHR_MAXDATA    2048
#define UCHR_BUF_SHIFT  24
#define UCHR_TIMEOUT_S  10
#define UCHR_NODES      16
#define UCHR_FILES      64

#define UCHR_IOC(dir, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'u' << 8) | (nr))

struct uchr_create { char path[64]; uint32_t mode, rdev; };     /* mode: permission bits (S_IFCHR is added) */
struct uchr_reply  { uint32_t fid, seq; int64_t result; uint64_t data; uint32_t len, pad; };
struct uchr_mem    { uint32_t fid, seq; uint64_t addr, buf, len; };   /* addr: the program's, buf: the server's */
struct uchr_poll   { uint32_t fid, mask; };
struct uchr_buf    { uint32_t fid, pad; uint64_t bytes; };

#define UCHR_CREATE  UCHR_IOC(1, 1, 72)   /* struct uchr_create: the node's number (>= 0), or -errno */
#define UCHR_REPLY   UCHR_IOC(1, 2, 32)   /* struct uchr_reply */
#define UCHR_RDMEM   UCHR_IOC(1, 3, 32)   /* struct uchr_mem: program -> server */
#define UCHR_WRMEM   UCHR_IOC(1, 4, 32)   /* struct uchr_mem: server -> program */
#define UCHR_POLL    UCHR_IOC(1, 5, 8)    /* struct uchr_poll */
#define UCHR_SHBUF   UCHR_IOC(1, 6, 16)   /* struct uchr_buf */
#define UCHR_WAIT    UCHR_IOC(0, 7, 0)    /* arg = ms a read() blocks at most (1..60000) */

#define UCM_OPEN    1
#define UCM_IOCTL   2
#define UCM_CLOSE   3
#define UCM_CANCEL  4
struct uchr_msg {
    uint32_t type, fid, seq, node;   /* node: the number UCHR_CREATE returned */
    uint32_t req, len;               /* len: the data bytes after this record */
    int32_t  pid, flags;             /* the program; its open flags (O_NONBLOCK ...) */
    uint64_t arg;
};

void uchr_init(void);

#endif /* UCHR_H */
