/* vm.h -- Virtual Machines (docs/virtual-machines.md): vm.c the window, vm_run.c starting QEMU, its monitor and the command dv-vm, vm_off.c what happens when DeviOS turns off, vm_conf.c a machine's file and
 * QEMU's command line */
#ifndef VM_H
#define VM_H
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "ui.h"
#include "smp.h"
#include "clock.h"
#include "mem.h"
#include "dvsys.h"

#define QEMU     "/usr/bin/qemu-system-x86_64"
#define QEMU_IMG "/usr/bin/qemu-img"
#define EFI_CODE "/usr/share/qemu/edk2-x86_64-code.fd"
#define EFI_VARS "/usr/share/qemu/edk2-i386-vars.fd"
#define CONF_MAX 4096
enum { VM_OFF, VM_STARTING, VM_RUNNING, VM_STOPPING, VM_PAUSED };
struct vm {
    char name[40], conf[CONF_MAX], note[220];
    int state, fd, pid, old, plug;      /* fd: QEMU's monitor; old: a QEMU that is ending; plug: the owner pulled it */
    uint64_t t0;                        /* when the state began */
    char in[4096]; size_t nin;          /* the monitor's line so far */
};
int name_ok(const char *s);
int kv_get(const char *t, const char *key, char *out, size_t cap);
int kv_set(char *t, size_t cap, const char *key, const char *val);          /* an empty value takes the line out */
int kv_num(const char *t, const char *key, int lo, int hi, int dflt);
const char *image_format(const char *path);
int image_stamp(const char *path, char *out, size_t cap);
int image_writable(const char *path);
struct vm_opts { int kvm, sound, window; const char *vncpw; };          /* this computer runs guests itself; it has a sound card; a desktop is there; the VNC password's file */
char **vm_argv(const struct vm *m, const struct vm_opts *o, char *why, size_t wcap);

#define VM_CHANGED 1
extern char vm_dir[256], vm_rt[100];    /* "Virtual Machines" in the owner's folder; the run folder */
extern int have_kvm;
int exists(const char *p);
void rt_path(char *out, size_t cap, const char *name, const char *end);
int launch(char *const *av, int out, int own);
int run_wait(char *const *av, int out);
void vm_paths(void);
void look_kvm(void);
int vm_save(const struct vm *m);
int vm_load(struct vm *m, const char *name);
const char *vm_next(vfs_file *d, char *name, size_t cap);
int vm_connect(const char *name, const char *which);
void vm_tell(int fd, const char *cmd);
void vm_button(const char *name, int fd);
void vm_kill(const char *name);
int vm_alive(const char *name);
int ctl_open(const char *name);
int hear(int fd, const char *want, char *l, size_t cap, int ms);
int vm_before_off(int argc, char **argv);
int vm_last_words(const char *name, char *out, size_t cap);
int vm_start(struct vm *m, int fresh, char *why, size_t cap);
void vm_up(const char *name);
int vm_command(int argc, char **argv);
#endif
