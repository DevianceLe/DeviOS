/* rescuehook.c -- the core's side of the rescue screen, whose
 * console, shell and drawing are the add-on rescue.ko (rescue.c; in the core's
 * image, bootmods.h).  kdisp.h's rescue_* names stay here and hand over to it.
 *
 * Without it (a damaged image, modules.blacklist=rescue) the screen is plain
 * text (textscr.c): why there is no desktop, what failed at the start and the
 * last lines of the log.  There is no shell then; R restarts the computer, also
 * with no keyboard driver.  An add-on that crashed is back a second later
 * (module.c) and shows what it showed. */
#include "kdisp.h"
#include "devwm.h"         /* devwm_live */
#include "rescueops.h"
#include "panicops.h"      /* textscr */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"     /* klog_tail */
#include "clock.h"
#include "input.h"
#include "net.h"           /* power_request */
#include "io.h"

static const struct rescue_ops *ops;
static struct module *mod;
static int asked;                  /* rescue_init ran: the screen has its size */
static int ready;                  /* the add-on's console: 1 there, -1 it could not (no memory) */
static int on;                     /* the rescue screen has the display */
static int fresh;                  /* the plain text is to be drawn again */
static char why[160];

static void gone(struct module *m, int handover)
{
    (void)handover;
    if (m != mod) return;
    mod = 0;
    ops = 0;
    ready = 0;
    fresh = 1;
}

int rescue_ops_register(struct module *self, const struct rescue_ops *o)
{
    static int hooked;
    if (o->size != sizeof *o) return -EINVAL;
    int rc = hooked ? 0 : mod_on_gone(gone);
    if (rc) return rc;
    hooked = 1;
    mod = self;
    ops = o;
    return 0;
}

#define CALL(f, a, b) mod_call(mod, (const void *)(uintptr_t)ops->f, (long)(a), (long)(b), 0, 0)
#define P(x) (uintptr_t)(x)

/* is the add-on there?  Its console is set up at the first call, and again after a crash */
static int there(void)
{
    if (!ops || !asked) return 0;
    if (!ready) {
        ready = CALL(init, 0, 0) ? -1 : 1;
        if (ready > 0 && on) CALL(show, 1, P(why));
    }
    return ready > 0;
}

static void plain(void)
{
    static uint32_t seen;
    static uint64_t at;
    static char tail[20][160];
    char line[160], *cut;
    struct klog_rec rec;
    uint32_t cur = 0;
    int k = 0;
    if (!fresh && (seen == klog_end() || clock_ms() - at < 2000)) return;
    fresh = 0;
    seen = klog_end();
    at = clock_ms();
    if (!textscr_begin()) return;
    int desk = devwm_live();                /* asked for (Ctrl+Alt+Shift+T): the desktop is still there */
    textscr(desk ? "The rescue screen does not work" : "The desktop is not running", TEXTSCR_HEAD);
    strlcpy(line, desk ? "" : why, sizeof line);
    if ((cut = strstr(line, " The commands below")) || (cut = strstr(line, " Type modload"))) *cut = 0;   /* the console's (kdisp.c, deskhook.c) */
    textscr(desk ? "Ctrl+Alt+Shift+T gives the desktop back." : line, TEXTSCR_TEXT);
    textscr(desk ? "The system's kernel file is damaged, or its add-on rescue.ko crashed." :
            "The rescue screen (rescue.ko) does not work either: the system's kernel file is damaged. "
            "To repair it, start from a DeviOS installer.", TEXTSCR_TEXT);
    while (k < 8 && dmesg_read(&cur, &rec, line, sizeof line))
        if (strstr(line, "FAILED") || strstr(line, "damaged")) {
            if (!k++) textscr("What failed", TEXTSCR_HEAD);
            textscr(line, TEXTSCR_TEXT);
        }
    textscr("Last log lines", TEXTSCR_HEAD);
    int n = klog_tail(tail, KARRAY_SIZE(tail));
    for (int i = 0; i < n; i++) textscr(tail[i], TEXTSCR_DIM);
    textscr_last("Press R to restart, or hold the power button to switch off.");
}

/* no keyboard driver either (ps2.ko is in the same file): R, from the keyboard as the firmware left it */
static void raw_r(void)
{
    uint8_t st = mod_find("ps2") ? 0 : inb(0x64);
    uint8_t c = st & 1 ? inb(0x60) : 0;
    if (c == 0x13 && !(st & 0x20)) power_request(1);        /* set 1, and not the mouse's */
}

/* ---------------------------------------------------------------- kdisp.h */
void rescue_init(void) { asked = 1; there(); }
int  rescue_shown(void) { return on; }
int  rescue_in_use(void) { return on && there() && CALL(in_use, 0, 0) > 0; }

void rescue_message(const char *w)
{
    strlcpy(why, w ? w : "", sizeof why);
    fresh = 1;
    if (there()) CALL(message, P(why), 0);
}

void rescue_show(int o, const char *w)
{
    if (o && w && *w) rescue_message(w);
    if (o == on) return;
    on = o;
    fresh = 1;
    if (there()) CALL(show, o, P(why));
    else if (o) klog(KLOG_ERR, "rescue: shown (%s), as plain text: rescue.ko is not there", why);
}

void rescue_input(const struct input_event *ev)
{
    if (there()) CALL(input, P(ev), 0);
    else if (on && ev->type == INPUT_KEY && ev->key.down && ev->key.code == KEY_R) power_request(1);
}

void rescue_tick(int may_present)
{
    if (there()) CALL(tick, may_present, 0);
    else if (on && may_present) { plain(); raw_r(); }
}

void rescue_redraw(void)
{
    fresh = 1;
    if (there()) CALL(redraw, 0, 0);
}
