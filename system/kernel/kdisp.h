/* kdisp.h -- who has the screen (kdisp.c): the boot intro, then
 * dv-compositor (through /dev/fb), or the kernel's rescue screen (rescue.c,
 * a text console with a shell; no kernel windows) */
#ifndef KDISP_H
#define KDISP_H
int  kdisp_presenting(void);              /* the compositor's presents go to the screen now */
void kdisp_fb_owner(int pid);             /* devfb.c: the screen was acquired (pid) or given back (0) */
int  kdisp_in_recovery(void);             /* Recovery has the screen, not the desktop */
void kdisp_rescue_done(void);             /* rescue.c: its shell ended (exit): the desktop again if it runs */
void kdisp_desktop_restart(void);         /* rescue.c: the `desktop` command */
void kdisp_rescue(int on, const char *why);   /* devshell.c: dv-shell missing (1) / back (0) */
int  kdisp_pass(void);                    /* desktop.ko's part of the main loop (deskhook.c) */
void kdisp_rescue_key(void);              /* Ctrl+Alt+Shift+T */
int kdisp_live(void);                     /* the intro is over (a compositor that starts now is a restart) */
void wm_present_enable(int on);           /* intro.c's full-screen views take the screen (0) and give it back */
/* rescue.c */
struct input_event;
void rescue_init(void);                   /* after vga_init: the console's size and memory */
void rescue_show(int on, const char *why);
int  rescue_shown(void);
int  rescue_in_use(void);                 /* shown, and the user typed since */
void rescue_message(const char *why);
void rescue_input(const struct input_event *ev);
void rescue_tick(int may_present);        /* the loop: the shell's output, the log, drawing (presents if may_present) */
void rescue_redraw(void);
/* devfb.c */
int  devfb_owner(void);
int  devfb_frame_waiting(void);
void devfb_init(void);
#endif
