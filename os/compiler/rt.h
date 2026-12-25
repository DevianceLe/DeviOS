/* rt.h -- the runtime API for the OS's toolchain programs.
 *
 * A toolchain program (cc's driver, as, ld, the build helpers) is written
 * against this header and nothing else from the outside world:
 *   - in DeviOS it is compiler/runtime.c, the only file that knows the
 *     system-call ABI underneath (the Linux syscalls, -DRT_ABI_LINUX,
 *     static ELF64 programs; the old int 0x80 variant is kept beside it);
 *   - on the PC it is compiler/rt_host.c, over the C library.
 * The program defines main(argc, argv); the runtime calls it, with every
 * "@file" argument replaced by the words of that file (response files: the OS
 * passes at most 64 arguments today), and exits with its return value.
 *
 * Plain C on purpose (no <stddef.h>, no varargs definitions). */
#ifndef RT_H
#define RT_H

#define RT_O_RDONLY 0          /* read */
#define RT_O_WRITE  1          /* write: create, or truncate an existing file */
#define RT_O_APPEND 2          /* write at the end: create if missing */

int   main(int argc, char **argv);

int   rt_open(const char *path, int how);                   /* fd >= 0, or < 0 */
long  rt_read(int fd, void *buf, unsigned long n);           /* bytes, 0 at the end, < 0 error */
long  rt_write(int fd, const void *buf, unsigned long n);    /* fd 1 stdout, 2 stderr */
int   rt_close(int fd);
long  rt_file_size(const char *path);                        /* < 0 if missing */
int   rt_unlink(const char *path);                           /* 0, or < 0 */
void *rt_alloc(unsigned long n);                             /* zeroed, 16-aligned; 0 if no memory */
void  rt_free(void *p);                                      /* may do nothing */
void  rt_exit(int code);                                     /* never returns */

/* conveniences */
void  rt_puts(int fd, const char *s);                        /* rt_write(fd, s, strlen(s)) */
void  rt_putnum(int fd, long v);                             /* decimal */
unsigned long rt_strlen(const char *s);
void *rt_memcpy(void *d, const void *s, unsigned long n);
void *rt_memset(void *d, int c, unsigned long n);
int   rt_memcmp(const void *a, const void *b, unsigned long n);
int   rt_strcmp(const char *a, const char *b);
/* a whole file into a fresh buffer with a NUL after it: 0, or < 0 */
int   rt_read_all(const char *path, char **data, unsigned long *len);
/* buf to a file (created or truncated): 0, or < 0 */
int   rt_write_all(const char *path, const void *buf, unsigned long len);

/* files, directories and
 * links.  Errors are -errno (-2 missing, -17 exists, -20 not a directory).
 * The RT_ABI_LINUX branch of runtime.c makes the system calls (open, mkdir,
 * chmod, symlink, link, lstat, utimes, readlink, getdents64); the flat
 * (int 0x80) branch returns -1 for all but rt_open_mode. */
#define RT_O_NEW    3          /* write a new file: -17 if the path exists (even as a dangling symlink) */
#define RT_S_IFMT   0170000
#define RT_S_IFDIR  0040000
#define RT_S_IFREG  0100000
#define RT_S_IFLNK  0120000
struct rt_stat { unsigned int mode; long size; long mtime; };   /* mode: type and permission bits */
int   rt_open_mode(const char *path, int how, long mode);    /* rt_open with the new file's mode (umask applies) */
int   rt_mkdir(const char *path, int mode);                  /* 0, or < 0 */
int   rt_chmod(const char *path, int mode);
int   rt_symlink(const char *target, const char *path);      /* path -> target */
int   rt_link(const char *target, const char *path);         /* a hard link: path is target */
int   rt_lstat(const char *path, struct rt_stat *st);        /* a symlink itself, not what it points to */
int   rt_set_mtime(const char *path, long secs);             /* follows a symlink */
long  rt_readlink(const char *path, char *buf, unsigned long cap);  /* length (NUL added when it fits), or < 0 */
/* the names in a directory but . and .., each NUL-terminated, into buf:
 * the bytes used, or < 0 (-34 when they do not fit in cap) */
long  rt_dir_names(const char *path, char *buf, unsigned long cap);

/* run the program argv[0] (a path) with
 * argv and this program's environment, and wait: its exit status (128 + signal),
 * or < 0 if it could not be started (-38 in the flat variant) */
int   rt_run(char *const *argv);
int   rt_getpid(void);

#endif /* RT_H */
