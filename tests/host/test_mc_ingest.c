#include <stdio.h>
#include "mc_ingest.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

int main(void)
{
    /* OK, SKIP продолжают префикс; RETRY_STORAGE останавливает на незаписанном элементе */
    mc_commit_prefix_t p;
    mc_commit_prefix_init(&p);
    CHECK(mc_commit_prefix_add(&p, 30, MC_INGEST_OK));
    CHECK(mc_commit_prefix_add(&p, 40, MC_INGEST_SKIP));
    CHECK(mc_commit_prefix_add(&p, 50, MC_INGEST_OK));
    CHECK(p.commit_bytes == 120 && p.commit_items == 3 && p.total_items == 3 && !p.stopped_on_retry);

    CHECK(!mc_commit_prefix_add(&p, 60, MC_INGEST_RETRY_STORAGE)); /* 4-й элемент не записан */
    CHECK(p.commit_bytes == 120 && p.commit_items == 3 && p.total_items == 4 && p.stopped_on_retry);
    /* Дальнейшие попытки не двигают коммит */
    CHECK(!mc_commit_prefix_add(&p, 20, MC_INGEST_OK));
    CHECK(p.commit_bytes == 120 && p.commit_items == 3);

    /* seen_mark и UI callback только по правилам */
    CHECK(mc_ingest_should_mark_seen(MC_INGEST_OK));
    CHECK(mc_ingest_should_mark_seen(MC_INGEST_SKIP));
    CHECK(!mc_ingest_should_mark_seen(MC_INGEST_RETRY_STORAGE));
    CHECK(mc_ingest_should_notify_ui(MC_INGEST_OK));
    CHECK(!mc_ingest_should_notify_ui(MC_INGEST_SKIP));
    CHECK(!mc_ingest_should_notify_ui(MC_INGEST_RETRY_STORAGE));

    /* Commit_bytes == 0 при ошибке на первом элементе */
    mc_commit_prefix_init(&p);
    CHECK(!mc_commit_prefix_add(&p, 80, MC_INGEST_RETRY_STORAGE));
    CHECK(p.commit_bytes == 0 && p.commit_items == 0);

    /* Backoff активный и сна P4 */
    CHECK(mc_backoff_next_ms(0, 500, 5000) == 500);
    CHECK(mc_backoff_next_ms(500, 500, 5000) == 1000);
    CHECK(mc_backoff_next_ms(1000, 500, 5000) == 2000);
    CHECK(mc_backoff_next_ms(4000, 500, 5000) == 5000);
    CHECK(mc_backoff_next_ms(5000, 500, 5000) == 5000);

    uint32_t b = mc_sleep_retry_backoff_ms(0, 30000, 900000);
    CHECK(b == 30000);
    b = mc_sleep_retry_backoff_ms(b, 30000, 900000);
    CHECK(b == 60000);
    b = mc_sleep_retry_backoff_ms(b, 30000, 900000);
    CHECK(b == 120000);
    for (int i = 0; i < 10; i++) b = mc_sleep_retry_backoff_ms(b, 30000, 900000);
    CHECK(b == 900000); /* потолок 15 мин */

    /* Сценарий частичного префикса окна из 5 записей: k=3 записано, 4-й дал RETRY.
     * Проверяем точный размер префикса в байтах (коммит на LP), затем повторный peek остатка
     * и то, что уже записанные 3 записи при сбое ответа store (RX_COMMIT не отправлен) идут как SKIP. */
    {
        const uint16_t wire_sz[5] = { 40, 55, 30, 62, 45 };
        mc_commit_prefix_t part;
        mc_commit_prefix_init(&part);
        CHECK(mc_commit_prefix_add(&part, wire_sz[0], MC_INGEST_OK));
        CHECK(mc_commit_prefix_add(&part, wire_sz[1], MC_INGEST_SKIP));
        CHECK(mc_commit_prefix_add(&part, wire_sz[2], MC_INGEST_OK));
        CHECK(!mc_commit_prefix_add(&part, wire_sz[3], MC_INGEST_RETRY_STORAGE));
        uint16_t expected_cb = wire_sz[0] + wire_sz[1] + wire_sz[2];
        CHECK(part.commit_bytes == expected_cb && part.commit_items == 3 && part.total_items == 4);
        CHECK(part.commit_bytes < (uint16_t)(wire_sz[0] + wire_sz[1] + wire_sz[2] + wire_sz[3] + wire_sz[4]));

        /* Второй сценарий: store записал 3 элемента, но HP получил таймаут и RX_COMMIT не ушёл:
         * LP курсор стоит на 0; повторное чтение тех же 5 элементов находит первые 3 в seen (SKIP),
         * 4-й теперь записывается OK, 5-й OK -> весь префикс коммитится одним куском без дублей файла. */
        mc_commit_prefix_t retry_all;
        mc_commit_prefix_init(&retry_all);
        int file_appends_this_retry = 0;
        for (int i = 0; i < 5; i++) {
            mc_ingest_result_t r;
            if (i < 3) r = MC_INGEST_SKIP; /* уже записаны в прошлой попытке, seen_hit на storage_task */
            else { r = MC_INGEST_OK; file_appends_this_retry++; }
            CHECK(mc_commit_prefix_add(&retry_all, wire_sz[i], r));
        }
        CHECK(file_appends_this_retry == 2 && retry_all.commit_items == 5 &&
              retry_all.commit_bytes == (uint16_t)(wire_sz[0] + wire_sz[1] + wire_sz[2] + wire_sz[3] + wire_sz[4]));
    }
    printf("PASS test_mc_ingest (OK/SKIP/RETRY, prefix rollback, partial k, timeout re-peek dedup, seen policy, backoff)\n");
    return 0;
}
