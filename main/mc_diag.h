#pragma once

/*
 * RAM-счётчики диагностики MeshCore (этап 0 шаг 5) и форматтер структурированной строки
 * MC-DIAG {json}. Ядро счётчиков чистое C без зависимостей ESP-IDF — собирается в host-тестах.
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mc_diag_counters {
    /* Приём / ingest классификация */
    uint32_t rx_stored;                     /* реально записано новых входящих чат-сообщений */
    uint32_t rx_adverts_processed;          /* OK-коммит ADVERT (обновление/добавление контакта): в commit_items, не в rx_stored */
    uint32_t rx_skipped_dup;                /* SKIP: дубль по seen_packet */
    uint32_t rx_skipped_decrypt_or_invalid; /* SKIP: битый/не расшифровался/не поддерживается */
    uint32_t rx_skipped_other;              /* SKIP: логируемые типы (GRP_DATA/MULTIPART и т.п.) */
    /* Хранилище / очередь */
    uint32_t storage_retry_events;          /* RETRY_STORAGE (ошибка записи SD/метаданных, пакет остаётся в LP) */
    uint32_t storage_write_errors;          /* ошибки fopen/fwrite/fflush/fclose/rename */
    uint32_t storage_queue_full_rejections; /* отказы постановки в очередь (целевое значение после этапа 1 — 0) */
    uint32_t storage_backpressure_events;   /* события backpressure (задержка/retry вместо молчаливой потери) */
    uint32_t storage_meta_save_errors;
    uint32_t storage_unmount_errors;
    uint32_t sd_mount_count;
    uint32_t sd_unmount_count;
    int32_t  sd_last_err;
    /* LP команды / транзакционный дренаж */
    uint32_t lp_cmd_timeouts;
    uint32_t lp_peek_retries;
    uint32_t lp_commit_retries;
    uint32_t lp_commit_errors;
    uint32_t drain_batches;
    uint32_t drain_items_committed;
    uint32_t rx_buf_corrupt_skips;
    uint32_t meta_bak_recoveries;
    uint32_t lp_unexpected_recoveries;
    /* Пробуждения и сон */
    uint32_t wakes_buffer_full;
    uint32_t wakes_sleep_button;
    uint32_t wakes_new_contact;
    uint32_t wakes_other;
    uint32_t headless_cycles;
    uint32_t headless_ui_aborts;
    uint32_t last_headless_duration_ms;
    uint32_t max_headless_duration_ms;
    /* TX */
    uint32_t tx_queued;
    uint32_t tx_radio_ok;
    uint32_t tx_radio_fail;
    uint32_t tx_ack_delivered;
    uint32_t tx_no_ack_failed;
} mc_diag_counters_t;

extern mc_diag_counters_t g_mc_diag;
#define MC_DIAG_INC(field) do { __atomic_add_fetch(&g_mc_diag.field, 1u, __ATOMIC_RELAXED); } while (0)

/* Сбросить все счётчики в 0 (вызывается при старте HP). */
void mc_diag_reset(mc_diag_counters_t *c);

/*
 * Сформировать JSON-объект для строки лога `MC-DIAG {json}`.
 * Возвращает длину записанной строки (без NUL) или -1 при недостатке буфера.
 * Чистая функция, host-тестируется и проверяется json.loads.
 */
int mc_diag_format_json(char *buf, size_t cap, const mc_diag_counters_t *c,
                        uint32_t uptime_ms, uint32_t boot_count, int last_reset_reason,
                        uint32_t lp_rx, uint32_t lp_filtered, uint32_t lp_rx_dropped,
                        uint32_t lp_ring_used_bytes, uint32_t lp_ack_sent, uint32_t lp_ack_fail,
                        uint32_t lp_fram_msg_count, uint32_t lp_fram_pending_drain,
                        uint32_t heap_int_free, uint32_t heap_int_min_ever, uint32_t heap_psram_free);

#ifdef __cplusplus
}
#endif
