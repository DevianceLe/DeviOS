/* rescueops.h -- the rescue screen is an add-on of the core's own
 * image, rescue.ko (rescue.c).  The core keeps kdisp.h's rescue_* names and
 * whether it is shown, and why (rescuehook.c); each call hands over to it. */
#ifndef RESCUEOPS_H
#define RESCUEOPS_H
#include <stdint.h>

struct module;
struct input_event;

struct rescue_ops {
    uint32_t size;                          /* sizeof (struct rescue_ops) */
    int  (*init)(void);                     /* the console, once the screen has its size: 0, or -errno */
    void (*show)(int on, const char *why);
    int  (*in_use)(void);
    void (*message)(const char *why);
    void (*input)(const struct input_event *ev);
    void (*tick)(int may_present);
    void (*redraw)(void);
};

int rescue_ops_register(struct module *self, const struct rescue_ops *o);     /* dropped when the module goes */

#endif
