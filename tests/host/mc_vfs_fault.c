#include "mc_vfs_fault.h"

#include <stdbool.h>

void mc_vfs_fault_init(mc_vfs_fault_state_t *st, uint32_t fail_mask, uint32_t fail_on_call)
{
    *st = (mc_vfs_fault_state_t){
        .base = mc_vfs_posix_ops(),
        .fail_mask = fail_mask,
        .fail_on_call = fail_on_call,
        .delay_ms_on_op = 0,
        .calls = {0},
        .injected = 0,
    };
}

static bool should_fail(mc_vfs_fault_state_t *st, uint32_t bit_index)
{
    uint32_t bit = 1u << bit_index;
    st->calls[bit_index]++;
    uint32_t cnt = st->calls[bit_index];
    if (!(st->fail_mask & bit)) return false;
    if (st->fail_on_call == 0 || cnt == st->fail_on_call) {
        st->injected++;
        return true;
    }
    return false;
}

static void *f_open(void *ctx, const char *path, const char *mode)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 0)) return NULL;
    return st->base->open(st->base->ctx, path, mode);
}

static int64_t f_read(void *ctx, void *fh, void *buf, uint32_t len)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 6)) return -1;
    return st->base->read(st->base->ctx, fh, buf, len);
}

static int64_t f_write(void *ctx, void *fh, const void *buf, uint32_t len)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 1)) return -1;
    return st->base->write(st->base->ctx, fh, buf, len);
}

static int f_fflush(void *ctx, void *fh)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 2)) return -1;
    return st->base->fflush(st->base->ctx, fh);
}

static int f_close(void *ctx, void *fh)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 3)) {
        /* Файл при ошибке close в тесте всё равно закрываем, чтобы не утекал дескриптор хоста */
        st->base->close(st->base->ctx, fh);
        return -1;
    }
    return st->base->close(st->base->ctx, fh);
}

static int64_t f_lseek(void *ctx, void *fh, int64_t offset, int whence)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    return st->base->lseek(st->base->ctx, fh, offset, whence);
}

static int64_t f_size(void *ctx, void *fh)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    return st->base->size(st->base->ctx, fh);
}

static int f_rename(void *ctx, const char *old_path, const char *new_path)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 4)) return -1;
    return st->base->rename(st->base->ctx, old_path, new_path);
}

static int f_remove(void *ctx, const char *path)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    return st->base->remove(st->base->ctx, path);
}

static int f_stat(void *ctx, const char *path, int64_t *size_out)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    return st->base->stat(st->base->ctx, path, size_out);
}

static int f_ftruncate(void *ctx, void *fh, int64_t len)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (st->base->ftruncate) return st->base->ftruncate(st->base->ctx, fh, len);
    return -1;
}

static int f_fsync(void *ctx, void *fh)
{
    mc_vfs_fault_state_t *st = (mc_vfs_fault_state_t *)ctx;
    if (should_fail(st, 5)) return -1;
    if (st->base->fsync) return st->base->fsync(st->base->ctx, fh);
    return st->base->fflush(st->base->ctx, fh);
}

const mc_vfs_ops_t *mc_vfs_fault_ops(void)
{
    static const mc_vfs_ops_t ops = {
        .ctx = NULL, /* ctx вызывающий подставляет свой &state */
        .open = f_open, .read = f_read, .write = f_write, .fflush = f_fflush,
        .close = f_close, .lseek = f_lseek, .size = f_size, .rename = f_rename,
        .remove = f_remove, .stat = f_stat, .ftruncate = f_ftruncate,
        .fsync = f_fsync,
    };
    return &ops;
}
