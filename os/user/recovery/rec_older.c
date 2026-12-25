/* rec_older.c -- the check of DeviOS's files, and a package that was put back to its version before: the updater that did
 * not start (kernel/addons/update/devupd.c), "Use the previous version" of an app that kept crashing (dv-session), `pkg rollback NAME`.
 *
 * Its files are not those that this build's signed list names, and that is no damage: Repair must not bring back what was left.
 * What they should be says the signed list that has the installed version: the one of the build before (previous/_release), or of
 * the release whose updater went first.  Without such a list they are not looked at.  A part of rec_pkg.c, which includes it. */
static void older_find(struct uctx *c, const int *own)
{
    static const char *const from[] = { D_REL "/installed.json", D_FIRST };
    struct uctx *b[KARRAY_SIZE(from)] = { 0 };
    char path[160], why[160];
    for (int j = 0; j < c->m.npk; j++) {
        if (wk.mine[j] != 1) continue;
        ksnprintf(path, sizeof path, D_INST "/%s.json", c->m.pk[j].name);
        struct pman *m = pman_read(path, why, sizeof why);
        if (!m || !strcmp(m->version, c->m.pk[j].version)) { pman_free(m); continue; }
        struct uman *l = 0;
        for (size_t k = 0; k < KARRAY_SIZE(from) && !l; k++) {
            if (!b[k] && (b[k] = upd_ctx_new(-1)) && man_signed(b[k], from[k])) {
                upd_man_free(&b[k]->m);
                memset(&b[k]->m, 0, sizeof b[k]->m);
            }
            for (int x = 0; b[k] && x < b[k]->m.npk; x++)
                if (!strcmp(b[k]->m.pk[x].name, c->m.pk[j].name) && !strcmp(b[k]->m.pk[x].version, m->version)) l = &b[k]->m;
        }
        for (int i = 0; i < c->m.n; i++) {
            if (own[i] != j) continue;
            struct ufile *f = &c->m.f[i], *o = l ? upd_ufind(l->f, l->n, f->path) : 0;
            f->gone = !o;                    /* not looked at */
            if (!o) continue;
            f->size = o->size;
            strlcpy(f->sha, o->sha, sizeof f->sha);
            f->gz = o->gz;
            f->nd = 0;
        }
        klog(KLOG_NOTICE, "recovery: check: package %s is %s, put back from %s: %s", c->m.pk[j].name, m->version, c->m.pk[j].version,
             l ? "compared with the signed list that has it" : "its files are not looked at");
        pman_free(m);
    }
    for (size_t k = 0; k < KARRAY_SIZE(from); k++) if (b[k]) upd_ctx_free(b[k]);
}
