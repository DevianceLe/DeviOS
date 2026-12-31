/* rec_main.c -- dv-recovery (docs/recovery.md).
 *
 *   dv-recovery --screen WHY    the Recovery screen; the kernel starts it (recovery.c).
 *                               It ends with status 10 for the Terminal
 *   dv-recovery --keep          a boot job: after a good start, renew the kept set
 *   dv-recovery status|check|repair|back|wrong|reset look|session|network
 *                               the same steps in a terminal
 *   dv-recovery drive [repair]  the drive itself (ext4, only in Recovery: its Terminal)
 *   dv-recovery next recovery|safe|normal      what the next start is
 *   dv-recovery next ext4       the next start moves this drive from XFS to ext4 (rec_move.c); in no list and no window
 * the owner's own builds of DeviOS's parts (apps/keeper/own.h):
 *   dv-recovery own             which there are
 *   dv-recovery own-back [--list|--yes] [--end-model]
 *                               "Undo all DeviBuilder changes to DeviOS" (rec_undo.c): the list, then one question (--yes: none);
 *                               --list only shows it.  When it would end the owner's model, --end-model is needed too
 *   dv-recovery own-start       linux.ko starts it before the desktop (svc.c): what was on trial goes
 *   dv-recovery own-watch N     own_put starts it: gives set N up when it breaks or nobody keeps it
 *
 * A static program with the updater's code inside: it needs no compositor, no
 * shell, no library and no other program. */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "proc.h"
#include "dvsys.h"
#include "../software/sw.h"
#include "own.h"

#define OUT(...) p_dprintf(1, __VA_ARGS__)

/* the updater's code calls these when it replaces itself: not here */
void sw_rerun(int op, const char *to, const char *url, int automatic) { (void)op; (void)to; (void)url; (void)automatic; }
void sw_daemon_idle(void) { }

static void tty_prog(int pct, const char *text)
{
    static char last[140];
    if (pct >= 0 || !strcmp(text, last)) return;
    strlcpy(last, text, sizeof last);
    OUT("%s...\n", text);
}

static int cmd_check(int repair)
{
    static struct rec_check r;
    int rc = rec_check_run(&r, tty_prog), fixed = 0;
    if (rc) { OUT("The check could not be done: %s\n", r.why); return 1; }
    OUT("Build %s: %d files checked, %d broken or missing%s.\n", r.build, r.files, r.nbroken, r.db ? "; the package list is damaged" : "");
    for (int i = 0; i < r.nshown; i++) OUT("  %s\n", r.broken[i]);
    if (r.own) OUT("%d changed by you: left as they are.\n", r.own);
    if (!r.nbroken && !r.db) return 0;
    if (!repair) return 3;
    rc = rec_repair_run(&r, tty_prog, &fixed);
    OUT("%d of %d files replaced.%s%s\n", fixed, r.nbroken, r.why[0] ? " " : "", r.why);
    return rc ? 1 : 0;
}

/* own-back: exit 0 done (or nothing to undo), 1 failed, 3 a restart is needed, 4 not done (no, or the model needs --end-model) */
static int cmd_undo(int n, char **a)
{
    static struct rec_undo u;
    static char t[24000];
    char why[400], line[16] = "";
    int list = 0, yes = 0, model = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(a[i], "--list")) list = 1;
        else if (!strcmp(a[i], "--yes")) yes = 1;
        else if (!strcmp(a[i], "--end-model")) model = 1;
        else { OUT("dv-recovery own-back [--list | --yes] [--end-model]\n"); return 2; }
    }
    int k = rec_undo_look(&u);
    if (k < 0) { OUT("The record of DeviBuilder's changes cannot be read: %s\n", kstrerror(k)); return 1; }
    if (!k) {
        char when[40];
        OUT("There is nothing to undo: DeviOS has no changes of DeviBuilder's.\n");
        if (rec_undone(when, sizeof when)) OUT("The undo of %s can be taken back: dv-builder --undo-back\n", when);
        return 0;
    }
    rec_undo_words(&u, t, sizeof t);
    OUT("Undo all DeviBuilder changes to DeviOS\n\n%s", t);
    OUT("summary parts=%d settings=%d core=%d window=%d restart=%d model=%d others=%d\n", u.nparts, u.conf.nfile - u.conf.nother, u.core, u.window, u.restart, u.model, u.conf.nother);
    if (list) return 0;
    if (!yes) {
        OUT("\nUndo all of it now? Type yes and Enter: ");
        long r = dv_read(0, line, sizeof line - 1);
        line[r > 0 ? r : 0] = 0;
        if (strncmp(line, "yes", 3)) { OUT("Nothing was done.\n"); return 4; }
    }
    if (u.model && !model) {
        if (yes) { OUT("\nNothing was done: this ends the owner's model (%s). Add --end-model to do it anyway.\n", u.model_names); return 4; }
        OUT("\nThis ends the owner's model if it runs (%s). End it and undo all? Type end and Enter: ", u.model_names);
        long r = dv_read(0, line, sizeof line - 1);
        line[r > 0 ? r : 0] = 0;
        if (strncmp(line, "end", 3)) { OUT("Nothing was done.\n"); return 4; }
        model = 1;
    }
    int rc = rec_undo_run(model, tty_prog, why, sizeof why);
    if (rc < 0) { OUT("Not everything could be put back: %s\nThe same command goes on where it stopped.\n", why); return 1; }
    if (rc == 2) { OUT("%s\n", why); return 0; }
    if (why[0]) OUT("%s\n", why);
    OUT("%s\nTo take this undo back: dv-builder --undo-back\n", rc ? "Done. A restart is needed for the rest: DeviOS does not restart by itself." : "Done. Everything is DeviOS's own again.");
    return rc ? 3 : 0;
}

int main(int argc, char **argv)
{
    int lg = dv_open("/dev/dvulog", DV_O_WRONLY | DV_O_CLOEXEC, 0);       /* klog's lines are the kernel log's */
    if (lg < 0) lg = dv_open("/dev/kmsg", DV_O_WRONLY | DV_O_CLOEXEC, 0); /* no update.ko in this start */
    if (lg >= 0) {
        long e = dv_syscall(72, 2, 1030 /* F_DUPFD_CLOEXEC */, 3, 0, 0, 0);
        if (e >= 0) sw_set_err_fd((int)e);
        dv_syscall(33, lg, 2, 0, 0, 0, 0);
        dv_close(lg);
    }
    const char *c = argc > 1 ? argv[1] : "status", *a = argc > 2 ? argv[2] : "";
    char why[200];
    sw_mode = SW_CLI;
    if (!strcmp(c, "--screen")) {
        rec_keep_log(a);
        rec_cards();
        return rec_screen(a);
    }
    if (!strcmp(c, "own-start")) return own_start();
    if (!strcmp(c, "own-watch")) return own_watch((int)kstrtol(a, 0, 10));
    if (!strcmp(c, "own-back")) return cmd_undo(argc - 2, argv + 2);
    if (!strcmp(c, "own")) {
        static char t[8000];
        OUT("%s%s", rec_own(t, sizeof t) ? "Your own changes in DeviOS:\n" : "There are no own changes: everything is DeviOS's.\n", t);
        return 0;
    }
    if (!strcmp(c, "--keep")) { rec_move_told(); return rec_keep(1) ? 1 : 0; }
    if (!strcmp(c, "check") || !strcmp(c, "repair")) return cmd_check(c[0] == 'r');
    if (!strcmp(c, "drive")) {
        static struct rec_drive r;
        int fix = !strcmp(a, "repair"), rc = rec_drive_run(&r, fix, tty_prog);
        for (int i = 0; i < r.nsaid; i++) OUT("  %s\n", r.said[i]);
        if (rc) OUT("%s\n", r.why);
        else OUT("%s\n", r.found ? "The drive has damage. Repair it: dv-recovery drive repair" : r.mended ? "The drive was repaired." : "The drive is in order.");
        if (r.restart) OUT("Nothing can be written until the restart: type reboot.\n");
        return rc ? 1 : r.found ? 3 : 0;
    }
    if (!strcmp(c, "back")) {
        int rc = rec_go_back(tty_prog, why, sizeof why);
        OUT("%s\n", rc ? why : "Done. Restart to use it; the same command undoes it.");
        return rc ? 1 : 0;
    }
    if (!strcmp(c, "reset")) {
        int w = !strcmp(a, "look") ? REC_SET_LOOK : !strcmp(a, "session") ? REC_SET_SESSION : !strcmp(a, "network") ? REC_SET_NET : -1;
        if (w >= 0) {
            int rc = rec_reset(w, why, sizeof why);
            OUT("%s\n", rc < 0 ? why : rc ? "Nothing to reset." : "Done. Restart to use it.");
            return rc < 0;
        }
    }
    if (!strcmp(c, "next") && !strcmp(a, "ext4")) {
        static char w[500];
        if (rec_move_ask(w, sizeof w)) { OUT("Not possible: %s\n%s", w, rec_move_files()); return 1; }
        OUT("The next start moves this drive to ext4: restart with the command reboot. It takes some minutes and restarts by itself; leave the computer on.\n"
            "To take it back before that: dv-recovery next normal\n");
        return 0;
    }
    if (!strcmp(c, "next") && !strcmp(a, "normal")) {
        rec_move_forget();
        vfs_unlink(REC_DIR "/want");
        rec_ctl("sync");
        return 0;
    }
    if (!strcmp(c, "next") && (!strcmp(a, "recovery") || !strcmp(a, "safe"))) return rec_want(a) ? 1 : 0;
    if (!strcmp(c, "wrong")) {
        static char t[6000];
        rec_what_wrong(t, sizeof t);
        OUT("%s", t);
        return 0;
    }
    if (!strcmp(c, "status")) {
        struct rec_back b;
        char id[32], m[24];
        int n;
        rec_installed(id, sizeof id, &n);
        rec_back_info(&b);
        rec_proc("mode", m, sizeof m);
        OUT("This start: %s. Installed: build %s (%d).\n", m, id, n);
        if (b.can) OUT("Go %s: build %s (%d).\n", b.forward ? "forward again" : "back", b.id, b.number);
        else OUT("There is no other version to go to.\n");
        return 0;
    }
    OUT("dv-recovery status | check | repair | drive [repair] | back | wrong | reset look|session|network | next recovery|safe|normal|ext4 | own | own-back [--list|--yes] [--end-model]\n");
    return 2;
}
