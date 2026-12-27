/* ux_itimer.c -- setitimer, getitimer and alarm for Linux programs (part of linux.ko).  Only the timer of real time
 * (ITIMER_REAL): when it is due the program gets SIGALRM.  One for each process, kept over execve, not given to a fork's child, as on
 * Linux.  sshd ends a sign-in that takes too long with it.  A process that is gone is noticed when its timer is due or a place is needed. */
#define ITIMERS 32
static struct itimer {
    int pid, ktid;
    uint64_t next, every;                 /* ns: when (clock_ns), and how often after that (0: once) */
} itimers[ITIMERS];

static void itm_fire(void *arg);
static void itm_arm(struct itimer *i)
{
    uint64_t now = clock_ns(), ms = i->next > now ? (i->next - now + 999999) / 1000000 : 1;
    i->ktid = ktimer_start((uint32_t)(ms > 0x7fffffff ? 0x7fffffff : ms), itm_fire, i);
}
static void itm_off(struct itimer *i)
{
    if (i->ktid > 0) ktimer_cancel(i->ktid);
    memset(i, 0, sizeof *i);
}
static void itm_fire(void *arg)
{
    struct itimer *i = arg;
    i->ktid = 0;
    if (!i->pid) return;
    if (clock_ns() < i->next) { itm_arm(i); return; }          /* further away than one timer reaches */
    if (proc_kill(i->pid, SIGALRM) || !i->every) { memset(i, 0, sizeof *i); return; }
    i->next = clock_ns() + i->every;
    itm_arm(i);
}
static struct itimer *itm_of(int pid)
{
    for (int k = 0; k < ITIMERS; k++) if (itimers[k].pid == pid) return &itimers[k];
    return 0;
}
/* value 0 stops it; -EAGAIN when there is no place (Linux has no such answer: a program takes it as an error, which it is) */
static int itm_set(int pid, uint64_t value, uint64_t every)
{
    struct itimer *i = itm_of(pid);
    if (i) itm_off(i);
    if (!value) return 0;
    for (int k = 0; k < ITIMERS && !(i = itimers[k].pid ? 0 : &itimers[k]); k++) { }
    for (int k = 0; k < ITIMERS && !i; k++) if (proc_kill(itimers[k].pid, 0)) { i = &itimers[k]; itm_off(i); }
    if (!i) return -EAGAIN;
    i->pid = pid;
    i->every = every;
    i->next = clock_ns() + value;
    itm_arm(i);
    if (i->ktid <= 0) { memset(i, 0, sizeof *i); return -EAGAIN; }
    return 0;
}
static uint64_t itm_left(int pid)
{
    struct itimer *i = itm_of(pid);
    uint64_t now = clock_ns();
    return !i ? 0 : i->next > now ? i->next - now : 1000;
}
/* struct itimerval: every (s, us), left (s, us) */
static int itm_get(struct uthread *t, int pid, uint64_t uptr)
{
    struct itimer *i = itm_of(pid);
    uint64_t e = i ? i->every : 0, l = itm_left(pid), v[4] = { e / 1000000000ull, e % 1000000000ull / 1000, l / 1000000000ull, l % 1000000000ull / 1000 };
    return ucopy_out(t->up->mm, uptr, v, 32, 1) ? -EFAULT : 0;
}
static long sys_setitimer(struct uthread *t, int which, uint64_t unew, uint64_t uold)
{
    int64_t v[4] = { 0, 0, 0, 0 };
    int pid = proc_pid(t->p);
    if (which < 0 || which > 2) return -EINVAL;
    if (which) return -ENOSYS;                                  /* the timers of processor time */
    if (unew && ucopy_in(t->up->mm, v, unew, 32, 1)) return -EFAULT;
    for (int k = 0; k < 4; k++) if (v[k] < 0 || v[k] >= (k & 1 ? 1000000 : 1000000000)) return -EINVAL;
    if (uold && itm_get(t, pid, uold)) return -EFAULT;
    return itm_set(pid, (uint64_t)v[2] * 1000000000ull + (uint64_t)v[3] * 1000, (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1] * 1000);
}
static long sys_getitimer(struct uthread *t, int which, uint64_t uptr)
{
    if (which < 0 || which > 2) return -EINVAL;
    return which ? -ENOSYS : itm_get(t, proc_pid(t->p), uptr);
}
static long sys_alarm(struct uthread *t, uint32_t s)
{
    int pid = proc_pid(t->p);
    uint64_t l = itm_left(pid);
    itm_set(pid, (uint64_t)s * 1000000000ull, 0);
    return (long)((l + 999999999ull) / 1000000000ull);
}
