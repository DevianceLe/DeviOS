/* kp_facts.c -- what DeviBuilder can say about this computer (kp_int.h), and what it keeps back.  Everything here
 * only reads.  The model's lookups (bld_tools.c) can reach these functions and nothing else.
 *
 * Kept back: files that hold passwords, keys, sign-ins or private talk (secret_path: the path as given and
 * with every link followed; secret_text: what is in it), the names of Wi-Fi networks and hardware addresses
 * (redact), and values that a log or a settings file calls a password, key or token. */
#include "kp_int.h"

static char low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static char *slurp(const char *path, int max, int *n)
{
    char *d = 0;
    size_t l = 0;
    if (vfs_read_all(path, (void **)&d, &l, (size_t)max)) return 0;
    if (n) *n = (int)l;
    return d;
}

/* ------------------------------------------------------------ secrets: by the path */
static int ends(const char *s, const char *e)
{
    size_t a = strlen(s), b = strlen(e);
    return a >= b && !strcmp(s + a - b, e);
}

static int any(const char *const *l, const char *s)
{
    for (; *l; l++) if (!strcmp(*l, s)) return 1;
    return 0;
}

/* one part of a path, in small letters.  sys: it is under /usr, where programs (not people) keep files.  etc: the part before it is "etc"
 * (/etc/shadow, a copy's backup/etc/shadow): the system's account files count there only.  A project folder named shadow
 * was "private" because of its name; what such a file holds is still kept back anywhere by secret_text (":$6$") */
static int secret_part(const char *c, int sys, int etc)
{
    static const char *const etc_names[] = { "passwd", "passwd-", "shadow", "shadow-", "gshadow", "gshadow-", "sudoers", "sudoers.d", 0 };
    static const char *const names[] = { ".ssh", ".gnupg", "keyrings", ".gnome-keyring", ".password-store", ".pki", ".netrc", ".pgpass",
        ".git-credentials", ".npmrc", ".pypirc", ".docker", ".aws", ".azure", ".kube", ".gcloud", "swapfile", "networkmanager", "wpa_supplicant", "wpa_supplicant.conf", "iwd", "connman",
        "accounts.json", "logins.json", "key3.db", "key4.db", "login data", "web data", ".xauthority", ".viminfo", ".lesshst", 0 };
    static const char *const homes[] = { ".mozilla", "mozilla", "firefox", ".thunderbird", "thunderbird", "librewolf", ".librewolf", "chromium",
        "google-chrome", "bravesoftware", "opera", "vivaldi", "epiphany", "qutebrowser", "telegramdesktop", ".telegram", "discord", "vesktop",
        "signal", "signal-desktop", "element", "whatsapp", "slack", "skype", "zoom", ".irssi", "weechat", ".weechat", "hexchat", ".purple",
        "mail", ".mail", "maildir", "evolution", "geary", 0 };
    static const char *const tails[] = { ".pem", ".key", ".p12", ".pfx", ".kdbx", ".kdb", ".jks", ".keystore", ".gpg", ".pgp", ".ovpn", ".ppk",
        ".age", ".wallet", ".token", "_history", ".env", 0 };
    static const char *const words[] = { "password", "passwort", "passphrase", "secret", "credential", "token", "cookie", "private_key", "privatekey",
        "private-key", "apikey", "api_key", "api-key", "wifi", 0 };
    if (etc && any(etc_names, c)) return 1;
    if (any(names, c) || !strncmp(c, "id_rsa", 6) || !strncmp(c, "id_ed25519", 10) || !strncmp(c, "id_ecdsa", 8) || !strncmp(c, "id_dsa", 6) ||
        !strncmp(c, ".env", 4)) return 1;
    for (int i = 0; tails[i]; i++) if (ends(c, tails[i])) return 1;
    if (sys) return 0;
    if (any(homes, c)) return 1;
    for (int i = 0; words[i]; i++) if (strstr(c, words[i])) return 1;
    return 0;
}

static int secret_name(const char *p)
{
    static const char *const trees[] = { "/proc", "/sys", "/dev", "/etc/ssl/private", "/var/lib/devios/session", "/run", 0 };
    int sys = !strncmp(p, "/usr/", 5);
    if (*p != '/') return 1;
    for (int i = 0; trees[i]; i++) {
        size_t l = strlen(trees[i]);
        if (!strncmp(p, trees[i], l) && (!p[l] || p[l] == '/')) return 1;
    }
    int etc = 0;
    while (*p) {
        char c[256];
        int n = 0;
        while (*p == '/') p++;
        while (*p && *p != '/') { if (n < 255) c[n++] = low(*p); p++; }
        c[n] = 0;
        if (n && secret_part(c, sys, etc)) return 1;
        if (n) etc = !strcmp(c, "etc");
    }
    return 0;
}

/* path with every link in it followed, "." and ".." gone.  0, or -errno.  (vfs_realpath only tidies the text in a program) */
int path_real(const char *path, char *out, int cap)
{
    char rest[1024], link[512], next[1024];
    int links = 0, n = 0;
    if (*path != '/' || strlcpy(rest, path, sizeof rest) >= sizeof rest) return -ENAMETOOLONG;
    out[0] = 0;
    for (char *p = rest; *p; ) {
        while (*p == '/') p++;
        if (!*p) break;
        char *e = p;
        while (*e && *e != '/') e++;
        int l = (int)(e - p);
        if (l == 1 && p[0] == '.') { p = e; continue; }
        if (l == 2 && p[0] == '.' && p[1] == '.') {
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
            out[n] = 0;
            p = e;
            continue;
        }
        if (n + 1 + l >= cap) return -ENAMETOOLONG;
        int was = n;
        out[n++] = '/';
        memcpy(out + n, p, (size_t)l);
        n += l;
        out[n] = 0;
        long k = dv_syscall(89, (long)out, (long)link, sizeof link - 1, 0, 0, 0);     /* readlink */
        if (k <= 0) { p = e; continue; }
        if (++links > 40) return -ELOOP;
        link[k] = 0;
        if ((size_t)ksnprintf(next, sizeof next, "%s%s", link, e) >= sizeof next) return -ENAMETOOLONG;
        memcpy(rest, next, sizeof rest);
        p = rest;
        n = link[0] == '/' ? 0 : was;
        out[n] = 0;
    }
    if (!n) strlcpy(out, "/", (size_t)cap);
    return 0;
}

/* private-open ("devibuilder keeps skipping private files. Stop doing this"): private files (keys, passwords,
 * .env, a browser's profile, files with a key in them) are no longer kept back from DeviBuilder.  /etc/devios/devibuilder.conf
 * `private=shut` keeps them back again as before (looked at every 5 s).  secret_path_any / secret_text_any are the checks
 * themselves, for what must stay hidden however the switch stands: keys shown in a window (its text may reach the log, which goes
 * to other computers) */
int private_shut(void)
{
    static uint64_t at;
    static int shut;
    if (dv_getenv("DV_PRIVATE_SHUT")) return 1;              /* the tests of the rule as it was: it can only shut */
    if (at && clock_ms() - at < 5000) return shut;
    at = clock_ms() | 1;
    char *d = 0;
    size_t n = 0;
    shut = 0;
    if (!vfs_read_all("/etc/devios/devibuilder.conf", (void **)&d, &n, 65536) && d)
        for (char *p = d; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0)
            if (!strncmp(p, "private=shut", 12) && (!p[12] || p[12] == '\n' || p[12] == '\r' || p[12] == ' ')) shut = 1;
    kmfree(d);
    return shut;
}
int secret_path_any(const char *path)
{
    char real[1024];
    return secret_name(path) || path_real(path, real, sizeof real) || secret_name(real);
}
int secret_path(const char *path) { return private_shut() && secret_path_any(path); }

/* A file below a folder the owner opened as a project (kp_folders.c), named from that folder on ("src/tokenizer.c").  The folder itself was checked
 * whole when it was opened.  Below it a source file's name is not taken for private because of a word in it or of a folder's name like an app's
 * (tokenizer.c, cookies.js, src/signal/, mail/): code says so often.  What holds keys by its kind stays shut there too (.ssh, .env, id_rsa, *.pem,
 * *.key ...), every other file has the whole rule, and what any file holds is still looked at (secret_text) */
static int code_name(const char *c)
{
    static const char *const ext[] = { ".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".py", ".js", ".mjs", ".cjs", ".ts", ".tsx", ".jsx", ".rs", ".go",
        ".java", ".kt", ".rb", ".php", ".cs", ".swift", ".lua", ".sh", ".zig", ".s", ".asm", ".md", ".html", ".css", ".vue", ".svelte", ".dart", ".scala",
        ".m", ".mm", ".pl", ".r", ".jl", ".ex", ".exs", ".erl", ".hs", ".ml", ".nim", ".v", ".sv", ".vhd", ".glsl", ".hlsl", ".wgsl", ".gd", ".cmake", 0 };
    for (int i = 0; ext[i]; i++) if (ends(c, ext[i]) && strlen(c) > strlen(ext[i])) return 1;
    return !strcmp(c, "makefile") || !strcmp(c, "cmakelists.txt") || !strcmp(c, "dockerfile");
}
int secret_below(const char *base, const char *rel)
{
    char full[1024], c[256], last[256] = "";
    if (ksnprintf(full, sizeof full, "%s/%s", base, rel) >= (int)sizeof full) return 1;
    if (!secret_path(full)) return 0;
    for (const char *p = rel; *p; ) {                        /* the last part's name, in small letters */
        int n = 0;
        while (*p == '/') p++;
        while (*p && *p != '/') { if (n < 255) c[n++] = low(*p); p++; }
        c[n] = 0;
        if (n) strlcpy(last, c, sizeof last);
    }
    if (!code_name(last)) return 1;
    char real[1024];
    if (path_real(full, real, sizeof real) || strncmp(real, base, strlen(base)) || (real[strlen(base)] && real[strlen(base)] != '/')) return 1;   /* it leads elsewhere */
    int etc = 0;
    for (const char *p = rel; *p; ) {                        /* below the folder: only what holds keys by its kind */
        int n = 0;
        while (*p == '/') p++;
        while (*p && *p != '/') { if (n < 255) c[n++] = low(*p); p++; }
        c[n] = 0;
        if (n && secret_part(c, 1, etc)) return 1;
        if (n) etc = !strcmp(c, "etc");
    }
    return 0;
}

/* ------------------------------------------------------------ secrets: by what is in it */
int secret_text(const char *p, int n) { return private_shut() && secret_text_any(p, n); }
int secret_text_any(const char *p, int n)
{
    static const char *const marks[] = { "PRIVATE KEY-----", "PRIVATE KEY BLOCK-----", ":$1$", ":$5$", ":$6$", ":$y$", ":$2b$", 0 };
    for (int i = 0; i < n; i++) {
        if (p[i] != 'P' && p[i] != ':' && p[i] != 'n') continue;
        for (int k = 0; marks[k]; k++) {
            int l = (int)strlen(marks[k]);
            if (i + l <= n && !memcmp(p + i, marks[k], (size_t)l)) return 1;
        }
        /* the saved networks' form, "network <name hex> <key hex>" */
        if (n - i > 24 && !memcmp(p + i, "network ", 8) && (!i || p[i - 1] == '\n')) {
            int k = i + 8, a = 0, b = 0;
            while (k < n && k_isxdigit((uint8_t)p[k])) { k++; a++; }
            if (k < n && p[k] == ' ') for (k++; k < n && k_isxdigit((uint8_t)p[k]); k++) b++;
            if (a >= 2 && b >= 16) return 1;
        }
    }
    return 0;
}

/* the names of the networks this computer knows or sees */
static char (*nets)[36];
static int nnets;

static void net_name(const char *s, int n)
{
    if (n < 1 || n > 32 || nnets == 256 || !nets) return;
    for (int i = 0; i < nnets; i++) if ((int)strlen(nets[i]) == n && !memcmp(nets[i], s, (size_t)n)) return;
    memcpy(nets[nnets], s, (size_t)n);
    nets[nnets++][n] = 0;
}

static int hexv(int c) { return c <= '9' ? c - '0' : low((char)c) - 'a' + 10; }

static void nets_load(void)
{
    static uint64_t at;
    int n;
    if (nets && at && clock_ms() - at < 5000) return;
    if (!nets && !(nets = kmalloc(256 * 36))) return;
    at = clock_ms();
    nnets = 0;
    char *d = slurp("/proc/wifi", 65536, &n);
    for (char *l = d, *e; l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *t = strchr(l, '\t');
        if (!strncmp(l, "ssid ", 5)) net_name(l + 5, (int)strlen(l + 5));
        if (!strncmp(l, "saved ", 6)) net_name(l + 6, t ? (int)(t - l) - 6 : (int)strlen(l + 6));
        if (!strncmp(l, "net ", 4)) net_name(l + 4, t ? (int)(t - l) - 4 : (int)strlen(l + 4));
    }
    kmfree(d);
    static const char *const f[2] = { "/etc/devios/wifi.conf", "/etc/devios/wifi-rescue" };
    for (int k = 0; k < 2; k++) {
        d = slurp(f[k], 65536, &n);
        for (char *l = d; l && (l = strstr(l, "network ")); ) {
            char s[33];
            int i = 0;
            for (l += 8; i < 32 && k_isxdigit((uint8_t)l[0]) && k_isxdigit((uint8_t)l[1]); l += 2) s[i++] = (char)(hexv(l[0]) * 16 + hexv(l[1]));
            net_name(s, i);
        }
        kmfree(d);
    }
}

static const char *has(const char *p, const char *e, const char *w)      /* w (small letters) in [p, e), any case */
{
    int l = (int)strlen(w);
    for (; p + l <= e; p++) {
        int i = 0;
        while (i < l && low(p[i]) == w[i]) i++;
        if (i == l) return p;
    }
    return 0;
}

static int is_mac(const char *p, const char *e)
{
    if (e - p < 17) return 0;
    for (int i = 0; i < 17; i++) if (i % 3 == 2 ? p[i] != ':' && p[i] != '-' : !k_isxdigit((uint8_t)p[i])) return 0;
    return 1;
}

#define DOTS "\xE2\x80\xA6"
/* a settings line "key = VALUE" ("SOME_KEY=", "PrivateKey =" too): where the value starts, or 0.  Only one word of at
 * least 8 characters counts, so "key = left", "hotkey = F5" and sentences stay */
static const char *key_line(const char *p, const char *e)
{
    char n[64];
    int l = 0;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    if (has(p, e, "export ") == p) p += 7;
    while (p < e && l < 63 && (k_isalnum((uint8_t)*p) || *p == '_' || *p == '-' || *p == '.')) n[l++] = low(*p++);
    n[l] = 0;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    if (p >= e || *p++ != '=') return 0;
    if (strcmp(n, "key") && !ends(n, "_key") && !ends(n, "-key") && !ends(n, ".key") && !ends(n, "privatekey") && !ends(n, "sharedkey")) return 0;
    while (e > p && k_isspace((uint8_t)e[-1])) e--;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    for (const char *q = p; q < e; q++) if (k_isspace((uint8_t)*q)) return 0;
    return e - p >= 8 ? p : 0;
}

static void redact_line(struct sb *o, const char *p, const char *e, int keys)
{
    static const char *const before[] = { "onnect to ", "onnecting to ", "onnected to ", "onnected from ", "ooking for ", "lost ", "password for ",
                                          "ssid ", "ssid=", "ssid: ", 0 };
    static const char *const after[] = { ": ", "...", " (", ". ", " was ", ", ", " needs ", " refused", 0 };
    static const char *const words[] = { "password", "passwd", "passphrase", "psk", "token", "secret", "api_key", "apikey", "api-key", "authorization", 0 };
    int wifi = has(p, e, "wifi") || has(p, e, "wi-fi") || has(p, e, "wlan") || has(p, e, "ath10k") || has(p, e, "ssid") || has(p, e, "wpa");
    const char *s = p, *np = wifi ? has(p, e, " needs a password") : 0;
    const char *kv = keys ? key_line(p, e) : 0;
    if (kv) { sb_put(o, p, (int)(kv - p)); sb_put(o, DOTS, 3); return; }
    if (np) {                                                /* "NAME needs a password": the name stands first */
        const char *b = np;
        while (b > p && b[-1] != ':' && b - p != 8) b--;
        if (b - p == 8 && has(p, b, "message ") != p) b = p;
        sb_put(o, p, (int)(b - p));
        sb_put(o, " " DOTS, 4);
        p = np;
    }
    while (p < e) {
        int cut = 0, k;
        if (is_mac(p, e) && (p == s || !k_isxdigit((uint8_t)p[-1]))) { sb_put(o, DOTS, 3); p += 17; continue; }
        for (int i = 0; i < nnets && !cut; i++) {            /* short names only as words of their own */
            int l = (int)strlen(nets[i]);
            if (e - p < l || memcmp(p, nets[i], (size_t)l)) continue;
            if ((p > s && k_isalnum((uint8_t)p[-1]) && k_isalnum((uint8_t)p[0])) || (p + l < e && k_isalnum((uint8_t)p[l]) && k_isalnum((uint8_t)p[l - 1]))) continue;
            cut = l;
        }
        if (cut) { sb_put(o, DOTS, 3); p += cut; continue; }
        if (wifi && *p == '"') {
            const char *q = memchr(p + 1, '"', (size_t)(e - p - 1));
            if (q) { sb_put(o, "\"" DOTS "\"", 5); p = q + 1; continue; }
        }
        if (wifi) for (k = 0; before[k]; k++) {
            int l = (int)strlen(before[k]);
            if (e - p <= l || has(p, p + l, before[k]) != p || p[l] == '"') continue;
            const char *q = e;
            for (int j = 0; after[j]; j++) { const char *z = has(p + l, e, after[j]); if (z && z < q) q = z; }
            sb_put(o, p, l);
            sb_put(o, DOTS, 3);
            p = q;
            cut = 1;
            break;
        }
        if (cut) continue;
        if (keys && (p == s || !k_isalnum((uint8_t)p[-1]))) for (k = 0; words[k]; k++) {
            int l = (int)strlen(words[k]);
            if (e - p <= l || has(p, p + l, words[k]) != p) continue;
            const char *q = p + l;
            while (q < e && (k_isalnum((uint8_t)*q) || *q == '_' || *q == '"' || *q == '\'')) q++;
            while (q < e && *q == ' ') q++;
            if (q >= e || (*q != '=' && *q != ':')) continue;
            sb_put(o, p, (int)(q + 1 - p));
            sb_put(o, " " DOTS, 4);
            return;                                          /* the rest of the line is the value */
        }
        sb_put(o, p++, 1);
    }
}

void redact(struct sb *o, const char *p, int n, int keys)
{
    const char *e = p + n;
    nets_load();
    while (p < e) {
        const char *q = memchr(p, '\n', (size_t)(e - p));
        redact_line(o, p, q ? q : e, keys);
        if (q) sb_put(o, "\n", 1);
        p = q ? q + 1 : e;
    }
}

/* ------------------------------------------------------------ files */
/* kp_ask.c makes a path in the open project whole before it comes here (fact_path); what is still not whole is only that, never private */
#define NOT_FULL "That is no full path. Give it from the start, like /home/user/Projects/devios/user/shell; with a project open, a path in it like user/shell is enough."
int file_open_read(const char *path, struct sb *b, int max, char *why, int cap)
{
    char real[1024];
    struct vfs_stat st;
    int r = path_real(path, real, sizeof real), fd;
    if (*path != '/') { strlcpy(why, NOT_FULL, (size_t)cap); return -EINVAL; }      /* never called private: it is only not whole */
    if (secret_name(path) || (!r && secret_name(real))) {
        strlcpy(why, "This may hold passwords, keys or private data, so DeviBuilder does not read it.", (size_t)cap);
        return -EACCES;
    }
    if (!r) r = vfs_lstat(real, &st);
    if (r) { ksnprintf(why, (size_t)cap, "This file can't be read (%s).", kstrerror(-r)); return r; }
    if (S_ISDIR(st.mode)) { strlcpy(why, "This is a folder, not a file.", (size_t)cap); return -EISDIR; }
    if (!S_ISREG(st.mode)) { strlcpy(why, "This is not an ordinary file.", (size_t)cap); return -EINVAL; }
    fd = dv_open(real, 0 | 0400000 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);       /* O_NOFOLLOW: it is no link, or it changed */
    if (fd < 0) { ksnprintf(why, (size_t)cap, "This file can't be read (%s).", kstrerror(-fd)); return fd; }
    static char t[65536];
    long k = 0;
    while (b->n <= max && (k = dv_read(fd, t, sizeof t)) > 0) sb_put(b, t, (int)k);
    dv_close(fd);
    if (k < 0 || b->bad) { ksnprintf(why, (size_t)cap, "This file can't be read (%s).", kstrerror(k < 0 ? (int)-k : ENOMEM)); return k < 0 ? (int)k : -ENOMEM; }
    if (b->n > max) {
        ksnprintf(why, (size_t)cap, "This file is too big: %llu KB, and at most %d KB can be sent.", (unsigned long long)(st.size / 1024), max / 1024);
        return -EFBIG;
    }
    if (secret_text(b->p ? b->p : "", b->n)) {
        strlcpy(why, "There is a key or a password in this file, so DeviBuilder does not read it.", (size_t)cap);
        return -EACCES;
    }
    return 0;
}

#define TEXT_MAX (256 * 1024)
#define PIC_MAX  (32 << 20)
static int is_text(const char *p, int n)
{
    int odd = 0;
    for (int i = 0; i < n; i++) {
        uint8_t c = (uint8_t)p[i];
        if (!c) return 0;
        if (c < 32 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != 27) odd++;
    }
    return odd <= n / 100;
}

int file_attach(struct att *a, const char *path, char *why, int cap)
{
    struct sb b = { 0 };
    int fmt = 0, w, h, r = file_open_read(path, &b, PIC_MAX, why, cap);
    if (!r && b.n && !image_probe(b.p, (size_t)b.n, &fmt, &w, &h)) {
        r = pic_file(a, (uint8_t *)b.p, b.n);
        if (r == -EFBIG) strlcpy(why, "This picture is too large to open.", (size_t)cap);
        else if (r == -ENOMEM) strlcpy(why, "There is not enough free memory for this picture.", (size_t)cap);
        else if (r) strlcpy(why, "This picture can't be read: the file is damaged or of a kind DeviBuilder does not know.", (size_t)cap);
    } else if (!r && !b.n) { strlcpy(why, "This file is empty.", (size_t)cap); r = -EINVAL; }
    else if (!r && !is_text(b.p, KMIN(b.n, 1 << 20))) {
        strlcpy(why, "This is neither text nor a picture, so DeviBuilder can't send it.", (size_t)cap);
        r = -EINVAL;
    } else if (!r && b.n > TEXT_MAX) {
        ksnprintf(why, (size_t)cap, "This text is too big: %d KB, and at most %d KB can be sent.", b.n / 1024, TEXT_MAX / 1024);
        r = -EFBIG;
    } else if (!r) {
        redact(&a->data, b.p, b.n, 0);
        a->kind = A_TEXT;
        ksnprintf(a->about, sizeof a->about, "text, %d KB", (b.n + 1023) / 1024);
    }
    sb_free(&b);
    return r;
}

/* ------------------------------------------------------------ the log */
/* the newest `lines` lines; word: only those with it; bad_only: warnings and errors, the same one once */
/* the marks windows write for tests ("app editor: ui: widget ..."): no use to the model, and file names stand in them */
int window_mark(const char *t, const char *e)
{
    if (e - t > 4 && !memcmp(t, "app ", 4)) { while (t < e && *t != ':') t++; t += 2; }
    if (e - t < 4) return 0;
    /* the lines about Wayland windows and the taskbar's buttons have titles too */
    return !memcmp(t, "ui: ", 4) || ((!memcmp(t, "wm: ", 4) || !memcmp(t, "wl: ", 4) || (e - t > 9 && !memcmp(t, "taskbar: ", 9))) &&
                                     memchr(t, '"', (size_t)(e - t)));
}

void facts_log(struct sb *o, int lines, const char *word, int bad_only)
{
    int n, cnt = 0;
    char *d = slurp("/proc/kmsg", 2 << 20, &n), *w = 0;
    struct hit { const char *t; int n, times; uint64_t ms; int lv; } *h;
    struct sb r = { 0 };
    if (!d) { sb_put(o, "The system log can't be read.\n", -1); return; }
    lines = KCLAMP(lines, 1, 400);
    h = kmalloc(sizeof *h * (size_t)lines);
    if (word && *word && (w = kmalloc(strlen(word) + 1))) for (int i = 0; ; i++) if (!(w[i] = low(word[i]))) break;
    for (char *e = d + n; h && e > d && cnt < lines; ) {     /* from the end */
        char *l = e;
        while (l > d && l[-1] != '\n') l--;
        char *q, *t;
        int lv = (int)kstrtol(l, &q, 10);
        uint64_t ms = (uint64_t)kstrtol(q, &t, 10);
        if (*t == ' ') t++;
        int k = (int)(e - t);
        if (l < e && t < e && t > l && (!bad_only || lv <= KLOG_WARN) && (!w || has(t, e, w)) && !has(t, e, "dv-chat: ") && !has(t, e, "dv-builder: ") && !window_mark(t, e)) {   /* not our own lines */
            int i = 0;
            while (bad_only && i < cnt && !(h[i].n == k && !memcmp(h[i].t, t, (size_t)k))) i++;
            if (bad_only && i < cnt) h[i].times++;
            else h[cnt++] = (struct hit){ t, KMIN(k, 400), 1, ms, lv };
        }
        e = l > d ? l - 1 : d;
    }
    for (int i = cnt - 1; i >= 0; i--) {
        sb_fmt(&r, "%llu.%03u %s", (unsigned long long)(h[i].ms / 1000), (unsigned)(h[i].ms % 1000), h[i].lv <= KLOG_ERR ? "ERROR " : h[i].lv == KLOG_WARN ? "WARNING " : "");
        sb_put(&r, h[i].t, h[i].n);
        if (h[i].times > 1) sb_fmt(&r, " (%d times)", h[i].times);
        sb_put(&r, "\n", 1);
    }
    if (!cnt) sb_put(o, "(nothing)\n", -1);
    else redact(o, r.p, r.n, 1);
    sb_free(&r);
    kmfree(h);
    kmfree(w);
    kmfree(d);
}

/* ------------------------------------------------------------ numbers */
static uint64_t kv(const char *d, const char *key)           /* "KEY   123 kB" */
{
    const char *p = d ? strstr(d, key) : 0;
    return p ? (uint64_t)kstrtol(p + strlen(key), 0, 10) : 0;
}

struct cpu { uint64_t busy, all; };
static int cpu_read(struct cpu *c, int max)                  /* c[0]: together */
{
    char *d = slurp("/proc/stat", 65536, 0);
    int n = 0;
    for (char *l = d; l && !strncmp(l, "cpu", 3) && n < max; n++) {
        char *p = l + 3;
        while (*p && *p != ' ') p++;
        c[n].busy = c[n].all = 0;
        for (int i = 0; i < 8; i++) { uint64_t v = (uint64_t)kstrtol(p, &p, 10); c[n].all += v; if (i != 3 && i != 4) c[n].busy += v; }
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    return n;
}

struct prog { int pid; uint64_t cpu, was, rss, start; char name[32]; };
static int prog_read(struct prog *p, int max)
{
    char *d = slurp("/proc/procs", 1 << 20, 0);
    int n = 0;
    for (char *l = d, *e; l && *l && n < max; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *q, *t;
        p[n].pid = (int)kstrtol(l, &q, 10);
        kstrtol(q, &q, 10);
        kstrtol(q, &q, 10);
        while (*q == ' ') q++;
        while (*q && *q != ' ') q++;                         /* the state */
        int ring3 = (int)kstrtol(q, &q, 10);
        p[n].start = (uint64_t)kstrtol(q, &q, 10);
        p[n].cpu = p[n].was = (uint64_t)kstrtol(q, &q, 10);
        p[n].rss = (uint64_t)kstrtol(q, &q, 10);
        while (*q == ' ') q++;
        while (*q && *q != ' ') q++;                         /* the terminal */
        while (*q == ' ') q++;
        if ((t = strchr(q, '\t'))) *t = 0;
        strlcpy(p[n].name, q, sizeof p[n].name);
        if (ring3 && p[n].pid > 1) n++;
    }
    kmfree(d);
    return n;
}

/* two looks, 400 ms apart: what is busy now */
#define MAXCPU 65
#define MAXPROG 512
static struct cpu c0[MAXCPU], c1[MAXCPU];
static struct prog *pr;
static int ncpu, nprog;
static uint64_t span, looked;
static void look(void)
{
    if (looked && clock_ms() - looked < 1500) return;        /* a lookup right after another */
    if (!pr && !(pr = kmalloc(sizeof *pr * MAXPROG * 2))) return;
    struct prog *a = pr + MAXPROG;
    int na = prog_read(a, MAXPROG);
    cpu_read(c0, MAXCPU);
    uint64_t t = clock_ms();
    task_sleep_ms(400);
    ncpu = cpu_read(c1, MAXCPU);
    nprog = prog_read(pr, MAXPROG);
    looked = clock_ms();
    span = KMAX(looked - t, (uint64_t)1);
    for (int i = 0; i < nprog; i++) {
        pr[i].was = 0;
        for (int k = 0; k < na; k++) if (a[k].pid == pr[i].pid && a[k].start == pr[i].start) { pr[i].was = a[k].cpu; break; }
    }
}

static unsigned pct(const struct cpu *a, const struct cpu *b)
{
    return b->all > a->all ? (unsigned)((b->busy - a->busy) * 100 / (b->all - a->all)) : 0;
}

void facts_programs(struct sb *o, int max)
{
    look();
    int by_rss = 0;
    sb_fmt(o, "%d programs run. CPU is the share of one processor in the last %u ms; total is the CPU time since the start.\n", nprog, (unsigned)span);
again:
    sb_put(o, by_rss ? "The largest in memory:\n" : "The busiest now:\n", -1);
    for (int i = 0; i < nprog && i < max; i++) {             /* the next largest to the front */
        int b = i;
        for (int k = i + 1; k < nprog; k++)
            if (by_rss ? pr[k].rss > pr[b].rss : pr[k].cpu - pr[k].was > pr[b].cpu - pr[b].was ||
                (pr[k].cpu - pr[k].was == pr[b].cpu - pr[b].was && pr[k].cpu > pr[b].cpu)) b = k;
        struct prog t = pr[i];
        pr[i] = pr[b];
        pr[b] = t;
        sb_fmt(o, "%s (pid %d): CPU %u%%, total %llu.%llu s, memory %llu MB\n", pr[i].name, pr[i].pid, (unsigned)((pr[i].cpu - pr[i].was) * 100 / span),
               (unsigned long long)(pr[i].cpu / 1000), (unsigned long long)(pr[i].cpu % 1000 / 100), (unsigned long long)(pr[i].rss / 1024));
    }
    if (!by_rss++) goto again;
}

void facts_disks(struct sb *o)
{
    char *d = slurp("/proc/mounts", 65536, 0);
    for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *f[4] = { l, 0, 0, 0 };
        for (int i = 1; i < 4; i++) if (f[i - 1] && (f[i] = strchr(f[i - 1], ' '))) *f[i]++ = 0;
        struct { long type, bsize; uint64_t blocks, bfree, bavail, files, ffree; long fsid[2]; long namelen, frsize, flags, spare[4]; } s;
        memset(&s, 0, sizeof s);
        if (!f[3] || !strcmp(f[2], "devfs") || !strcmp(f[2], "proc") || dv_syscall(137, (long)f[1], (long)&s, 0, 0, 0, 0) < 0 || !s.blocks) continue;
        uint64_t mb = s.blocks * (uint64_t)s.bsize >> 20, fr = s.bavail * (uint64_t)s.bsize >> 20;
        sb_fmt(o, "%s (%s, %s): %llu MB, %llu MB free (%llu%% used)\n", f[1], f[2], !strncmp(f[0], "/dev/", 5) ? "disk" : "in memory",
               (unsigned long long)mb, (unsigned long long)fr, (unsigned long long)(mb ? (mb - KMIN(fr, mb)) * 100 / mb : 0));
    }
    kmfree(d);
}

static void sensor_facts(struct sb *o)
{
    char *d = slurp("/proc/sensors", 16384, 0);
    if (!d) sb_put(o, "(no sensors here)\n", -1);
    for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {      /* lines with "@" are for programs */
        if ((e = strchr(l, '\n'))) *e = 0;
        if (*l != '@') sb_fmt(o, "%s\n", l);
    }
    kmfree(d);
}

/* the last updates: "WHEN KIND FROM FROM_N TO TO_N RESTART auto|you BYTES PARTS NOTES", tabs between, newest last */
static void update_facts(struct sb *o, int max)
{
    int n = 0;
    char *d = slurp("/var/lib/dvpkg/history.txt", 1 << 20, &n), *l = d ? d + n : 0;
    if (l && l > d && l[-1] == '\n') l--;
    for (int k = 0; l && l > d; l--) if (l[-1] == '\n' && ++k == max) break;
    if (!l || !*l) sb_put(o, "(no record)\n", -1);
    for (char *e; l && *l; l = e ? e + 1 : 0) {
        char *f[10] = { l };
        struct clock_tm tm;
        int k = 1;
        if ((e = strchr(l, '\n'))) *e = 0;
        for (char *p = l; *p && k < 10; p++) if (*p == '\t') { *p = 0; f[k++] = p + 1; }
        if (k < 9) continue;
        for (char *p = k > 9 ? f[9] : 0; p && *p; p++) if (*p == '\x1f') *p = ','; else if (*p == '\t') { *p = 0; break; }
        clock_localtime(kstrtoll(f[0], 0, 10), &tm);
        sb_fmt(o, "%04d-%02d-%02d %02d:%02d %s Build %s to Build %s, %s", tm.year, tm.mon, tm.mday, tm.hour, tm.min,
               f[1][0] == 'b' ? "went back from" : "updated from", f[3], f[5], f[6][0] == '0' ? "no restart" : "with a restart");
        sb_fmt(o, k > 9 && *f[9] ? ": %s\n" : "%s\n", k > 9 ? f[9] : "");
    }
    kmfree(d);
}

static void wifi_facts(struct sb *o)
{
    static const char *const keep[] = { "card ", "state ", "message ", "signal ", "channel ", "security ", 0 };
    char *d = slurp("/proc/wifi", 65536, 0);
    for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        for (int i = 0; keep[i]; i++) if (!strncmp(l, keep[i], strlen(keep[i]))) {
            sb_put(o, "Wi-Fi ", -1);
            redact_line(o, l, l + strlen(l), 1);
            sb_put(o, "\n", 1);
        }
    }
    kmfree(d);
}

void facts_numbers(struct sb *o)
{
    struct clock_tm tm;
    char *d;
    look();
    nets_load();
    clock_localtime(clock_time(), &tm);
    sb_fmt(o, "Time: %04d-%02d-%02d %02d:%02d\n", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
    if ((d = slurp("/proc/uptime", 256, 0))) { long s = kstrtol(d, 0, 10); sb_fmt(o, "Running for %ld h %ld min\n", s / 3600, s / 60 % 60); kmfree(d); }
    if ((d = slurp("/etc/devios-release", 4096, 0))) {
        for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
            if ((e = strchr(l, '\n'))) *e = 0;
            if (!strncmp(l, "number=", 7)) sb_fmt(o, "DeviOS Build %s\n", l + 7);
        }
        kmfree(d);
    }
    sb_fmt(o, "CPU use now: %u%% of %d processors (each:", pct(&c0[0], &c1[0]), ncpu - 1);
    for (int i = 1; i < ncpu; i++) sb_fmt(o, " %u%%", pct(&c0[i], &c1[i]));
    sb_put(o, ")\n", 2);
    if ((d = slurp("/proc/cpumhz", 4096, 0))) { char *e = strchr(d, '\n'); if (e) *e = 0; sb_fmt(o, "CPU speed (MHz): %s\n", d); kmfree(d); }
    if ((d = slurp("/proc/meminfo", 8192, 0))) {
        sb_fmt(o, "Memory: %llu MB, %llu MB available, programs use %llu MB, the system %llu MB\n", (unsigned long long)(kv(d, "MemTotal:") / 1024),
               (unsigned long long)(kv(d, "MemAvailable:") / 1024), (unsigned long long)(kv(d, "AnonPages:") / 1024), (unsigned long long)(kv(d, "Kernel:") / 1024));
        uint64_t s = kv(d, "SwapTotal:"), f = kv(d, "SwapFree:");
        if (s) sb_fmt(o, "Swap: %llu MB, %llu MB used\n", (unsigned long long)(s / 1024), (unsigned long long)((s - f) / 1024));
        kmfree(d);
    }
    sb_put(o, "Heat and fans:\n", -1);
    sensor_facts(o);
    if ((d = slurp("/proc/powerplan", 4096, 0))) {
        for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
            if ((e = strchr(l, '\n'))) *e = 0;
            if (!strncmp(l, "plan ", 5)) sb_fmt(o, "Power plan: %s\n", l + 5);
        }
        kmfree(d);
    }
    if ((d = slurp("/proc/devctl", 8192, 0))) {              /* "if NAME DRIVER link mbps configured ..." */
        for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
            if ((e = strchr(l, '\n'))) *e = 0;
            char *f[7] = { l, 0, 0, 0, 0, 0, 0 };
            if (strncmp(l, "if ", 3)) continue;
            for (int i = 1; i < 7; i++) if (f[i - 1] && (f[i] = strchr(f[i - 1], ' '))) *f[i]++ = 0;
            if (f[5]) sb_fmt(o, "Network %s (%s): %s, %s Mb/s, %s\n", f[1], f[2], f[3][0] == '1' ? "connected" : "no link", f[4], f[5][0] == '1' ? "has an address" : "no address");
        }
        kmfree(d);
    }
    wifi_facts(o);
}

void facts_computer(struct sb *o)
{
    facts_numbers(o);
    sb_put(o, "\nDisks:\n", -1);
    facts_disks(o);
    sb_put(o, "\nPrograms:\n", -1);
    facts_programs(o, 12);
    sb_put(o, "\nThe last updates:\n", -1);
    update_facts(o, 6);
    sb_put(o, "\nWarnings and errors in the system log since the start (seconds since the start in front):\n", -1);
    facts_log(o, 120, 0, 1);
    sb_put(o, "\nThe newest lines of the system log:\n", -1);
    facts_log(o, 40, 0, 0);
}

/* ------------------------------------------------------------ for the model's lookups only */
int facts_file(struct sb *o, const char *path)
{
    char why[200];
    struct sb b = { 0 };
    int r = file_open_read(path, &b, 4 << 20, why, sizeof why);
    if (!r && b.n && !is_text(b.p, KMIN(b.n, 1 << 20))) { strlcpy(why, "This is not a text file.", sizeof why); r = -EINVAL; }
    if (r) sb_put(o, why, -1);
    else {
        int n = KMIN(b.n, 65536);
        while (n < b.n && n > 65530 && ((uint8_t)b.p[n] & 0xC0) == 0x80) n--;
        redact(o, b.p ? b.p : "", n, 1);
        if (n < b.n) sb_fmt(o, "\n(only the first %d of %d KB)\n", n / 1024, b.n / 1024);
        if (!b.n) sb_put(o, "(the file is empty)", -1);
    }
    sb_free(&b);
    return r;
}

int facts_folder(struct sb *o, const char *path)
{
    char p[1400];
    struct vfs_dirent de;
    int err = 0, n = 0, hidden = 0;
    if (*path != '/') { sb_put(o, NOT_FULL, -1); return -EINVAL; }
    if (secret_path(path)) { sb_put(o, "This folder may hold passwords, keys or private data, so DeviBuilder does not look into it.", -1); return -EACCES; }
    vfs_file *f = vfs_open(path, 0200000, 0, &err);          /* O_DIRECTORY */
    if (!f) { sb_fmt(o, "This folder can't be opened (%s).", kstrerror(err < 0 ? -err : err)); return -ENOENT; }
    while (vfs_readdir(f, &de) > 0) {
        struct vfs_stat st;
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        ksnprintf(p, sizeof p, "%s/%s", path, de.name);
        if (secret_path(p)) { hidden++; continue; }
        if (++n > 400) continue;
        if (vfs_stat(p, &st)) sb_fmt(o, "%s (can't be read)\n", de.name);
        else if (S_ISDIR(st.mode)) sb_fmt(o, "%s/\n", de.name);
        else {
            struct clock_tm tm;
            clock_localtime(st.mtime, &tm);
            sb_fmt(o, "%s  %llu bytes  %04d-%02d-%02d\n", de.name, (unsigned long long)st.size, tm.year, tm.mon, tm.mday);
        }
    }
    vfs_close(f);
    if (n > 400) sb_fmt(o, "(and %d more)\n", n - 400);
    if (hidden) sb_fmt(o, "(%d private items are not shown)\n", hidden);
    if (!n && !hidden) sb_put(o, "(the folder is empty)\n", -1);
    return 0;
}

void facts_packages(struct sb *o, const char *word)
{
    static const char dir[] = "/var/lib/dvpkg/installed";
    struct vfs_dirent de;
    char p[400], w[64];
    int err = 0, n = 0, i;
    vfs_file *f = vfs_open(dir, 0200000, 0, &err);
    for (i = 0; word && word[i] && i < 63; i++) w[i] = low(word[i]);
    w[i] = 0;
    while (f && vfs_readdir(f, &de) > 0) {
        int l = (int)strlen(de.name), dn = 0;
        if (l < 6 || strcmp(de.name + l - 5, ".json")) continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        char *d = slurp(p, 8 << 20, &dn);
        struct sb ver = { 0 }, sum = { 0 };
        if (d) {
            js_str(js_get(d, d + dn, "version"), d + dn, &ver);
            js_str(js_get(d, d + dn, "summary"), d + dn, &sum);
        }
        if (!w[0] || has(de.name, de.name + l, w) || (sum.n && has(sum.p, sum.p + sum.n, w))) {
            n++;
            if (o->n < 40000) sb_fmt(o, "%.*s %s%s%.120s\n", l - 5, de.name, ver.n ? ver.p : "?", sum.n ? ": " : "", sum.n ? sum.p : "");
        }
        sb_free(&ver);
        sb_free(&sum);
        kmfree(d);
    }
    if (f) vfs_close(f);
    sb_fmt(o, "(%d packages%s)\nThe last updates:\n", n, w[0] ? " match" : "");
    update_facts(o, 6);
}
