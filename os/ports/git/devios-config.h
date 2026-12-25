/* devios-config.h -- DeviOS: what git's Makefile passes as -D
 * flags for x86_64 Linux with musl (config.mak.uname), written out once for the
 * OS's build (ports/git/git.dv adds -include devios-config.h): dvmake runs no
 * shell, so values with spaces or quotes live here.  Installed under /usr. */
#define GIT_HOST_CPU "x86_64"
#define HAVE_ALLOCA_H 1
#define NO_CURL 1
#define NO_OPENSSL 1
#define NO_GETTEXT 1
#define NO_UNIX_SOCKETS 1               /* until the OS has AF_UNIX for ELF programs */
#define SHA1_DC 1
#define SHA1DC_NO_STANDARD_INCLUDES 1
#define SHA1DC_INIT_SAFE_HASH_DEFAULT 0
#define SHA1DC_CUSTOM_INCLUDE_SHA1_C "git-compat-util.h"
#define SHA1DC_CUSTOM_INCLUDE_UBC_CHECK_C "git-compat-util.h"
#define SHA256_BLK 1
#define HAVE_PATHS_H 1
#define HAVE_DEV_TTY 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_CLOCK_MONOTONIC 1
#define HAVE_SYSINFO 1
#define HAVE_GETDELIM 1
#define HAVE_GETRANDOM 1
#define FREAD_READS_DIRECTORIES 1
#define NO_STRLCPY 1
#define SHELL_PATH "/bin/sh"
/* the per-object ones (git.o, builtin/help.o, pager.o, exec-cmd.o, setup.o, config.o, attr.o, gettext.o) */
#define GIT_HTML_PATH "share/doc/git-doc"
#define GIT_MAN_PATH "share/man"
#define GIT_INFO_PATH "share/info"
#define PAGER_ENV "LESS=FRX LV=-c"
#define GIT_EXEC_PATH "/usr/libexec/git-core"
#define GIT_LOCALE_PATH "share/locale"
#define BINDIR "/usr/bin"
#define FALLBACK_RUNTIME_PREFIX "/usr"
#define DEFAULT_GIT_TEMPLATE_DIR "/usr/share/git-core/templates"
#define ETC_GITCONFIG "/etc/gitconfig"
#define ETC_GITATTRIBUTES "/etc/gitattributes"
