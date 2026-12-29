/* uvcvideo.c -- the webcam driver as the
 * module `uvcvideo` (kernel/mod/uvcvideo.ko, package mod-uvcvideo): the USB
 * Video Class driver (usb_uvc.c), its helpers (uvc_parse.c), /dev/video<k>
 * for programs (uvc_v4l2.c; dv-camera is the Camera).  The USB autoload loads it for an interface of
 * class 0x0E (video).
 *
 * RELOAD.  An open /dev/video holds it (MOD_F_RELOAD_IDLE): `modreload
 * uvcvideo` is refused while a program has the camera open ("it reloads
 * once they are closed"; an update of the file waits for that too).
 * What a program still has mapped does not hold it: the pages count their users (uvc_v4l2.c).
 * Otherwise it is cold: the cameras are let go and probed again (tens of ms);
 * /dev/video<k> goes and comes back with them. */
#include "usb_uvc.c"
#define start_locked v4l2_start_locked
#define stop_locked v4l2_stop_locked
#include "uvc_v4l2.c"
#undef start_locked
#undef stop_locked
/* every camera here is a USB one: c->net is never set in this source */
static int  ncam_start(struct uvc_cam *c, int frame, uint32_t ival) { (void)c; (void)frame; (void)ival; return -ENODEV; }
static void ncam_stop(struct uvc_cam *c) { (void)c; }
static void ncam_free(struct uvc_cam *c) { (void)c; }
#include "uvc_parse.c"
#include "module.h"
#include "drvmod.h"

static int uvcm_init(struct module *self)
{
    uvc_self = self;
    usb_add_driver_mod(&usb_uvc_driver, self);
    return 0;
}

static void uvcm_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    for (int i = 0; i < UVC_MAX_CAMS; i++)       /* a stream nobody holds: stop it first */
        if (cams[i] && cams[i]->streaming && !cams[i]->gone) stop_locked(cams[i]);
    usb_del_driver(&usb_uvc_driver);
}

MOD_INFO_BEGIN("uvcvideo", "1.0", "USB webcams (USB Video Class), /dev/video")
    .depends = "usbcore",                /* the USB core is a module */
    .flags = MOD_F_RELOAD_IDLE,
    .nusb = 1, .usb = { { MOD_ANY_ID, MOD_ANY_ID, 0x0E, MOD_ANY_CLASS, 0 } },
    .init = uvcm_init,
    .exit = uvcm_exit,
MOD_INFO_END
