/* livepatch.c -- livepatch: the running core's live patches (/proc/livepatch: kernel/addons/update/livepatch.c, which has the words). */
#include "sys.h"

int livepatch_main(int argc, char **argv)
{
    char line[1024] = "", path[VFS_PATH_MAX], *a;
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i];
        if (i == 2 && (!strcmp(argv[1], "apply") || !strcmp(argv[1], "force")) && p_abspath(w, path, sizeof path) >= 0) w = path;
        size_t n = strlen(line);
        ksnprintf(line + n, sizeof line - n, "%s%s", n ? " " : "", w);
    }
    int rc = sys_command("/proc/livepatch", line[0] ? line : "status", &a);
    if (rc && !a) return sys_missing(argc, argv, "/proc/livepatch", rc);
    p_printf("%s", a);
    return !rc ? 0 : rc == -EBUSY ? 2 : 1;
}
