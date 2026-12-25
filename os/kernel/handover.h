/* handover.h -- the quick core swap (modular
 * contract v1.1, sections 5.5-5.6).
 *
 * The running core loads a new core image, ends the session the way a
 * restart would (layer 4: apps get prepare(core-swap), then end), writes a
 * handover record, stops every other CPU and every device's DMA, and jumps
 * to the new core without the BIOS.  The new core finds the record, keeps the
 * screen as it was (no mode set, no intro), and once its desktop is up brings
 * the session back: the apps and windows (the SESSION record) and
 * every Terminal with its scrollback and directory.
 *
 * Layer 3 (programs keep running) is not built yet: every swap is layer 4.
 *
 * THE CORE INFO BLOCK (DVCI): kernel.bin's header dword at +12 is the offset
 * of `dvci_block` (handover.c) in the image.  The old core reads it in the
 * staged image before it stops anything: no DVCI, or no DVCI_F_SWAP4, means
 * "this core cannot take a swap" and the restart is a BIOS restart.
 *
 * THE RECORD: "DVHAND01", 4 KiB aligned, above 256 MiB, in one piece; the
 * new core's _start gets RDI = its address and RSI = HO_ENTRY_MAGIC.  The
 * new core cuts it out of its memory map before the arenas are made, checks
 * its SHA-256, and copies what it needs.  Sections (type, version):
 *   MEMMAP 1    the E820 map the old core used (24-byte BIOS entries)
 *   BOOTINFO 1  the stage-2 bootinfo block (bootinfo.h), as it was
 *   CMDLINE 1   the old command line (text)
 *   FB 1        struct ho_fb: the screen the new core must keep
 *   CLOCK 1     struct ho_clock: TSC rate, time zone offset
 *   SESSION 1   the session_record() bytes (JSON)
 *   TERMS 1     the kernel Terminals' text: empty (no kernel Terminals)
 *   LOG 1       the last 64 KiB of the old core's log (text)
 *
 * MARKERS
 *   coreswap: start <from> -> <to> layer 4
 *   coreswap: aborted <reason>
 *   boot: core swap build <id> layer 4            (the new core, at boot)
 *   coreswap: up <id> layer 4 in <ms> ms apps <n> (the new core, desktop and session back)
 * plus "coreswap: freeze <ms> ms" (old core, steps 2-5) and
 * "coreswap: fallback layer 4: <reason>" when the record is damaged. */
#ifndef HANDOVER_H
#define HANDOVER_H
#include <stdint.h>
#include <stddef.h>

#define DVCI_MAGIC        0x49435644u     /* "DVCI" */
#define DVCI_F_LIVEPATCH  1u
#define DVCI_F_SWAP4      2u
#define DVCI_F_SWAP3      4u

struct dvci_cap { char type[8]; uint32_t min, max; };
struct dvci {
    uint32_t magic, version;              /* DVCI_MAGIC, 1 */
    char     kabi[24];                    /* KABI_HASH, 16 hex, NUL-padded */
    uint32_t features;                    /* DVCI_F_* */
    uint32_t ho_version;                  /* the handover header version it reads: 1 */
    uint32_t ncaps;
    struct dvci_cap caps[64];
};

#define HO_MAGIC        "DVHAND01"
#define HO_ENTRY_MAGIC  0x4F485644u       /* "DVHO" in RSI */
#define HO_REQ          1u                /* must be adopted; otherwise layer 4 */

struct ho_header {
    char     magic[8];                    /* "DVHAND01" */
    uint32_t version;                     /* 1 */
    uint32_t layer;                       /* 3 or 4 */
    uint64_t bytes;                       /* the whole record */
    uint8_t  sha256[32];                  /* of the whole record with this field zeroed */
    char     from_build[16], to_build[16];
    char     from_abi[16];
    uint64_t freeze_tsc;                  /* rdtsc at the freeze */
    uint64_t freeze_mono_ns;
    int64_t  freeze_real_ns;
    uint32_t nsect, reserved;
};
struct ho_sect { char type[8]; uint32_t version, flags; uint64_t off, len; };

struct ho_fb {                            /* FB 1 */
    uint64_t addr;
    uint32_t width, height, pitch, bpp;
    uint32_t dispi;                       /* 1: QEMU's DISPI mode (vga.c set it), 0: stage 2's VBE mode */
    uint32_t reserved;
};
struct ho_clock {                         /* CLOCK 1 */
    uint64_t tsc_hz;
    int64_t  real_ms;                     /* UTC then, ms */
    int32_t  tz_min;                      /* reserved: 0 */
    int32_t  reserved;
};

/* ---- the old core (coreswap.c, in the add-on update.ko) ---- */
/* Swap to the core image at path (0 = /boot/kernel.bin).  Returns only when
 * the swap was refused or aborted (why says why; the caller can then restart
 * through the BIOS); on success the new core is running. */
int coreswap_restart(const char *path, const char *to, char *why, size_t cap);
/* the same in a task of its own (Software's Restart now, update.c): when the
 * swap is refused it restarts through the BIOS (power_request).  0 = started;
 * -EPERM with coreswap=0 on the command line. */
int coreswap_request(const char *path, const char *to);
/* The DVCI of an image in memory: 0 and *out, or -ENOENT. */
int coreswap_dvci(const void *image, size_t len, struct dvci *out);

/* ---- the new core (handover.c) ---- */
extern const struct dvci dvci_block;      /* this core's */
const struct ho_header *handover_record(const char **bad);   /* the swap that brought this core, or 0; *bad: why a record was refused, "" */
int  handover_active(void);               /* 1: this core came from a core swap with a good record */
/* the record's range, for mem.c to keep out of the arenas (0 when none) */
int  handover_reserved(uint64_t *base, uint64_t *len);
/* a section's bytes (in the record, until coreswap_desktop_up), or 0 */
const void *handover_find(const char *type, uint32_t *version, uint64_t *len);
int  handover_fb(uint32_t *w, uint32_t *h, int *dispi);   /* vga.c: the screen to keep */
void coreswap_desktop_up(void);         /* kdisp.c: the desktop is up: the session comes back */

/* term.c (its kernel build, gone): the Terminals across a core swap */
int  term_session_save(char *buf, size_t cap);          /* bytes written (or needed when >= cap) */
void term_session_restore(const char *buf, size_t len); /* the next Terminals opened get them */
int  term_session_open_all(void);                       /* opens one per saved Terminal; how many */
/* proc.c: a process's current directory */
int  proc_cwd_of(int pid, char *buf, size_t cap);

#endif
