/* fat32.h -- the round-2 file API, kept as a thin layer over the VFS (vfs.h,
 * round 3).  Paths are absolute ("/notes/credits.txt"); directory arguments
 * may carry a trailing '/'.
 *
 *   fat32_mount     0 once the VFS has a root (vfs_init), else -1.
 *   fat32_readfile  reads up to *len bytes; *len becomes the count read.
 *   fat32_listdir   up to max_entries child names (no "." or ".."), each at
 *                   most FAT32_PATH_MAX characters, into names[][64].
 *   fat32_stat      0 for a file (*size set), 1 for a directory, -1 missing.
 *   fat32_writefile creates or replaces a file, making its parent
 *                   directories; on a media root it lives in RAM, on the
 *                   installed XFS root it is on the disk.  Logs
 *                   "fat32: write <path> <len> bytes".
 *   fat32_sync      vfs_sync().
 * All return -1 on failure (the callers predate errno values). */
#ifndef FAT32_H
#define FAT32_H
#include <stdint.h>

#define FAT32_MAX_ENTRIES     128        /* manifest entries */
#define FAT32_MANIFEST_BYTES  16384      /* manifest size: 32 sectors */
#define FAT32_PATH_MAX        63         /* characters in a path, NUL excluded */
#define FAT32_STORE_BYTES     8388608    /* written-file pool: 8 MiB */
#define FAT32_STORE_FILES     64         /* written files */

/* Read the manifest off the disk.  Returns 0 on success, -1 on failure.
 * Logs "fat32: mounted (manifest mode) entries=N". */
int fat32_mount(void);

/* Read a file.  buf has room for *len bytes; on success *len becomes the
 * number of bytes read, min(*len, file size).  Never writes past buf + *len.
 * Returns 0 on success, -1 if the file is missing or the disk read fails. */
int fat32_readfile(const char *path, void *buf, uint32_t *len);

/* List a directory: up to max_entries child names (files and directories,
 * each name at most 63 characters) into names[][64].  Returns the number of
 * entries, or -1 if dir is not an absolute path.  Callers may pass 128. */
int fat32_listdir(const char *dir, char names[][64], int max_entries);

/* File metadata.  Returns 0 for a file (and sets *size, if size is not 0),
 * 1 for a directory, -1 if the path does not exist. */
int fat32_stat(const char *path, uint32_t *size);

/* Create or replace a file with len bytes from buf.  Returns 0, or -1 with
 * nothing changed (see WRITING above).  Logs
 * "fat32: write <path> <len> bytes (store: <n> files, <used> bytes)".
 * Ring 3 reaches it as int 0x80 nr 6 with (path, buf, len) in ebx/ecx/edx. */
int fat32_writefile(const char *path, const void *buf, uint32_t len);

/* Flush written files to the disk.  There is no disk write path yet, so it
 * logs "fat32: sync: no disk write path yet" and returns -1. */
int fat32_sync(void);

#endif
