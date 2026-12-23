/* dvseat.h -- /dev/dvseat, what linux.ko does for dv-compositor with the kernel's input
 * (dvseat.c).  One command a write:
 *     put X Y     the kernel's pointer goes to X, Y: a game held the pointer, and the kernel's own one
 *                 went on moving out of sight
 *     awake       somebody watches the screen (a film, a game): the idle time starts again
 * Both are an input event with source DVSEAT_SRC and the command in mouse.wheel, so everything that
 * looks at input sees them in order: the compositor knows from its own `put` which movements were made
 * before it, and never passes either on to a window. */
#ifndef DVSEAT_H
#define DVSEAT_H
#define DVSEAT_DEV   "/dev/dvseat"
#define DVSEAT_SRC   16             /* input_event.source; input.h's INPUT_SRC_* are the devices */
#define DVSEAT_AWAKE 1              /* input_mouse.wheel */
#define DVSEAT_PUT   2
#endif
