#include "mc_store_filefmt.h"

#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
#define MC_FMT_ASSERT(x, msg) static_assert(x, msg)
#else
#define MC_FMT_ASSERT(x, msg) _Static_assert(x, msg)
#endif

typedef struct {
    uint8_t  index;
    char     name[MC_STORE_MAX_NAME];
    uint8_t  psk[32];
    uint8_t  psk_len;
    uint8_t  hash;
    uint16_t total_msgs;
    uint16_t unread_count;
    uint32_t last_read_msg_index;
    char     scope[MC_SCOPE_NAME_LEN];
} mc_channel_v2_t;

typedef struct {
    uint8_t  index;
    char     name[MC_STORE_MAX_NAME];
    uint8_t  psk[32];
    uint8_t  psk_len;
    uint8_t  hash;
    uint16_t total_msgs;
    uint16_t unread_count;
    uint32_t last_read_msg_index;
} mc_channel_v1_t;

typedef struct {
    uint8_t  index;
    char     name[MC_STORE_MAX_NAME];
    uint8_t  psk[32];
    uint8_t  psk_len;
    uint8_t  hash;
    uint16_t total_msgs;
    uint16_t unread_count;
} mc_channel_v0_t;

MC_FMT_ASSERT(sizeof(mc_contact_t) == 92, "mc_contact_t size");
MC_FMT_ASSERT(sizeof(mc_channel_t) == 112, "mc_channel_t size");
MC_FMT_ASSERT(sizeof(mc_channel_v2_t) == 108, "mc_channel_v2_t size");
MC_FMT_ASSERT(sizeof(mc_channel_v1_t) == 76, "mc_channel_v1_t size");
MC_FMT_ASSERT(sizeof(mc_channel_v0_t) == 72, "mc_channel_v0_t size");
MC_FMT_ASSERT(sizeof(mc_stored_msg_hdr_t) == 83, "mc_stored_msg_hdr_t size");

uint32_t mc_file_contacts_rec_size(void)
{
    return (uint32_t)sizeof(mc_contact_t);
}

static int rollback_and_close(const mc_vfs_ops_t *vfs, void *fh, const char *path, int64_t pre_size)
{
    if (vfs->ftruncate) vfs->ftruncate(vfs->ctx, fh, pre_size);
    if (vfs->fflush) vfs->fflush(vfs->ctx, fh);
    int rc = vfs->close(vfs->ctx, fh);
    if (rc != 0 && vfs->ftruncate) {
        /* close мог завершить поток с ошибкой — повторяем усечение на новом дескрипторе */
        void *rf = vfs->open(vfs->ctx, path, "r+b");
        if (rf) {
            vfs->ftruncate(vfs->ctx, rf, pre_size);
            vfs->close(vfs->ctx, rf);
        }
    }
    return -1;
}

int mc_file_append_msg(const mc_vfs_ops_t *vfs, const char *path,
                       const mc_stored_msg_hdr_t *hdr, const char *text, uint8_t text_len)
{
    if (!vfs || !path || !hdr || (!text && text_len > 0)) return -1;
    if (text_len > MC_STORE_MAX_MSG_TEXT - 1) return -1;

    uint8_t buf[sizeof(mc_stored_msg_hdr_t) + MC_STORE_MAX_MSG_TEXT];
    mc_stored_msg_hdr_t local_hdr;
    memcpy(&local_hdr, hdr, sizeof(local_hdr));
    local_hdr.text_len = text_len;
    memcpy(buf, &local_hdr, sizeof(local_hdr));
    if (text_len > 0) memcpy(buf + sizeof(local_hdr), text, text_len);
    uint32_t total = (uint32_t)sizeof(local_hdr) + (uint32_t)text_len;

    void *fh = vfs->open(vfs->ctx, path, "ab");
    if (!fh) return -1;

    int64_t pre_size = vfs->size(vfs->ctx, fh);
    if (pre_size < 0) return rollback_and_close(vfs, fh, path, 0);

    int ok = 1;
    if (vfs->write(vfs->ctx, fh, buf, total) != (int64_t)total) ok = 0;
    if (ok && vfs->fflush(vfs->ctx, fh) != 0) ok = 0;
    if (!ok) return rollback_and_close(vfs, fh, path, pre_size);

    if (vfs->close(vfs->ctx, fh) != 0) {
        void *rf = vfs->open(vfs->ctx, path, "r+b");
        if (rf && vfs->ftruncate) {
            vfs->ftruncate(vfs->ctx, rf, pre_size);
            vfs->close(vfs->ctx, rf);
        }
        return -1;
    }
    return 0;
}

int mc_file_swap_tmp_to_main(const mc_vfs_ops_t *vfs, const char *main_path)
{
    if (!vfs || !main_path) return -1;
    char tmp_path[96], bak_path[96];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", main_path) >= (int)sizeof(tmp_path) ||
        snprintf(bak_path, sizeof(bak_path), "%s.bak", main_path) >= (int)sizeof(bak_path)) {
        return -1;
    }

    int64_t sz = 0;
    int main_exists = (vfs->stat(vfs->ctx, main_path, &sz) == 0);
    if (vfs->stat(vfs->ctx, bak_path, &sz) == 0) {
        vfs->remove(vfs->ctx, bak_path);
    }
    if (main_exists && vfs->rename(vfs->ctx, main_path, bak_path) != 0) {
        vfs->remove(vfs->ctx, tmp_path);
        return -1;
    }
    if (vfs->rename(vfs->ctx, tmp_path, main_path) != 0) {
        if (main_exists) vfs->rename(vfs->ctx, bak_path, main_path);
        vfs->remove(vfs->ctx, tmp_path);
        return -1;
    }
    return 0;
}

int mc_file_atomic_write_records(const mc_vfs_ops_t *vfs, const char *main_path,
                                 const void *header, uint32_t header_len,
                                 const void *items, uint32_t item_size, uint32_t count)
{
    if (!vfs || !main_path || (count > 0 && !items) || (header_len > 0 && !header)) return -1;
    if ((uint64_t)item_size * count > (64ULL * 1024ULL)) return -1;

    char tmp_path[96];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", main_path) >= (int)sizeof(tmp_path)) return -1;

    void *fh = vfs->open(vfs->ctx, tmp_path, "wb");
    if (!fh) return -1;

    int ok = 1;
    if (header_len > 0 && vfs->write(vfs->ctx, fh, header, header_len) != (int64_t)header_len) ok = 0;
    if (ok && count > 0) {
        uint32_t bytes = item_size * count;
        if (vfs->write(vfs->ctx, fh, items, bytes) != (int64_t)bytes) ok = 0;
    }
    if (ok && vfs->fflush(vfs->ctx, fh) != 0) ok = 0;
    int close_rc = vfs->close(vfs->ctx, fh);
    if (close_rc != 0) ok = 0;
    if (!ok) {
        vfs->remove(vfs->ctx, tmp_path);
        return -1;
    }

    return mc_file_swap_tmp_to_main(vfs, main_path);
}

int mc_file_quarantine(const mc_vfs_ops_t *vfs, const char *main_path)
{
    if (!vfs || !main_path) return -1;
    char cand[96];
    for (int n = 1; n <= 999; n++) {
        if (snprintf(cand, sizeof(cand), "%s.corrupt.%d", main_path, n) >= (int)sizeof(cand)) return -1;
        int64_t sz = 0;
        if (vfs->stat(vfs->ctx, cand, &sz) != 0) {
            return vfs->rename(vfs->ctx, main_path, cand);
        }
    }
    return -1;
}

int mc_file_load_with_recovery(const mc_vfs_ops_t *vfs, const char *main_path,
                               void *out, int max_count, int *out_count,
                               mc_file_parse_fn parse, void *ctx,
                               int *out_recovered, int *out_quarantined)
{
    if (out_count) *out_count = 0;
    if (out_recovered) *out_recovered = 0;
    if (out_quarantined) *out_quarantined = 0;
    if (!vfs || !main_path || !out || !out_count || !parse) return -2;

    char tmp_path[96], bak_path[96];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", main_path) >= (int)sizeof(tmp_path) ||
        snprintf(bak_path, sizeof(bak_path), "%s.bak", main_path) >= (int)sizeof(bak_path)) {
        return -2;
    }

    int64_t sz = 0;
    int main_existed = (vfs->stat(vfs->ctx, main_path, &sz) == 0);
    int quarantined = 0;
    if (main_existed) {
        int n = 0;
        if (parse(vfs, main_path, out, max_count, &n, ctx) == 0) {
            *out_count = n;
            return 0;
        }
        if (mc_file_quarantine(vfs, main_path) == 0) quarantined = 1;
        else {
            /* Не удалось переименовать в карантин — не перезаписываем файл поверх */
            if (out_quarantined) *out_quarantined = 1;
            return -2;
        }
    }
    if (out_quarantined) *out_quarantined = quarantined;

    const char *cands[2] = { tmp_path, bak_path };
    for (int i = 0; i < 2; i++) {
        if (vfs->stat(vfs->ctx, cands[i], &sz) != 0) continue;
        int n = 0;
        if (parse(vfs, cands[i], out, max_count, &n, ctx) == 0) {
            vfs->rename(vfs->ctx, cands[i], main_path);
            *out_count = n;
            if (out_recovered) *out_recovered = 1;
            return 1;
        }
    }

    return quarantined ? -2 : -1;
}

int mc_file_parse_contacts(const mc_vfs_ops_t *vfs, const char *path,
                           void *out, int max_count, int *out_count, void *ctx)
{
    (void)ctx;
    if (!vfs || !path || !out || !out_count || max_count < 0) return -1;

    void *fh = vfs->open(vfs->ctx, path, "rb");
    if (!fh) return -1;

    int rc = -1;
    uint32_t rec_size = 0;
    int32_t count = -1;
    int64_t file_size = vfs->size(vfs->ctx, fh);

    if (vfs->read(vfs->ctx, fh, &rec_size, 4) != 4 ||
        vfs->read(vfs->ctx, fh, &count, 4) != 4) {
        goto done;
    }
    if (rec_size < MC_CONTACTS_MIN_REC_SIZE || rec_size > MC_CONTACTS_MAX_REC_SIZE ||
        count < 0 || count > max_count) {
        goto done;
    }
    if (file_size != (int64_t)8 + (int64_t)count * (int64_t)rec_size) goto done;

    mc_contact_t *dst = (mc_contact_t *)out;
    for (int i = 0; i < count; i++) {
        memset(&dst[i], 0, sizeof(mc_contact_t));
        uint32_t nread = (rec_size < sizeof(mc_contact_t)) ? rec_size : (uint32_t)sizeof(mc_contact_t);
        if (vfs->read(vfs->ctx, fh, &dst[i], nread) != (int64_t)nread) goto done;
        if (rec_size > nread && vfs->lseek(vfs->ctx, fh, (int64_t)(rec_size - nread), SEEK_CUR) < 0) goto done;

        dst[i].name[MC_STORE_MAX_NAME - 1] = '\0';
        if (rec_size < offsetof(mc_contact_t, last_read_msg_index) + sizeof(uint32_t)) {
            dst[i].last_read_msg_index = (dst[i].total_msgs > 0) ? (uint32_t)(dst[i].total_msgs - 1) : 0;
        }
    }
    *out_count = count;
    rc = 0;

done:
    vfs->close(vfs->ctx, fh);
    return rc;
}

int mc_file_parse_channels(const mc_vfs_ops_t *vfs, const char *path,
                           void *out, int max_count, int *out_count, void *ctx)
{
    (void)ctx;
    if (!vfs || !path || !out || !out_count || max_count < 0) return -1;

    void *fh = vfs->open(vfs->ctx, path, "rb");
    if (!fh) return -1;

    int rc = -1;
    int32_t count = -1;
    int64_t file_size = vfs->size(vfs->ctx, fh);
    if (vfs->read(vfs->ctx, fh, &count, 4) != 4) goto done;
    if (count < 0 || count > max_count) goto done;

    size_t rec_size = sizeof(mc_channel_t);
    if (file_size == (int64_t)4 + (int64_t)count * (int64_t)sizeof(mc_channel_t)) {
        rec_size = sizeof(mc_channel_t);
    } else if (file_size == (int64_t)4 + (int64_t)count * (int64_t)sizeof(mc_channel_v2_t)) {
        rec_size = sizeof(mc_channel_v2_t);
    } else if (file_size == (int64_t)4 + (int64_t)count * (int64_t)sizeof(mc_channel_v1_t)) {
        rec_size = sizeof(mc_channel_v1_t);
    } else if (file_size == (int64_t)4 + (int64_t)count * (int64_t)sizeof(mc_channel_v0_t)) {
        rec_size = sizeof(mc_channel_v0_t);
    } else {
        goto done;
    }

    mc_channel_t *dst = (mc_channel_t *)out;
    uint8_t rec_buf[sizeof(mc_channel_t)];
    for (int i = 0; i < count; i++) {
        memset(rec_buf, 0, sizeof(rec_buf));
        memset(&dst[i], 0, sizeof(mc_channel_t));
        if (vfs->read(vfs->ctx, fh, rec_buf, (uint32_t)rec_size) != (int64_t)rec_size) goto done;
        uint32_t cp = (rec_size < sizeof(mc_channel_t)) ? (uint32_t)rec_size : (uint32_t)sizeof(mc_channel_t);
        memcpy(&dst[i], rec_buf, cp);

        if ((rec_size == sizeof(mc_channel_v1_t) || rec_size == sizeof(mc_channel_v0_t)) &&
            dst[i].total_msgs > 0 && dst[i].last_read_msg_index == 0) {
            dst[i].last_read_msg_index = (uint32_t)(dst[i].total_msgs - 1);
        }
        dst[i].name[MC_STORE_MAX_NAME - 1] = '\0';
        dst[i].scope[MC_SCOPE_NAME_LEN - 1] = '\0';
        if (rec_size == sizeof(mc_channel_v1_t) || rec_size == sizeof(mc_channel_v0_t)) {
            dst[i].scope[0] = '\0';
        }
        if (rec_size != sizeof(mc_channel_t)) {
            dst[i].retention_sec = 0;
        }
    }
    *out_count = count;
    rc = 0;

done:
    vfs->close(vfs->ctx, fh);
    return rc;
}
