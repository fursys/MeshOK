#pragma once

/*
 * Тонкая таблица низкоуровневых операций файловой системы (этап 0 шаг 5).
 * На плате реализация работает поверх POSIX/stdio (ESP VFS FAT); в host-тестах —
 * реальная временная папка с управляемой fault-обёрткой.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mc_vfs_ops {
    void *ctx;
    void *(*open)(void *ctx, const char *path, const char *mode);
    int64_t (*read)(void *ctx, void *fh, void *buf, uint32_t len);
    int64_t (*write)(void *ctx, void *fh, const void *buf, uint32_t len);
    int (*fflush)(void *ctx, void *fh);
    int (*close)(void *ctx, void *fh);
    int64_t (*lseek)(void *ctx, void *fh, int64_t offset, int whence);
    int64_t (*size)(void *ctx, void *fh);
    int (*rename)(void *ctx, const char *old_path, const char *new_path);
    int (*remove)(void *ctx, const char *path);
    int (*stat)(void *ctx, const char *path, int64_t *size_out);
    int (*ftruncate)(void *ctx, void *fh, int64_t len);
    /* Опционально (NULL = fallback на fflush): сброс FatFs f_sync на носитель (FAT + запись каталога). */
    int (*fsync)(void *ctx, void *fh);
} mc_vfs_ops_t;

#ifdef __cplusplus
}
#endif
