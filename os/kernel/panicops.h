/* panicops.h -- the panic screen is an add-on of the core's own
 * image, panic.ko (panic_mod.c): the owner's drawing, its fonts, the layout,
 * and the start's half of the crash reports (crashrec_boot.c).
 *
 * THE CORE KEEPS (panic.c): stopping the machine, the report in the log, the
 * saved crash report, the restart, and the same facts as plain text on the
 * screen (textscr.c).  The plain text shows when panic.ko is not loaded, says
 * it cannot draw, or faults while it draws: every step of a panic runs once,
 * and a fault in one goes on with the next (panic.c: go_on). */
#ifndef PANICOPS_H
#define PANICOPS_H
#include <stdint.h>
#include <stddef.h>

struct panic_info {
    const char *what;                   /* what happened, one line */
    int         vec;                    /* the CPU exception, or < 0: -1 panic(), -2 and -3 the watchdog */
    const char *vshort, *vname;         /* "#PF", "page fault" */
    const char *sentence;               /* the exception in plain words */
    int         have_regs;
    const char *where, *addr, *err;     /* rip as a name; what cr2 is; the error code's meaning ("": none) */
    uint64_t    cr2, up_ms;
    int         cpu, ncpus;
    const char *task;
    const uint64_t *pcs;                /* the backtrace */
    int         npcs;
    const char (*tail)[160];            /* the last log lines before it */
    int         ntail;
    int         secs, hold;             /* the restart comes in secs s, or not at all */
    void      (*name)(uint64_t addr, char *buf, size_t cap);
};

/* screen and bottom run in the panic: interrupts off, the other CPUs halted, no heap, no locks, any CPU */
struct panic_ops {
    uint32_t size;                                  /* sizeof (struct panic_ops) */
    int  (*screen)(const struct panic_info *pi);    /* draw it; 0: it cannot (no frame buffer) */
    void (*bottom)(int secs, int hold);             /* its last line again, each second */
    void (*boot)(void);                             /* once, after the root is mounted: crashrec_boot.c */
};

struct module;
int panic_ops_register(struct module *self, const struct panic_ops *o);    /* dropped when the module goes */

/* textscr.c: plain text straight into the frame buffer in the core's own font; no heap, no locks */
int  textscr_begin(void);                       /* an empty screen; 0: no usable frame buffer */
void textscr(const char *s, uint32_t colour);   /* the next line(s), wrapped; nothing once the screen is full */
void textscr_last(const char *s);               /* the bottom line, in place */
#define TEXTSCR_HEAD 0xFF5C8Au
#define TEXTSCR_TEXT 0xF2ECFFu
#define TEXTSCR_DIM  0xB8AECBu

#endif
