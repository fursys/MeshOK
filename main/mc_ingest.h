#pragma once

/*
 * Чистые правила классификации ingest (OK / SKIP / RETRY_STORAGE, P8), накопления
 * непрерывного commit-префикса окна (P3) и расчёта экспоненциального backoff (P4).
 * Используются в хранилище HP и в host-тестах (один общий код, без дублей).
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MC_INGEST_OK = 0,             /* записано новое или обновлено состояние хранилища */
    MC_INGEST_SKIP = 1,           /* внешний пакет: дубль / не расшифровался / невалиден / не хранится — входит в коммит */
    MC_INGEST_RETRY_STORAGE = 2,  /* временная локальная ошибка SD/очереди: префикс обрывается ДО этого элемента */
} mc_ingest_result_t;

/* Результат одной записи из окна (используется чистым накопителем префикса). */
typedef struct {
    uint16_t commit_bytes;  /* сумма длин закоммиченного префикса (OK + SKIP до первого RETRY) */
    uint16_t commit_items;  /* число закоммиченных записей префикса */
    uint16_t total_items;   /* сколько всего записей окна было обработано (попытано) */
    bool     stopped_on_retry;
} mc_commit_prefix_t;

static inline void mc_commit_prefix_init(mc_commit_prefix_t *p)
{
    p->commit_bytes = 0;
    p->commit_items = 0;
    p->total_items = 0;
    p->stopped_on_retry = false;
}

/*
 * Добавить результат очередного элемента с размером на проводе/в окне item_wire_bytes.
 * Возвращает true, если обработку окна следует продолжать; false — если встретился RETRY_STORAGE
 * и обработку остатка окна нужно остановить, чтобы не перепрыгнуть незаписанный элемент.
 */
static inline bool mc_commit_prefix_add(mc_commit_prefix_t *p, uint16_t item_wire_bytes,
                                        mc_ingest_result_t r)
{
    if (p->stopped_on_retry) return false;
    p->total_items++;
    if (r == MC_INGEST_RETRY_STORAGE) {
        p->stopped_on_retry = true;
        return false;
    }
    p->commit_bytes = (uint16_t)(p->commit_bytes + item_wire_bytes);
    p->commit_items = (uint16_t)(p->commit_items + 1u);
    return true;
}

/* Политика seen_mark: отмечаем в RAM seen-таблице ТОЛЬКО при OK или SKIP, но НЕ при RETRY_STORAGE. */
static inline bool mc_ingest_should_mark_seen(mc_ingest_result_t r)
{
    return (r == MC_INGEST_OK || r == MC_INGEST_SKIP);
}

/* Политика UI callback: сообщение показывается/обновляется только при реальном сохранении (OK), не при SKIP/RETRY. */
static inline bool mc_ingest_should_notify_ui(mc_ingest_result_t r)
{
    return (r == MC_INGEST_OK);
}

/* Следующий шаг экспоненциального backoff активного цикла (удвоение, потолок max_ms, минимум base_ms). */
static inline uint32_t mc_backoff_next_ms(uint32_t cur_ms, uint32_t base_ms, uint32_t max_ms)
{
    if (cur_ms < base_ms) return base_ms;
    if (cur_ms >= max_ms / 2u) return max_ms;
    uint32_t next = cur_ms * 2u;
    return (next > max_ms) ? max_ms : next;
}

/* Шаг backoff повторных сервисных пробуждений P4: 30 с -> 1 мин -> 2 мин -> ... -> 15 мин потолок. */
static inline uint32_t mc_sleep_retry_backoff_ms(uint32_t prev_ms, uint32_t floor_ms, uint32_t cap_ms)
{
    if (prev_ms < floor_ms) return floor_ms;
    if (prev_ms >= cap_ms / 2u) return cap_ms;
    uint32_t next = prev_ms * 2u;
    return (next > cap_ms) ? cap_ms : next;
}

#ifdef __cplusplus
}
#endif
