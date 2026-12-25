/* filesystem.cpp -- files and directories, through the C library's POSIX functions */
#include <filesystem>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace std {
namespace filesystem {

/* Every function is written with an error_code; the other form calls it and throws. */
static void check(const char *who, const error_code &e, const path &a, const path &b = path()) { if (e) throw filesystem_error(who, a, b, e); }
static void put(error_code &e, int no) noexcept { e.assign(no, generic_category()); }
static bool ok(int r, error_code &e) noexcept { if (r == 0) { e.clear(); return true; } put(e, errno); return false; }
static bool missing(int no) noexcept { return no == ENOENT || no == ENOTDIR; }

static file_type kind(mode_t m) noexcept
{
    return S_ISREG(m) ? file_type::regular : S_ISDIR(m) ? file_type::directory : S_ISLNK(m) ? file_type::symlink : S_ISBLK(m) ? file_type::block : S_ISCHR(m) ? file_type::character
        : S_ISFIFO(m) ? file_type::fifo : S_ISSOCK(m) ? file_type::socket : file_type::unknown;
}
static file_status look(const path &p, bool follow, struct stat &s, error_code &e) noexcept
{
    if (ok(follow ? ::stat(p.c_str(), &s) : ::lstat(p.c_str(), &s), e)) return file_status(kind(s.st_mode), static_cast<perms>(s.st_mode & 07777));
    if (missing(e.value())) return file_status(file_type::not_found);
    return file_status(e.value() == EOVERFLOW ? file_type::unknown : file_type::none);
}
file_status status(const path &p, error_code &e) noexcept { struct stat s; return look(p, true, s, e); }
file_status symlink_status(const path &p, error_code &e) noexcept { struct stat s; return look(p, false, s, e); }
file_status status(const path &p) { error_code e; const file_status s = status(p, e); if (s.type() == file_type::none) check("status", e, p); return s; }
file_status symlink_status(const path &p) { error_code e; const file_status s = symlink_status(p, e); if (s.type() == file_type::none) check("symlink_status", e, p); return s; }

/* ------------------------------------------------------------------ paths of files */
path current_path(error_code &e)
{
    char *s = ::getcwd(nullptr, 0);
    if (!ok(s ? 0 : -1, e)) return path();
    path p(s);
    free(s);
    return p;
}
path current_path() { error_code e; path p = current_path(e); check("cannot get current path", e, path()); return p; }
void current_path(const path &p, error_code &e) noexcept { ok(::chdir(p.c_str()), e); }
void current_path(const path &p) { error_code e; current_path(p, e); check("cannot set current path", e, p); }
path absolute(const path &p, error_code &e)
{
    e.clear();
    if (p.is_absolute()) return p;
    if (p.empty()) { put(e, EINVAL); return path(); }
    const path c = current_path(e);
    return e ? path() : c / p;
}
path absolute(const path &p) { error_code e; path r = absolute(p, e); check("cannot make absolute path", e, p); return r; }
path canonical(const path &p, error_code &e)
{
    char *s = ::realpath(p.c_str(), nullptr);
    if (!ok(s ? 0 : -1, e)) return path();
    path r(s);
    free(s);
    return r;
}
path canonical(const path &p) { error_code e; path r = canonical(p, e); check("cannot make canonical path", e, p); return r; }
path weakly_canonical(const path &p, error_code &e)
{
    path head, r;
    auto i = p.begin();
    const auto end = p.end();
    for (; i != end; ++i) {                                 /* as far as it exists */
        const path t = head / *i;
        const file_status s = status(t, e);
        if (s.type() == file_type::none) return path();
        if (!exists(s)) break;
        head = t;
    }
    e.clear();
    if (!head.empty()) { r = canonical(head, e); if (e) return path(); }
    for (; i != end; ++i) r /= *i;
    return r.lexically_normal();
}
path weakly_canonical(const path &p) { error_code e; path r = weakly_canonical(p, e); check("cannot make canonical path", e, p); return r; }
path relative(const path &p, const path &b, error_code &e)
{
    const path x = weakly_canonical(p, e);
    if (e) return path();
    const path y = weakly_canonical(b, e);
    return e ? path() : x.lexically_relative(y);
}
path relative(const path &p, const path &b) { error_code e; path r = relative(p, b, e); check("cannot make relative path", e, p, b); return r; }
path proximate(const path &p, const path &b, error_code &e)
{
    const path x = weakly_canonical(p, e);
    if (e) return path();
    const path y = weakly_canonical(b, e);
    return e ? path() : x.lexically_proximate(y);
}
path proximate(const path &p, const path &b) { error_code e; path r = proximate(p, b, e); check("cannot make proximate path", e, p, b); return r; }
path temp_directory_path(error_code &e)
{
    const char *s = nullptr;
    for (const char *n : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"}) if (!s) s = getenv(n);
    path p(s ? s : "/tmp");
    const file_status t = status(p, e);
    if (e) return path();
    if (!is_directory(t)) { put(e, ENOTDIR); return path(); }
    return p;
}
path temp_directory_path() { error_code e; path p = temp_directory_path(e); check("temp_directory_path", e, p); return p; }
path read_symlink(const path &p, error_code &e)
{
    std::string s(256, '\0');
    for (;;) {
        const ssize_t n = ::readlink(p.c_str(), &s[0], s.size());
        if (!ok(n < 0 ? -1 : 0, e)) return path();
        if (static_cast<size_t>(n) < s.size()) { s.resize(static_cast<size_t>(n)); return path(static_cast<std::string &&>(s)); }
        s.resize(s.size() * 2);
    }
}
path read_symlink(const path &p) { error_code e; path r = read_symlink(p, e); check("read_symlink", e, p); return r; }

/* ------------------------------------------------------------------ copying */
static bool has(copy_options o, copy_options bit) noexcept { return (o & bit) != copy_options::none; }
static bool move_bytes(int in, int out) noexcept
{
    static const size_t size = 1 << 16;
    char *b = static_cast<char *>(malloc(size));
    if (!b) { errno = ENOMEM; return false; }
    bool good = false;
    for (;;) {
        const ssize_t n = ::read(in, b, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { good = n == 0; break; }
        ssize_t k = 0;
        while (k < n) { const ssize_t w = ::write(out, b + k, static_cast<size_t>(n - k)); if (w < 0 && errno == EINTR) continue; if (w <= 0) break; k += w; }
        if (k < n) break;
    }
    const int no = errno;
    free(b);
    errno = no;
    return good;
}
bool copy_file(const path &from, const path &to, copy_options o, error_code &e)
{
    struct stat a, b;
    const file_status f = look(from, true, a, e);
    if (e) return false;
    if (!is_regular_file(f)) { put(e, EINVAL); return false; }
    const file_status t = look(to, true, b, e);
    if (e && t.type() != file_type::not_found) return false;
    e.clear();
    if (exists(t)) {
        if (!is_regular_file(t)) { put(e, EINVAL); return false; }
        if (a.st_dev == b.st_dev && a.st_ino == b.st_ino) { put(e, EEXIST); return false; }
        if (has(o, copy_options::skip_existing)) return false;
        if (has(o, copy_options::update_existing)) { if (a.st_mtim.tv_sec < b.st_mtim.tv_sec || (a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec <= b.st_mtim.tv_nsec)) return false; }
        else if (!has(o, copy_options::overwrite_existing)) { put(e, EEXIST); return false; }
    }
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) { put(e, errno); return false; }
    const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (exists(t) ? O_TRUNC : O_EXCL), S_IWUSR);
    if (out < 0) { put(e, errno); ::close(in); return false; }
    const bool good = ::fchmod(out, a.st_mode & 07777) == 0 && move_bytes(in, out);
    const int no = errno;
    ::close(in);
    if (::close(out) != 0 && good) { put(e, errno); return false; }
    if (!good) put(e, no);
    return good;
}
bool copy_file(const path &a, const path &b, copy_options o) { error_code e; const bool r = copy_file(a, b, o, e); check("cannot copy file", e, a, b); return r; }
void copy_symlink(const path &from, const path &to, error_code &e) noexcept
{
    _CXX_TRY { const path t = read_symlink(from, e); if (!e) create_symlink(t, to, e); }
    _CXX_CATCH_ALL { put(e, ENOMEM); }
}
void copy_symlink(const path &a, const path &b) { error_code e; copy_symlink(a, b, e); check("cannot copy symlink", e, a, b); }
static const copy_options inside = static_cast<copy_options>(0x8000);      /* copy() called itself */
void copy(const path &from, const path &to, copy_options o, error_code &e)
{
    const bool links = has(o, copy_options::copy_symlinks), skip = has(o, copy_options::skip_symlinks), make = has(o, copy_options::create_symlinks);
    struct stat a, b;
    const file_status f = look(from, !(links || skip || make), a, e);
    if (e) return;
    const file_status t = look(to, !(skip || make), b, e);
    if (e && t.type() != file_type::not_found) return;
    e.clear();
    if (exists(t) && a.st_dev == b.st_dev && a.st_ino == b.st_ino) { put(e, EEXIST); return; }
    if (is_other(f) || is_other(t)) { put(e, EINVAL); return; }
    if (is_directory(f) && is_regular_file(t)) { put(e, EISDIR); return; }
    if (is_symlink(f)) {
        if (skip) return;
        if (!exists(t) && links) copy_symlink(from, to, e); else put(e, exists(t) && links ? EEXIST : EINVAL);
        return;
    }
    if (is_regular_file(f)) {
        if (has(o, copy_options::directories_only)) return;
        if (make) create_symlink(from, to, e);
        else if (has(o, copy_options::create_hard_links)) create_hard_link(from, to, e);
        else if (is_directory(t)) copy_file(from, to / from.filename(), o, e);
        else copy_file(from, to, o, e);
        return;
    }
    if (is_directory(f)) {
        if (make) { put(e, EISDIR); return; }
        if (!has(o, copy_options::recursive) && (o & ~inside) != copy_options::none) return;
        if (has(o, inside) && !has(o, copy_options::recursive)) return;
        if (!exists(t)) { create_directory(to, from, e); if (e) return; }
        for (directory_iterator i(from, e), end; !e && i != end; i.increment(e)) { copy(i->path(), to / i->path().filename(), o | inside, e); if (e) return; }
    }
}
void copy(const path &a, const path &b, copy_options o) { error_code e; copy(a, b, o, e); check("cannot copy", e, a, b); }

/* ------------------------------------------------------------------ making */
static bool make_dir(const path &p, mode_t m, error_code &e) noexcept
{
    if (ok(::mkdir(p.c_str(), m), e)) return true;
    if (e.value() == EEXIST) { error_code f; if (is_directory(p, f)) e.clear(); }
    return false;
}
bool create_directory(const path &p, error_code &e) noexcept { return make_dir(p, 0777, e); }
bool create_directory(const path &p) { error_code e; const bool r = create_directory(p, e); check("cannot create directory", e, p); return r; }
bool create_directory(const path &p, const path &like, error_code &e) noexcept
{
    struct stat s;
    if (!ok(::stat(like.c_str(), &s), e)) return false;
    if (!S_ISDIR(s.st_mode)) { put(e, ENOTDIR); return false; }
    return make_dir(p, s.st_mode & 07777, e);
}
bool create_directory(const path &p, const path &like) { error_code e; const bool r = create_directory(p, like, e); check("cannot create directory", e, p, like); return r; }
bool create_directories(const path &p, error_code &e)
{
    if (p.empty()) { put(e, ENOENT); return false; }
    const file_status s = status(p, e);
    if (is_directory(s)) return false;
    if (exists(s)) { put(e, ENOTDIR); return false; }
    if (e && !missing(e.value())) return false;
    bool made = false;
    path t;
    for (const path &n : p) {
        if (n.empty()) continue;                            /* a / at the end */
        t /= n;
        if (n == "." || n == "..") continue;
        made = make_dir(t, 0777, e);
        if (e) { if (e.value() == EEXIST) put(e, ENOTDIR); return false; }
    }
    e.clear();
    return made;
}
bool create_directories(const path &p) { error_code e; const bool r = create_directories(p, e); check("cannot create directories", e, p); return r; }
void create_symlink(const path &to, const path &p, error_code &e) noexcept { ok(::symlink(to.c_str(), p.c_str()), e); }
void create_symlink(const path &to, const path &p) { error_code e; create_symlink(to, p, e); check("cannot create symlink", e, to, p); }
void create_directory_symlink(const path &to, const path &p, error_code &e) noexcept { create_symlink(to, p, e); }
void create_directory_symlink(const path &to, const path &p) { error_code e; create_symlink(to, p, e); check("cannot create directory symlink", e, to, p); }
void create_hard_link(const path &to, const path &p, error_code &e) noexcept { ok(::link(to.c_str(), p.c_str()), e); }
void create_hard_link(const path &to, const path &p) { error_code e; create_hard_link(to, p, e); check("cannot create hard link", e, to, p); }

/* ------------------------------------------------------------------ asking */
bool equivalent(const path &p, const path &q, error_code &e) noexcept
{
    struct stat a, b;
    return ok(::stat(p.c_str(), &a), e) && ok(::stat(q.c_str(), &b), e) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
bool equivalent(const path &p, const path &q) { error_code e; const bool r = equivalent(p, q, e); check("cannot check file equivalence", e, p, q); return r; }
uintmax_t file_size(const path &p, error_code &e) noexcept
{
    struct stat s;
    if (!ok(::stat(p.c_str(), &s), e)) return static_cast<uintmax_t>(-1);
    if (S_ISREG(s.st_mode)) return static_cast<uintmax_t>(s.st_size);
    put(e, S_ISDIR(s.st_mode) ? EISDIR : ENOTSUP);
    return static_cast<uintmax_t>(-1);
}
uintmax_t file_size(const path &p) { error_code e; const uintmax_t r = file_size(p, e); check("cannot get file size", e, p); return r; }
uintmax_t hard_link_count(const path &p, error_code &e) noexcept { struct stat s; return ok(::stat(p.c_str(), &s), e) ? static_cast<uintmax_t>(s.st_nlink) : static_cast<uintmax_t>(-1); }
uintmax_t hard_link_count(const path &p) { error_code e; const uintmax_t r = hard_link_count(p, e); check("cannot get link count", e, p); return r; }
bool is_empty(const path &p, error_code &e)
{
    struct stat s;
    const file_status t = look(p, true, s, e);
    if (e) return false;
    if (is_directory(t)) { const directory_iterator i(p, e); return !e && i == directory_iterator(); }
    if (is_regular_file(t)) return s.st_size == 0;
    put(e, ENOTSUP);
    return false;
}
bool is_empty(const path &p) { error_code e; const bool r = is_empty(p, e); check("cannot check if file is empty", e, p); return r; }
file_time_type last_write_time(const path &p, error_code &e) noexcept
{
    struct stat s;
    return ok(::stat(p.c_str(), &s), e) ? file_time_type(chrono::nanoseconds(s.st_mtim.tv_sec * 1000000000L + s.st_mtim.tv_nsec)) : file_time_type::min();
}
file_time_type last_write_time(const path &p) { error_code e; const file_time_type r = last_write_time(p, e); check("cannot get file time", e, p); return r; }
void last_write_time(const path &p, file_time_type t, error_code &e) noexcept
{
    const long n = t.time_since_epoch().count(), rest = n % 1000000000, part = rest < 0 ? rest + 1000000000 : rest;
    struct timespec s[2] = {};
    s[0].tv_nsec = UTIME_OMIT;
    s[1].tv_sec = (n - part) / 1000000000;
    s[1].tv_nsec = part;
    ok(::utimensat(AT_FDCWD, p.c_str(), s, 0), e);
}
void last_write_time(const path &p, file_time_type t) { error_code e; last_write_time(p, t, e); check("cannot set file time", e, p); }
void permissions(const path &p, perms m, perm_options o, error_code &e)
{
    const bool add = (o & perm_options::add) == perm_options::add, off = (o & perm_options::remove) == perm_options::remove, put_all = (o & perm_options::replace) == perm_options::replace, link = (o & perm_options::nofollow) == perm_options::nofollow;
    if (add + off + put_all != 1) { put(e, EINVAL); return; }
    m &= perms::mask;
    struct stat s;
    if (add || off || link) {
        const file_status t = look(p, !link, s, e);
        if (e) return;
        if (add) m |= t.permissions(); else if (off) m = t.permissions() & ~m;
        if (link && !is_symlink(t)) { ok(::chmod(p.c_str(), static_cast<mode_t>(m)), e); return; }
    }
    ok(::fchmodat(AT_FDCWD, p.c_str(), static_cast<mode_t>(m), link ? AT_SYMLINK_NOFOLLOW : 0), e);
}
void permissions(const path &p, perms m, perm_options o) { error_code e; permissions(p, m, o, e); check("cannot set permissions", e, p); }
space_info space(const path &p, error_code &e) noexcept
{
    struct statvfs s;
    if (!ok(::statvfs(p.c_str(), &s), e)) return {static_cast<uintmax_t>(-1), static_cast<uintmax_t>(-1), static_cast<uintmax_t>(-1)};
    const uintmax_t u = s.f_frsize ? s.f_frsize : s.f_bsize;
    return {s.f_blocks * u, s.f_bfree * u, s.f_bavail * u};
}
space_info space(const path &p) { error_code e; const space_info r = space(p, e); check("cannot get free space", e, p); return r; }

/* ------------------------------------------------------------------ moving and removing */
bool remove(const path &p, error_code &e) noexcept
{
    if (ok(::remove(p.c_str()), e)) return true;
    if (e.value() == ENOENT) e.clear();
    return false;
}
bool remove(const path &p) { error_code e; const bool r = remove(p, e); check("cannot remove", e, p); return r; }
/* goes through open directories, so that nobody can lead it elsewhere by putting a link in place of a directory */
static uintmax_t remove_tree(int at, const char *name, error_code &e) noexcept
{
    const int fd = ::openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOTDIR && errno != ELOOP) { if (errno == ENOENT) e.clear(); else put(e, errno); return 0; }
        if (::unlinkat(at, name, 0) == 0) return 1;         /* a file or a link */
        if (errno != ENOENT) put(e, errno);
        return 0;
    }
    DIR *d = ::fdopendir(fd);
    if (!d) { put(e, errno); ::close(fd); return 0; }
    uintmax_t n = 0;
    for (;;) {
        errno = 0;
        const struct dirent *x = ::readdir(d);
        if (!x) { if (errno) put(e, errno); break; }
        const char *s = x->d_name;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        n += remove_tree(fd, s, e);
        if (e) break;
    }
    ::closedir(d);
    if (e) return n;
    if (::unlinkat(at, name, AT_REMOVEDIR) == 0) return n + 1;
    if (errno != ENOENT) put(e, errno);
    return n;
}
uintmax_t remove_all(const path &p, error_code &e)
{
    e.clear();
    const uintmax_t n = remove_tree(AT_FDCWD, p.c_str(), e);
    return e ? static_cast<uintmax_t>(-1) : n;
}
uintmax_t remove_all(const path &p) { error_code e; const uintmax_t r = remove_all(p, e); check("cannot remove all", e, p); return r; }
void rename(const path &a, const path &b, error_code &e) noexcept { ok(::rename(a.c_str(), b.c_str()), e); }
void rename(const path &a, const path &b) { error_code e; rename(a, b, e); check("cannot rename", e, a, b); }
void resize_file(const path &p, uintmax_t n, error_code &e) noexcept { ok(::truncate(p.c_str(), static_cast<off_t>(n)), e); }
void resize_file(const path &p, uintmax_t n) { error_code e; resize_file(p, n, e); check("cannot resize file", e, p); }

/* ------------------------------------------------------------------ directories */
struct __dir_state {
    struct Dir { DIR *d; path p; };
    vector<Dir> open;                                       /* the last one is being read */
    directory_entry entry;
    directory_options how;
    bool deep, pending = true;
    __dir_state(directory_options o, bool r) : how(o), deep(r) {}
    ~__dir_state() { while (!open.empty()) close(); }
    __dir_state(const __dir_state &) = delete;
    __dir_state &operator=(const __dir_state &) = delete;
    void close() { ::closedir(open.back().d); open.pop_back(); }
    bool skip(int no) const { return no == EACCES && (how & directory_options::skip_permission_denied) != directory_options::none; }
    /* false: not opened; then no is the error, or 0 if it is to be left out */
    bool enter(const path &p, int &no)
    {
        DIR *d = ::opendir(p.c_str());
        if (!d) { no = skip(errno) ? 0 : errno; return false; }
        open.push_back(Dir{nullptr, p});
        open.back().d = d;
        return true;
    }
    /* the next entry of the last directory; false: there is none (or an error) */
    bool read(int &no)
    {
        for (;;) {
            errno = 0;
            const struct dirent *x = ::readdir(open.back().d);
            if (!x) { no = skip(errno) ? 0 : errno; return false; }
            const char *s = x->d_name;
            if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
            entry._M_p = open.back().p / s;
            entry._M_t = x->d_type == DT_REG ? file_type::regular : x->d_type == DT_DIR ? file_type::directory : x->d_type == DT_LNK ? file_type::symlink : x->d_type == DT_BLK ? file_type::block : x->d_type == DT_CHR ? file_type::character
                : x->d_type == DT_FIFO ? file_type::fifo : x->d_type == DT_SOCK ? file_type::socket : file_type::none;
            return true;
        }
    }
    /* on to the next one; false: the end, or no is an error */
    bool next(int &no)
    {
        no = 0;
        if (deep && pending) {
            error_code e;
            const file_status t = entry._M_t != file_type::none ? file_status(entry._M_t) : filesystem::symlink_status(entry._M_p, e);
            const bool go = is_directory(t) || (is_symlink(t) && (how & directory_options::follow_directory_symlink) != directory_options::none && filesystem::is_directory(entry._M_p, e));
            if (go) { const path p = entry._M_p; if (!enter(p, no) && no) return false; }
        }
        pending = true;
        while (!open.empty()) { if (read(no)) return true; if (no) return false; close(); }
        return false;
    }
};
static void tell(const char *who, int no, const path &p, error_code *e)
{
    if (e) { if (no) put(*e, no); else e->clear(); }
    else if (no) throw filesystem_error(who, p, error_code(no, generic_category()));
}
__dir_iter::__dir_iter(const path &p, directory_options o, bool deep, error_code *e)
{
    shared_ptr<__dir_state> s = make_shared<__dir_state>(o, deep);
    int no = 0;
    if (s->enter(p, no) && s->read(no)) _M_s = static_cast<shared_ptr<__dir_state> &&>(s);
    tell(deep ? "recursive directory iterator cannot open directory" : "directory iterator cannot open directory", no, p, e);
}
const directory_entry &__dir_iter::operator*() const noexcept { return _M_s->entry; }
void __dir_iter::_M_next(error_code *e)
{
    if (!_M_s) { tell("cannot advance a directory iterator that is at the end", EINVAL, path(), e); return; }
    int no;
    const path was = _M_s->entry.path();
    if (!_M_s->next(no)) _M_s.reset();
    tell("directory iterator cannot advance", no, was, e);
}
directory_options recursive_directory_iterator::options() const noexcept { return _M_s->how; }
int recursive_directory_iterator::depth() const noexcept { return static_cast<int>(_M_s->open.size()) - 1; }
bool recursive_directory_iterator::recursion_pending() const noexcept { return _M_s->pending; }
void recursive_directory_iterator::disable_recursion_pending() noexcept { _M_s->pending = false; }
void recursive_directory_iterator::_M_pop(error_code *e)
{
    if (!_M_s) { tell("cannot pop a directory iterator that is at the end", EINVAL, path(), e); return; }
    int no = 0;
    _M_s->close();
    if (_M_s->open.empty()) _M_s.reset();
    else { _M_s->pending = false; if (!_M_s->next(no)) _M_s.reset(); }
    tell("recursive directory iterator cannot pop", no, path(), e);
}

}
}
