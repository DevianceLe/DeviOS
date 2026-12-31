/* fence.h -- the fence around an app that nobody has read (DeviBuilder's apps, their builds).
 *
 * A process walks in by itself (DVF_ENTER) and never gets out; every process it starts is born inside.  The fence
 * stands in linux.ko (kernel/addons/linux/ux_fence.c; the rules and the ways out it closes: docs/fence.md).
 *
 * STARTING AN APP
 *     struct dvf_policy p;
 *     memset(&p, 0, sizeof p);
 *     p.size = sizeof p;
 *     p.flags = DVFP_WAYLAND | DVFP_SOUND | DVFP_RO_PROJECT;
 *     strlcpy(p.project, "/var/lib/appkit/apps/my-timer", sizeof p.project);          ... data, tmp, exec
 *     p.report_fd = -1;                                                                0 would be a file!
 *     long e = dv_fence(DVF_ENTER, &p);
 *     if (e) { say one plain sentence; exit; }                                         never start it without
 *     execve(app);                                                                     same pid, inside the fence
 *
 *  - Between ENTER and execve the caller is inside already: open what it needs before (and the program it starts
 *    must be an ELF file of the project or in exec[]).
 *  - Folders: absolute paths of folders that exist; links in them are followed once, at ENTER.  Not "/", not a home
 *    folder itself, nothing of the system's.  Make data and tmp before ENTER.  An app gets DVFP_RO_PROJECT (its
 *    sources and .builds are not its business); only a build writes in the project.
 *  - /tmp is the policy's tmp folder inside: the app says /tmp/x and gets TMP/x.  Without one there is no /tmp.
 *  - The app starts in the folder the caller is in, if that is one of its own, else in project (or data, or tmp).
 *  - Open files: 0, 1 and 2 stay, and must be /dev/null, a pipe, /dev/applog, /dev/wlapplog or (DVFP_TTY) a terminal,
 *    else ENTER says -EBADF.  Every other one gets close-on-exec.  To give the app one more (a pipe that says what to click),
 *    take that flag off again with fcntl(fd, F_SETFD, 0) after ENTER.
 *  - The environment goes with execve as always: hand over a short list of your own, not everything you have.
 *  - When the process that called ENTER ends, everything it started ends with it.  waitpid tells when that is; the end
 *    of the report pipe is no sign (a linux.ko without the fence that comes in between never closes it).
 *
 * ENTER's answers: 0 inside; -ENOSYS this linux.ko has no fence; -EAGAIN a linux.ko without the fence was replaced by this
 * one less than 90 s ago and may still come back, or linux.ko crashed less than 3.5 minutes ago with an app inside: try
 * again later; -EBUSY the caller has more than one thread or its memory is another process's too (a vfork child: use
 * fork); -EPERM inside already; -EINVAL size, a flag, a path or a number is wrong; -ENOENT, -ENOTDIR a folder of the
 * policy; -EBADF see above, or report_fd is not a pipe's writing end; -ENOMEM.
 *
 * A NEW linux.ko under a running app: the app is held for a few milliseconds and goes on.  It ends (SIGKILL) when
 * the new one has no fence, and when linux.ko crashes.
 *
 * WHAT THE APP MAY DO: read /usr, /lib and the few files of /etc a program needs (fonts, certificates, time zone,
 * ui.conf, clock.conf; not passwd); read and write its folders; start ELF files of the project and exec[]; memory,
 * threads and disk up to the caps (memory: all that is mapped, 8 MB of stack for each process too); send signals to its
 * own processes, see only them in /proc.  What is different for it from any other program:
 *  - no links: symlink and link fail, a link that lies there leads only where the app may go;
 *  - a folder cannot be renamed (-EXDEV; mv and Python's shutil.move copy it then), a file can;
 *  - no /dev/shm (memfd_create works), no process can be stopped (SIGSTOP);
 *  - no sendfile (-EINVAL), preadv2, pwritev2 (-ENOSYS): programs read and write then.  One call reads or writes 64 MB at
 *    most and says how much;
 *  - at most 32 pipes and sockets in each process, 64 sockets in the app, 24 of them for the internet (32 for all apps
 *    together; -ENOBUFS when the computer has too many connections as it is), 1024 files watched by epoll, 8 GB of
 *    addresses, used or not, and 8000 areas of memory in each process;
 *  - connect may say -EINTR while a new linux.ko comes in (the connection goes on: poll);
 *  - what it is not told: a file outside "may not be looked at" (-EACCES), whether it exists or not.
 *  - Point DV_STATE_DIR at the data folder, or a dvui program cannot keep its state (it says nothing and goes on).
 *  - DVFP_WAYLAND: connect to the socket of a process that called DVF_WATCH (dv-compositor), to no other.
 *    Open files go to that one only (no sockets, no epoll), and a memory file that comes from it can be read, not written.
 *  - DVFP_NET: the internet (TCP and UDP to public addresses, DNS at the resolvers of /etc/resolv.conf).  Never
 *    this computer, the home network, a port of its own.  Without it no internet socket can be made.
 *  - DVFP_SOUND: sound goes through /dev/snd/dvsnd (dv-sound serves it; devsnd.h, libdvsys' sound_play_event uses it),
 *    never through a socket, dvhw, dvctl or the ALSA card.  Open there: SNDIO_INFO, STREAM (and its mmap), WRITE, POS,
 *    STOP, FLAGS, EVENT.  Refused: SNDIO_SET (the volume and the mute are the owner's).  No microphone.
 *  - DVFP_TTY: its own terminal, /dev/tty: read, write, its modes and size.  Not: typing into it (TIOCSTI), taking it
 *    over, changing who is in front.
 *
 * REPORTS: with report_fd one line for each new thing that was refused, at most 40, each at most 240 bytes and whole:
 *     refused open /etc/passwd         refused write /usr/x          refused start /bin/sh
 *     refused connect 192.168.1.1 port 80   refused internet         refused signal 1 (the process it aimed at)
 *     refused device request 5412      refused system call 165       refused memory over 512 MB
 *     refused more than 48 threads     refused files over 256 MB     refused more (the last line)
 *     refused listen /tmp/x            refused listen port 80        refused passing an open file
 *     refused memory over 8192 MB of addresses
 * The names in them come from the app: text of a stranger, not of the system.  A reader that is slow or gone holds up
 * nothing; lines are lost then.  The app cannot reach the pipe.  Not reported: a mere look at a file (stat, access), and /proc.
 *
 * DVFP_GPU (with DVFP_BIG): the render nodes /dev/dri/renderD128..135 (never /dev/dri/cardN), the list of /dev/dri, what
 *    /sys/dev/char/226:N says of the card (libdrm, Mesa), the render-safe DRM requests (no GEM names, no mode setting) and the
 *    driver's own (the driver judges those: each file has its own GPU memory space), its dma-bufs (DMA_BUF and sync_file
 *    requests, mapping them) and passing them to the desktop.  The cards' half: kernel/gpudri.h.
 *
 * THE COMPOSITOR: DVF_WATCH at start (again after each exec), then for each client DVF_ASK(the pid of SO_PEERCRED).  For a
 * client from inside that is the pid of the process that called ENTER, whichever process of the app connected. */
#ifndef DV_FENCE_H
#define DV_FENCE_H
#include <stdint.h>

#define DV_SYS_FENCE 0x4C60                      /* outside Linux's numbers; an older linux.ko answers -ENOSYS */
enum { DVF_ENTER = 1,                            /* (const struct dvf_policy *): fences the caller in, for ever; single thread, once; 0 or -errno */
       DVF_ASK   = 2,                            /* (pid): 1 fenced or gone, 0 not */
       DVF_WATCH = 3,                            /* I ask DVF_ASK about each of my clients: fenced programs may connect to the sockets I listen on */
       DVF_WHO   = 4 };                          /* (pid): the pid of the process that walked in with it, 0 not fenced; an older linux.ko says -EINVAL */
enum { DVFP_NET = 1, DVFP_SOUND = 2, DVFP_TTY = 4, DVFP_RO_PROJECT = 8, DVFP_WAYLAND = 16,
       DVFP_BIG = 32,                            /* a large program from a known maker, of several processes (docs/fence.md, "Large programs"): never for what
                                                  * a model wrote. */
       DVFP_GPU = 64 };                          /* gpu-unified: with DVFP_BIG only (else -EPERM): the cards' render nodes, to draw with Mesa (docs/fence.md, "The graphics card for drawing").  An older linux.ko says -EINVAL: walk in again without it, and draw with the CPU */
struct dvf_policy {
    uint32_t size, flags;
    char project[256], data[256], tmp[256];      /* "" = none; read and write below them */
    char exec[4][128];                           /* programs it may start besides ELF files of the project: /usr/bin/python3; cc, as, ld for a build */
    uint32_t mem_mb, nproc, disk_mb;             /* 0 = the default cap */
    int32_t report_fd;                           /* a pipe: one line for each kind of refusal, "refused open /etc/passwd"; -1 none; 0 is refused: it would be a file */
};

#define DVF_MEM_MB  512                          /* the default caps: memory of all its processes together, */
#define DVF_NPROC   48                           /* its processes and threads, */
#define DVF_DISK_MB 256                          /* and how much its files may grow in one run */

/* with dvsys.h: long dv_fence(DVF_ENTER, &policy), dv_fence(DVF_ASK, pid), dv_fence(DVF_WATCH, 0), dv_fence(DVF_WHO, pid) */
#define dv_fence(op, arg) dv_syscall(DV_SYS_FENCE, (op), (long)(arg), 0, 0, 0, 0)

#endif
