/* act_click.h -- the approval.  ONLY the window's click handler includes this file.
 * act_show() when a card is drawn for the first time gives the window the card's ticket: a random number and the
 * seal, a SHA-256 over everything the card shows and everything that will run.  The window keeps it in its own
 * variable: never in the talk, a log, a file or the state.  act_yes() takes it back once. */
#ifndef ACT_CLICK_H
#define ACT_CLICK_H
#include "actions.h"

struct act_ticket { int id; uint8_t token[16], seal[32]; };

int  act_show(int id, struct act_ticket *t);        /* 0; -EALREADY: it was handed out before; -errno */
/* the owner clicked the card's button, or pressed it with a key: 0 it runs now.  -EAGAIN: the card was on the screen
 * for less than half a second (a click meant for something else): the ticket stays good.  -EBUSY: another one runs,
 * the ticket stays good.  Everything else ends the card: -ETIMEDOUT too late, -EPERM not this ticket or not these
 * bytes any more, others: it could not start (act_line and act_result say why). */
int  act_yes(const struct act_ticket *t);
int  act_go(int id);                                /* Full mode only (act_full): it runs now, without a card: 0, -EBUSY another one runs, -EPERM the mode is off, -errno */
int  act_free(int id);                              /* a card with `fenced` (behind the fence, changes nothing): it runs now, in any mode; -EPERM it is no such card */
void act_no(int id);                                /* the other button; needs no ticket */
int  act_key(int id, uint8_t out[32]);              /* what it would do, as a number: the same for a card that does exactly the same */
int  act_again(int id);                             /* "Always" was clicked on a card with this key before: it runs now.  -EPERM a strong one, -EBUSY, -errno */

extern int  act_early_ms, act_late_ms;              /* 500, 600000 */
extern char act_dir[256];                           /* /var/lib/devios/devibuilder; the tests use another */
#endif
