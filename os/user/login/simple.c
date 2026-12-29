/* simple.c -- an account's desktop.conf (simple.h, docs/accounts.md "Simple desktop"). */
#include "simple.h"
#include "accounts.h"
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

#define NR_FSYNC 74

static const char *const kind_words[] = { "app", "web", "help" };
const char *sd_kind_word(int kind) { return kind >= SDT_APP && kind <= SDT_HELP ? kind_words[kind] : "app"; }

static void tile(struct sd_conf *c, const char *label, int kind, const char *target, const char *arg)
{
    if (c->ntiles >= SD_TILES) return;
    struct sd_tile *t = &c->t[c->ntiles++];
    strlcpy(t->label, label, sizeof t->label);
    t->kind = kind;
    strlcpy(t->target, target, sizeof t->target);
    strlcpy(t->arg, arg, sizeof t->arg);
}

static void default_tiles(struct sd_conf *c)
{
    c->ntiles = 0;
    tile(c, "Internet", SDT_WEB, "https://www.google.com/", "");
    tile(c, "Email", SDT_WEB, "https://mail.google.com/", "");
    tile(c, "Photos", SDT_APP, "files", "~/Pictures");
    tile(c, "Card games", SDT_APP, "solitaire", "");
    tile(c, "Help", SDT_HELP, "", "");
}

void sd_defaults(struct sd_conf *c)
{
    memset(c, 0, sizeof *c);
    c->lock_min = -1;
    default_tiles(c);
}

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    size_t k = 0;
    while (s[k] == ' ' || s[k] == '\t') k++;
    if (k) memmove(s, s + k, strlen(s + k) + 1);
}

int sd_tile_parse(const char *v, struct sd_tile *t)
{
    char f[4][SD_TARGET];
    int n = 0;
    memset(f, 0, sizeof f);
    for (const char *s = v; n < 4; n++) {
        const char *e = strchr(s, '|');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l >= SD_TARGET) l = SD_TARGET - 1;
        memcpy(f[n], s, l);
        f[n][l] = 0;
        trim(f[n]);
        if (!e) { n++; break; }
        s = e + 1;
    }
    if (n < 2 || !f[0][0]) return -EINVAL;
    memset(t, 0, sizeof *t);
    strlcpy(t->label, f[0], sizeof t->label);
    t->kind = !strcmp(f[1], "web") ? SDT_WEB : !strcmp(f[1], "help") ? SDT_HELP : !strcmp(f[1], "app") ? SDT_APP : -1;
    if (t->kind < 0) return -EINVAL;
    strlcpy(t->target, f[2], sizeof t->target);
    strlcpy(t->arg, f[3], sizeof t->arg);
    if (t->kind != SDT_HELP && !t->target[0]) return -EINVAL;
    if (t->kind == SDT_WEB && strncasecmp(t->target, "https://", 8) && strncasecmp(t->target, "http://", 7)) return -EINVAL;
    return 0;
}

void sd_tile_text(const struct sd_tile *t, char *out, size_t cap)
{
    if (t->arg[0]) ksnprintf(out, cap, "%s|%s|%s|%s", t->label, sd_kind_word(t->kind), t->target, t->arg);
    else ksnprintf(out, cap, "%s|%s|%s", t->label, sd_kind_word(t->kind), t->target);
}

int sd_browser(const struct sd_conf *c, int (*there)(const char *id, char *out, size_t cap), char *out, size_t cap)
{
    char list[sizeof c->browser + 32];
    ksnprintf(list, sizeof list, "%s%schrome,firefox,browser", c->browser, c->browser[0] ? "," : "");
    for (char *s = list, *e; *s; s = *e ? e + 1 : e) {
        char one[48];
        for (e = s; *e && *e != ','; e++) { }
        size_t l = (size_t)(e - s);
        while (l && s[l - 1] == ' ') l--;
        while (l && *s == ' ') s++, l--;
        if (!l || l >= sizeof one) continue;
        memcpy(one, s, l);
        one[l] = 0;
        if (!strchr(one, '/') && there(one, out, cap)) return 1;
    }
    return 0;
}

void sd_browser_choose(struct sd_conf *c, const char *id)
{
    char was[sizeof c->browser];
    strlcpy(was, c->browser, sizeof was);
    strlcpy(c->browser, id, sizeof c->browser);
    for (char *s = was, *e; *s; s = *e ? e + 1 : e) {
        char one[48], have[sizeof c->browser + 2];
        for (e = s; *e && *e != ','; e++) { }
        size_t l = (size_t)(e - s), n = strlen(c->browser);
        while (l && s[l - 1] == ' ') l--;
        while (l && *s == ' ') s++, l--;
        if (!l || l >= sizeof one) continue;
        memcpy(one, s, l);
        one[l] = 0;
        ksnprintf(have, sizeof have, ",%s,", c->browser);
        char find[52];
        ksnprintf(find, sizeof find, ",%s,", one);
        if (strstr(have, find) || n + 1 + l >= sizeof c->browser) continue;     /* had it already; or it does not fit */
        c->browser[n] = ',';
        memcpy(c->browser + n + 1, one, l + 1);
    }
}

int sd_load_home(const char *home, struct sd_conf *c)
{
    sd_defaults(c);
    if (!home || home[0] != '/') return -ENOENT;
    char path[160];
    ksnprintf(path, sizeof path, "%s/.config/devios/" SD_NAME, home);
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(path, &d, &len, 16384) || !d) return -ENOENT;
    int ntile = 0;
    for (char *l = d; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        trim(l);
        char *eq = strchr(l, '=');
        if (l[0] != '#' && eq) {
            *eq = 0;
            char *k = l, *v = eq + 1;
            trim(k);
            trim(v);
            if (!strcmp(k, "simple")) c->simple = kstrtol(v, 0, 10) != 0;
            else if (!strcmp(k, "lock_after_min") && v[0]) { long m = kstrtol(v, 0, 10); c->lock_min = m < 0 ? 0 : m > 1440 ? 1440 : (int)m; }
            else if (!strcmp(k, "pointer")) { long p = kstrtol(v, 0, 10); c->pointer = p <= 0 ? 0 : p < 100 ? 100 : p > 300 ? 300 : (int)p; }
            else if (!strcmp(k, "browser")) strlcpy(c->browser, v, sizeof c->browser);
            else if (!strcmp(k, "assistant")) c->assistant = !strcmp(v, "chat") ? SDA_CHAT : SDA_BUILDER;
            else if (!strcmp(k, "icon") && c->nicons < SD_ICONS) {
                struct sd_tile t;
                if (!sd_tile_parse(v, &t) && t.kind != SDT_HELP) c->ic[c->nicons++] = t;
            }
            else if (!strcmp(k, "tile") && ntile < SD_TILES) {
                struct sd_tile t;
                if (!sd_tile_parse(v, &t)) {
                    if (!ntile) c->ntiles = 0;           /* the file's own list replaces the default one */
                    c->t[c->ntiles++] = t;
                    ntile++;
                }
            }
        }
        l = nl ? nl + 1 : 0;
    }
    c->tiles_set = ntile > 0;
    kmfree(d);
    return 0;
}

int sd_load_current(struct sd_conf *c, char *home, size_t cap)
{
    struct acct a;
    char h[ACCT_HOME];
    if (!acct_current(&a)) strlcpy(h, a.home, sizeof h);
    else {
        struct acct all[ACCT_MAX];
        acct_load(all, ACCT_MAX);                    /* no file: the implicit account; else account 1 signs in by itself */
        strlcpy(h, all[0].home, sizeof h);
    }
    if (home) strlcpy(home, h, cap);
    return sd_load_home(h, c);
}

int sd_pointer_pct(const struct sd_conf *c)
{
    if (c->pointer) return c->pointer;
    return c->simple ? 200 : 100;
}

int sd_save_home(const char *home, const struct sd_conf *c)
{
    if (!home || home[0] != '/') return -EINVAL;
    char dir[160], path[176], tmp[184];
    ksnprintf(dir, sizeof dir, "%s/.config/devios", home);
    vfs_mkdir_p(dir, 0755);
    ksnprintf(path, sizeof path, "%s/" SD_NAME, dir);
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    char *b = kmalloc(8192);
    if (!b) return -ENOMEM;
    int k = ksnprintf(b, 8192, "# this account's desktop (Settings > Accounts, Programs > Default browser; docs/accounts.md)\nsimple=%d\n", c->simple ? 1 : 0);
    if (c->lock_min >= 0) k += ksnprintf(b + k, 8192 - (size_t)k, "lock_after_min=%d\n", c->lock_min);
    if (c->pointer) k += ksnprintf(b + k, 8192 - (size_t)k, "pointer=%d\n", c->pointer);
    if (c->browser[0]) k += ksnprintf(b + k, 8192 - (size_t)k, "browser=%s\n", c->browser);
    if (c->assistant == SDA_CHAT) k += ksnprintf(b + k, 8192 - (size_t)k, "assistant=chat\n");
    for (int i = 0; c->tiles_set && i < c->ntiles && k < 7800; i++) {
        char t[360];
        sd_tile_text(&c->t[i], t, sizeof t);
        k += ksnprintf(b + k, 8192 - (size_t)k, "tile=%s\n", t);
    }
    for (int i = 0; i < c->nicons && k < 7800; i++) {
        char t[360];
        sd_tile_text(&c->ic[i], t, sizeof t);
        k += ksnprintf(b + k, 8192 - (size_t)k, "icon=%s\n", t);
    }
    dv_unlink(tmp);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    int rc = fd;
    if (fd >= 0) {
        long r = dv_write(fd, b, (size_t)k);
        rc = r == k ? 0 : r < 0 ? (int)r : -EIO;
        if (!rc) rc = (int)dv_syscall(NR_FSYNC, fd, 0, 0, 0, 0, 0);
        dv_close(fd);
        if (!rc) rc = dv_rename(tmp, path);
        if (rc) dv_unlink(tmp);
    }
    kmfree(b);
    return rc;
}
