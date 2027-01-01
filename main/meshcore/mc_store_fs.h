#pragma once

/*
 * Этап 4: чистый слой файлового хранилища MeshCore поверх mc_vfs_ops_t (без FreeRTOS/ESP-IDF/LVGL).
 * Состоит из двух единиц трансляции: mc_store_fs.c (низкоуровневые операции, CRC32, meta v1/v2, v1 chat)
 * и mc_store_chat_v2.c (сканер/индекс/append/update_status/read_page/retention/миграция чатов v2).
 *
 * Все функции исполняются ТОЛЬКО на единственной задаче хранилища (storage_task / mc_store_task)
 * либо однопоточно до её запуска (init/startup recovery). Прямых вызовов stdio здесь нет —
 * только обращения через ctx->vfs с передачей ctx->vfs->ctx.
 *
 * Контрольная точка сброса на SD перед продвижением курсоров FRAM/RAM:
 * mc_fs_flush_sync() вызывает сначала fflush (сброс пользовательского буфера stdio в FatFs),
 * затем fsync(fileno(f)) -> VFS FAT -> f_sync (запись кластеров/таблицы FAT и размера в записи
 * каталога на SD). Только после успешных обоих вызовов и close считается запись подтверждённой.
 * В ESP-IDF 6.0.1 vfs_fat_fsync реализован через f_sync (components/fatfs/vfs/vfs_fat.c),
 * а ftruncate поддержан (vfs_fat_ftruncate). Переименование на FATFS использует f_rename,
 * который НЕ перезаписывает существующий файл (FR_EXIST): перед rename целевого пути мы всегда
 * явно убираем цель в .bak/.deleting или удаляем временную копию только ПОСЛЕ проверки новой копии.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "mc_vfs_ops.h"
#include "mc_store_filefmt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MC_STORE_PATH_MAX          160u
#define MC_STORE_FS_SCRATCH_MIN    8192u

/* Результаты операций store (int32_t code в mc_store_op_result_t) */
typedef enum {
    MC_STORE_OK               = 0,
    MC_STORE_ERR_INVALID      = -1,
    MC_STORE_ERR_NOT_FOUND    = -2,
    MC_STORE_ERR_IO           = -3,
    MC_STORE_ERR_NOSPACE      = -4,
    MC_STORE_ERR_CORRUPT      = -5,
    MC_STORE_ERR_CURSOR_STALE = -6,
    MC_STORE_ERR_VERSION      = -7,
    MC_STORE_ERR_NOMEM        = -8,
    MC_STORE_ERR_NOENT        = -9,   /* чистое первое включение: файлов не было */
    MC_STORE_ERR_DEGRADED     = -10   /* битые копии карантинированы, валидных нет — пустой поверх не создаём */
} mc_store_code_t;

#define MC_FS_LATCH_DEGRADED_SD   0x44454752u
#define MC_FS_LATCH_IO_WRITE      0x49574452u

/* Флаги/причины в mc_store_msg_rec_t.reason */
#define MC_STORE_REASON_FAIL_REBOOT_SLEEP 1
#define MC_STORE_REASON_SALVAGED_STATUS   2

/* ---- Метаданные v2 (раздел 5.4 плана) ---- */
#define MC_FOURCC(a,b,c,d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                            ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define MC_META_CONTACTS_MAGIC_V2  MC_FOURCC('M', 'C', 'T', '2')
#define MC_META_CHANNELS_MAGIC_V2  MC_FOURCC('M', 'C', 'N', '2')
#define MC_META_FILE_VERSION_V2    2u

#define MC_CHAT_DISK_FLAG_V2_MIGRATED     0x00000001u
#define MC_CHAT_DISK_FLAG_READ_SEQ_EXACT  0x00000002u

typedef struct __attribute__((packed)) {
    uint32_t magic;        /* 0 */
    uint16_t version;      /* 4 */
    uint16_t header_size;  /* 6 */
    uint32_t count;        /* 8 */
    uint32_t rec_size;     /* 12 */
    uint32_t flags;        /* 16 */
    uint32_t payload_crc32;/* 20 */
    uint32_t header_crc32; /* 24: CRC32 первых 24 байт */
} mc_meta_file_hdr_v2_t;   /* 28 */

typedef struct __attribute__((packed)) {
    mc_contact_t base;     /* 0..91: байт-в-байт текущие поля v1 */
    uint32_t stored_count; /* 92 */
    uint32_t next_seq;     /* 96 */
    uint32_t last_read_seq;/* 100 */
    uint32_t disk_flags;   /* 104 */
    uint32_t unread_u32;   /* 108 */
} mc_contact_disk_v2_t;    /* 112 */

typedef struct __attribute__((packed)) {
    mc_channel_t base;     /* 0..111 */
    uint32_t stored_count; /* 112 */
    uint32_t next_seq;     /* 116 */
    uint32_t last_read_seq;/* 120 */
    uint32_t disk_flags;   /* 124 */
    uint32_t unread_u32;   /* 128 */
} mc_channel_disk_v2_t;    /* 132 */

/* ---- Формат истории v2 (раздел 5.2 плана) ---- */
#define MC_CHAT_FILE_MAGIC_V2     0x3248434Du /* "MCH2" LE */
#define MC_CHAT_FILE_VERSION_V2   2u
#define MC_CHAT_REC_MAX_TEXT      161u
#define MC_CHAT_V2_HDR_SIZE       16u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t flags;
    uint32_t hdr_crc32;      /* CRC32 первых 12 байт */
} mc_chat_file_hdr_v2_t;     /* 16 */

typedef struct __attribute__((packed)) {
    uint32_t rec_len;        /* 0 */
    uint32_t rec_crc32;      /* 4: CRC32 байт записи от смещения 8 до rec_len */
    uint64_t record_uid;     /* 8 */
    uint32_t seq;            /* 16 */
    uint32_t timestamp;      /* 20 */
    uint16_t text_len;       /* 24 */
    uint8_t  is_outgoing;    /* 26 */
    uint8_t  status;         /* 27 */
    int8_t   snr;            /* 28 */
    uint8_t  path_len_enc;   /* 29 */
    uint8_t  sender_prefix[6]; /* 30 */
    uint8_t  path_bytes[64]; /* 36 */
    /* далее ровно text_len байт UTF-8 без NUL */ /* 100 */
} mc_stored_msg_v2_hdr_t;    /* 100 */

#ifdef __cplusplus
#define MC_FS_ASSERT(c, m) static_assert(c, m)
#else
#define MC_FS_ASSERT(c, m) _Static_assert(c, m)
#endif

MC_FS_ASSERT(sizeof(mc_meta_file_hdr_v2_t) == 28, "meta hdr v2 size");
MC_FS_ASSERT(offsetof(mc_meta_file_hdr_v2_t, header_crc32) == 24, "meta hdr crc offset");
MC_FS_ASSERT(sizeof(mc_contact_t) == 92, "contact v1 size");
MC_FS_ASSERT(sizeof(mc_channel_t) == 112, "channel v1 size");
MC_FS_ASSERT(sizeof(mc_contact_disk_v2_t) == 112, "contact disk v2 size");
MC_FS_ASSERT(offsetof(mc_contact_disk_v2_t, stored_count) == 92, "contact disk stored_count offset");
MC_FS_ASSERT(sizeof(mc_channel_disk_v2_t) == 132, "channel disk v2 size");
MC_FS_ASSERT(offsetof(mc_channel_disk_v2_t, stored_count) == 112, "channel disk stored_count offset");
MC_FS_ASSERT(sizeof(mc_chat_file_hdr_v2_t) == 16, "chat file hdr v2 size");
MC_FS_ASSERT(sizeof(mc_stored_msg_v2_hdr_t) == 100, "chat rec hdr v2 size");
MC_FS_ASSERT(offsetof(mc_stored_msg_v2_hdr_t, seq) == 16, "v2 seq offset");
MC_FS_ASSERT(offsetof(mc_stored_msg_v2_hdr_t, text_len) == 24, "v2 text_len offset");
MC_FS_ASSERT(offsetof(mc_stored_msg_v2_hdr_t, path_bytes) == 36, "v2 path_bytes offset");
MC_FS_ASSERT(sizeof(mc_stored_msg_hdr_t) == 83, "v1 stored hdr size");

/* ---- Контекст низкоуровневого FS и sticky-ошибки сессии ---- */
typedef void *(*mc_fs_alloc_fn)(void *ud, uint32_t size);
typedef void (*mc_fs_free_fn)(void *ud, void *ptr);

typedef struct mc_store_fs_ctx {
    const mc_vfs_ops_t *vfs;
    uint32_t store_error_latch; /* sticky-флаг сессии (0 = не было ошибки) */
    int last_io_err;            /* последний errno/код ошибки */
    uint32_t io_error_count;    /* число зафиксированных I/O ошибок с начала сессии */
    uint32_t meta_recovery_from_bak;
    uint32_t quarantine_events;
    uint32_t torn_tail_events;
    uint32_t crc_salvaged_records;
    uint32_t corrupt_gap_events;
    uint32_t duplicate_records_skipped;
    uint32_t bytes_lost_in_gaps;
    uint32_t migration_recoveries;
    uint32_t delete_restore_events;
    uint8_t *scratch;           /* общий скретч >= MC_STORE_FS_SCRATCH_MIN (не вложенный!) */
    uint32_t scratch_size;
    mc_fs_alloc_fn alloc;
    mc_fs_free_fn free;
    void *alloc_ud;
    int64_t (*get_free_bytes)(void *ud); /* NULL — свободное место неизвестно */
    void *free_ud;
} mc_store_fs_ctx_t;

void mc_store_fs_init(mc_store_fs_ctx_t *ctx, const mc_vfs_ops_t *vfs,
                      uint8_t *scratch, uint32_t scratch_size,
                      mc_fs_alloc_fn alloc_fn, mc_fs_free_fn free_fn, void *alloc_ud);
void mc_fs_latch_clear(mc_store_fs_ctx_t *ctx);
void mc_fs_note_error(mc_store_fs_ctx_t *ctx, uint32_t latch_code);

/* CRC-32/ISO-HDLC: prev_crc = 0 на старте, возвращаемое значение можно передавать в следующий вызов.
 * Проверочный вектор: "123456789" -> 0xCBF43926. */
uint32_t mc_store_crc32(uint32_t prev_crc, const void *data, size_t len);
size_t mc_fs_utf8_safe_prefix(const char *s, size_t len, size_t max_bytes);

int mc_fs_path_suffix(const char *base, const char *suffix, char *out, size_t out_sz);
int64_t mc_fs_file_size(mc_store_fs_ctx_t *ctx, const char *path); /* -1 если нет */
int mc_fs_file_exists(mc_store_fs_ctx_t *ctx, const char *path);
int mc_fs_flush_sync(mc_store_fs_ctx_t *ctx, void *fh); /* 0 или -1 (latch) */

/* Проверка файла по размеру и/или CRC32 всего содержимого (0 = совпало). */
int mc_fs_verify_file_crc(mc_store_fs_ctx_t *ctx, const char *path, int64_t expected_size, uint32_t expected_crc32);

/* Атомарная запись <main>.tmp -> swap с .bak и .main (через таблицу 5.4). Не затирает main при сбое до swap. */
int mc_fs_write_file_atomic(mc_store_fs_ctx_t *ctx, const char *main_path,
                            const void *header, uint32_t header_len,
                            const void *items, uint32_t item_size, uint32_t count);
int mc_fs_swap_tmp_to_main(mc_store_fs_ctx_t *ctx, const char *main_path);

typedef int (*mc_fs_validate_fn)(mc_store_fs_ctx_t *ctx, const char *path, void *user);
typedef enum {
    MC_FS_REC_MAIN = 0,
    MC_FS_REC_FROM_TMP = 1,
    MC_FS_REC_FROM_BAK = 2,
    MC_FS_REC_ABSENT = -1,
    MC_FS_REC_DEGRADED = -2
} mc_fs_recover_result_t;

int mc_fs_recover_atomic(mc_store_fs_ctx_t *ctx, const char *main_path,
                         mc_fs_validate_fn validate, void *user);
int mc_fs_quarantine_corrupt(mc_store_fs_ctx_t *ctx, const char *path);
int mc_fs_remove_file(mc_store_fs_ctx_t *ctx, const char *path);
int mc_fs_rename_path(mc_store_fs_ctx_t *ctx, const char *from_path, const char *to_path); /* 0 ok/не было, -1 ошибка удаления */

/* Проверенное копирование src -> <dst>.tmp (с контрольным чтением CRC) -> rename в dst. */
int mc_fs_copy_verified(mc_store_fs_ctx_t *ctx, const char *src, const char *dst,
                        uint32_t *out_src_crc, int64_t *out_src_size);

/* Упорядоченное удаление истории: begin (.deleting) -> сохранение метаданных вызывающим -> finish/remove. */
int mc_fs_delete_begin(mc_store_fs_ctx_t *ctx, const char *chat_path); /* 0 ok (в т.ч. файла не было) */
int mc_fs_delete_finish(mc_store_fs_ctx_t *ctx, const char *chat_path, bool metadata_committed);
typedef bool (*mc_fs_chat_exists_fn)(const char *chat_path, void *user);
void mc_fs_recover_deleting(mc_store_fs_ctx_t *ctx, const char *chat_path,
                            mc_fs_chat_exists_fn exists_cb, void *user);

/* ---- Метаданные v1/v2 ---- */
typedef struct {
    uint32_t stored_count;
    uint32_t next_seq;
    uint32_t last_read_seq;
    uint32_t unread_count;
} mc_chat_meta_extra_t;

/* Сохранение через atomic .tmp/.bak. v2=false пишет прежний v1 layout (для совместимости). */
int mc_fs_meta_save_contacts(mc_store_fs_ctx_t *ctx, const char *path,
                             const mc_contact_t *items, const mc_chat_meta_extra_t *extra,
                             int count, bool v2);
int mc_fs_meta_save_channels(mc_store_fs_ctx_t *ctx, const char *path,
                             const mc_channel_t *items, const mc_chat_meta_extra_t *extra_by_slot,
                             int count, bool v2);
/* Загрузка с таблицей восстановления; поддерживает v2 и все v1 rec_size. extra_by_slot для каналов индексируется по slot (base.index). */
int mc_fs_meta_load_contacts(mc_store_fs_ctx_t *ctx, const char *path,
                             mc_contact_t *items, mc_chat_meta_extra_t *extra, int max_count,
                             int *out_count, bool *out_is_v2);
int mc_fs_meta_load_channels(mc_store_fs_ctx_t *ctx, const char *path,
                             mc_channel_t *items, mc_chat_meta_extra_t *extra_by_slot, int max_count,
                             int *out_count, bool *out_is_v2);

/* Валидаторы файлов (для recover_atomic и тестов) */
int mc_fs_validate_meta_contacts(mc_store_fs_ctx_t *ctx, const char *path, void *user);
int mc_fs_validate_meta_channels(mc_store_fs_ctx_t *ctx, const char *path, void *user);

/* ---- Нейтральная запись сообщения (без sender_name — имя разрешает repository) ---- */
typedef struct {
    uint32_t seq;           /* v1: msg_index+1; v2: монотонный seq */
    uint32_t msg_index;     /* v1: msg_index; v2: seq-1 (для совместимости RAM) */
    uint32_t timestamp;
    uint64_t record_uid;    /* 0 для v1 */
    uint16_t text_len;      /* фактическая длина text (без NUL) */
    uint8_t is_outgoing;
    uint8_t status;
    uint8_t reason;
    int8_t snr;
    uint8_t path_len_enc;
    uint8_t sender_prefix[6];
    uint8_t path_bytes[64];
    char text[MC_STORE_MAX_MSG_TEXT]; /* <=160 символов + NUL (гарантировано для out-буферов) */
} mc_store_msg_rec_t;

/* ---- Чат v1 (совместимость и источник миграции) ---- */
typedef enum {
    MC_CHAT_FMT_MISSING = 0,
    MC_CHAT_FMT_V1 = 1,
    MC_CHAT_FMT_V2 = 2,
    MC_CHAT_FMT_V2_BADHDR = 3 /* magic V2 есть, но заголовок/CRC повреждён */
} mc_chat_file_fmt_t;

int mc_fs_chat_file_format(mc_store_fs_ctx_t *ctx, const char *path);
int mc_fs_v2_write_empty_file(mc_store_fs_ctx_t *ctx, const char *path); /* атомарно создаёт пустой v2 файл */
int mc_fs_validate_chat_v2_file(mc_store_fs_ctx_t *ctx, const char *path, void *user);

int mc_fs_v1_append(mc_store_fs_ctx_t *ctx, const char *path,
                    const mc_stored_msg_hdr_t *hdr, const char *text, uint16_t text_len);
/* Чтение валидного v1-префикса; останавливается на битом хвосте и возвращает уже прочитанное число записей. */
int mc_fs_v1_count_valid(mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_count, int64_t *out_valid_bytes);
/* Чтение страницы v1; from_newest=false — с начала (offset от начала), иначе offset_from_newest. */
int mc_fs_v1_read_page(mc_store_fs_ctx_t *ctx, const char *path, bool from_newest,
                       int32_t offset, uint32_t offset_from_newest, int max_msgs,
                       mc_store_msg_rec_t *out, int *out_count, uint32_t *out_total);
int mc_fs_v1_retention_cutoff(mc_store_fs_ctx_t *ctx, const char *path, uint32_t cutoff_ts,
                              uint32_t last_read_seq_1based, int *out_kept, uint32_t *out_unread);
/* Потоковое чтение следующей валидной записи v1 в пределах valid_bytes (pos_io смещается на длину записи). */
int mc_fs_v1_read_next(mc_store_fs_ctx_t *ctx, void *fh, int64_t *pos_io, int64_t valid_bytes,
                       mc_stored_msg_hdr_t *hdr_out, char *text_buf);

/* ---- Индекс и операции чата v2 (mc_store_chat_v2.c) ---- */
typedef struct {
    uint64_t record_uid;    /* первое поле — естественное выравнивание 8 */
    uint32_t file_offset;
    uint32_t rec_len;
    uint32_t seq;
    uint16_t text_len;
    uint8_t status;
    uint8_t is_outgoing;
    uint8_t salvaged;
    uint8_t reason;
} mc_v2_idx_entry_t;

typedef struct {
    bool used;
    bool loaded;
    char path[MC_STORE_PATH_MAX];
    uint64_t lru_tick;
    uint32_t generation;
    uint32_t next_seq;      /* следующий 1-based seq */
    uint32_t last_read_seq;
    uint32_t stored_count;
    uint32_t unread_count;
    uint32_t max_seq;       /* максимальный seq, встреченный в файле (для монотонности next_seq) */
    uint32_t count;         /* число записей в entries */
    uint32_t cap;           /* ёмкость entries */
    uint32_t hash_cap;      /* размер uid_hash (степень 2) */
    mc_v2_idx_entry_t *entries;
    uint32_t *uid_hash;     /* хеш-таблица: entry index + 1, 0 = пусто (только для record_uid != 0) */
    int64_t clean_end_offset; /* физический конец обработанного потока в файле (offset следующей записи) */
} mc_chat_index_t;

#define MC_V2_INDEX_CACHE_HARD_MAX 32

typedef struct {
    mc_chat_index_t slots[MC_V2_INDEX_CACHE_HARD_MAX];
    uint32_t num_slots;     /* активный размер LRU (<= MC_V2_INDEX_CACHE_HARD_MAX) */
    uint32_t gen_counter;   /* монотонный генератор свежих generation при привязке/перестроении индекса */
    uint64_t tick;
    uint32_t stat_scans;
    uint32_t stat_salvaged;
    uint32_t stat_gaps;
    uint32_t stat_dup_skipped;
    uint32_t stat_torn_tails;
    uint32_t stat_gap_bytes;
    uint32_t stat_reused_uids; /* повторные append с already_present */
} mc_v2_index_cache_t;

void mc_v2_cache_init(mc_v2_index_cache_t *cache, uint32_t num_slots);
void mc_v2_cache_invalidate_path(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path);
void mc_v2_cache_free_all(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx);

/* Строит/возвращает индекс чата v2 (при необходимости перестраивает после torn-tail обрезки). */
int mc_v2_get_index(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    mc_chat_index_t **out_idx);

/* Потоковая проверка файла v2: заголовок + CRC всех записей до конца без мусора (0 = файл полностью валиден). */
int mc_v2_verify_file(mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_records);

typedef struct {
    uint64_t record_uid;
    uint32_t timestamp;
    uint8_t is_outgoing;
    uint8_t status;
    int8_t snr;
    uint8_t path_len_enc;
    uint8_t sender_prefix[6];
    uint8_t path_bytes[64];
    const char *text;
    uint16_t text_len;
    uint32_t out_seq;
    uint8_t out_already_present;
} mc_v2_append_item_t;

typedef struct {
    int32_t code;
    uint32_t handled_count; /* непрерывный подтверждённый префикс (OK + already_present) */
    uint32_t newly_written;
    uint32_t stored_count;
    uint32_t next_seq;
    uint32_t unread_count;
    uint32_t last_read_seq;
    uint32_t generation;
    uint64_t bytes_written;
} mc_v2_append_batch_result_t;

int mc_v2_append_batch(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                       mc_v2_append_item_t *items, uint32_t count, uint32_t checkpoint_items,
                       mc_v2_append_batch_result_t *out_res);

/* Перезапись записи целиком по смещению из индекса. record_uid!=0 ищет по record_uid (и seq, если seq!=0),
 * иначе ищет по seq. Не найдена -> MC_STORE_ERR_NOT_FOUND (без ошибки хранения). */
int mc_v2_update_status(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                        uint64_t record_uid, uint32_t seq, uint8_t new_status, uint32_t *out_seq);

/* Этап 5: в старшем ниббле поля status записи v2 хранится reason (0..15), в младшем — MC_MSG_STATUS_*.
 * Размер записи и все смещения неизменны; старые записи с status 0..4 читаются с reason=0. */
#define MC_V2_ST_LOW(st)        ((uint8_t)((st) & 0x0Fu))
#define MC_V2_ST_ENCODE(st, r)  ((uint8_t)(((st) & 0x0Fu) | (((r) & 0x0Fu) << 4)))

int mc_v2_update_status_ex(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                           uint64_t record_uid, uint32_t seq, uint8_t new_status, int8_t new_reason,
                           uint32_t *out_seq);
/* Помечает исходящие PENDING в v2-файле как FAILED с причиной fail_reason. Возвращает число изменённых или <0. */
int mc_v2_fail_stale_pending(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path, uint8_t fail_reason);

int mc_v2_read_page(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    uint32_t offset_from_newest, uint16_t limit, uint32_t expected_generation,
                    uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    mc_store_msg_rec_t *out, uint16_t *out_count,
                    uint32_t *out_total_stored, uint32_t *out_generation);

int mc_v2_mark_read(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                    bool all, uint32_t last_read_seq_arg, uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                    uint32_t *out_last_read_seq, uint32_t *out_unread, uint32_t *out_max_seq);

int mc_v2_retention_cutoff(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                           uint32_t cutoff_ts, uint32_t meta_next_seq, uint32_t meta_last_read_seq,
                           uint32_t *out_removed, mc_chat_meta_extra_t *out_meta, uint32_t *out_generation);

int mc_v2_clear_chat(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path, uint32_t *out_generation);

/* Миграция одного чата v1 -> v2 (одна команда store_task, последовательная с append этого чата). */
int mc_v2_migrate_chat(mc_v2_index_cache_t *cache, mc_store_fs_ctx_t *ctx, const char *path,
                       const uint8_t install_salt[4], uint32_t v1_unread_count, uint32_t v1_last_read_msg_index,
                       mc_chat_meta_extra_t *out_meta, uint32_t *out_generation);

/* Восстановление миграции по таблице из 5 строк плана. Возвращает MC_STORE_OK или ошибку I/O;
 * *out_fmt — формат основного файла после восстановления. */
int mc_v2_recover_migration(mc_store_fs_ctx_t *ctx, const char *path, mc_chat_file_fmt_t *out_fmt);

/* Запусковое восстановление чата (без учёта .deleting, который обрабатывается после загрузки meta):
 * чистит/завершает .tmp и таблицу миграции, никогда не затирает валидный v1 молча. */
int mc_v2_recover_chat_startup(mc_store_fs_ctx_t *ctx, const char *path, mc_chat_file_fmt_t *out_fmt);

#ifdef __cplusplus
}
#endif
