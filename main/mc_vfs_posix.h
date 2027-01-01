#pragma once

/* POSIX/stdio реализация mc_vfs_ops_t (ESP VFS FAT на плате и локальный FS на хосте). */

#include "mc_vfs_ops.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void *mc_vfs_posix_open(void *ctx, const char *path, const char *mode)
{
    (void)ctx;
    FILE *f = fopen(path, mode);
    if (f && mode && strchr(mode, 'a')) {
        /* Небуферизованный append: при ошибке SD/fwrite/fflush в буфере FILE* не остаётся данных,
         * которые повторно записались бы в хвост при close после отката ftruncate. */
        setvbuf(f, NULL, _IONBF, 0);
    }
    return (void *)f;
}

static inline int64_t mc_vfs_posix_read(void *ctx, void *fh, void *buf, uint32_t len)
{
    (void)ctx;
    if (!fh || !buf) return -1;
    size_t n = fread(buf, 1, (size_t)len, (FILE *)fh);
    if (n < (size_t)len && ferror((FILE *)fh)) return -1;
    return (int64_t)n;
}

static inline int64_t mc_vfs_posix_write(void *ctx, void *fh, const void *buf, uint32_t len)
{
    (void)ctx;
    if (!fh || !buf) return -1;
    size_t n = fwrite(buf, 1, (size_t)len, (FILE *)fh);
    return (n == (size_t)len) ? (int64_t)n : -1;
}

static inline int mc_vfs_posix_fflush(void *ctx, void *fh)
{
    (void)ctx;
    if (!fh) return -1;
    return fflush((FILE *)fh) == 0 ? 0 : -1;
}

static inline int mc_vfs_posix_close(void *ctx, void *fh)
{
    (void)ctx;
    if (!fh) return -1;
    return fclose((FILE *)fh) == 0 ? 0 : -1;
}

static inline int64_t mc_vfs_posix_lseek(void *ctx, void *fh, int64_t offset, int whence)
{
    (void)ctx;
    if (!fh) return -1;
    if (fseek((FILE *)fh, (long)offset, whence) != 0) return -1;
    return (int64_t)ftell((FILE *)fh);
}

static inline int64_t mc_vfs_posix_size(void *ctx, void *fh)
{
    (void)ctx;
    if (!fh) return -1;
    long cur = ftell((FILE *)fh);
    if (cur < 0) return -1;
    if (fseek((FILE *)fh, 0, SEEK_END) != 0) return -1;
    long end = ftell((FILE *)fh);
    if (fseek((FILE *)fh, cur, SEEK_SET) != 0) return -1;
    return (int64_t)end;
}

static inline int mc_vfs_posix_rename(void *ctx, const char *old_path, const char *new_path)
{
    (void)ctx;
    return rename(old_path, new_path) == 0 ? 0 : -1;
}

static inline int mc_vfs_posix_remove(void *ctx, const char *path)
{
    (void)ctx;
    return remove(path) == 0 ? 0 : -1;
}

static inline int mc_vfs_posix_stat(void *ctx, const char *path, int64_t *size_out)
{
    (void)ctx;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (size_out) *size_out = (int64_t)st.st_size;
    return 0;
}

static inline int mc_vfs_posix_ftruncate(void *ctx, void *fh, int64_t len)
{
    (void)ctx;
    if (!fh || len < 0) return -1;
    return ftruncate(fileno((FILE *)fh), (off_t)len) == 0 ? 0 : -1;
}

static inline int mc_vfs_posix_fsync(void *ctx, void *fh)
{
    (void)ctx;
    if (!fh) return -1;
    return fsync(fileno((FILE *)fh)) == 0 ? 0 : -1;
}

static inline const mc_vfs_ops_t *mc_vfs_posix_ops(void)
{
    static const mc_vfs_ops_t ops = {
        .ctx = NULL,
        .open = mc_vfs_posix_open,
        .read = mc_vfs_posix_read,
        .write = mc_vfs_posix_write,
        .fflush = mc_vfs_posix_fflush,
        .close = mc_vfs_posix_close,
        .lseek = mc_vfs_posix_lseek,
        .size = mc_vfs_posix_size,
        .rename = mc_vfs_posix_rename,
        .remove = mc_vfs_posix_remove,
        .stat = mc_vfs_posix_stat,
        .ftruncate = mc_vfs_posix_ftruncate,
        .fsync = mc_vfs_posix_fsync,
    };
    return &ops;
}

#ifdef __cplusplus
}
#endif
