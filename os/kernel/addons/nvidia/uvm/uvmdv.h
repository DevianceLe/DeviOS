/* uvmdv.h -- between lx.c (our small "Linux" for UVM) and uvmdv.c (DeviOS): plain types only, since both sides have their
 * own meaning for many names. */
#ifndef UVMDV_H
#define UVMDV_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/* uvmdv.c: DeviOS */
void *dv_alloc(size_t n);                               /* not cleared; any size, in a row */
void dv_free(void *p);
uint64_t dv_pages(uint64_t n);                          /* cleared pages in a row, 0: none */
void dv_page_get(uint64_t pa);
void dv_page_put(uint64_t pa);
int  dv_page_count(uint64_t pa);
uint64_t dv_mem_pages(void);
int  dv_in(void *d, uint64_t user, size_t n);           /* the calling program's memory; 0 or -errno */
int  dv_out(uint64_t user, const void *s, size_t n);
int  dv_self(void);                                     /* the task's number */
uint32_t dv_mm(void **mm);                              /* the calling program's memory: id and address, 0: none */
int  dv_mm_lives(uint32_t id, void *mm);
int  dv_pid(void);
const char *dv_name(void);
int  dv_dying(void);
/* takes pages out of a program's memory, but only where they are still ours; the addresses stay taken.  How many. */
long dv_take_out(uint32_t id, void *mm, uint64_t addr, uint64_t n, const uint64_t *pa);
int  dv_all_ours(uint32_t id, void *mm, uint64_t addr, uint64_t n, const uint64_t *pa);     /* each of them is still there */
uint64_t dv_ns(void);
void dv_delay(unsigned long us);
void dv_log(int level, const char *line);
int  dv_vsnprintf(char *b, size_t n, const char *f, va_list a);
void dv_random(void *b, size_t n);
int  dv_node(int on);                                   /* /dev/nvidia-uvm */
void *dv_file(int fd);                                  /* lx's file behind a number of the calling program, 0: not ours */
int  dv_later(void **t, void (*fn)(void *), void *arg, unsigned ms);    /* once, in a task of ours */
int  dv_later_off(void **t);
struct dv_pci { const void *d; unsigned bus, devfn, vendor, device; uint64_t bar[3], len[3]; };

/* lx.c: what uvmdv.c calls, always inside nv_enter_for */
int  lx_start(void);                                    /* UVM's module_init */
void lx_stop(void);
void *lx_open(int *err);
void lx_close(void *f);
long lx_ioctl(void *f, uint32_t req, uint64_t arg);
int  lx_mmap(void *f, uint64_t addr, uint64_t len, int prot, uint64_t **pages);  /* pages: dv_alloc'ed, one address each */
const void *lx_card(const struct dv_pci *p);
void lx_files_gone(void);                               /* no file is open: the programs' records go */
struct lx_held { long blocks, bytes, pages, pages_peak, programs, maps, put_in, taken_out, not_ours, tasks; };
extern struct lx_held lx_held;
#endif
