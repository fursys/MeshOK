#include "mc_store_fs.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MC_META_CHUNK_ITEMS 32u

void mc_store_fs_init(mc_store_fs_ctx_t *ctx, const mc_vfs_ops_t *vfs,
                      uint8_t *scratch, uint32_t scratch_size,
                      mc_fs_alloc_fn alloc_fn, mc_fs_free_fn free_fn, void *alloc_ud)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->vfs = vfs;
    ctx->scratch = scratch;
    ctx->scratch_size = scratch_size;
    ctx->alloc = alloc_fn;
    ctx->free = free_fn;
    ctx->alloc_ud = alloc_ud;
}

void mc_fs_latch_clear(mc_store_fs_ctx_t *ctx)
{
    if (!ctx) return;
    ctx->store_error_latch = 0;
}

void mc_fs_note_error(mc_store_fs_ctx_t *ctx, uint32_t latch_code)
{
    if (!ctx) return;
    if (ctx->store_error_latch == 0) ctx->store_error_latch = latch_code ? latch_code : MC_FS_LATCH_IO_WRITE;
    ctx->last_io_err = errno;
    ctx->io_error_count++;
}

uint32_t mc_store_crc32(uint32_t prev_crc, const void *data, size_t len)
{
    static const uint32_t poly = 0xEDB88320u;
    uint32_t crc = prev_crc ^ 0xFFFFFFFFu;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ poly) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

size_t mc_fs_utf8_safe_prefix(const char *s, size_t len, size_t max_bytes)
{
    if (!s) return 0;
    if (len > max_bytes) len = max_bytes;
    size_t i = 0;
    while (i < len) {
        uint8_t c = (uint8_t)s[i];
        if (c == 0) break;
        size_t cl = 1;
        if ((c & 0x80u) == 0) cl = 1;
        else if ((c & 0xE0u) == 0xC0u) cl = 2;
        else if ((c & 0xF0u) == 0xE0u) cl = 3;
        else if ((c & 0xF8u) == 0xF0u) cl = 4;
        else break;
        if (i + cl > len) break;
        bool ok = true;
        for (size_t k = 1; k < cl; k++) {
            if (((uint8_t)s[i + k] & 0xC0u) != 0x80u) { ok = false; break; }
        }
        if (!ok) break;
        i += cl;
    }
    return i;
}

int mc_fs_path_suffix(const char *base, const char *suffix, char *out, size_t out_sz)
{
    if (!base || !suffix || !out || out_sz == 0) return -1;
    int n = snprintf(out, out_sz, "%s%s", base, suffix);
    if (n < 0 || (size_t)n >= out_sz) return -1;
    return 0;
}

int64_t mc_fs_file_size(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (!ctx || !ctx->vfs || !path) return -1;
    int64_t sz = -1;
    if (ctx->vfs->stat(ctx->vfs->ctx, path, &sz) != 0) return -1;
    return sz;
}

int mc_fs_file_exists(mc_store_fs_ctx_t *ctx, const char *path)
{
    return mc_fs_file_size(ctx, path) >= 0 ? 1 : 0;
}

int mc_fs_flush_sync(mc_store_fs_ctx_t *ctx, void *fh)
{
    if (!ctx || !ctx->vfs || !fh) return -1;
    if (ctx->vfs->fflush(ctx->vfs->ctx, fh) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1;
    }
    if (ctx->vfs->fsync && ctx->vfs->fsync(ctx->vfs->ctx, fh) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1;
    }
    return 0;
}

int mc_fs_verify_file_crc(mc_store_fs_ctx_t *ctx, const char *path, int64_t expected_size, uint32_t expected_crc32)
{
    if (!ctx || !ctx->vfs || !path) return -1;
    if (!ctx->scratch || ctx->scratch_size < 512u) return -1;
    int64_t sz = mc_fs_file_size(ctx, path);
    if (sz < 0 || (expected_size >= 0 && sz != expected_size)) return -1;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return -1; }
    uint32_t crc = 0;
    int64_t off = 0;
    int rc = 0;
    uint32_t chunk = (ctx->scratch_size > 8192u) ? 8192u : ctx->scratch_size;
    while (off < sz) {
        uint32_t want = (uint32_t)((uint64_t)(sz - off) > chunk ? chunk : (uint32_t)(sz - off));
        int64_t n = ctx->vfs->read(ctx->vfs->ctx, fh, ctx->scratch, want);
        if (n != (int64_t)want) { rc = -1; break; }
        crc = mc_store_crc32(crc, ctx->scratch, want);
        off += n;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (rc != 0) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return -1; }
    if (expected_crc32 != 0 && crc != expected_crc32) return -1;
    return 0;
}

static void remove_if_exists(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (mc_fs_file_exists(ctx, path)) ctx->vfs->remove(ctx->vfs->ctx, path);
}

int mc_fs_swap_tmp_to_main(mc_store_fs_ctx_t *ctx, const char *main_path)
{
    char tmp_path[MC_STORE_PATH_MAX], bak_path[MC_STORE_PATH_MAX];
    if (!ctx || !ctx->vfs || !main_path) return -1;
    if (mc_fs_path_suffix(main_path, ".tmp", tmp_path, sizeof(tmp_path)) != 0 ||
        mc_fs_path_suffix(main_path, ".bak", bak_path, sizeof(bak_path)) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1;
    }

    int main_exists = mc_fs_file_exists(ctx, main_path);
    /* На FATFS rename не перезаписывает существующий файл (FR_EXIST), поэтому старый .bak
     * удаляется только когда валидный main ещё на месте и мы готовы переместить его в .bak. */
    if (mc_fs_file_exists(ctx, bak_path)) remove_if_exists(ctx, bak_path);
    if (main_exists && ctx->vfs->rename(ctx->vfs->ctx, main_path, bak_path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1; /* .tmp остаётся на диске — startup recovery поднимет его */
    }
    if (ctx->vfs->rename(ctx->vfs->ctx, tmp_path, main_path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        if (main_exists) ctx->vfs->rename(ctx->vfs->ctx, bak_path, main_path);
        return -1; /* .tmp НЕ удаляем: при неудачном откате восстановление найдёт данные в .tmp/.bak */
    }
    return 0;
}

int mc_fs_write_file_atomic(mc_store_fs_ctx_t *ctx, const char *main_path,
                            const void *header, uint32_t header_len,
                            const void *items, uint32_t item_size, uint32_t count)
{
    if (!ctx || !ctx->vfs || !main_path || (count > 0 && !items) || (header_len > 0 && !header)) {
        return MC_STORE_ERR_INVALID;
    }
    uint64_t bytes64 = (uint64_t)header_len + (uint64_t)item_size * (uint64_t)count;
    if (bytes64 > 0xFFFFFFFFULL) return MC_STORE_ERR_INVALID;

    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(main_path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }

    uint32_t crc = 0;
    int ok = 1;
    if (header_len > 0) {
        if (ctx->vfs->write(ctx->vfs->ctx, fh, header, header_len) != (int64_t)header_len) ok = 0;
        if (ok) crc = mc_store_crc32(crc, header, header_len);
    }
    if (ok && count > 0) {
        uint32_t bytes = item_size * count;
        if (ctx->vfs->write(ctx->vfs->ctx, fh, items, bytes) != (int64_t)bytes) ok = 0;
        if (ok) crc = mc_store_crc32(crc, items, bytes);
    }
    if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, fh) != 0) ok = 0;

    if (ok) {
        uint32_t whole_crc = (bytes64 == 0) ? 0u : crc;
        if (mc_fs_verify_file_crc(ctx, tmp_path, (int64_t)bytes64, whole_crc) != 0) ok = 0;
    }
    if (!ok) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, main_path) != 0) return MC_STORE_ERR_IO;
    return MC_STORE_OK;
}

int mc_fs_rename_path(mc_store_fs_ctx_t *ctx, const char *from_path, const char *to_path)
{
    if (!ctx || !ctx->vfs || !from_path || !to_path) return -1;
    if (ctx->vfs->rename(ctx->vfs->ctx, from_path, to_path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1;
    }
    return 0;
}

int mc_fs_remove_file(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (!ctx || !ctx->vfs || !path) return -1;
    if (!mc_fs_file_exists(ctx, path)) return 0;
    if (ctx->vfs->remove(ctx->vfs->ctx, path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return -1;
    }
    return 0;
}

int mc_fs_quarantine_corrupt(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (!ctx || !ctx->vfs || !path) return -1;
    char cand[MC_STORE_PATH_MAX];
    for (int n = 1; n <= 999; n++) {
        int k = snprintf(cand, sizeof(cand), "%s.corrupt.%d", path, n);
        if (k < 0 || (size_t)k >= sizeof(cand)) return -1;
        if (!mc_fs_file_exists(ctx, cand)) {
            if (ctx->vfs->rename(ctx->vfs->ctx, path, cand) != 0) {
                mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
                return -1;
            }
            ctx->quarantine_events++;
            return 0;
        }
    }
    return -1;
}

typedef struct {
    mc_fs_validate_fn validate;
    void *user;
} validate_ctx_wrap_t;

int mc_fs_recover_atomic(mc_store_fs_ctx_t *ctx, const char *main_path,
                         mc_fs_validate_fn validate, void *user)
{
    if (!ctx || !ctx->vfs || !main_path || !validate) return MC_FS_REC_DEGRADED;
    char tmp_path[MC_STORE_PATH_MAX], bak_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(main_path, ".tmp", tmp_path, sizeof(tmp_path)) != 0 ||
        mc_fs_path_suffix(main_path, ".bak", bak_path, sizeof(bak_path)) != 0) {
        return MC_FS_REC_DEGRADED;
    }

    int main_ex = mc_fs_file_exists(ctx, main_path);
    int tmp_ex = mc_fs_file_exists(ctx, tmp_path);
    int bak_ex = mc_fs_file_exists(ctx, bak_path);

    if (main_ex && validate(ctx, main_path, user) == 0) {
        if (tmp_ex) remove_if_exists(ctx, tmp_path);
        return MC_FS_REC_MAIN;
    }

    if (main_ex) {
        if (mc_fs_quarantine_corrupt(ctx, main_path) != 0) return MC_FS_REC_DEGRADED;
    }

    if (mc_fs_file_exists(ctx, tmp_path) && validate(ctx, tmp_path, user) == 0) {
        if (ctx->vfs->rename(ctx->vfs->ctx, tmp_path, main_path) != 0) {
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            return MC_FS_REC_DEGRADED; /* .tmp не тронут при ошибке rename */
        }
        return MC_FS_REC_FROM_TMP;
    }

    if (bak_ex && validate(ctx, bak_path, user) == 0) {
        if (mc_fs_copy_verified(ctx, bak_path, main_path, NULL, NULL) != 0) {
            return MC_FS_REC_DEGRADED;
        }
        ctx->meta_recovery_from_bak++;
        remove_if_exists(ctx, tmp_path);
        return MC_FS_REC_FROM_BAK;
    }

    if (tmp_ex) mc_fs_quarantine_corrupt(ctx, tmp_path);
    if (bak_ex) mc_fs_quarantine_corrupt(ctx, bak_path);

    if (!main_ex && !tmp_ex && !bak_ex) return MC_FS_REC_ABSENT;

    ctx->store_error_latch = MC_FS_LATCH_DEGRADED_SD;
    ctx->io_error_count++;
    return MC_FS_REC_DEGRADED;
}

int mc_fs_copy_verified(mc_store_fs_ctx_t *ctx, const char *src, const char *dst,
                        uint32_t *out_src_crc, int64_t *out_src_size)
{
    if (!ctx || !ctx->vfs || !src || !dst || !ctx->scratch || ctx->scratch_size < 1024u) {
        return MC_STORE_ERR_INVALID;
    }
    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(dst, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;

    void *in = ctx->vfs->open(ctx->vfs->ctx, src, "rb");
    if (!in) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    void *out = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!out) {
        ctx->vfs->close(ctx->vfs->ctx, in);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }

    uint32_t chunk = (ctx->scratch_size > 8192u) ? 8192u : ctx->scratch_size;
    uint32_t src_crc = 0;
    int64_t total = 0;
    int ok = 1;
    for (;;) {
        int64_t n = ctx->vfs->read(ctx->vfs->ctx, in, ctx->scratch, chunk);
        if (n < 0) { ok = 0; break; }
        if (n == 0) break;
        if (ctx->vfs->write(ctx->vfs->ctx, out, ctx->scratch, (uint32_t)n) != n) { ok = 0; break; }
        src_crc = mc_store_crc32(src_crc, ctx->scratch, (size_t)n);
        total += n;
    }
    if (ok && mc_fs_flush_sync(ctx, out) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, out) != 0) ok = 0;
    ctx->vfs->close(ctx->vfs->ctx, in);

    if (ok) {
        int64_t dst_sz = mc_fs_file_size(ctx, tmp_path);
        if (dst_sz != total) ok = 0;
        else if (mc_fs_verify_file_crc(ctx, tmp_path, total, src_crc) != 0) ok = 0;
    }
    if (!ok) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }

    if (mc_fs_file_exists(ctx, dst)) remove_if_exists(ctx, dst);
    if (ctx->vfs->rename(ctx->vfs->ctx, tmp_path, dst) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO; /* <dst>.tmp остаётся целым для recovery */
    }
    if (out_src_crc) *out_src_crc = src_crc;
    if (out_src_size) *out_src_size = total;
    return MC_STORE_OK;
}

int mc_fs_delete_begin(mc_store_fs_ctx_t *ctx, const char *chat_path)
{
    if (!ctx || !ctx->vfs || !chat_path) return MC_STORE_ERR_INVALID;
    char del_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(chat_path, ".deleting", del_path, sizeof(del_path)) != 0) return MC_STORE_ERR_INVALID;

    if (!mc_fs_file_exists(ctx, chat_path)) {
        /* Осиротевший .deleting при уже отсутствующем основном */
        remove_if_exists(ctx, del_path);
        return MC_STORE_OK;
    }
    if (mc_fs_file_exists(ctx, del_path)) remove_if_exists(ctx, del_path);
    if (ctx->vfs->rename(ctx->vfs->ctx, chat_path, del_path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    return MC_STORE_OK;
}

int mc_fs_delete_finish(mc_store_fs_ctx_t *ctx, const char *chat_path, bool metadata_committed)
{
    if (!ctx || !ctx->vfs || !chat_path) return MC_STORE_ERR_INVALID;
    char del_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(chat_path, ".deleting", del_path, sizeof(del_path)) != 0) return MC_STORE_ERR_INVALID;
    if (!mc_fs_file_exists(ctx, del_path)) return MC_STORE_OK;

    if (metadata_committed) {
        if (ctx->vfs->remove(ctx->vfs->ctx, del_path) != 0) {
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            return MC_STORE_ERR_IO;
        }
        return MC_STORE_OK;
    }
    /* Метаданные не подтверждены — возвращаем историю на место, если основного нет */
    if (!mc_fs_file_exists(ctx, chat_path)) {
        if (ctx->vfs->rename(ctx->vfs->ctx, del_path, chat_path) != 0) {
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            return MC_STORE_ERR_IO;
        }
    } else {
        remove_if_exists(ctx, del_path);
    }
    return MC_STORE_OK;
}

void mc_fs_recover_deleting(mc_store_fs_ctx_t *ctx, const char *chat_path,
                            mc_fs_chat_exists_fn exists_cb, void *user)
{
    if (!ctx || !ctx->vfs || !chat_path) return;
    char del_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(chat_path, ".deleting", del_path, sizeof(del_path)) != 0) return;
    if (!mc_fs_file_exists(ctx, del_path)) return;

    bool still_in_meta = exists_cb ? exists_cb(chat_path, user) : false;
    if (still_in_meta) {
        if (!mc_fs_file_exists(ctx, chat_path)) {
            if (ctx->vfs->rename(ctx->vfs->ctx, del_path, chat_path) == 0) {
                ctx->delete_restore_events++;
                return;
            }
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            return;
        }
        remove_if_exists(ctx, del_path);
    } else {
        remove_if_exists(ctx, del_path);
    }
}

/* ---- Метаданные v1/v2 ---- */

static void extra_from_v1_contact(const mc_contact_t *c, mc_chat_meta_extra_t *ex)
{
    uint32_t tot = c->total_msgs;
    ex->stored_count = tot;
    ex->next_seq = tot + 1u;
    ex->unread_count = c->unread_count;
    if (tot == 0 || c->unread_count == 0) ex->last_read_seq = (tot == 0) ? 0u : tot;
    else {
        uint32_t l = c->last_read_msg_index;
        if (l > tot - 1u) l = tot - 1u;
        ex->last_read_seq = l + 1u;
    }
}

static void extra_from_v1_channel(const mc_channel_t *ch, mc_chat_meta_extra_t *ex)
{
    uint32_t tot = ch->total_msgs;
    ex->stored_count = tot;
    ex->next_seq = tot + 1u;
    ex->unread_count = ch->unread_count;
    if (tot == 0 || ch->unread_count == 0) ex->last_read_seq = (tot == 0) ? 0u : tot;
    else {
        uint32_t l = ch->last_read_msg_index;
        if (l > tot - 1u) l = tot - 1u;
        ex->last_read_seq = l + 1u;
    }
}

static int parse_meta_v2_contacts(mc_store_fs_ctx_t *ctx, const char *path, bool verify_crc,
                                  mc_contact_t *items, mc_chat_meta_extra_t *extra, int max_count, int *out_count)
{
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int rc = -1;
    mc_meta_file_hdr_v2_t h;
    int64_t fsz = ctx->vfs->size(ctx->vfs->ctx, fh);
    if (fsz < (int64_t)sizeof(h)) goto done;
    if (ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) goto done;
    if (h.magic != MC_META_CONTACTS_MAGIC_V2 || h.version != MC_META_FILE_VERSION_V2 ||
        h.header_size != sizeof(mc_meta_file_hdr_v2_t) || h.rec_size != sizeof(mc_contact_disk_v2_t) ||
        h.count > (uint32_t)max_count || fsz != (int64_t)sizeof(h) + (int64_t)h.count * (int64_t)h.rec_size) goto done;
    if (mc_store_crc32(0, &h, offsetof(mc_meta_file_hdr_v2_t, header_crc32)) != h.header_crc32) goto done;

    uint32_t pcrc = 0;
    uint32_t nread_items = 0;
    while (nread_items < h.count) {
        uint32_t chunk = h.count - nread_items;
        if (chunk > MC_META_CHUNK_ITEMS) chunk = MC_META_CHUNK_ITEMS;
        uint32_t nbytes = chunk * (uint32_t)sizeof(mc_contact_disk_v2_t);
        if (!ctx->scratch || nbytes > ctx->scratch_size) goto done;
        if (ctx->vfs->read(ctx->vfs->ctx, fh, ctx->scratch, nbytes) != (int64_t)nbytes) goto done;
        pcrc = mc_store_crc32(pcrc, ctx->scratch, nbytes);
        for (uint32_t k = 0; k < chunk; k++) {
            mc_contact_disk_v2_t d;
            memcpy(&d, ctx->scratch + (size_t)k * sizeof(d), sizeof(d));
            uint32_t idx = nread_items + k;
            if (items) {
                memcpy(&items[idx], &d.base, sizeof(mc_contact_t));
                items[idx].name[MC_STORE_MAX_NAME - 1] = '\0';
            }
            if (extra) {
                extra[idx].stored_count = d.stored_count;
                extra[idx].next_seq = d.next_seq ? d.next_seq : (d.stored_count + 1u);
                extra[idx].last_read_seq = d.last_read_seq;
                extra[idx].unread_count = d.unread_u32;
            }
        }
        nread_items += chunk;
    }
    if (verify_crc && pcrc != h.payload_crc32) goto done;
    *out_count = (int)h.count;
    rc = 0;
done:
    ctx->vfs->close(ctx->vfs->ctx, fh);
    return rc;
}

static int parse_meta_v2_channels(mc_store_fs_ctx_t *ctx, const char *path, bool verify_crc,
                                  mc_channel_t *items, mc_chat_meta_extra_t *extra_by_slot, int max_count, int *out_count)
{
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int rc = -1;
    mc_meta_file_hdr_v2_t h;
    int64_t fsz = ctx->vfs->size(ctx->vfs->ctx, fh);
    if (fsz < (int64_t)sizeof(h)) goto done;
    if (ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) goto done;
    if (h.magic != MC_META_CHANNELS_MAGIC_V2 || h.version != MC_META_FILE_VERSION_V2 ||
        h.header_size != sizeof(mc_meta_file_hdr_v2_t) || h.rec_size != sizeof(mc_channel_disk_v2_t) ||
        h.count > (uint32_t)max_count || fsz != (int64_t)sizeof(h) + (int64_t)h.count * (int64_t)h.rec_size) goto done;
    if (mc_store_crc32(0, &h, offsetof(mc_meta_file_hdr_v2_t, header_crc32)) != h.header_crc32) goto done;

    uint32_t pcrc = 0;
    uint32_t nread_items = 0;
    while (nread_items < h.count) {
        uint32_t chunk = h.count - nread_items;
        if (chunk > MC_META_CHUNK_ITEMS) chunk = MC_META_CHUNK_ITEMS;
        uint32_t nbytes = chunk * (uint32_t)sizeof(mc_channel_disk_v2_t);
        if (!ctx->scratch || nbytes > ctx->scratch_size) goto done;
        if (ctx->vfs->read(ctx->vfs->ctx, fh, ctx->scratch, nbytes) != (int64_t)nbytes) goto done;
        pcrc = mc_store_crc32(pcrc, ctx->scratch, nbytes);
        for (uint32_t k = 0; k < chunk; k++) {
            mc_channel_disk_v2_t d;
            memcpy(&d, ctx->scratch + (size_t)k * sizeof(d), sizeof(d));
            uint32_t pos = nread_items + k;
            if (items) {
                memcpy(&items[pos], &d.base, sizeof(mc_channel_t));
                items[pos].name[MC_STORE_MAX_NAME - 1] = '\0';
                items[pos].scope[MC_SCOPE_NAME_LEN - 1] = '\0';
            }
            if (extra_by_slot && d.base.index < MC_STORE_MAX_CHANNELS) {
                mc_chat_meta_extra_t *ex = &extra_by_slot[d.base.index];
                ex->stored_count = d.stored_count;
                ex->next_seq = d.next_seq ? d.next_seq : (d.stored_count + 1u);
                ex->last_read_seq = d.last_read_seq;
                ex->unread_count = d.unread_u32;
            }
        }
        nread_items += chunk;
    }
    if (verify_crc && pcrc != h.payload_crc32) goto done;
    *out_count = (int)h.count;
    rc = 0;
done:
    ctx->vfs->close(ctx->vfs->ctx, fh);
    return rc;
}

int mc_fs_validate_meta_contacts(mc_store_fs_ctx_t *ctx, const char *path, void *user)
{
    int max_count = MC_STORE_MAX_CONTACTS;
    if (user) max_count = *(const int *)user;
    uint32_t magic = 0;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int64_t n = ctx->vfs->read(ctx->vfs->ctx, fh, &magic, 4);
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (n != 4) return -1;
    if (magic == MC_META_CONTACTS_MAGIC_V2) {
        int cnt = 0;
        return parse_meta_v2_contacts(ctx, path, true, NULL, NULL, max_count, &cnt);
    }
    if (!ctx->alloc || !ctx->free) return -1;
    mc_contact_t *tmp = (mc_contact_t *)ctx->alloc(ctx->alloc_ud, (uint32_t)(max_count > 0 ? max_count : 1) * sizeof(mc_contact_t));
    if (!tmp) return -1;
    int cnt = 0;
    int rc = mc_file_parse_contacts(ctx->vfs, path, tmp, max_count, &cnt, NULL);
    ctx->free(ctx->alloc_ud, tmp);
    return (rc == 0) ? 0 : -1;
}

int mc_fs_validate_meta_channels(mc_store_fs_ctx_t *ctx, const char *path, void *user)
{
    int max_count = MC_STORE_MAX_CHANNELS;
    if (user) max_count = *(const int *)user;
    uint32_t magic = 0;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int64_t n = ctx->vfs->read(ctx->vfs->ctx, fh, &magic, 4);
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (n != 4) return -1;
    if (magic == MC_META_CHANNELS_MAGIC_V2) {
        int cnt = 0;
        return parse_meta_v2_channels(ctx, path, true, NULL, NULL, max_count, &cnt);
    }
    if (!ctx->alloc || !ctx->free) return -1;
    mc_channel_t *tmp = (mc_channel_t *)ctx->alloc(ctx->alloc_ud, (uint32_t)(max_count > 0 ? max_count : 1) * sizeof(mc_channel_t));
    if (!tmp) return -1;
    int cnt = 0;
    int rc = mc_file_parse_channels(ctx->vfs, path, tmp, max_count, &cnt, NULL);
    ctx->free(ctx->alloc_ud, tmp);
    return (rc == 0) ? 0 : -1;
}

int mc_fs_meta_save_contacts(mc_store_fs_ctx_t *ctx, const char *path,
                             const mc_contact_t *items, const mc_chat_meta_extra_t *extra,
                             int count, bool v2)
{
    if (!ctx || !items || count < 0 || count > MC_STORE_MAX_CONTACTS) return MC_STORE_ERR_INVALID;
    if (!v2) {
        uint8_t hdr8[8];
        uint32_t rec_size = (uint32_t)sizeof(mc_contact_t);
        int32_t cnt32 = (int32_t)count;
        memcpy(hdr8, &rec_size, 4);
        memcpy(hdr8 + 4, &cnt32, 4);
        return mc_fs_write_file_atomic(ctx, path, hdr8, sizeof(hdr8), items, sizeof(mc_contact_t), (uint32_t)count);
    }

    /* v2: потоковая сериализация по MC_META_CHUNK_ITEMS записей через ctx->scratch (без malloc). */
    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    if (!ctx->scratch || ctx->scratch_size < MC_META_CHUNK_ITEMS * sizeof(mc_contact_disk_v2_t)) return MC_STORE_ERR_INVALID;

    mc_meta_file_hdr_v2_t h;
    memset(&h, 0, sizeof(h));
    h.magic = MC_META_CONTACTS_MAGIC_V2;
    h.version = MC_META_FILE_VERSION_V2;
    h.header_size = (uint16_t)sizeof(h);
    h.count = (uint32_t)count;
    h.rec_size = (uint32_t)sizeof(mc_contact_disk_v2_t);
    h.flags = MC_CHAT_DISK_FLAG_V2_MIGRATED;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    int ok = 1;
    uint32_t payload_crc = 0;
    uint32_t written_recs = 0;
    if (ctx->vfs->write(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) ok = 0;
    while (ok && written_recs < (uint32_t)count) {
        uint32_t chunk = (uint32_t)count - written_recs;
        if (chunk > MC_META_CHUNK_ITEMS) chunk = MC_META_CHUNK_ITEMS;
        for (uint32_t k = 0; k < chunk; k++) {
            int i = (int)(written_recs + k);
            mc_contact_disk_v2_t d;
            memset(&d, 0, sizeof(d));
            memcpy(&d.base, &items[i], sizeof(mc_contact_t));
            if (extra) {
                d.base.total_msgs = (extra[i].stored_count > 65535u) ? 65535u : (uint16_t)extra[i].stored_count;
                d.stored_count = extra[i].stored_count;
                d.next_seq = extra[i].next_seq ? extra[i].next_seq : (extra[i].stored_count + 1u);
                d.last_read_seq = extra[i].last_read_seq;
                d.unread_u32 = extra[i].unread_count;
                d.disk_flags = MC_CHAT_DISK_FLAG_V2_MIGRATED | MC_CHAT_DISK_FLAG_READ_SEQ_EXACT;
            } else {
                mc_chat_meta_extra_t ex;
                extra_from_v1_contact(&items[i], &ex);
                d.stored_count = ex.stored_count;
                d.next_seq = ex.next_seq;
                d.last_read_seq = ex.last_read_seq;
                d.unread_u32 = ex.unread_count;
                d.disk_flags = MC_CHAT_DISK_FLAG_V2_MIGRATED;
            }
            memcpy(ctx->scratch + k * sizeof(d), &d, sizeof(d));
        }
        uint32_t nb = chunk * (uint32_t)sizeof(mc_contact_disk_v2_t);
        if (ctx->vfs->write(ctx->vfs->ctx, fh, ctx->scratch, nb) != (int64_t)nb) { ok = 0; break; }
        payload_crc = mc_store_crc32(payload_crc, ctx->scratch, nb);
        written_recs += chunk;
    }

    h.payload_crc32 = payload_crc;
    h.header_crc32 = mc_store_crc32(0, &h, offsetof(mc_meta_file_hdr_v2_t, header_crc32));
    if (ok && ctx->vfs->lseek(ctx->vfs->ctx, fh, 0, SEEK_SET) < 0) ok = 0;
    if (ok && ctx->vfs->write(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) ok = 0;
    if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, fh) != 0) ok = 0;
    if (!ok) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    int cnt_check = 0;
    int64_t exp_sz = (int64_t)sizeof(h) + (int64_t)count * (int64_t)sizeof(mc_contact_disk_v2_t);
    if (parse_meta_v2_contacts(ctx, tmp_path, true, NULL, NULL, MC_STORE_MAX_CONTACTS, &cnt_check) != 0 ||
        cnt_check != count || mc_fs_file_size(ctx, tmp_path) != exp_sz) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, path) != 0) return MC_STORE_ERR_IO;
    return MC_STORE_OK;
}

int mc_fs_meta_save_channels(mc_store_fs_ctx_t *ctx, const char *path,
                             const mc_channel_t *items, const mc_chat_meta_extra_t *extra_by_slot,
                             int count, bool v2)
{
    if (!ctx || !items || count < 0 || count > MC_STORE_MAX_CHANNELS) return MC_STORE_ERR_INVALID;
    if (!v2) {
        int32_t cnt32 = (int32_t)count;
        return mc_fs_write_file_atomic(ctx, path, &cnt32, sizeof(cnt32), items, sizeof(mc_channel_t), (uint32_t)count);
    }

    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    if (!ctx->scratch || ctx->scratch_size < MC_META_CHUNK_ITEMS * sizeof(mc_channel_disk_v2_t)) return MC_STORE_ERR_INVALID;

    mc_meta_file_hdr_v2_t h;
    memset(&h, 0, sizeof(h));
    h.magic = MC_META_CHANNELS_MAGIC_V2;
    h.version = MC_META_FILE_VERSION_V2;
    h.header_size = (uint16_t)sizeof(h);
    h.count = (uint32_t)count;
    h.rec_size = (uint32_t)sizeof(mc_channel_disk_v2_t);
    h.flags = MC_CHAT_DISK_FLAG_V2_MIGRATED;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    int ok = 1;
    uint32_t payload_crc = 0;
    uint32_t written_recs = 0;
    if (ctx->vfs->write(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) ok = 0;
    while (ok && written_recs < (uint32_t)count) {
        uint32_t chunk = (uint32_t)count - written_recs;
        if (chunk > MC_META_CHUNK_ITEMS) chunk = MC_META_CHUNK_ITEMS;
        for (uint32_t k = 0; k < chunk; k++) {
            int i = (int)(written_recs + k);
            mc_channel_disk_v2_t d;
            memset(&d, 0, sizeof(d));
            memcpy(&d.base, &items[i], sizeof(mc_channel_t));
            const mc_chat_meta_extra_t *ex = NULL;
            mc_chat_meta_extra_t local_ex;
            if (extra_by_slot && items[i].index < MC_STORE_MAX_CHANNELS) {
                ex = &extra_by_slot[items[i].index];
            } else {
                extra_from_v1_channel(&items[i], &local_ex);
                ex = &local_ex;
            }
            d.base.total_msgs = (ex->stored_count > 65535u) ? 65535u : (uint16_t)ex->stored_count;
            d.stored_count = ex->stored_count;
            d.next_seq = ex->next_seq ? ex->next_seq : (ex->stored_count + 1u);
            d.last_read_seq = ex->last_read_seq;
            d.unread_u32 = ex->unread_count;
            d.disk_flags = MC_CHAT_DISK_FLAG_V2_MIGRATED | MC_CHAT_DISK_FLAG_READ_SEQ_EXACT;
            memcpy(ctx->scratch + k * sizeof(d), &d, sizeof(d));
        }
        uint32_t nb = chunk * (uint32_t)sizeof(mc_channel_disk_v2_t);
        if (ctx->vfs->write(ctx->vfs->ctx, fh, ctx->scratch, nb) != (int64_t)nb) { ok = 0; break; }
        payload_crc = mc_store_crc32(payload_crc, ctx->scratch, nb);
        written_recs += chunk;
    }

    h.payload_crc32 = payload_crc;
    h.header_crc32 = mc_store_crc32(0, &h, offsetof(mc_meta_file_hdr_v2_t, header_crc32));
    if (ok && ctx->vfs->lseek(ctx->vfs->ctx, fh, 0, SEEK_SET) < 0) ok = 0;
    if (ok && ctx->vfs->write(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) ok = 0;
    if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, fh) != 0) ok = 0;
    if (!ok) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    int cnt_check = 0;
    int64_t exp_sz = (int64_t)sizeof(h) + (int64_t)count * (int64_t)sizeof(mc_channel_disk_v2_t);
    if (parse_meta_v2_channels(ctx, tmp_path, true, NULL, NULL, MC_STORE_MAX_CHANNELS, &cnt_check) != 0 ||
        cnt_check != count || mc_fs_file_size(ctx, tmp_path) != exp_sz) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, path) != 0) return MC_STORE_ERR_IO;
    return MC_STORE_OK;
}

int mc_fs_meta_load_contacts(mc_store_fs_ctx_t *ctx, const char *path,
                             mc_contact_t *items, mc_chat_meta_extra_t *extra, int max_count,
                             int *out_count, bool *out_is_v2)
{
    if (!ctx || !path || !items || !out_count || max_count < 0) return MC_FS_REC_DEGRADED;
    *out_count = 0;
    int int_max = max_count;

    int vr = mc_fs_recover_atomic(ctx, path, mc_fs_validate_meta_contacts, &int_max);
    if (vr == MC_FS_REC_ABSENT || vr == MC_FS_REC_DEGRADED) {
        if (out_is_v2) *out_is_v2 = false;
        return vr;
    }

    uint32_t magic = 0;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (fh) {
        if (ctx->vfs->read(ctx->vfs->ctx, fh, &magic, 4) != 4) magic = 0;
        ctx->vfs->close(ctx->vfs->ctx, fh);
    }
    if (out_is_v2) *out_is_v2 = (magic == MC_META_CONTACTS_MAGIC_V2);

    int cnt = 0;
    int rc = -1;
    if (magic == MC_META_CONTACTS_MAGIC_V2) {
        rc = parse_meta_v2_contacts(ctx, path, true, items, extra, max_count, &cnt);
    } else {
        memset(items, 0, sizeof(mc_contact_t) * (size_t)(max_count > 0 ? max_count : 1));
        rc = mc_file_parse_contacts(ctx->vfs, path, items, max_count, &cnt, NULL);
        if (rc == 0 && extra) {
            for (int i = 0; i < cnt; i++) extra_from_v1_contact(&items[i], &extra[i]);
        }
    }
    if (rc != 0) {
        *out_count = 0;
        if (out_is_v2) *out_is_v2 = false;
        return MC_FS_REC_DEGRADED;
    }
    *out_count = cnt;
    return vr;
}

int mc_fs_meta_load_channels(mc_store_fs_ctx_t *ctx, const char *path,
                             mc_channel_t *items, mc_chat_meta_extra_t *extra_by_slot, int max_count,
                             int *out_count, bool *out_is_v2)
{
    if (!ctx || !path || !items || !out_count || max_count < 0) return MC_FS_REC_DEGRADED;
    *out_count = 0;
    int int_max = max_count;

    int vr = mc_fs_recover_atomic(ctx, path, mc_fs_validate_meta_channels, &int_max);
    if (vr == MC_FS_REC_ABSENT || vr == MC_FS_REC_DEGRADED) {
        if (out_is_v2) *out_is_v2 = false;
        return vr;
    }

    uint32_t magic = 0;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (fh) {
        if (ctx->vfs->read(ctx->vfs->ctx, fh, &magic, 4) != 4) magic = 0;
        ctx->vfs->close(ctx->vfs->ctx, fh);
    }
    if (out_is_v2) *out_is_v2 = (magic == MC_META_CHANNELS_MAGIC_V2);

    int cnt = 0;
    int rc = -1;
    if (magic == MC_META_CHANNELS_MAGIC_V2) {
        rc = parse_meta_v2_channels(ctx, path, true, items, extra_by_slot, max_count, &cnt);
    } else {
        memset(items, 0, sizeof(mc_channel_t) * (size_t)(max_count > 0 ? max_count : 1));
        rc = mc_file_parse_channels(ctx->vfs, path, items, max_count, &cnt, NULL);
        if (rc == 0 && extra_by_slot) {
            for (int s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
                memset(&extra_by_slot[s], 0, sizeof(extra_by_slot[s]));
                extra_by_slot[s].next_seq = 1;
            }
            for (int i = 0; i < cnt; i++) {
                if (items[i].index < MC_STORE_MAX_CHANNELS) {
                    extra_from_v1_channel(&items[i], &extra_by_slot[items[i].index]);
                }
            }
        }
    }
    if (rc != 0) {
        *out_count = 0;
        if (out_is_v2) *out_is_v2 = false;
        return MC_FS_REC_DEGRADED;
    }
    *out_count = cnt;
    return vr;
}

/* ---- Формат чата: определение и v2 заголовок ---- */

int mc_fs_chat_file_format(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (!ctx || !ctx->vfs || !path) return MC_CHAT_FMT_MISSING;
    int64_t sz = mc_fs_file_size(ctx, path);
    if (sz < 0) return MC_CHAT_FMT_MISSING;
    if (sz < (int64_t)sizeof(mc_chat_file_hdr_v2_t)) return MC_CHAT_FMT_V1;

    mc_chat_file_hdr_v2_t h;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return MC_CHAT_FMT_V1;
    int64_t n = ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h));
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (n != (int64_t)sizeof(h) || h.magic != MC_CHAT_FILE_MAGIC_V2) return MC_CHAT_FMT_V1;

    if (h.version != MC_CHAT_FILE_VERSION_V2 || h.header_size != sizeof(mc_chat_file_hdr_v2_t) ||
        mc_store_crc32(0, &h, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32)) != h.hdr_crc32) {
        return MC_CHAT_FMT_V2_BADHDR;
    }
    return MC_CHAT_FMT_V2;
}

static int write_chat_v2_header(mc_store_fs_ctx_t *ctx, void *fh)
{
    mc_chat_file_hdr_v2_t h;
    memset(&h, 0, sizeof(h));
    h.magic = MC_CHAT_FILE_MAGIC_V2;
    h.version = MC_CHAT_FILE_VERSION_V2;
    h.header_size = (uint16_t)sizeof(h);
    h.flags = 0;
    h.hdr_crc32 = mc_store_crc32(0, &h, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32));
    if (ctx->vfs->write(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) return -1;
    return 0;
}

int mc_fs_v2_write_empty_file(mc_store_fs_ctx_t *ctx, const char *path)
{
    if (!ctx || !path) return MC_STORE_ERR_INVALID;
    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    int ok = (write_chat_v2_header(ctx, fh) == 0) ? 1 : 0;
    if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, fh) != 0) ok = 0;
    if (!ok) {
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_file_size(ctx, tmp_path) != MC_CHAT_V2_HDR_SIZE) {
        remove_if_exists(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, path) != 0) return MC_STORE_ERR_IO;
    return MC_STORE_OK;
}

/* ---- Чат v1 ---- */

int mc_fs_v1_append(mc_store_fs_ctx_t *ctx, const char *path,
                    const mc_stored_msg_hdr_t *hdr, const char *text, uint16_t text_len)
{
    if (!ctx || !ctx->vfs || !path || !hdr || (!text && text_len > 0)) return MC_STORE_ERR_INVALID;
    if (text_len >= MC_STORE_MAX_MSG_TEXT) return MC_STORE_ERR_INVALID;

    uint8_t buf[sizeof(mc_stored_msg_hdr_t) + MC_STORE_MAX_MSG_TEXT];
    mc_stored_msg_hdr_t lh = *hdr;
    lh.text_len = (uint8_t)text_len;
    memcpy(buf, &lh, sizeof(lh));
    if (text_len > 0) memcpy(buf + sizeof(lh), text, text_len);
    uint32_t total = (uint32_t)sizeof(lh) + text_len;

    int existed = mc_fs_file_exists(ctx, path);
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, existed ? "r+b" : "wb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    int64_t pre_size = existed ? ctx->vfs->size(ctx->vfs->ctx, fh) : 0;
    if (pre_size < 0 || ctx->vfs->lseek(ctx->vfs->ctx, fh, pre_size, SEEK_SET) < 0) {
        ctx->vfs->close(ctx->vfs->ctx, fh);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }

    int ok = (ctx->vfs->write(ctx->vfs->ctx, fh, buf, total) == (int64_t)total);
    if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    if (!ok) {
        if (ctx->vfs->ftruncate) {
            ctx->vfs->lseek(ctx->vfs->ctx, fh, pre_size, SEEK_SET);
            ctx->vfs->ftruncate(ctx->vfs->ctx, fh, pre_size);
        }
        mc_fs_flush_sync(ctx, fh);
        ctx->vfs->close(ctx->vfs->ctx, fh);
        return MC_STORE_ERR_IO;
    }
    if (ctx->vfs->close(ctx->vfs->ctx, fh) != 0) {
        void *rf = ctx->vfs->open(ctx->vfs->ctx, path, "r+b");
        if (rf) {
            if (ctx->vfs->ftruncate) {
                ctx->vfs->lseek(ctx->vfs->ctx, rf, pre_size, SEEK_SET);
                ctx->vfs->ftruncate(ctx->vfs->ctx, rf, pre_size);
            }
            mc_fs_flush_sync(ctx, rf);
            ctx->vfs->close(ctx->vfs->ctx, rf);
        }
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    return MC_STORE_OK;
}

int mc_fs_v1_count_valid(mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_count, int64_t *out_valid_bytes)
{
    if (out_count) *out_count = 0;
    if (out_valid_bytes) *out_valid_bytes = 0;
    if (!ctx || !ctx->vfs || !path) return -1;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int64_t sz = ctx->vfs->size(ctx->vfs->ctx, fh);
    int64_t pos = 0;
    uint32_t cnt = 0;
    mc_stored_msg_hdr_t h;
    while (pos + (int64_t)sizeof(h) <= sz) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) break;
        if (h.text_len >= MC_STORE_MAX_MSG_TEXT) break;
        int64_t next = pos + (int64_t)sizeof(h) + h.text_len;
        if (next > sz) break;
        pos = next;
        cnt++;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (out_count) *out_count = cnt;
    if (out_valid_bytes) *out_valid_bytes = pos;
    return 0;
}

int mc_fs_v1_read_next(mc_store_fs_ctx_t *ctx, void *fh, int64_t *pos_io, int64_t valid_bytes,
                       mc_stored_msg_hdr_t *hdr_out, char *text_buf)
{
    if (!ctx || !fh || !pos_io || !hdr_out) return MC_STORE_ERR_INVALID;
    int64_t pos = *pos_io;
    if (pos + (int64_t)sizeof(*hdr_out) > valid_bytes) return MC_STORE_ERR_NOENT;
    if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0) return MC_STORE_ERR_IO;
    if (ctx->vfs->read(ctx->vfs->ctx, fh, hdr_out, sizeof(*hdr_out)) != (int64_t)sizeof(*hdr_out)) return MC_STORE_ERR_IO;
    if (hdr_out->text_len >= MC_STORE_MAX_MSG_TEXT || pos + (int64_t)sizeof(*hdr_out) + hdr_out->text_len > valid_bytes) {
        return MC_STORE_ERR_CORRUPT;
    }
    if (hdr_out->text_len > 0) {
        char *dst = text_buf ? text_buf : (char *)ctx->scratch;
        if (ctx->vfs->read(ctx->vfs->ctx, fh, dst, hdr_out->text_len) != (int64_t)hdr_out->text_len) return MC_STORE_ERR_IO;
    }
    *pos_io = pos + (int64_t)sizeof(*hdr_out) + hdr_out->text_len;
    return MC_STORE_OK;
}

static void v1_hdr_to_rec(mc_store_fs_ctx_t *ctx, const mc_stored_msg_hdr_t *h, void *fh,
                          mc_store_msg_rec_t *out)
{
    memset(out, 0, sizeof(*out));
    out->seq = h->msg_index + 1u;
    out->msg_index = h->msg_index;
    out->timestamp = h->timestamp;
    out->record_uid = 0;
    out->is_outgoing = h->is_outgoing;
    out->status = h->status;
    out->snr = h->snr;
    out->path_len_enc = h->path_len_enc;
    memcpy(out->path_bytes, h->path_bytes, sizeof(out->path_bytes));
    memcpy(out->sender_prefix, h->sender_prefix, sizeof(out->sender_prefix));

    uint16_t tl = (h->text_len < MC_CHAT_REC_MAX_TEXT) ? h->text_len : (uint16_t)(MC_CHAT_REC_MAX_TEXT - 1u);
    if (tl > MC_STORE_MAX_MSG_TEXT - 1u) tl = MC_STORE_MAX_MSG_TEXT - 1u;
    char tmp[MC_CHAT_REC_MAX_TEXT + 2];
    if (tl > 0) {
        if (ctx->vfs->read(ctx->vfs->ctx, fh, tmp, tl) != (int64_t)tl) {
            out->text_len = 0;
            out->text[0] = '\0';
            return;
        }
        size_t safe = mc_fs_utf8_safe_prefix(tmp, tl, sizeof(out->text) - 1u);
        memcpy(out->text, tmp, safe);
        out->text[safe] = '\0';
        out->text_len = (uint16_t)safe;
    } else {
        out->text[0] = '\0';
    }
}

int mc_fs_v1_read_page(mc_store_fs_ctx_t *ctx, const char *path, bool from_newest,
                       int32_t offset, uint32_t offset_from_newest, int max_msgs,
                       mc_store_msg_rec_t *out, int *out_count, uint32_t *out_total)
{
    if (out_count) *out_count = 0;
    if (out_total) *out_total = 0;
    if (!ctx || !ctx->vfs || !path || max_msgs <= 0 || !out) return MC_STORE_ERR_INVALID;
    if (out_count) *out_count = 0;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return MC_STORE_OK; /* нет файла — пустой чат, 0 записей */
    int64_t sz = ctx->vfs->size(ctx->vfs->ctx, fh);
    mc_stored_msg_hdr_t h;
    int64_t pos = 0;
    uint32_t total = 0;
    while (pos + (int64_t)sizeof(h) <= sz) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) break;
        if (h.text_len >= MC_STORE_MAX_MSG_TEXT) break;
        if (pos + (int64_t)sizeof(h) + h.text_len > sz) break;
        pos += (int64_t)sizeof(h) + h.text_len;
        total++;
    }
    if (out_total) *out_total = total;

    uint32_t skip = 0;
    if (from_newest) {
        uint64_t end_off = (uint64_t)offset_from_newest + (uint64_t)max_msgs;
        skip = (total > end_off) ? (uint32_t)((uint64_t)total - end_off) : 0u;
    } else {
        uint32_t off = (offset < 0) ? (uint32_t)((total > (uint32_t)max_msgs) ? (total - (uint32_t)max_msgs) : 0u)
                                    : (uint32_t)offset;
        skip = (off > total) ? total : off;
    }

    pos = 0;
    uint32_t idx = 0;
    int produced = 0;
    while (idx < total && produced < max_msgs) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, &h, sizeof(h)) != (int64_t)sizeof(h)) break;
        if (h.text_len >= MC_STORE_MAX_MSG_TEXT) break;
        if (idx >= skip) {
            v1_hdr_to_rec(ctx, &h, fh, &out[produced]);
            /* v1_hdr_to_rec сам дочитал text_len байт из fh */
            produced++;
        } else {
            if (ctx->vfs->lseek(ctx->vfs->ctx, fh, h.text_len, SEEK_CUR) < 0) break;
        }
        pos += (int64_t)sizeof(h) + h.text_len;
        idx++;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (out_count) *out_count = produced;
    return MC_STORE_OK;
}

int mc_fs_v1_retention_cutoff(mc_store_fs_ctx_t *ctx, const char *path, uint32_t cutoff_ts,
                              uint32_t last_read_seq_1based, int *out_kept, uint32_t *out_unread)
{
    if (out_kept) *out_kept = 0;
    if (out_unread) *out_unread = 0;
    if (!ctx || !ctx->vfs || !path) return MC_STORE_ERR_INVALID;
    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;

    uint32_t total = 0;
    int64_t valid_bytes = 0;
    if (mc_fs_v1_count_valid(ctx, path, &total, &valid_bytes) != 0 || total == 0) return MC_STORE_OK;

    void *in = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!in) return MC_STORE_ERR_IO;

    mc_stored_msg_hdr_t h;
    uint32_t expired = 0;
    int64_t pos = 0;
    while (pos < valid_bytes) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, in, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, in, &h, sizeof(h)) != (int64_t)sizeof(h)) break;
        if (h.timestamp != 0 && h.timestamp < cutoff_ts) expired++;
        pos += (int64_t)sizeof(h) + h.text_len;
    }
    if (expired == 0) {
        ctx->vfs->close(ctx->vfs->ctx, in);
        if (out_kept) *out_kept = (int)total;
        return MC_STORE_OK;
    }

    void *out = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!out) {
        ctx->vfs->close(ctx->vfs->ctx, in);
        remove_if_exists(ctx, tmp_path);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }

    int kept = 0;
    uint32_t unread = 0;
    int io_err = 0;
    pos = 0;
    while (pos < valid_bytes) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, in, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, in, &h, sizeof(h)) != (int64_t)sizeof(h) ||
            h.text_len >= MC_STORE_MAX_MSG_TEXT) { io_err = 1; break; }
        if (h.timestamp != 0 && h.timestamp < cutoff_ts) {
            if (ctx->vfs->lseek(ctx->vfs->ctx, in, h.text_len, SEEK_CUR) < 0) { io_err = 1; break; }
        } else {
            uint32_t seq = h.msg_index + 1u;
            if (!h.is_outgoing && seq > last_read_seq_1based) unread++;
            if (ctx->vfs->write(ctx->vfs->ctx, out, &h, sizeof(h)) != (int64_t)sizeof(h)) { io_err = 1; break; }
            uint16_t left = h.text_len;
            while (left > 0) {
                uint32_t step = ((uint32_t)left > ctx->scratch_size) ? ctx->scratch_size : (uint32_t)left;
                if (ctx->vfs->read(ctx->vfs->ctx, in, ctx->scratch, step) != (int64_t)step ||
                    ctx->vfs->write(ctx->vfs->ctx, out, ctx->scratch, step) != (int64_t)step) { io_err = 1; break; }
                left = (uint16_t)(left - step);
            }
            if (io_err) break;
            kept++;
        }
        pos += (int64_t)sizeof(h) + h.text_len;
    }
    ctx->vfs->close(ctx->vfs->ctx, in);
    if (!io_err && mc_fs_flush_sync(ctx, out) != 0) io_err = 1;
    if (ctx->vfs->close(ctx->vfs->ctx, out) != 0) io_err = 1;
    if (io_err) {
        remove_if_exists(ctx, tmp_path);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, path) != 0) return MC_STORE_ERR_IO;
    if (out_kept) *out_kept = kept;
    if (out_unread) *out_unread = unread;
    return MC_STORE_OK;
}
