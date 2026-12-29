/* docs/session.md "The boot settles first").
 *
 * So that USB devices, USB audio too, are ready before the desktop: at a start
 * dv-session (user/session/dv_session.c), before the desktop's programs start, waits for usbcore's first pass and for the
 * boot jobs marked to run before the desktop (the card's: dv-nvidia), each with a time cap, while the boot intro plays on.
 * Files, all in /tmp (tmpfs: empty at every start; /run is on the drive and keeps its files):
 *
 *   BS_SETTLING  dv-session settles this start: written at its first start of a boot, before its hello to the kernel.
 *                Its lines say what it waits for.  kdisp.c (desktop.ko) holds the compositor back while it is there.
 *   BS_DESKTOP   the desktop may start: everything said it is ready, or a cap ran out.  kdisp.c starts dv-compositor.
 *   BS_SETTLED   everything really is ready: usbcore's first pass is over and every boot job marked before-desktop said it
 *                is ready (or ended).  Written with BS_DESKTOP, or later when a job ran past its cap.  snd-usb-audio
 *                (kernel/addons/sound/uac.c) starts a USB sound device claimed during the boot then (start_s stays the
 *                upper bound), so the A50 never streams while the card is brought up.
 *   BS_USB       usbcore's text: its first line "first-pass done MS" or "first-pass running MS" (ms since usbcore
 *                loaded); "controllers N", "devices N".  Not there: no usbcore, nothing to wait for.
 *
 * A boot job is marked by its file's second line (/usr/share/devios/boot-jobs.d/NAME; an older dv-session reads only the
 * first line, the command):
 *   before-desktop [SECONDS [READY-FILE]]
 * SECONDS is its cap (default BS_JOB_CAP_S, at most BS_JOB_MAX_S); READY-FILE, if given, is a file the job writes when its
 * start is over (it may keep running), else the job's end is its "ready".  Each with a dot: none of these is meant to be
 * opened by people. */
#ifndef BOOTSETTLE_H
#define BOOTSETTLE_H

#define BS_SETTLING     "/tmp/.dv-boot-settling"
#define BS_DESKTOP      "/tmp/.dv-boot-desktop"
#define BS_SETTLED      "/tmp/.dv-boot-settled"
#define BS_USB          "/proc/usbcore"

#define BS_JOB_CAP_S    4           /* a marked boot job without its own cap */
#define BS_JOB_MAX_S    15
#define BS_USB_CAP_S    4           /* usbcore's first pass */
#define BS_USB_CAP_MS   (BS_USB_CAP_S * 1000)
#define BS_SETTLE_MAX_MS 180000     /* dv-session stops looking for BS_SETTLED (snd-usb-audio.start_s is the bound anyway) */
#define BS_LATE_MS      60000       /* a dv-session that starts later than this after the start never settles */
#define BS_KDISP_CAP_MS 16000       /* kdisp.c: the compositor starts after this much settling whatever dv-session does */
#define BS_KDISP_HELLO_MS 3000      /* kdisp.c: no BS_SETTLING and no dv-session hello in this time: the desktop starts */

#endif /* BOOTSETTLE_H */
