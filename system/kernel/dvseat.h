/* dvseat.h -- /dev/dvseat, what linux.ko does for dv-compositor with the kernel's input
 * (dvseat.c).  One command a write:
 *     put X Y     the kernel's pointer goes to X, Y: a game held the pointer, and the kernel's own one
 *                 went on moving out of sight
 *     awake       somebody watches the screen (a film, a game): the idle time starts again
 * Both are an input event with source DVSEAT_SRC and the command in mouse.wheel, so everything that
 * looks at input sees them in order: the compositor knows from its own `put` which movements were made
 * before it, and never passes either on to a window.
 *
 * /dev/dvlock (docs/login.md), the screen lock's hold on the keys (docs/login.md).  dv-compositor writes
 *     lock        from now on every key goes to this process alone, by read() here (whole struct
 *                 input_event records); the kernel's rescue screen, its key and everyone else get none.
 *                 Said again every second: a new linux.ko knows nothing of it
 *     open        the end of it, from the process that locked
 *     back        the rescue screen has the display while the lock is on: give the desktop back
 * If the process ends, the keys go nowhere (but to Recovery) until another one writes lock.  Reading
 * /dev/dvseat says "unknown|locked|open PID": what a compositor that starts again goes by. */
#ifndef DVSEAT_H
#define DVSEAT_H
#define DVSEAT_DEV   "/dev/dvseat"
#define DVSEAT_SRC   16             /* input_event.source; input.h's INPUT_SRC_* are the devices */
#define DVSEAT_AWAKE 1              /* input_mouse.wheel */
#define DVSEAT_PUT   2
#define DVSEAT_KEYS  3              /* the lock's holder: keys wait in /dev/dvlock */
#define DVLOCK_DEV   "/dev/dvlock"
enum { DVLOCK_UNKNOWN, DVLOCK_LOCKED, DVLOCK_OPEN };
#endif
