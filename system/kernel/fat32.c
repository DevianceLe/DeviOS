/* fat32.c -- the round-2 file API (fat32.h), kept for its callers (the
 * desktop, Tracker, the loader, the ring-3 syscalls 1, 2 and 6) as a thin
 * layer over the VFS (vfs.h).  On a media root the files are the manifest
 * plus the RAM overlay; on an installed system they are the XFS root, so
 * fat32_writefile now persists there. */
#include "fat32.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "io.h"

int fat32_mount(void)
{
    return vfs_root_kind() ? 0 : -1;
}

int fat32_readfile(const char *path, void *buf, uint32_t *len)
{
    vfs_file *f = vfs_open(path, O_RDONLY, 0, 0);
    if (!f) return -1;
    uint32_t want = *len, got = 0;
    while (got < want) {
        ssize_t r = vfs_read(f, (uint8_t *)buf + got, want - got);
        if (r < 0) { vfs_close(f); return -1; }
        if (!r) break;
        got += (uint32_t)r;
    }
    vfs_close(f);
    *len = got;
    return 0;
}

int fat32_listdir(const char *dir, char names[][64], int max_entries)
{
    if (!dir || dir[0] != '/') return -1;
    vfs_file *f = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, 0);
    if (!f) return 0;
    struct vfs_dirent *e = kmalloc(sizeof *e);
    int n = 0;
    while (e && n < max_entries && vfs_readdir(f, e) > 0) {
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..") || strlen(e->name) > FAT32_PATH_MAX) continue;
        strlcpy(names[n++], e->name, 64);
    }
    kmfree(e);
    vfs_close(f);
    return n;
}

int fat32_stat(const char *path, uint32_t *size)
{
    struct vfs_stat st;
    if (!path || path[0] != '/' || vfs_stat(path, &st)) return -1;
    if (S_ISDIR(st.mode)) return 1;
    if (size) *size = st.size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)st.size;
    return 0;
}

int fat32_writefile(const char *path, const void *buf, uint32_t len)
{
    char dir[VFS_PATH_MAX];
    const char *slash = path ? strrchr(path, '/') : 0;
    if (!slash || path[0] != '/' || !slash[1]) { dbg_print("fat32: write refused\n"); return -1; }
    if (slash > path) {
        ksnprintf(dir, sizeof dir, "%.*s", (int)(slash - path), path);
        vfs_mkdir_p(dir, 0755);
    }
    int rc = vfs_write_all(path, buf, len);
    if (rc) {
        klog(KLOG_WARN, "fat32: write refused: %s: %s", path, kstrerror(rc));
        return -1;
    }
    klog(KLOG_INFO, "fat32: write %s %u bytes", path, len);
    return 0;
}

int fat32_sync(void)
{
    return vfs_sync() ? -1 : 0;
}
