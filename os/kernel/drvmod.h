/* drvmod.h -- the core's side of the drivers
 * that became loadable modules: USB HID (usb-hid), USB sticks
 * (usb-storage), webcams (uvcvideo) and FAT (vfat).  Outside the module
 * ABI's hash (kexports.c does not include it): the functions are additive
 * exports (kexports_add.c).
 *
 * USB.  usb.c's built-in drivers are the hub driver only; the others
 * register when their module loads (usb_add_driver_mod: interfaces already
 * on the bus are probed at once) and leave when it goes (usb_del_driver,
 * from the module's exit: every interface bound to the driver has its
 * transfers cancelled, then the driver's own detach and release run).  If
 * a module goes without that (a crash), usb.c cancels the transfers itself
 * and drops the interfaces (their memory is left: the module's code that
 * knew it is gone).  A device with no driver asks the module autoload,
 * which matches mod_info.usb[] by vendor, product AND interface class
 * (class_code; MOD_ANY_CLASS any).
 *
 * FILE SYSTEMS.  vfs.c knows ramfs itself; the others register
 * (vfs_fstype_register; mediafs and xfs lie in the core's image,
 * bootmods.h).  mount -t <type> and the
 * removable disks' automount load the module of that name when the type is
 * not registered (vfs_fstype_load: "vfat").  A module's mounts hold it
 * (mod_get), so it cannot be unloaded under them; when it goes anyway (a
 * crash) they are marked dead (-EIO).
 *
 * BUSY.  A module may name a hook "busy" (mod_info.hooks):
 *   int busy(struct module *self, int reload, char *msg, int cap)
 * nonzero refuses `modunload` (reload 0) or `modreload` (reload 1) with msg
 * as the reason ("a file on sdb1 is open", say). */
#ifndef DRVMOD_H
#define DRVMOD_H
#include <stdint.h>
#include <stddef.h>

struct module;
struct usb_driver;
struct vfs_mnt;
struct blk_dev;

/* module.c: the autoload for a USB device's interfaces no driver took (cls: their classes) */
void mod_check_usb_intf(uint16_t vid, uint16_t pid, const uint8_t *cls, int ncls);

/* usb.c */
void usb_add_driver_mod(const struct usb_driver *d, struct module *owner);
void usb_del_driver(const struct usb_driver *d);

/* vfs.c */
struct vfs_fstype {
    const char *name;                                       /* "vfat" */
    int  (*probe)(struct blk_dev *d, char *buf, size_t cap); /* 0: this file system (buf: one line) */
    int  (*mount)(struct vfs_mnt *m, struct blk_dev *d);     /* fill m->ops, m->fs, m->root */
    uint32_t flags;                                         /* VFS_MNT_* every mount gets (VFS_MNT_RDONLY) */
};
int  vfs_fstype_register(const struct vfs_fstype *t, struct module *owner);
void vfs_fstype_unregister(const struct vfs_fstype *t);
int  vfs_fstype_probe(const char *name, struct blk_dev *d, char *buf, size_t cap);  /* -ENODEV: no such type */
int  vfs_fstype_open_files(const char *name);       /* files open on that type's mounts */
int  vfs_dev_open_files(struct blk_dev *d);         /* files open on d's mounts (its partitions' too) */

/* mod_info.flags of a provider module (usbcore): a reload first
 * unloads the modules that use it, then loads them again (cold); refused while
 * one of them is busy.  Here, not in module.h: module.h is part of KABI_HASH
 * (0x0001 RELOAD_IDLE module.h, 0x0002 CORESYMS kexports_add.h, 0x0004 LIVE modlive.h) */
#define MOD_F_CASCADE 0x0008

#endif /* DRVMOD_H */
