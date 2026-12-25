/* netsys.h -- the ring-3 daemons' own system calls (netd_sys.c),
 * beside the kernel API names it implements (klog, clock_ms, net_socket ...) */
#ifndef NETSYS_H
#define NETSYS_H
#include <stdint.h>
#include <stddef.h>
void    netsys_log_to(int fd, uint32_t op);   /* klog: one record of op (u32 level + text) on fd */
int64_t netsys_real_us(void);                 /* the wall clock, UNIX microseconds */
int     netsys_write_file(const char *path, const void *data, size_t len, int mode);
int     netsys_send(int fd, uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen);
#endif
