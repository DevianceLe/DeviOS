/* devhook.h -- what the core still calls of three parts that left
 * it, each a module loaded at every start (module.c autoload):
 *
 *   swap.ko   (swap_mod.c: swap.c)             pages to the disk and back, the
 *             low-memory notice, the choice of the program that ends when RAM
 *             and swap are full
 *   sound.ko  (sound_mod.c: sound.c, uchr.c)   /dev/snd/dvhw, the event sounds'
 *             queue, dv-sound's supervision, devices served by ring-3 programs
 *   acpi.ko   (acpi_mod.c: power.c, powerd.c)  power off (ACPI S5), the power
 *             button, the safe shutdown with its screen, dv-power's device
 *
 * devhook.c has the names the rest of the core (and other modules) call; each
 * forwards to the table its module registered.  With no module:
 *   swap     clean file pages are still given back when memory is short; a
 *            program that then gets no memory ends
 *   sound    none ("no sound hardware")
 *   power    a restart always works (power_reboot is the core's own); a
 *            shutdown syncs the files, ends the programs, leaves the disks
 *            read-only and says that the computer can be switched off.  The
 *            same way ends a shutdown in which acpi.ko crashed, or another
 *            module it called
 *
 * All three are MOD_F_LIVE (modlive.h): a new version takes over while they
 * are in use, with the running one's data.  Raise DEVHOOK_VERSION when a
 * table changes. */
#ifndef DEVHOOK_H
#define DEVHOOK_H
#include <stdint.h>
#include <stddef.h>

#define DEVHOOK_VERSION 1

struct mm;
struct module;
struct sound_drv;

struct swap_ops {
    uint32_t version, size;
    int  (*reclaim)(int want);
    int  (*exhausted)(void);
    void (*free_slot)(uint64_t slot);
    void (*dup_slot)(uint64_t slot);
    int  (*in)(struct mm *mm, uint64_t va);
    void (*wait_io)(void);
    void (*kick)(void);
    void (*totals)(uint64_t *total, uint64_t *fr);
    void (*oom)(void);
};

struct sound_ops {
    uint32_t version, size;
    int  (*ready)(void);
    int  (*startup)(void);
    void (*play_event)(int ev);
    uint32_t (*start_shutdown)(void);
    int  (*volume)(void);
    void (*set_volume)(int pct);
    int  (*muted)(void);
    void (*set_mute)(int on);
    int16_t *(*dma_ring)(void);
    int  (*attach)(const struct sound_drv *d, struct module *owner, int resumed);
    void (*detach)(const struct sound_drv *d);
};

struct power_ops {
    uint32_t version, size;
    int  (*run)(int reboot);         /* the safe shutdown, in the core's task "power"; 0: S5 did nothing, the machine goes on */
    int  (*off)(void);               /* ACPI S5; it returns (0) when that did not work */
};

#define DEVHOOK_SWAP  0
#define DEVHOOK_SOUND 1
#define DEVHOOK_POWER 2
/* a module's init and its exit (ops 0: gone).  0, or -EPROTO: another version */
int devhook_set(int which, struct module *self, const void *ops);

#endif /* DEVHOOK_H */
