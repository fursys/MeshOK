#include "mc_store_fs.h"

#include <stdio.h>
#include <string.h>

#define MC_V2_MAX_REC_LEN     (sizeof(mc_stored_msg_v2_hdr_t) + MC_CHAT_REC_MAX_TEXT)
#define MC_V2_RESYNC_BYTES    4096u
#define MC_V2_MIN_RESYNC_FILE (MC_V2_RESYNC_BYTES + MC_V2_MAX_REC_LEN + 64u)

static void rm_if_ex(mc_store_fs_ctx_t *ctx, const char *p)
{
    if (mc_fs_file_exists(ctx, p)) ctx->vfs->remove(ctx->vfs->ctx, p);
}

static uint32_t next_gen(mc_v2_index_cache_t *cache)
{
    cache->gen_counter++;
    if (cache->gen_counter == 0) cache->gen_counter = 1;
    return cache->gen_counter;
}

static uint64_t mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static inline uint32_t hash_bucket(uint64_t uid, uint32_t mask)
{
    return (uint32_t)(mix64(uid) & (uint64_t)mask);
}

static void hash_insert_one(mc_chat_index_t *idx, uint64_t uid, uint32_t pos)
{
    if (uid == 0 || idx->hash_cap == 0 || !idx->uid_hash) return;
    uint32_t mask = idx->hash_cap - 1u;
    uint32_t b = hash_bucket(uid, mask);
    while (idx->uid_hash[b] != 0) {
        uint32_t existing = idx->uid_hash[b] - 1u;
        if (idx->entries[existing].record_uid == uid) return; /* первый экземпляр уже в таблице */
        b = (b + 1u) & mask;
    }
    idx->uid_hash[b] = pos + 1u;
}

static int hash_find_pos(const mc_chat_index_t *idx, uint64_t uid)
{
    if (uid == 0 || idx->hash_cap == 0 || !idx->uid_hash) return -1;
    uint32_t mask = idx->hash_cap - 1u;
    uint32_t b = hash_bucket(uid, mask);
    while (idx->uid_hash[b] != 0) {
        uint32_t pos = idx->uid_hash[b] - 1u;
        if (pos < idx->count && idx->entries[pos].record_uid == uid) return (int)pos;
        b = (b + 1u) & mask;
    }
    return -1;
}

static void hash_rebuild(mc_chat_index_t *idx)
{
    if (idx->uid_hash && idx->hash_cap > 0) {
        memset(idx->uid_hash, 0, (size_t)idx->hash_cap * sizeof(uint32_t));
        for (uint32_t i = 0; i < idx->count; i++) {
            if (idx->entries[i].record_uid != 0) hash_insert_one(idx, idx->entries[i].record_uid, i);
        }
    }
}

static void recompute_counts(mc_chat_index_t *idx)
{
    uint32_t unread = 0;
    uint32_t max_seq = 0;
    for (uint32_t i = 0; i < idx->count; i++) {
        uint32_t s = idx->entries[i].seq;
        if (s > max_seq) max_seq = s;
        if (!idx->entries[i].is_outgoing && s > idx->last_read_seq) unread++;
    }
    idx->stored_count = idx->count;
    idx->unread_count = unread;
    if (max_seq > idx->max_seq) idx->max_seq = max_seq;
}

static int index_ensure_cap(mc_chat_index_t *idx, mc_store_fs_ctx_t *ctx, uint32_t need)
{
    if (!ctx->alloc || !ctx->free) return MC_STORE_ERR_NOMEM;
    uint32_t want_cap = (idx->cap >= 64u) ? idx->cap : 64u;
    while (want_cap < need) want_cap *= 2u;

    if (want_cap != idx->cap) {
        mc_v2_idx_entry_t *ne = (mc_v2_idx_entry_t *)ctx->alloc(ctx->alloc_ud, want_cap * (uint32_t)sizeof(mc_v2_idx_entry_t));
        if (!ne) return MC_STORE_ERR_NOMEM;
        if (idx->count > 0 && idx->entries) {
            memcpy(ne, idx->entries, (size_t)idx->count * sizeof(mc_v2_idx_entry_t));
        }
        if (idx->entries) ctx->free(ctx->alloc_ud, idx->entries);
        idx->entries = ne;
        idx->cap = want_cap;
    }

    uint32_t want_hash = 32u;
    while (want_hash < want_cap * 2u) want_hash *= 2u;
    if (want_hash != idx->hash_cap) {
        uint32_t *nh = (uint32_t *)ctx->alloc(ctx->alloc_ud, want_hash * (uint32_t)sizeof(uint32_t));
        if (!nh) return MC_STORE_ERR_NOMEM;
        memset(nh, 0, want_hash * sizeof(uint32_t));
        if (idx->uid_hash) ctx->free(ctx->alloc_ud, idx->uid_hash);
        idx->uid_hash = nh;
        idx->hash_cap = want_hash;
        hash_rebuild(idx);
    }
    return MC_STORE_OK;
}

static int index_add_entry(mc_chat_index_t *idx, mc_store_fs_ctx_t *ctx, const mc_v2_idx_entry_t *e)
{
    int rc = index_ensure_cap(idx, ctx, idx->count + 1u);
    if (rc != MC_STORE_OK) return rc;
    uint32_t pos = idx->count;
    idx->entries[pos] = *e;
    idx->count++;
    if (e->record_uid != 0) hash_insert_one(idx, e->record_uid, pos);
    if (e->seq > idx->max_seq) idx->max_seq = e->seq;
    return MC_STORE_OK;
}

void mc_v2_cache_init(mc_v2_index_cache_t *cache, uint32_t num_slots)
{
    if (!cache) return;
    memset(cache, 0, sizeof(*cache));
    if (num_slots == 0) num_slots = 8;
    if (num_slots > MC_V2_INDEX_CACHE_HARD_MAX) num_slots = MC_V2_INDEX_CACHE_HARD_MAX;
    cache->num_slots = num_slots;
    cache->gen_counter = 100u;
    cache->tick = 1u;
}

void mc_v2_cache_invalidate_path(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path)
{
    (void)ctx;
    if (!cache || !path) return;
    for (uint32_t i = 0; i < cache->num_slots; i++) {
        if (cache->slots[i].used && strcmp(cache->slots[i].path, path) == 0) {
            cache->slots[i].loaded = false;
        }
    }
}

void mc_v2_cache_free_all(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx)
{
    if (!cache) return;
    for (uint32_t i = 0; i < MC_V2_INDEX_CACHE_HARD_MAX; i++) {
        mc_chat_index_t *s = &cache->slots[i];
        if (s->entries && ctx && ctx->free) ctx->free(ctx->alloc_ud, s->entries);
        if (s->uid_hash && ctx && ctx->free) ctx->free(ctx->alloc_ud, s->uid_hash);
        memset(s, 0, sizeof(*s));
    }
    cache->num_slots = 0;
}

static mc_chat_index_t *acquire_slot(mc_v2_index_cache_t *cache, const char *path)
{
    uint32_t n = cache->num_slots;
    if (n == 0 || n > MC_V2_INDEX_CACHE_HARD_MAX) n = MC_V2_INDEX_CACHE_HARD_MAX;
    for (uint32_t i = 0; i < n; i++) {
        if (cache->slots[i].used && strcmp(cache->slots[i].path, path) == 0) {
            cache->slots[i].lru_tick = ++cache->tick;
            return &cache->slots[i];
        }
    }
    int pick = -1;
    for (uint32_t i = 0; i < n; i++) {
        if (!cache->slots[i].used) { pick = (int)i; break; }
        if (pick < 0 || cache->slots[i].lru_tick < cache->slots[pick].lru_tick) pick = (int)i;
    }
    if (pick < 0) return NULL;
    mc_chat_index_t *s = &cache->slots[pick];
    s->used = true;
    s->loaded = false;
    snprintf(s->path, sizeof(s->path), "%s", path);
    s->count = 0;
    s->stored_count = 0;
    s->unread_count = 0;
    s->lru_tick = ++cache->tick;
    s->generation = next_gen(cache);
    hash_rebuild(s);
    return s;
}

int mc_v2_verify_file(mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_records)
{
    if (out_records) *out_records = 0;
    if (!ctx || !ctx->vfs || !path) return MC_STORE_ERR_INVALID;
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return MC_STORE_ERR_NOENT;
    int64_t fsz = ctx->vfs->size(ctx->vfs->ctx, fh);
    mc_chat_file_hdr_v2_t fh_hdr;
    int rc = MC_STORE_ERR_CORRUPT;
    if (fsz < (int64_t)sizeof(fh_hdr)) goto done;
    if (ctx->vfs->read(ctx->vfs->ctx, fh, &fh_hdr, sizeof(fh_hdr)) != (int64_t)sizeof(fh_hdr)) goto done;
    if (fh_hdr.magic != MC_CHAT_FILE_MAGIC_V2 || fh_hdr.version != MC_CHAT_FILE_VERSION_V2 ||
        fh_hdr.header_size != sizeof(fh_hdr) ||
        mc_store_crc32(0, &fh_hdr, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32)) != fh_hdr.hdr_crc32) goto done;

    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    int64_t pos = (int64_t)sizeof(fh_hdr);
    uint32_t cnt = 0;
    while (pos < fsz) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, rbuf, sizeof(mc_stored_msg_v2_hdr_t)) != (int64_t)sizeof(mc_stored_msg_v2_hdr_t)) {
            goto done;
        }
        mc_stored_msg_v2_hdr_t *h = (mc_stored_msg_v2_hdr_t *)rbuf;
        uint32_t rl = h->rec_len;
        if (rl < sizeof(mc_stored_msg_v2_hdr_t) || rl > MC_V2_MAX_REC_LEN || pos + (int64_t)rl > fsz) goto done;
        if (ctx->vfs->read(ctx->vfs->ctx, fh, rbuf + sizeof(mc_stored_msg_v2_hdr_t),
                           rl - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t)) != (int64_t)(rl - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t))) {
            goto done;
        }
        if (mc_store_crc32(0, rbuf + 8, rl - 8) != h->rec_crc32) goto done;
        pos += rl;
        cnt++;
    }
    rc = (pos == fsz) ? MC_STORE_OK : MC_STORE_ERR_CORRUPT;
    if (rc == MC_STORE_OK && out_records) *out_records = cnt;
done:
    ctx->vfs->close(ctx->vfs->ctx, fh);
    return rc;
}

int mc_fs_validate_chat_v2_file(mc_store_fs_ctx_t *ctx, const char *path, void *user)
{
    (void)user;
    return (mc_v2_verify_file(ctx, path, NULL) == MC_STORE_OK) ? 0 : -1;
}

/* Атомарная обрезка хвоста: переписываем проверенный префикс [0, keep_bytes) через .tmp + swap. */
static int atomic_keep_prefix(mc_store_fs_ctx_t *ctx, const char *path, int64_t keep_bytes)
{
    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    if (keep_bytes < 0) return MC_STORE_ERR_INVALID;
    if (keep_bytes == 0) return MC_STORE_ERR_INVALID;

    void *in = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!in) return MC_STORE_ERR_IO;
    void *out = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!out) {
        ctx->vfs->close(ctx->vfs->ctx, in);
        rm_if_ex(ctx, tmp_path);
        return MC_STORE_ERR_IO;
    }

    uint32_t chunk = (ctx->scratch_size >= 4096u) ? 4096u : ctx->scratch_size;
    int64_t off = 0;
    int ok = 1;
    uint32_t crc = 0;
    while (ok && off < keep_bytes) {
        uint32_t want = (uint32_t)((uint64_t)(keep_bytes - off) > chunk ? chunk : (uint32_t)(keep_bytes - off));
        int64_t n = ctx->vfs->read(ctx->vfs->ctx, in, ctx->scratch, want);
        if (n != (int64_t)want) { ok = 0; break; }
        if (ctx->vfs->write(ctx->vfs->ctx, out, ctx->scratch, want) != (int64_t)want) { ok = 0; break; }
        crc = mc_store_crc32(crc, ctx->scratch, want);
        off += want;
    }
    if (ok && mc_fs_flush_sync(ctx, out) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, out) != 0) ok = 0;
    ctx->vfs->close(ctx->vfs->ctx, in);

    if (ok && mc_fs_verify_file_crc(ctx, tmp_path, keep_bytes, crc) != 0) ok = 0;
    if (!ok) {
        rm_if_ex(ctx, tmp_path);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    return (mc_fs_swap_tmp_to_main(ctx, path) == 0) ? MC_STORE_OK : MC_STORE_ERR_IO;
}

static void salvage_or_set_fields(mc_v2_idx_entry_t *dst, const mc_stored_msg_v2_hdr_t *h, bool salvaged)
{
    memset(dst, 0, sizeof(*dst));
    dst->file_offset = 0;
    dst->rec_len = h->rec_len;
    dst->seq = h->seq;
    dst->record_uid = h->record_uid;
    uint32_t body_max = (h->rec_len > sizeof(mc_stored_msg_v2_hdr_t))
                        ? (uint32_t)(h->rec_len - sizeof(mc_stored_msg_v2_hdr_t)) : 0u;
    uint32_t tl = h->text_len;
    if (salvaged && (tl != body_max || tl > MC_CHAT_REC_MAX_TEXT)) {
        tl = (body_max < MC_CHAT_REC_MAX_TEXT) ? body_max : MC_CHAT_REC_MAX_TEXT;
    } else if (tl > MC_CHAT_REC_MAX_TEXT) {
        tl = MC_CHAT_REC_MAX_TEXT;
    }
    dst->text_len = (uint16_t)tl;
    dst->is_outgoing = h->is_outgoing ? 1u : 0u;
    dst->salvaged = salvaged ? 1u : 0u;
    dst->reason = (uint8_t)((h->status >> 4) & 0x0Fu);
    if (dst->reason > 5u) dst->reason = 0u;
    uint8_t st = (uint8_t)(h->status & 0x0Fu);
    if (salvaged) {
        if (st > MC_MSG_STATUS_FAILED) st = h->is_outgoing ? MC_MSG_STATUS_FAILED : MC_MSG_STATUS_OK;
        if (h->is_outgoing && st == MC_MSG_STATUS_PENDING) st = MC_MSG_STATUS_FAILED;
    } else if (st > MC_MSG_STATUS_FAILED) {
        st = h->is_outgoing ? MC_MSG_STATUS_FAILED : MC_MSG_STATUS_OK;
    }
    dst->status = st;
}

static int scan_file_to_index(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, mc_chat_index_t *idx,
                              uint32_t meta_next_seq, uint32_t meta_last_read_seq)
{
    void *fh = ctx->vfs->open(ctx->vfs->ctx, idx->path, "rb");
    if (!fh) return MC_STORE_ERR_NOENT;
    int64_t fsz = ctx->vfs->size(ctx->vfs->ctx, fh);
    mc_chat_file_hdr_v2_t fh_hdr;
    int rc = MC_STORE_ERR_CORRUPT;
    if (fsz < (int64_t)sizeof(fh_hdr)) goto fail_close;
    if (ctx->vfs->lseek(ctx->vfs->ctx, fh, 0, SEEK_SET) < 0 ||
        ctx->vfs->read(ctx->vfs->ctx, fh, &fh_hdr, sizeof(fh_hdr)) != (int64_t)sizeof(fh_hdr)) goto fail_close;
    if (fh_hdr.magic != MC_CHAT_FILE_MAGIC_V2 || fh_hdr.version != MC_CHAT_FILE_VERSION_V2 ||
        fh_hdr.header_size != sizeof(fh_hdr) ||
        mc_store_crc32(0, &fh_hdr, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32)) != fh_hdr.hdr_crc32) {
        goto fail_close;
    }

    idx->count = 0;
    idx->max_seq = 0;
    if (idx->uid_hash && idx->hash_cap) memset(idx->uid_hash, 0, (size_t)idx->hash_cap * sizeof(uint32_t));

    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    int64_t pos = (int64_t)sizeof(fh_hdr);
    uint32_t disk_max_seq = 0;
    bool torn_tail = false;
    uint32_t torn_pos_start = 0;

    while (pos < fsz) {
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, rbuf, sizeof(mc_stored_msg_v2_hdr_t)) != (int64_t)sizeof(mc_stored_msg_v2_hdr_t)) {
            torn_tail = true;
            torn_pos_start = (uint32_t)pos;
            break;
        }
        mc_stored_msg_v2_hdr_t *h = (mc_stored_msg_v2_hdr_t *)rbuf;
        uint32_t rl = h->rec_len;
        bool len_ok = (rl >= sizeof(mc_stored_msg_v2_hdr_t)) && (rl <= MC_V2_MAX_REC_LEN) &&
                      (pos + (int64_t)rl <= fsz);
        if (len_ok) {
            if (ctx->vfs->read(ctx->vfs->ctx, fh, rbuf + sizeof(mc_stored_msg_v2_hdr_t),
                               rl - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t)) !=
                (int64_t)(rl - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t))) {
                torn_tail = true;
                torn_pos_start = (uint32_t)pos;
                break;
            }
            bool crc_ok = (mc_store_crc32(0, rbuf + 8, rl - 8) == h->rec_crc32);
            if (h->seq > disk_max_seq) disk_max_seq = h->seq;

            if (crc_ok) {
                /* Ветка 1: валидная запись */
                mc_v2_idx_entry_t e;
                salvage_or_set_fields(&e, h, false);
                if (e.record_uid != 0 && hash_find_pos(idx, e.record_uid) >= 0) {
                    cache->stat_dup_skipped++;
                    ctx->duplicate_records_skipped++;
                } else if (index_add_entry(idx, ctx, &e) == MC_STORE_OK) {
                    idx->entries[idx->count - 1].file_offset = (uint32_t)pos;
                }
                pos += rl;
                continue;
            } else {
                /* Ветка 2: допустимая длина, битый CRC -> salvage, переход строго pos += rec_len */
                uint64_t uid = h->record_uid;
                if (uid != 0 && hash_find_pos(idx, uid) >= 0) {
                    cache->stat_dup_skipped++;
                    ctx->duplicate_records_skipped++;
                } else {
                    mc_v2_idx_entry_t e;
                    salvage_or_set_fields(&e, h, true);
                    e.file_offset = (uint32_t)pos;
                    /* Для record_uid == 0 поле остаётся 0 и в hash-таблицу не попадает */
                    if (index_add_entry(idx, ctx, &e) == MC_STORE_OK) {
                        ctx->crc_salvaged_records++;
                        cache->stat_salvaged++;
                    }
                }
                pos += rl;
                continue;
            }
        }

        /* Ветка 3: недопустимая длина или выход за файл -> ресинхронизация в окне 4 КБ */
        int64_t win_bytes64 = fsz - pos;
        if (win_bytes64 > (int64_t)MC_V2_MIN_RESYNC_FILE) win_bytes64 = MC_V2_MIN_RESYNC_FILE;
        uint32_t win_len = (uint32_t)win_bytes64;
        int64_t found_q = -1;
        if (ctx->scratch && ctx->scratch_size >= win_len && win_len >= (uint32_t)sizeof(mc_stored_msg_v2_hdr_t) &&
            ctx->vfs->lseek(ctx->vfs->ctx, fh, pos, SEEK_SET) >= 0 &&
            ctx->vfs->read(ctx->vfs->ctx, fh, ctx->scratch, win_len) == (int64_t)win_len) {
            uint32_t max_q_off = MC_V2_RESYNC_BYTES;
            if (max_q_off >= win_len - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t)) {
                max_q_off = win_len - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t);
            }
            for (uint32_t q = 1; q <= max_q_off; q++) {
                uint32_t cand_rl = 0;
                memcpy(&cand_rl, ctx->scratch + q, 4);
                if (cand_rl < sizeof(mc_stored_msg_v2_hdr_t) || cand_rl > MC_V2_MAX_REC_LEN) continue;
                if ((uint64_t)q + cand_rl > win_len) continue;
                if (pos + (int64_t)q + cand_rl > fsz) continue;
                uint32_t want_crc = 0;
                memcpy(&want_crc, ctx->scratch + q + 4, 4);
                if (mc_store_crc32(0, ctx->scratch + q + 8, cand_rl - 8) == want_crc) {
                    found_q = pos + (int64_t)q;
                    break;
                }
            }
        }

        if (found_q >= 0) {
            uint32_t gap = (uint32_t)(found_q - pos);
            ctx->corrupt_gap_events++;
            ctx->bytes_lost_in_gaps += gap;
            cache->stat_gaps++;
            cache->stat_gap_bytes += gap;
            pos = found_q;
            continue;
        }

        /* Следующий CRC-валидный блок не найден -> недописанный/битый хвост */
        torn_tail = true;
        torn_pos_start = (uint32_t)pos;
        break;
    }

    (void)torn_pos_start;
    ctx->vfs->close(ctx->vfs->ctx, fh);
    idx->max_seq = disk_max_seq;
    idx->clean_end_offset = pos;
    idx->next_seq = meta_next_seq;
    if (idx->next_seq == 0 || idx->next_seq <= disk_max_seq) idx->next_seq = disk_max_seq + 1u;
    if (idx->next_seq == 0) idx->next_seq = 1u;
    idx->last_read_seq = meta_last_read_seq;
    recompute_counts(idx);
    idx->loaded = true;
    cache->stat_scans++;

    if (torn_tail) {
        ctx->torn_tail_events++;
        cache->stat_torn_tails++;
        /* Атомарно обрезаем физический хвост через tmp+swap; при неудаче append откажется писать
         * поверх мусора (сверка clean_end_offset с реальным размером файла). */
        if (atomic_keep_prefix(ctx, idx->path, pos) != MC_STORE_OK) {
            /* Хвост остался на диске, но индекс остаётся валидным для чтения; clean_end_offset сохраняем. */
            idx->clean_end_offset = pos;
        }
    }
    return MC_STORE_OK;

fail_close:
    ctx->vfs->close(ctx->vfs->ctx, fh);
    idx->loaded = false;
    return rc;
}

int mc_v2_get_index(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    mc_chat_index_t **out_idx)
{
    if (out_idx) *out_idx = NULL;
    if (!cache || !ctx || !path) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = acquire_slot(cache, path);
    if (!idx) return MC_STORE_ERR_NOMEM;
    if (!idx->loaded) {
        int rc = scan_file_to_index(cache, ctx, idx, meta_next_seq, meta_last_read_seq);
        if (rc != MC_STORE_OK) return rc;
    }
    if (out_idx) *out_idx = idx;
    return MC_STORE_OK;
}

static int ensure_clean_end_on_disk(mc_store_fs_ctx_t *ctx, mc_chat_index_t *idx)
{
    int64_t fsz = mc_fs_file_size(ctx, idx->path);
    if (fsz == idx->clean_end_offset) return MC_STORE_OK;
    /* На диске остался мусорный хвост — пробуем ещё раз обрезать до известного валидного конца. */
    if (atomic_keep_prefix(ctx, idx->path, idx->clean_end_offset) == MC_STORE_OK) {
        fsz = mc_fs_file_size(ctx, idx->path);
        if (fsz == idx->clean_end_offset) return MC_STORE_OK;
    }
    return MC_STORE_ERR_IO;
}

static void build_v2_record_buf(uint8_t *rbuf, const uint64_t uid, uint32_t seq, uint32_t ts,
                                uint8_t is_out, uint8_t status, int8_t snr, uint8_t path_len_enc,
                                const uint8_t spref[6], const uint8_t pbytes[64],
                                const char *text, uint16_t text_len)
{
    memset(rbuf, 0, (size_t)(sizeof(mc_stored_msg_v2_hdr_t) + MC_CHAT_REC_MAX_TEXT));
    mc_stored_msg_v2_hdr_t h;
    memset(&h, 0, sizeof(h));
    uint16_t tl = text_len;
    if (tl > MC_STORE_MAX_MSG_TEXT - 1u) tl = MC_STORE_MAX_MSG_TEXT - 1u;
    size_t safe = text ? mc_fs_utf8_safe_prefix(text, tl, sizeof(mc_stored_msg_v2_hdr_t) + MC_CHAT_REC_MAX_TEXT) : 0u;
    if (safe > MC_STORE_MAX_MSG_TEXT - 1u) safe = MC_STORE_MAX_MSG_TEXT - 1u;
    tl = (uint16_t)safe;
    uint32_t rl = (uint32_t)sizeof(h) + tl;
    h.rec_len = rl;
    h.record_uid = uid;
    h.seq = seq;
    h.timestamp = ts;
    h.text_len = tl;
    h.is_outgoing = is_out ? 1u : 0u;
    h.status = status;
    h.snr = snr;
    h.path_len_enc = path_len_enc;
    if (spref) memcpy(h.sender_prefix, spref, 6);
    if (pbytes) memcpy(h.path_bytes, pbytes, 64);
    memcpy(rbuf, &h, sizeof(h));
    if (tl > 0 && text) memcpy(rbuf + sizeof(h), text, tl);
    uint32_t crc = mc_store_crc32(0, rbuf + 8, rl - 8);
    memcpy(rbuf + 4, &crc, 4);
}

static uint64_t fallback_record_uid(const char *path, uint32_t seq, const uint8_t *rbuf, uint32_t rl)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = path; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ULL; }
    for (int i = 0; i < 4; i++) { h ^= (uint8_t)(seq >> (8 * i)); h *= 1099511628211ULL; }
    for (uint32_t i = 8; i < rl; i++) { h ^= rbuf[i]; h *= 1099511628211ULL; }
    h = mix64(h);
    return h ? h : 1ULL;
}

int mc_v2_append_batch(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                       mc_v2_append_item_t *items, uint32_t count, uint32_t checkpoint_items,
                       mc_v2_append_batch_result_t *out_res)
{
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!cache || !ctx || !path || (count > 0 && !items) || !out_res) return MC_STORE_ERR_INVALID;
    if (checkpoint_items == 0) checkpoint_items = 8u;

    out_res->code = MC_STORE_OK;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, 0, 0, &idx);
    if (rc != MC_STORE_OK) { out_res->code = rc; return rc; }

    /* Не пишем в конец физического мусора: clean_end_offset должен совпадать с размером файла. */
    if (mc_fs_file_size(ctx, path) != idx->clean_end_offset) {
        idx->loaded = false;
        if (mc_v2_get_index(cache, ctx, path, 0, 0, &idx) != MC_STORE_OK ||
            ensure_clean_end_on_disk(ctx, idx) != MC_STORE_OK ||
            mc_fs_file_size(ctx, path) != idx->clean_end_offset) {
            out_res->code = MC_STORE_ERR_IO;
            return out_res->code;
        }
    }

    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "r+b");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); out_res->code = MC_STORE_ERR_IO; return out_res->code; }
    const int64_t start_off = idx->clean_end_offset;
    if (ctx->vfs->lseek(ctx->vfs->ctx, fh, start_off, SEEK_SET) < 0) {
        ctx->vfs->close(ctx->vfs->ctx, fh);
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        out_res->code = MC_STORE_ERR_IO;
        return out_res->code;
    }

    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    uint32_t ckpt_idx_count = idx->count;
    uint32_t ckpt_item_count = 0;
    uint32_t ckpt_next_seq = idx->next_seq;
    uint32_t ckpt_max_seq = idx->max_seq;
    int64_t ckpt_off = start_off;
    int64_t cur_off = start_off;
    uint32_t new_since_ckpt = 0;
    bool failed = false;

    for (uint32_t i = 0; i < count; i++) {
        mc_v2_append_item_t *it = &items[i];
        it->out_already_present = 0;
        if (it->record_uid != 0) {
            int found = hash_find_pos(idx, it->record_uid);
            if (found >= 0) {
                it->out_seq = idx->entries[found].seq;
                it->out_already_present = 1;
                cache->stat_reused_uids++;
                continue;
            }
        }

        uint32_t seq = idx->next_seq ? idx->next_seq : 1u;
        uint64_t uid = it->record_uid ? it->record_uid : fallback_record_uid(path, seq, (const uint8_t *)it->text, it->text_len);
        build_v2_record_buf(rbuf, uid, seq, it->timestamp, it->is_outgoing, it->status, it->snr,
                            it->path_len_enc, it->sender_prefix, it->path_bytes, it->text, it->text_len);
        uint32_t rl = 0;
        memcpy(&rl, rbuf, 4);

        int64_t wr = ctx->vfs->write(ctx->vfs->ctx, fh, rbuf, rl);
        if (wr != (int64_t)rl) {
            failed = true;
            break; /* откат к последнему подтверждённому чекпоинту ниже */
        }
        cur_off += rl;

        mc_v2_idx_entry_t e;
        memset(&e, 0, sizeof(e));
        e.record_uid = uid;
        e.file_offset = (uint32_t)(cur_off - rl);
        e.rec_len = rl;
        e.seq = seq;
        e.text_len = (uint16_t)(rl - (uint32_t)sizeof(mc_stored_msg_v2_hdr_t));
        e.status = it->status;
        e.reason = 0;
        e.is_outgoing = it->is_outgoing ? 1u : 0u;
        if (index_add_entry(idx, ctx, &e) != MC_STORE_OK) { failed = true; break; }
        idx->next_seq = seq + 1u;
        it->out_seq = seq;

        new_since_ckpt++;
        if (new_since_ckpt >= checkpoint_items) {
            if (mc_fs_flush_sync(ctx, fh) != 0) { failed = true; break; }
            ckpt_idx_count = idx->count;
            /* Сколько входных элементов покрыто этим чекпоинтом? До текущего i включительно
             * (already_present элементы тоже уже на диске). */
            ckpt_item_count = i + 1u;
            ckpt_next_seq = idx->next_seq;
            ckpt_max_seq = idx->max_seq;
            ckpt_off = cur_off;
            new_since_ckpt = 0;
        }
    }

    if (!failed && mc_fs_flush_sync(ctx, fh) != 0) failed = true;

    if (!failed) {
        idx->clean_end_offset = cur_off;
        recompute_counts(idx);
        ctx->vfs->close(ctx->vfs->ctx, fh);
        out_res->code = MC_STORE_OK;
        out_res->handled_count = count;
        uint32_t nw = 0;
        for (uint32_t i = 0; i < count; i++) if (!items[i].out_already_present) nw++;
        out_res->newly_written = nw;
        out_res->bytes_written = (uint64_t)(cur_off - start_off);
        out_res->stored_count = idx->stored_count;
        out_res->next_seq = idx->next_seq;
        out_res->unread_count = idx->unread_count;
        out_res->last_read_seq = idx->last_read_seq;
        out_res->generation = idx->generation;
        return MC_STORE_OK;
    }

    /* Откат к последнему подтверждённому flush-чекпоинту: неподтверждённый хвост не коммитится
     * в LP-курсоры и будет прочитан повторно из LP после перезапуска/следующей попытки. */
    idx->count = ckpt_idx_count;
    idx->next_seq = ckpt_next_seq;
    idx->max_seq = ckpt_max_seq;
    hash_rebuild(idx);
    recompute_counts(idx);

    bool trunc_ok = (ctx->vfs->lseek(ctx->vfs->ctx, fh, ckpt_off, SEEK_SET) >= 0);
    if (trunc_ok && ctx->vfs->ftruncate) trunc_ok = (ctx->vfs->ftruncate(ctx->vfs->ctx, fh, ckpt_off) == 0);
    if (trunc_ok && mc_fs_flush_sync(ctx, fh) == 0) {
        idx->clean_end_offset = ckpt_off;
        idx->loaded = true;
    } else {
        /* Не удалось физически усечь — инвалидируем индекс, следующее обращение перечитает диск */
        idx->loaded = false;
        idx->clean_end_offset = ckpt_off;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);

    out_res->code = MC_STORE_ERR_IO;
    out_res->handled_count = ckpt_item_count;
    uint32_t nw = 0;
    for (uint32_t i = 0; i < ckpt_item_count; i++) if (!items[i].out_already_present) nw++;
    out_res->newly_written = nw;
    out_res->bytes_written = (uint64_t)(ckpt_off - start_off);
    out_res->stored_count = idx->stored_count;
    out_res->next_seq = idx->next_seq;
    out_res->unread_count = idx->unread_count;
    out_res->last_read_seq = idx->last_read_seq;
    out_res->generation = idx->generation;
    return out_res->code;
}

int mc_v2_update_status(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                        uint64_t record_uid, uint32_t seq, uint8_t new_status, uint32_t *out_seq)
{
    return mc_v2_update_status_ex(cache, ctx, path, record_uid, seq, new_status, -1, out_seq);
}

int mc_v2_update_status_ex(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                           uint64_t record_uid, uint32_t seq, uint8_t new_status, int8_t new_reason,
                           uint32_t *out_seq)
{
    if (out_seq) *out_seq = 0;
    if (!cache || !ctx || !path || new_status > MC_MSG_STATUS_FAILED) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, 0, 0, &idx);
    if (rc != MC_STORE_OK) return rc;

    int pos = -1;
    if (record_uid != 0) {
        int by_uid = hash_find_pos(idx, record_uid);
        if (by_uid >= 0 && (seq == 0 || idx->entries[by_uid].seq == seq)) pos = by_uid;
    } else if (seq != 0) {
        for (uint32_t i = 0; i < idx->count; i++) {
            if (idx->entries[i].seq == seq) { pos = (int)i; break; }
        }
    }
    if (pos < 0) return MC_STORE_ERR_NOT_FOUND;

    mc_v2_idx_entry_t *e = &idx->entries[pos];
    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    if (e->rec_len < sizeof(mc_stored_msg_v2_hdr_t) || e->rec_len > MC_V2_MAX_REC_LEN) return MC_STORE_ERR_CORRUPT;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "r+b");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    int ok = (ctx->vfs->lseek(ctx->vfs->ctx, fh, e->file_offset, SEEK_SET) >= 0) &&
             (ctx->vfs->read(ctx->vfs->ctx, fh, rbuf, e->rec_len) == (int64_t)e->rec_len);

    int rsn = (new_reason >= 0) ? (int)(new_reason & 0x0F) : 0;
    uint8_t enc_status = MC_V2_ST_ENCODE(new_status, rsn);
    if (ok) {
        mc_stored_msg_v2_hdr_t h;
        memcpy(&h, rbuf, sizeof(h));
        h.status = enc_status;
        memcpy(rbuf, &h, sizeof(h));
        uint32_t crc = mc_store_crc32(0, rbuf + 8, e->rec_len - 8);
        memcpy(rbuf + 4, &crc, 4);
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, e->file_offset, SEEK_SET) < 0 ||
            ctx->vfs->write(ctx->vfs->ctx, fh, rbuf, e->rec_len) != (int64_t)e->rec_len) {
            ok = 0;
        }
        if (ok && mc_fs_flush_sync(ctx, fh) != 0) ok = 0;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);

    if (!ok) {
        idx->loaded = false; /* сбросить RAM-индекс на случай частичной перезаписи — сканер salvage поднимет текст */
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    e->status = new_status;
    e->reason = (uint8_t)rsn;
    e->salvaged = 0;
    if (out_seq) *out_seq = e->seq;
    return MC_STORE_OK;
}

int mc_v2_fail_stale_pending(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path, uint8_t fail_reason)
{
    if (!cache || !ctx || !path) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, 0, 0, &idx);
    if (rc != MC_STORE_OK) return rc;
    if (!idx || idx->count == 0) return 0;

    uint32_t changed = 0;
    for (uint32_t i = 0; i < idx->count; i++) {
        uint8_t st = idx->entries[i].status;
        uint8_t outg = idx->entries[i].is_outgoing;
        uint32_t seq = idx->entries[i].seq;
        if (outg && st == MC_MSG_STATUS_PENDING) {
            int urc = mc_v2_update_status_ex(cache, ctx, path, 0, seq, MC_MSG_STATUS_FAILED,
                                             (int8_t)(fail_reason & 0x0Fu), NULL);
            if (urc == MC_STORE_OK) changed++;
            else if (urc != MC_STORE_ERR_NOT_FOUND) return (int)changed > 0 ? (int)changed : urc;
        }
    }
    return (int)changed;
}

int mc_v2_read_page(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    uint32_t offset_from_newest, uint16_t limit, uint32_t expected_generation,
                    uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    mc_store_msg_rec_t *out, uint16_t *out_count,
                    uint32_t *out_total_stored, uint32_t *out_generation)
{
    if (out_count) *out_count = 0;
    if (!cache || !ctx || !path || !out || limit == 0) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, meta_next_seq, meta_last_read_seq, &idx);
    if (rc != MC_STORE_OK) return rc;

    if (out_total_stored) *out_total_stored = idx->stored_count;
    if (out_generation) *out_generation = idx->generation;

    if (expected_generation != 0 && expected_generation != idx->generation) {
        return MC_STORE_ERR_CURSOR_STALE;
    }

    uint32_t total = idx->count;
    uint64_t end_off = (uint64_t)offset_from_newest + (uint64_t)limit;
    uint32_t first = (total > end_off) ? (uint32_t)((uint64_t)total - end_off) : 0u;
    if (offset_from_newest >= total) {
        return MC_STORE_OK; /* пустая страница за пределами старых */
    }
    uint32_t end_idx = total - offset_from_newest;
    if (end_idx < first) end_idx = first;

    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) { mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE); return MC_STORE_ERR_IO; }
    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    uint16_t produced = 0;
    for (uint32_t i = first; i < end_idx; i++) {
        const mc_v2_idx_entry_t *e = &idx->entries[i];
        if (ctx->vfs->lseek(ctx->vfs->ctx, fh, e->file_offset, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, fh, rbuf, e->rec_len) != (int64_t)e->rec_len) {
            ctx->vfs->close(ctx->vfs->ctx, fh);
            if (out_count) *out_count = produced;
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            return MC_STORE_ERR_IO;
        }
        mc_stored_msg_v2_hdr_t *h = (mc_stored_msg_v2_hdr_t *)rbuf;
        mc_store_msg_rec_t *m = &out[produced];
        memset(m, 0, sizeof(*m));
        m->seq = e->seq ? e->seq : (h->seq);
        m->msg_index = (m->seq > 0) ? (m->seq - 1u) : 0u;
        m->timestamp = h->timestamp;
        m->record_uid = e->record_uid ? e->record_uid : h->record_uid;
        m->is_outgoing = h->is_outgoing;
        m->status = e->status;
        m->reason = e->salvaged ? MC_STORE_REASON_SALVAGED_STATUS : (e->status == MC_MSG_STATUS_FAILED ? e->reason : 0);
        m->snr = h->snr;
        m->path_len_enc = h->path_len_enc;
        memcpy(m->sender_prefix, h->sender_prefix, sizeof(m->sender_prefix));
        memcpy(m->path_bytes, h->path_bytes, sizeof(m->path_bytes));
        uint16_t tl = h->text_len;
        uint32_t body_len = (e->rec_len > sizeof(mc_stored_msg_v2_hdr_t))
                            ? (uint32_t)(e->rec_len - sizeof(mc_stored_msg_v2_hdr_t)) : 0u;
        if (tl > body_len) tl = (body_len < MC_STORE_MAX_MSG_TEXT - 1u) ? (uint16_t)body_len : (MC_STORE_MAX_MSG_TEXT - 1u);
        if (tl > MC_STORE_MAX_MSG_TEXT - 1u) tl = MC_STORE_MAX_MSG_TEXT - 1u;
        if (tl > 0) {
            size_t safe = mc_fs_utf8_safe_prefix((const char *)(rbuf + sizeof(mc_stored_msg_v2_hdr_t)),
                                                 tl, sizeof(m->text) - 1u);
            memcpy(m->text, rbuf + sizeof(mc_stored_msg_v2_hdr_t), safe);
            m->text[safe] = '\0';
            m->text_len = (uint16_t)safe;
        } else {
            m->text[0] = '\0';
            m->text_len = 0;
        }
        produced++;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    if (out_count) *out_count = produced;
    return MC_STORE_OK;
}

int mc_v2_mark_read(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    bool all, uint32_t last_read_seq_arg, uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    uint32_t *out_last_read_seq, uint32_t *out_unread, uint32_t *out_max_seq)
{
    if (!cache || !ctx || !path) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, meta_next_seq, meta_last_read_seq, &idx);
    if (rc != MC_STORE_OK) return rc;

    uint32_t max_seq = 0;
    for (uint32_t i = 0; i < idx->count; i++) if (idx->entries[i].seq > max_seq) max_seq = idx->entries[i].seq;

    uint32_t target = idx->last_read_seq;
    if (all) {
        if (max_seq > target) target = max_seq;
    } else {
        uint32_t cl = last_read_seq_arg;
        if (max_seq > 0 && cl > max_seq) cl = max_seq;
        if (cl > target) target = cl;
    }
    idx->last_read_seq = target;
    recompute_counts(idx);
    if (out_last_read_seq) *out_last_read_seq = target;
    if (out_unread) *out_unread = idx->unread_count;
    if (out_max_seq) *out_max_seq = max_seq;
    return MC_STORE_OK;
}

int mc_v2_retention_cutoff(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                           uint32_t cutoff_ts, uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                           uint32_t *out_removed, mc_chat_meta_extra_t *out_meta, uint32_t *out_generation)
{
    if (out_removed) *out_removed = 0;
    if (!cache || !ctx || !path) return MC_STORE_ERR_INVALID;
    mc_chat_index_t *idx = NULL;
    int rc = mc_v2_get_index(cache, ctx, path, meta_next_seq, meta_last_read_seq, &idx);
    if (rc != MC_STORE_OK) return rc;
    if (idx->count == 0) {
        if (out_meta) {
            out_meta->stored_count = 0;
            out_meta->next_seq = idx->next_seq;
            out_meta->last_read_seq = idx->last_read_seq;
            out_meta->unread_count = 0;
        }
        if (out_generation) *out_generation = idx->generation;
        return MC_STORE_OK;
    }

    /* Предварительный проход: если удалять нечего — файл и индекс вообще не меняются. */
    uint32_t expired_precount = 0;
    {
        void *pfh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
        if (!pfh) return MC_STORE_ERR_IO;
        for (uint32_t i = 0; i < idx->count; i++) {
            uint32_t ts = 0;
            int64_t toff = (int64_t)idx->entries[i].file_offset + (int64_t)offsetof(mc_stored_msg_v2_hdr_t, timestamp);
            if (ctx->vfs->lseek(ctx->vfs->ctx, pfh, toff, SEEK_SET) < 0 ||
                ctx->vfs->read(ctx->vfs->ctx, pfh, &ts, 4) != 4) {
                ctx->vfs->close(ctx->vfs->ctx, pfh);
                return MC_STORE_ERR_IO;
            }
            if (ts != 0 && ts < cutoff_ts) expired_precount++;
        }
        ctx->vfs->close(ctx->vfs->ctx, pfh);
    }
    if (expired_precount == 0) {
        if (out_removed) *out_removed = 0;
        if (out_meta) {
            out_meta->stored_count = idx->stored_count;
            out_meta->next_seq = idx->next_seq;
            out_meta->last_read_seq = idx->last_read_seq;
            out_meta->unread_count = idx->unread_count;
        }
        if (out_generation) *out_generation = idx->generation;
        return MC_STORE_OK;
    }

    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    void *in = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!in) return MC_STORE_ERR_IO;
    void *out = ctx->vfs->open(ctx->vfs->ctx, tmp_path, "wb");
    if (!out) { ctx->vfs->close(ctx->vfs->ctx, in); return MC_STORE_ERR_IO; }

    mc_chat_file_hdr_v2_t fh_hdr;
    memset(&fh_hdr, 0, sizeof(fh_hdr));
    fh_hdr.magic = MC_CHAT_FILE_MAGIC_V2;
    fh_hdr.version = MC_CHAT_FILE_VERSION_V2;
    fh_hdr.header_size = (uint16_t)sizeof(fh_hdr);
    fh_hdr.hdr_crc32 = mc_store_crc32(0, &fh_hdr, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32));

    int ok = (ctx->vfs->write(ctx->vfs->ctx, out, &fh_hdr, sizeof(fh_hdr)) == (int64_t)sizeof(fh_hdr));
    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    uint32_t kept = 0, dropped = 0;
    uint32_t new_max_seq = 0;
    int64_t off = (int64_t)sizeof(fh_hdr);

    for (uint32_t i = 0; ok && i < idx->count; i++) {
        const mc_v2_idx_entry_t *e = &idx->entries[i];
        if (ctx->vfs->lseek(ctx->vfs->ctx, in, e->file_offset, SEEK_SET) < 0 ||
            ctx->vfs->read(ctx->vfs->ctx, in, rbuf, e->rec_len) != (int64_t)e->rec_len) { ok = 0; break; }
        mc_stored_msg_v2_hdr_t h;
        memcpy(&h, rbuf, sizeof(h));
        if (h.timestamp != 0 && h.timestamp < cutoff_ts) { dropped++; continue; }

        if (e->salvaged || h.status != MC_V2_ST_ENCODE(e->status, e->reason)) {
            /* В сохранённом файле приводим статус, причину и CRC к чистому виду */
            h.status = MC_V2_ST_ENCODE(e->status, e->reason);
            memcpy(rbuf, &h, sizeof(h));
            uint32_t crc = mc_store_crc32(0, rbuf + 8, e->rec_len - 8);
            memcpy(rbuf + 4, &crc, 4);
        }
        if (ctx->vfs->write(ctx->vfs->ctx, out, rbuf, e->rec_len) != (int64_t)e->rec_len) { ok = 0; break; }

        mc_v2_idx_entry_t updated = *e;
        updated.file_offset = (uint32_t)off;
        updated.salvaged = 0;
        idx->entries[kept] = updated;
        if (h.seq > new_max_seq) new_max_seq = h.seq;
        off += e->rec_len;
        kept++;
    }

    ctx->vfs->close(ctx->vfs->ctx, in);
    if (ok && dropped == 0) {
        /* Предпроверка уже гарантировала expired_precount > 0 — сюда попасть нельзя. */
        ctx->vfs->close(ctx->vfs->ctx, out);
        rm_if_ex(ctx, tmp_path);
        idx->loaded = false;
        return MC_STORE_ERR_IO;
    }

    if (ok && mc_fs_flush_sync(ctx, out) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, out) != 0) ok = 0;
    if (!ok) {
        rm_if_ex(ctx, tmp_path);
        idx->loaded = false;
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }

    uint32_t vcnt = 0;
    if (mc_v2_verify_file(ctx, tmp_path, &vcnt) != MC_STORE_OK || vcnt != kept) {
        rm_if_ex(ctx, tmp_path);
        idx->loaded = false;
        return MC_STORE_ERR_IO;
    }
    if (mc_fs_swap_tmp_to_main(ctx, path) != 0) {
        idx->loaded = false;
        return MC_STORE_ERR_IO;
    }

    idx->count = kept;
    hash_rebuild(idx);
    recompute_counts(idx);
    if (meta_next_seq > idx->next_seq) idx->next_seq = meta_next_seq;
    if (new_max_seq + 1u > idx->next_seq) idx->next_seq = new_max_seq + 1u;
    if (idx->next_seq == 0) idx->next_seq = 1u;
    if (idx->max_seq < new_max_seq) idx->max_seq = new_max_seq;
    idx->clean_end_offset = off;
    idx->generation = next_gen(cache);

    if (out_removed) *out_removed = dropped;
    if (out_meta) {
        out_meta->stored_count = idx->stored_count;
        out_meta->next_seq = idx->next_seq;
        out_meta->last_read_seq = idx->last_read_seq;
        out_meta->unread_count = idx->unread_count;
    }
    if (out_generation) *out_generation = idx->generation;
    return MC_STORE_OK;
}

int mc_v2_clear_chat(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_generation)
{
    if (!cache || !ctx || !path) return MC_STORE_ERR_INVALID;
    int rc = mc_fs_v2_write_empty_file(ctx, path);
    if (rc != MC_STORE_OK) return rc;

    mc_chat_index_t *idx = acquire_slot(cache, path);
    if (idx) {
        idx->count = 0;
        idx->stored_count = 0;
        idx->unread_count = 0;
        idx->last_read_seq = 0;
        idx->next_seq = 1u;
        idx->max_seq = 0;
        idx->clean_end_offset = (int64_t)MC_CHAT_V2_HDR_SIZE;
        idx->loaded = true;
        idx->generation = next_gen(cache);
        if (idx->uid_hash && idx->hash_cap) memset(idx->uid_hash, 0, (size_t)idx->hash_cap * sizeof(uint32_t));
        if (out_generation) *out_generation = idx->generation;
    }
    return MC_STORE_OK;
}

/* ---- Миграция v1 -> v2 ---- */

static uint64_t migration_uid(const uint8_t salt[4], uint32_t ordinal,
                              const mc_stored_msg_hdr_t *vh, const char *text, uint16_t tl)
{
    uint64_t h = 1469598103934665603ULL;
    const uint8_t tag[4] = {'V', '1', 'M', '2'};
    uint32_t il = ordinal;
    uint8_t ib[4] = {(uint8_t)il, (uint8_t)(il >> 8), (uint8_t)(il >> 16), (uint8_t)(il >> 24)};
    const uint8_t *parts[4] = {salt, tag, ib, (const uint8_t *)vh};
    const uint32_t lens[4] = {4, 4, 4, (uint32_t)sizeof(*vh)};
    for (int p = 0; p < 4; p++) {
        for (uint32_t k = 0; k < lens[p]; k++) { h ^= parts[p][k]; h *= 1099511628211ULL; }
    }
    for (uint16_t k = 0; k < tl && text; k++) { h ^= (uint8_t)text[k]; h *= 1099511628211ULL; }
    h = mix64(h);
    return h ? h : 0x9E3779B97F4A7C15ULL;
}

static int compute_file_crc(mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_crc, int64_t *out_size)
{
    void *fh = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
    if (!fh) return -1;
    int64_t sz = ctx->vfs->size(ctx->vfs->ctx, fh);
    if (sz < 0) { ctx->vfs->close(ctx->vfs->ctx, fh); return -1; }
    uint32_t crc = 0;
    int64_t off = 0;
    uint32_t chunk = (ctx->scratch_size >= 4096u) ? 4096u : ctx->scratch_size;
    while (off < sz) {
        uint32_t want = (uint32_t)((uint64_t)(sz - off) > chunk ? chunk : (uint32_t)(sz - off));
        int64_t n = ctx->vfs->read(ctx->vfs->ctx, fh, ctx->scratch, want);
        if (n != (int64_t)want) { ctx->vfs->close(ctx->vfs->ctx, fh); return -1; }
        crc = mc_store_crc32(crc, ctx->scratch, want);
        off += n;
    }
    ctx->vfs->close(ctx->vfs->ctx, fh);
    *out_crc = crc;
    *out_size = sz;
    return 0;
}

static int ensure_v1bak(mc_store_fs_ctx_t *ctx, const char *main_path, const char *v1bak_path)
{
    uint32_t src_crc = 0;
    int64_t src_sz = 0;
    if (compute_file_crc(ctx, main_path, &src_crc, &src_sz) != 0) return MC_STORE_ERR_IO;

    if (mc_fs_file_exists(ctx, v1bak_path)) {
        uint32_t b_crc = 0;
        int64_t b_sz = 0;
        if (compute_file_crc(ctx, v1bak_path, &b_crc, &b_sz) == 0 && b_sz == src_sz && b_crc == src_crc) {
            return MC_STORE_OK; /* валидная .v1bak уже есть — повторно не затираем */
        }
        /* Существующая отличающаяся .v1bak никогда не удаляется — уводим в .v1bak.old.N */
        char cand[MC_STORE_PATH_MAX];
        int moved = 0;
        for (int n = 1; n <= 999; n++) {
            int k = snprintf(cand, sizeof(cand), "%s.old%d", v1bak_path, n);
            if (k < 0 || (size_t)k >= sizeof(cand)) break;
            if (!mc_fs_file_exists(ctx, cand)) {
                if (ctx->vfs->rename(ctx->vfs->ctx, v1bak_path, cand) == 0) moved = 1;
                break;
            }
        }
        if (!moved) {
            /* Не можем сохранить старую .v1bak отдельно — не рискуем затирать её */
            return MC_STORE_ERR_IO;
        }
    }

    uint32_t got_crc = 0;
    int64_t got_sz = 0;
    if (mc_fs_copy_verified(ctx, main_path, v1bak_path, &got_crc, &got_sz) != MC_STORE_OK ||
        got_sz != src_sz || got_crc != src_crc) {
        return MC_STORE_ERR_IO;
    }
    return MC_STORE_OK;
}

int mc_v2_migrate_chat(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                       const uint8_t install_salt[4], uint32_t v1_unread_count, uint32_t v1_last_read_msg_index,
                       mc_chat_meta_extra_t *out_meta, uint32_t *out_generation)
{
    const uint8_t zero_salt[4] = {0, 0, 0, 0};
    if (!install_salt) install_salt = zero_salt;
    if (!ctx || !path || !out_meta) return MC_STORE_ERR_INVALID;

    mc_chat_file_fmt_t fmt = MC_CHAT_FMT_MISSING;
    int rc = mc_v2_recover_migration(ctx, path, &fmt);
    if (rc != MC_STORE_OK && rc != MC_STORE_ERR_NOENT) return rc;
    if (fmt == MC_CHAT_FMT_V2) {
        /* Миграция уже завершена ранее — не сливаем .v1bak и не дублируем записи */
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(cache, ctx, path, 0, 0, &idx) != MC_STORE_OK) return MC_STORE_ERR_CORRUPT;
        out_meta->stored_count = idx->stored_count;
        out_meta->next_seq = idx->next_seq;
        out_meta->last_read_seq = idx->last_read_seq;
        out_meta->unread_count = idx->unread_count;
        if (out_generation) *out_generation = idx->generation;
        return MC_STORE_OK;
    }

    uint32_t nrec = 0;
    int64_t v1_valid_bytes = 0;
    if (fmt != MC_CHAT_FMT_MISSING) {
        if (mc_fs_v1_count_valid(ctx, path, &nrec, &v1_valid_bytes) != 0) return MC_STORE_ERR_IO;
    }

    uint32_t last_read_seq = 0;
    if (nrec == 0) last_read_seq = 0;
    else if (v1_unread_count == 0) last_read_seq = nrec;
    else {
        uint32_t l = v1_last_read_msg_index;
        if (l > nrec - 1u) l = nrec - 1u;
        last_read_seq = l + 1u;
    }

    char v2tmp_path[MC_STORE_PATH_MAX], v1bak_path[MC_STORE_PATH_MAX], swap_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".v2tmp", v2tmp_path, sizeof(v2tmp_path)) != 0 ||
        mc_fs_path_suffix(path, ".v1bak", v1bak_path, sizeof(v1bak_path)) != 0 ||
        mc_fs_path_suffix(path, ".v2bak_swap", swap_path, sizeof(swap_path)) != 0) {
        return MC_STORE_ERR_INVALID;
    }

    /* Проверка свободного места на .v1bak + .v2tmp с запасом 20% и минимальным буфером (P7). */
    int64_t v1_full_sz = mc_fs_file_size(ctx, path);
    if (v1_full_sz < 0) v1_full_sz = 0;
    int64_t est_v2_sz = MC_CHAT_V2_HDR_SIZE + v1_valid_bytes + (int64_t)nrec * 17;
    if (ctx->get_free_bytes) {
        int64_t free_b = ctx->get_free_bytes(ctx->free_ud);
        int64_t base_need = v1_full_sz + est_v2_sz;
        int64_t need = base_need + base_need / 5 + (1024 * 1024);
        if (free_b >= 0 && free_b < need) return MC_STORE_ERR_NOSPACE;
    }

    /* 1. Записываем <path>.v2tmp потоково и одним write на запись. */
    void *in = NULL;
    if (fmt != MC_CHAT_FMT_MISSING) {
        in = ctx->vfs->open(ctx->vfs->ctx, path, "rb");
        if (!in) return MC_STORE_ERR_IO;
    }
    void *out = ctx->vfs->open(ctx->vfs->ctx, v2tmp_path, "wb");
    if (!out) {
        if (in) ctx->vfs->close(ctx->vfs->ctx, in);
        return MC_STORE_ERR_IO;
    }

    uint8_t rbuf[MC_V2_MAX_REC_LEN];
    memset(rbuf, 0, sizeof(rbuf));
    uint8_t *hdr_v2_ptr = rbuf;
    mc_chat_file_hdr_v2_t fh_hdr;
    memset(&fh_hdr, 0, sizeof(fh_hdr));
    fh_hdr.magic = MC_CHAT_FILE_MAGIC_V2;
    fh_hdr.version = MC_CHAT_FILE_VERSION_V2;
    fh_hdr.header_size = (uint16_t)sizeof(fh_hdr);
    fh_hdr.hdr_crc32 = mc_store_crc32(0, &fh_hdr, offsetof(mc_chat_file_hdr_v2_t, hdr_crc32));
    memcpy(hdr_v2_ptr, &fh_hdr, sizeof(fh_hdr));

    int ok = (ctx->vfs->write(ctx->vfs->ctx, out, &fh_hdr, sizeof(fh_hdr)) == (int64_t)sizeof(fh_hdr));
    int64_t pos = 0;
    uint32_t i = 0;
    uint32_t unread_new = 0;
    uint32_t written_bytes = (uint32_t)sizeof(fh_hdr);

    while (ok && i < nrec && pos < v1_valid_bytes) {
        mc_stored_msg_hdr_t vh;
        char text[MC_STORE_MAX_MSG_TEXT];
        int rr = mc_fs_v1_read_next(ctx, in, &pos, v1_valid_bytes, &vh, text);
        if (rr != MC_STORE_OK) { ok = 0; break; }
        text[vh.text_len < MC_STORE_MAX_MSG_TEXT ? vh.text_len : (MC_STORE_MAX_MSG_TEXT - 1)] = '\0';
        uint8_t status = (vh.status <= MC_MSG_STATUS_FAILED) ? vh.status : (vh.is_outgoing ? MC_MSG_STATUS_FAILED : MC_MSG_STATUS_OK);
        if (vh.is_outgoing && status == MC_MSG_STATUS_PENDING) status = MC_MSG_STATUS_FAILED;
        uint16_t tl = vh.text_len;
        if (tl > MC_STORE_MAX_MSG_TEXT - 1u) tl = MC_STORE_MAX_MSG_TEXT - 1u;
        uint16_t safe_tl = (uint16_t)mc_fs_utf8_safe_prefix(text, tl, tl);
        uint64_t uid = migration_uid(install_salt, i, &vh, text, safe_tl);

        memset(rbuf, 0, sizeof(rbuf));
        mc_stored_msg_v2_hdr_t h;
        memset(&h, 0, sizeof(h));
        h.rec_len = (uint32_t)sizeof(h) + safe_tl;
        h.record_uid = uid;
        h.seq = i + 1u;
        h.timestamp = vh.timestamp;
        h.text_len = safe_tl;
        h.is_outgoing = vh.is_outgoing;
        h.status = status;
        h.snr = vh.snr;
        h.path_len_enc = vh.path_len_enc;
        memcpy(h.sender_prefix, vh.sender_prefix, sizeof(h.sender_prefix));
        memcpy(h.path_bytes, vh.path_bytes, sizeof(h.path_bytes));
        memcpy(rbuf, &h, sizeof(h));
        if (safe_tl > 0) memcpy(rbuf + sizeof(h), text, safe_tl);
        uint32_t crc = mc_store_crc32(0, rbuf + 8, h.rec_len - 8);
        memcpy(rbuf + 4, &crc, 4);

        if (ctx->vfs->write(ctx->vfs->ctx, out, rbuf, h.rec_len) != (int64_t)h.rec_len) { ok = 0; break; }
        if (!h.is_outgoing && h.seq > last_read_seq) unread_new++;
        written_bytes += h.rec_len;
        i++;
    }
    if (ok && i != nrec) ok = 0;
    if (ok && mc_fs_flush_sync(ctx, out) != 0) ok = 0;
    if (ctx->vfs->close(ctx->vfs->ctx, out) != 0) ok = 0;
    if (in) ctx->vfs->close(ctx->vfs->ctx, in);

    /* 2. Контрольное чтение .v2tmp с проверкой CRC всех записей и числа N */
    uint32_t vcnt = 0;
    if (!ok || mc_v2_verify_file(ctx, v2tmp_path, &vcnt) != MC_STORE_OK || vcnt != nrec ||
        mc_fs_file_size(ctx, v2tmp_path) != (int64_t)written_bytes) {
        rm_if_ex(ctx, v2tmp_path);
        return MC_STORE_ERR_IO;
    }

    /* 3. Защищённая копия исходного v1 в .v1bak (никогда не удаляется автоматически) */
    if (fmt != MC_CHAT_FMT_MISSING) {
        if (ensure_v1bak(ctx, path, v1bak_path) != MC_STORE_OK) {
            rm_if_ex(ctx, v2tmp_path);
            return MC_STORE_ERR_IO;
        }
    }

    /* 4. Строгая последовательность переименований */
    int main_is_v1 = (fmt == MC_CHAT_FMT_V1);
    /* Если основной файл уже был заменён на v2 параллельным шагом — не трогаем */
    if (mc_fs_chat_file_format(ctx, path) == MC_CHAT_FMT_V2) {
        rm_if_ex(ctx, v2tmp_path);
        return MC_STORE_OK;
    }

    int moved_main_to_swap = 0;
    if (main_is_v1) {
        rm_if_ex(ctx, swap_path); /* только temp-копия прошлой прерванной попытки при живом main v1 */
        if (ctx->vfs->rename(ctx->vfs->ctx, path, swap_path) != 0) {
            mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
            rm_if_ex(ctx, v2tmp_path);
            return MC_STORE_ERR_IO;
        }
        moved_main_to_swap = 1;
    } else if (mc_fs_file_exists(ctx, path)) {
        /* main существует, но не распознан как V1/V2 — отказ, ничего не затираем */
        rm_if_ex(ctx, v2tmp_path);
        return MC_STORE_ERR_IO;
    }

    if (ctx->vfs->rename(ctx->vfs->ctx, v2tmp_path, path) != 0) {
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        if (moved_main_to_swap) ctx->vfs->rename(ctx->vfs->ctx, swap_path, path);
        return MC_STORE_ERR_IO; /* .v2tmp и .v2bak_swap остаются для startup recovery */
    }

    if (mc_fs_chat_file_format(ctx, path) != MC_CHAT_FMT_V2 ||
        mc_fs_file_size(ctx, path) != (int64_t)written_bytes) {
        /* Основной не прошёл проверку — .v2bak_swap НЕ удаляем, поднимет recover_migration */
        mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
        return MC_STORE_ERR_IO;
    }
    rm_if_ex(ctx, swap_path); /* удаляем только после проверки валидности нового основного */

    mc_v2_cache_invalidate_path(cache, ctx, path);
    out_meta->stored_count = nrec;
    out_meta->next_seq = nrec + 1u;
    out_meta->last_read_seq = last_read_seq;
    out_meta->unread_count = unread_new;
    if (out_generation) *out_generation = cache ? next_gen(cache) : 1u;
    return MC_STORE_OK;
}

static bool is_v1_readable_file(mc_store_fs_ctx_t *ctx, const char *p)
{
    mc_chat_file_fmt_t f = mc_fs_chat_file_format(ctx, p);
    return f == MC_CHAT_FMT_V1;
}

int mc_v2_recover_migration(mc_store_fs_ctx_t *ctx, const char *path, mc_chat_file_fmt_t *out_fmt)
{
    if (out_fmt) *out_fmt = MC_CHAT_FMT_MISSING;
    if (!ctx || !ctx->vfs || !path) return MC_STORE_ERR_INVALID;

    char v2tmp[MC_STORE_PATH_MAX], v1bak[MC_STORE_PATH_MAX], swap[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".v2tmp", v2tmp, sizeof(v2tmp)) != 0 ||
        mc_fs_path_suffix(path, ".v1bak", v1bak, sizeof(v1bak)) != 0 ||
        mc_fs_path_suffix(path, ".v2bak_swap", swap, sizeof(swap)) != 0) {
        return MC_STORE_ERR_INVALID;
    }

    mc_chat_file_fmt_t main_fmt = mc_fs_chat_file_format(ctx, path);

    /* 1. Основной валиден v2 -> миграция завершена, чистим temp, .v1bak оставляем */
    if (main_fmt == MC_CHAT_FMT_V2 && mc_v2_verify_file(ctx, path, NULL) == MC_STORE_OK) {
        rm_if_ex(ctx, v2tmp);
        rm_if_ex(ctx, swap);
        if (out_fmt) *out_fmt = MC_CHAT_FMT_V2;
        return MC_STORE_OK;
    }

    /* 2-4. Основного нет (missing) */
    if (main_fmt == MC_CHAT_FMT_MISSING) {
        if (mc_fs_file_exists(ctx, v2tmp) && mc_v2_verify_file(ctx, v2tmp, NULL) == MC_STORE_OK &&
            (mc_fs_file_exists(ctx, v1bak) || mc_fs_file_size(ctx, v2tmp) == (int64_t)MC_CHAT_V2_HDR_SIZE)) {
            if (ctx->vfs->rename(ctx->vfs->ctx, v2tmp, path) != 0) {
                mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
                return MC_STORE_ERR_IO;
            }
            rm_if_ex(ctx, swap);
            ctx->migration_recoveries++;
            if (out_fmt) *out_fmt = MC_CHAT_FMT_V2;
            return MC_STORE_OK;
        }
        rm_if_ex(ctx, v2tmp);
        if (mc_fs_file_exists(ctx, swap)) {
            if (ctx->vfs->rename(ctx->vfs->ctx, swap, path) != 0) {
                mc_fs_note_error(ctx, MC_FS_LATCH_IO_WRITE);
                return MC_STORE_ERR_IO;
            }
            ctx->migration_recoveries++;
            if (out_fmt) *out_fmt = mc_fs_chat_file_format(ctx, path);
            return MC_STORE_OK;
        }
        if (mc_fs_file_exists(ctx, v1bak)) {
            if (mc_fs_copy_verified(ctx, v1bak, path, NULL, NULL) != MC_STORE_OK) return MC_STORE_ERR_IO;
            ctx->migration_recoveries++;
            if (out_fmt) *out_fmt = mc_fs_chat_file_format(ctx, path);
            return MC_STORE_OK;
        }
        return MC_STORE_ERR_NOENT;
    }

    /* Основной существует: либо v1, либо повреждённый v2 (V2_BADHDR) */
    if (is_v1_readable_file(ctx, path) && main_fmt != MC_CHAT_FMT_V2_BADHDR) {
        /* Основной всё ещё v1 -> миграция не применялась, повторим с исходного v1 */
        rm_if_ex(ctx, v2tmp);
        rm_if_ex(ctx, swap);
        if (out_fmt) *out_fmt = MC_CHAT_FMT_V1;
        return MC_STORE_OK;
    }

    /* Битый v2-основной (CRC заголовка или тела не сошёлся) — в карантин и восстановление из .v1bak */
    if (mc_fs_quarantine_corrupt(ctx, path) != 0) return MC_STORE_ERR_IO;
    ctx->migration_recoveries++;
    if (mc_fs_file_exists(ctx, v1bak)) {
        if (mc_fs_copy_verified(ctx, v1bak, path, NULL, NULL) != MC_STORE_OK) return MC_STORE_ERR_IO;
        if (out_fmt) *out_fmt = mc_fs_chat_file_format(ctx, path);
        return MC_STORE_OK;
    }
    if (mc_fs_file_exists(ctx, swap)) {
        if (ctx->vfs->rename(ctx->vfs->ctx, swap, path) != 0) return MC_STORE_ERR_IO;
        if (out_fmt) *out_fmt = mc_fs_chat_file_format(ctx, path);
        return MC_STORE_OK;
    }
    if (out_fmt) *out_fmt = MC_CHAT_FMT_MISSING;
    return MC_STORE_ERR_CORRUPT;
}

int mc_v2_recover_chat_startup(mc_store_fs_ctx_t *ctx, const char *path, mc_chat_file_fmt_t *out_fmt)
{
    mc_chat_file_fmt_t fmt = MC_CHAT_FMT_MISSING;
    int rc = mc_v2_recover_migration(ctx, path, &fmt);
    if (rc != MC_STORE_OK && rc != MC_STORE_ERR_NOENT) return rc;

    char tmp_path[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".tmp", tmp_path, sizeof(tmp_path)) != 0) return MC_STORE_ERR_INVALID;
    if (mc_fs_file_exists(ctx, tmp_path)) {
        if (fmt == MC_CHAT_FMT_V2 || fmt == MC_CHAT_FMT_V1) {
            rm_if_ex(ctx, tmp_path); /* основной валиден и новее/подтверждён — старый temp убираем */
        } else if (!mc_fs_file_exists(ctx, path)) {
            int tfmt = mc_fs_chat_file_format(ctx, tmp_path);
            bool tmp_ok = (tfmt == MC_CHAT_FMT_V2) || (tfmt == MC_CHAT_FMT_V1);
            if (tmp_ok && tfmt == MC_CHAT_FMT_V2) tmp_ok = (mc_v2_verify_file(ctx, tmp_path, NULL) == MC_STORE_OK);
            if (tmp_ok) {
                if (ctx->vfs->rename(ctx->vfs->ctx, tmp_path, path) == 0) {
                    fmt = (tfmt == MC_CHAT_FMT_V2) ? MC_CHAT_FMT_V2 : MC_CHAT_FMT_V1;
                    ctx->migration_recoveries++;
                } else {
                    return MC_STORE_ERR_IO;
                }
            } else {
                /* Повреждённый .tmp не должен мешать восстановлению из .bak */
                mc_fs_quarantine_corrupt(ctx, tmp_path);
            }
        }
    }
    if (!mc_fs_file_exists(ctx, path)) {
        char bak_path[MC_STORE_PATH_MAX];
        if (mc_fs_path_suffix(path, ".bak", bak_path, sizeof(bak_path)) == 0 && mc_fs_file_exists(ctx, bak_path)) {
            int bfmt = mc_fs_chat_file_format(ctx, bak_path);
            bool bak_ok = (bfmt == MC_CHAT_FMT_V2) ? (mc_v2_verify_file(ctx, bak_path, NULL) == MC_STORE_OK)
                                                  : (bfmt == MC_CHAT_FMT_V1);
            if (bak_ok && mc_fs_copy_verified(ctx, bak_path, path, NULL, NULL) == MC_STORE_OK) {
                fmt = mc_fs_chat_file_format(ctx, path);
                ctx->migration_recoveries++;
            }
        }
    }
    if (out_fmt) *out_fmt = fmt;
    return MC_STORE_OK;
}
