#pragma once

/*
 * Этап 4 шаг 4.1: единая структура результата store-команды и коды операций хранилища.
 * Используется предвыделенными слотами пула storage_task (никаких malloc/строк в событиях очереди).
 * Физический исполнитель на переходном этапе 4 — storage_task (единственный владелец SD-файлов
 * MeshCore), которая вызывает реализацию форматов из mc_store_fs.c / mc_store_chat_v2.c.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MC_STORE_OP_NONE = 0,
    MC_STORE_OP_APPEND_BATCH,      /* идемпотентная партия записей (record_uid) */
    MC_STORE_OP_UPDATE_STATUS,     /* перезапись статуса по record_uid/(seq) без сдвига соседей */
    MC_STORE_OP_READ_PAGE,         /* чтение страницы через индекс (offset_from_newest + generation) */
    MC_STORE_OP_WRITE_META,        /* атомарный снимок метаданных v1/v2 */
    MC_STORE_OP_MARK_READ,         /* last_read_seq + точный unread по правилу incoming && seq > last_read_seq */
    MC_STORE_OP_CLEAR_CHAT,        /* очистка чата через atomic header + рост generation */
    MC_STORE_OP_COMPACT_RETENTION, /* retention без перенумерации seq */
    MC_STORE_OP_REMOVE_CHAT_DATA,  /* .deleting -> метаданные -> удаление */
    MC_STORE_OP_FLUSH_BARRIER,     /* барьер с проверкой sticky latch и dirty-флагов */
    MC_STORE_OP_MIGRATE_CHAT       /* v1 -> v2 с .v1bak/.v2tmp/.v2bak_swap и верификацией */
} mc_store_op_kind_t;

typedef struct {
    uint32_t request_id;
    int32_t code;              /* MC_STORE_OK (0) или отрицательный mc_store_code_t */
    uint32_t handled_items;    /* обработано элементов (для APPEND_BATCH — подтверждённый префикс) */
    uint32_t out_count;        /* элементов выдано/записано новых */
    uint32_t out_total;        /* stored_count / всего записей после операции */
    uint32_t out_generation;   /* поколение истории чата */
    uint64_t bytes_affected;   /* записано байт на диск */
    uint32_t next_seq;         /* актуальный next_seq после команды */
    uint32_t last_read_seq;    /* актуальный last_read_seq */
    uint32_t unread_count;     /* пересчитанный unread_count */
} mc_store_op_result_t;

#ifdef __cplusplus
}
#endif
