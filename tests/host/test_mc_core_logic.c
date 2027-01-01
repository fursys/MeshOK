#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mc_core_logic.h"
#include "mc_host_crypto.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int g_suites = 0;

static mc_chat_key_t dm_key(uint8_t seed)
{
    uint8_t pk[32];
    for (int i = 0; i < 32; i++) pk[i] = (uint8_t)(seed + i);
    return mc_chat_key_dm(pk);
}

static uint8_t g_self_pub[32];
static uint8_t g_secret[32];
static const uint8_t *g_scope;

static void flush_store_status_until_stable(mc_tx_item_t *it, uint64_t now_ms, int *out_status_writes)
{
    for (int guard = 0; guard < 8; guard++) {
        uint8_t st = 0, rsn = 0;
        if (!mc_tx_item_next_store_status(it, &st, &rsn)) break;
        uint32_t f = mc_tx_item_on_store_status_done(it, true, st, now_ms);
        if (out_status_writes) (*out_status_writes)++;
        if (it->state == MC_TX_ST_TERMINAL && (f & MC_TEV_FREE_READY)) {
            it->used = false; /* core освобождает слот */
            return;
        }
    }
}

static void test_dm_happy_ack_and_multipart(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    for (int mode = 0; mode < 2; mode++) { /* 0: прямой ACK, 1: MULTIPART-ACK */
        mc_ack_table_t tab;
        mc_ack_table_reset(&tab);
        mc_tx_item_t it;
        mc_tx_item_start(&it, dm_key(0x40), "Hello DM", 1700000000u, 0x11112222u, true);
        it.request_id = 0x22220000u + (uint32_t)mode;

        uint32_t f = mc_tx_item_on_initial_store_done(&it, true, 7);
        CHECK(f & MC_TEV_EMIT_STORED && it.state == MC_TX_ST_QUEUED && it.store_seq == 7);

        uint8_t pkt[256];
        uint16_t plen = 0;
        CHECK(mc_tx_item_build_packet(&it, ops, g_self_pub, NULL, g_secret, 0, NULL, NULL, NULL, 1,
                                      pkt, sizeof(pkt), &plen) == MC_PROTO_OK);

        uint64_t t = 1000;
        mc_tx_item_on_radio_started(&it, t, 6000);
        CHECK(it.state == MC_TX_ST_RADIO);
        /* Во время передачи tick не блокируется и не падает; до watchdog тишина */
        t += 500;
        CHECK(mc_tx_item_tick(&it, t) == MC_TEV_NONE && it.state == MC_TX_ST_RADIO);

        f = mc_tx_item_on_radio_done(&it, true, t, false, 50, 0);
        CHECK((f & MC_TEV_EMIT_REQ_OK) && (f & MC_TEV_STATUS_FLUSH));
        CHECK(it.state == MC_TX_ST_WAIT_ACK && it.ack_armed && it.ack_deadline_ms == t + it.last_ack_timeout_ms);
        uint64_t ack_dead = it.ack_deadline_ms;

        /* SENT записан на SD до финального статуса */
        flush_store_status_until_stable(&it, t, NULL);
        CHECK(it.synced_status == MC_MSG_STATUS_SENT && it.used && it.state == MC_TX_ST_WAIT_ACK);

        mc_ack_table_add(&tab, it.expected_ack, 0, it.store_seq, it.attempt, t + 2ull * it.last_ack_timeout_ms);

        /* Собираем настоящий проводной пакет ACK или MULTIPART-ACK и извлекаем хеш кодеком */
        uint8_t wire[64];
        uint16_t wlen = 0;
        if (mode == 0) {
            CHECK(mc_proto_build_ack(ops, wire, sizeof(wire), &wlen, it.expected_ack, MC_ROUTE_FLOOD, NULL, 1) == MC_PROTO_OK);
        } else {
            CHECK(mc_proto_build_multi_ack(wire, sizeof(wire), &wlen, it.expected_ack, 2, MC_ROUTE_DIRECT, NULL, ops, 1) == MC_PROTO_OK);
        }
        mc_proto_hdr_t h;
        CHECK(mc_proto_parse_header(wire, wlen, &h) == MC_PROTO_OK);
        uint8_t hashes[MC_PROTO_MAX_ACKS_PER_PKT][4];
        CHECK(mc_proto_extract_ack_hashes(h.payload, h.payload_len, h.ptype, hashes, MC_PROTO_MAX_ACKS_PER_PKT) == 1);

        int ti = mc_ack_table_find(&tab, hashes[0], t);
        CHECK(ti >= 0);
        mc_ack_table_remove(&tab, ti);
        uint32_t af = mc_tx_item_on_matching_ack(&it, t);
        CHECK((af & MC_TEV_STATUS_FLUSH) && it.target_status == MC_MSG_STATUS_DELIVERED && !it.ack_armed);

        /* Продвигаем время за дедлайн — повторной отправки быть НЕ должно */
        CHECK(mc_tx_item_tick(&it, ack_dead + 100000) == MC_TEV_NONE);
        flush_store_status_until_stable(&it, ack_dead + 100000, NULL);
        CHECK(!it.used && it.synced_status == MC_MSG_STATUS_DELIVERED);
        CHECK(mc_tx_item_tick(&it, ack_dead + 500000) == MC_TEV_NONE);
    }

    /* Неизвестный ACK не меняет ничего */
    mc_ack_table_t tab;
    mc_ack_table_reset(&tab);
    uint8_t unknown4[4] = {1, 2, 3, 4};
    CHECK(mc_ack_table_find(&tab, unknown4, 100) == -1);
    g_suites++;
    printf("PASS test_dm_happy_ack_and_multipart\n");
}

static void test_dm_fail_and_watchdog(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    mc_tx_item_t it;
    mc_tx_item_start(&it, dm_key(0x50), "Fail me", 1700000000u, 0x33330001u, true);
    CHECK(mc_tx_item_on_initial_store_done(&it, true, 3) & MC_TEV_EMIT_STORED);

    uint8_t pkt[256]; uint16_t pl = 0;
    CHECK(mc_tx_item_build_packet(&it, ops, g_self_pub, NULL, g_secret, 0, NULL, NULL, NULL, 1, pkt, sizeof(pkt), &pl) == MC_PROTO_OK);
    mc_tx_item_on_radio_started(&it, 1000, 5000);

    /* Случай A: LP вернул FAIL */
    uint32_t f = mc_tx_item_on_radio_done(&it, false, 2000, false, 50, 0);
    CHECK(it.state == MC_TX_ST_TERMINAL && it.target_status == MC_MSG_STATUS_FAILED && (f & MC_TEV_EMIT_REQ_ERR));
    flush_store_status_until_stable(&it, 2000, NULL);
    CHECK(!it.used && it.synced_status == MC_MSG_STATUS_FAILED && it.reason == MC_MSG_REASON_TX_FAIL);

    /* Случай B: зависший ticket — срабатывает только watchdog дедлайна в tick, не блокируя поток */
    mc_tx_item_start(&it, dm_key(0x50), "Fail watchdog", 1700000000u, 0x33330002u, true);
    mc_tx_item_on_initial_store_done(&it, true, 4);
    mc_tx_item_build_packet(&it, ops, g_self_pub, NULL, g_secret, 0, NULL, NULL, NULL, 1, pkt, sizeof(pkt), &pl);
    mc_tx_item_on_radio_started(&it, 10000, 3000);
    CHECK(mc_tx_item_tick(&it, 12999) == MC_TEV_NONE && it.state == MC_TX_ST_RADIO);
    f = mc_tx_item_tick(&it, 13000);
    CHECK((f & MC_TEV_EMIT_REQ_ERR) && it.state == MC_TX_ST_TERMINAL && it.target_status == MC_MSG_STATUS_FAILED);
    flush_store_status_until_stable(&it, 13000, NULL);
    CHECK(!it.used && it.synced_status == MC_MSG_STATUS_FAILED);

    g_suites++;
    printf("PASS test_dm_fail_and_watchdog\n");
}

static void test_dm_no_ack_exact_attempts_and_disabled_retries(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    mc_tx_item_t it;
    mc_tx_item_start(&it, dm_key(0x60), "No ACK expected", 1700000000u, 0x44440001u, true);
    mc_tx_item_on_initial_store_done(&it, true, 9);

    uint8_t pkt[256]; uint16_t pl = 0;
    uint64_t now = 100000;
    uint8_t seen_attempts[8];
    int tx_count = 0;

    while (it.used && tx_count < 20) {
        /* Элементы в QUEUED выходят в радио по одному */
        if (it.state == MC_TX_ST_QUEUED) {
            seen_attempts[tx_count] = it.attempt;
            tx_count++;
            CHECK(mc_tx_item_build_packet(&it, ops, g_self_pub, NULL, g_secret, 0, NULL, NULL, NULL, 1,
                                          pkt, sizeof(pkt), &pl) == MC_PROTO_OK);
            mc_tx_item_on_radio_started(&it, now, 3000);
            now += 300; /* радио завершилось через 300 мс */
            mc_tx_item_on_radio_done(&it, true, now, true, 100, 0);
            flush_store_status_until_stable(&it, now, NULL);
        }
        /* Перемещаем часы к точному дедлайну ACK текущей попытки */
        uint64_t dl = it.ack_deadline_ms;
        CHECK(mc_tx_item_tick(&it, dl - 1) == MC_TEV_NONE || it.state == MC_TX_ST_TERMINAL);
        uint32_t f = mc_tx_item_tick(&it, dl);
        if (f & MC_TEV_REQUEUE) {
            CHECK(it.state == MC_TX_ST_QUEUED);
        } else {
            flush_store_status_until_stable(&it, dl, NULL);
            if (it.state == MC_TX_ST_TERMINAL && !it.status_dirty && !it.status_in_flight) it.used = false;
        }
        now = dl + 50;
    }

    /* Политика референса FAQ 5.3 + attempt&3: начальная (0) + 3 повтора (1,2,3) = ровно 4 передачи */
    CHECK(tx_count == (int)MC_PROTO_DM_MAX_ATTEMPTS);
    CHECK(tx_count == 4);
    for (int i = 0; i < 4; i++) CHECK(seen_attempts[i] == (uint8_t)i);
    CHECK(!it.used && it.synced_status == MC_MSG_STATUS_FAILED && it.reason == MC_MSG_REASON_NO_ACK);

    /* Выключенные повторы: после таймаута остаётся SENT без повторов */
    mc_tx_item_start(&it, dm_key(0x60), "No retry", 1700000001u, 0x44440002u, false);
    mc_tx_item_on_initial_store_done(&it, true, 10);
    mc_tx_item_build_packet(&it, ops, g_self_pub, NULL, g_secret, 0, NULL, NULL, NULL, 1, pkt, sizeof(pkt), &pl);
    mc_tx_item_on_radio_started(&it, 500000, 3000);
    mc_tx_item_on_radio_done(&it, true, 500200, true, 100, 0);
    flush_store_status_until_stable(&it, 500200, NULL);
    uint64_t dl = it.ack_deadline_ms;
    uint32_t tf = mc_tx_item_tick(&it, dl + 1);
    flush_store_status_until_stable(&it, dl + 1, NULL);
    if (tf & MC_TEV_FREE_READY) it.used = false;
    CHECK(it.synced_status == MC_MSG_STATUS_SENT && it.target_status == MC_MSG_STATUS_SENT && !it.used);

    g_suites++;
    printf("PASS test_dm_no_ack_exact_attempts_and_disabled_retries (total attempts = %d)\n", tx_count);
}

static void test_ack_race_with_slow_sent_store_write_and_queued_retry(void)
{
    mc_tx_item_t it;
    mc_tx_item_start(&it, dm_key(0x70), "Race", 1700000000u, 0x55550001u, true);
    mc_tx_item_on_initial_store_done(&it, true, 4);
    it.state = MC_TX_ST_RADIO;
    mc_tx_item_on_radio_done(&it, true, 1000, false, 50, 0);

    /* Начали писать SENT на SD (медленная запись ещё не завершилась) */
    uint8_t st = 0, rsn = 0;
    CHECK(mc_tx_item_next_store_status(&it, &st, &rsn) && st == MC_MSG_STATUS_SENT && it.status_in_flight);

    /* В этот момент пришёл ACK -> target_status становится DELIVERED */
    mc_tx_item_on_matching_ack(&it, 1050);
    CHECK(it.target_status == MC_MSG_STATUS_DELIVERED);

    /* Медленная запись SENT завершается: она НЕ должна считаться финальной — идёт допись DELIVERED */
    uint32_t f = mc_tx_item_on_store_status_done(&it, true, MC_MSG_STATUS_SENT, 1100);
    CHECK(f & MC_TEV_STATUS_FLUSH);
    CHECK(!(f & MC_TEV_EMIT_STATUS)); /* промежуточный SENT не анонсируется финальным */
    CHECK(mc_tx_item_next_store_status(&it, &st, &rsn) && st == MC_MSG_STATUS_DELIVERED);
    f = mc_tx_item_on_store_status_done(&it, true, MC_MSG_STATUS_DELIVERED, 1200);
    CHECK((f & MC_TEV_EMIT_STATUS) && (f & MC_TEV_FREE_READY) && it.synced_status == MC_MSG_STATUS_DELIVERED);
    it.used = false;

    /* Поздний ACK во время ожидания retry в очереди (state == QUEUED после timeout) отменяет retry */
    mc_tx_item_start(&it, dm_key(0x70), "LateAck", 1700000000u, 0x55550002u, true);
    mc_tx_item_on_initial_store_done(&it, true, 5);
    it.attempt = 1;
    it.state = MC_TX_ST_QUEUED; /* повтор уже стоит в очереди core, но ещё не взят в радио */
    f = mc_tx_item_on_matching_ack(&it, 3000);
    CHECK(f & MC_TEV_STATUS_FLUSH && it.state == MC_TX_ST_TERMINAL);
    /* Когда очередь до него дойдёт, core проверяет state == QUEUED — его там уже нет */
    CHECK(mc_tx_item_tick(&it, 999999) == MC_TEV_NONE);

    g_suites++;
    printf("PASS test_ack_race_with_slow_sent_store_write_and_queued_retry\n");
}

static void test_commit_prefix_rules(void)
{
    /* Байты записей окна и типы исходов */
    mc_win_rec_info_t recs[6];
    uint8_t outc[6];
    uint32_t sizes[6] = { 40, 120, 60, 90, 200, 50 }; /* сумма 560 */
    uint8_t kinds[6] = { MC_WIN_OUT_STORE, MC_WIN_OUT_SKIP, MC_WIN_OUT_STORE,
                         MC_WIN_OUT_SKIP, MC_WIN_OUT_STORE, MC_WIN_OUT_SKIP };
    for (int i = 0; i < 6; i++) { recs[i].wire_bytes = (uint16_t)sizes[i]; outc[i] = kinds[i]; }

    uint16_t cb = 0, ci = 0;
    /* STORE элементы: индексы 0 (store#0), 2 (store#1), 4 (store#2). Сбой на store#1 -> processed_store_items = 1 */
    CHECK(mc_core_compute_commit_prefix(recs, 6, outc, 3, 1, &cb, &ci) == 0);
    CHECK(cb == 40u + 120u && ci == 2); /* только rec0(STORE) + rec1(SKIP); rec3(SKIP) после сбоя НЕ коммитится */

    /* Сбой на первом STORE (store#0), но перед ним нет SKIP (rec0 = STORE): commit = 0 */
    uint8_t outc2[6] = { MC_WIN_OUT_STORE, MC_WIN_OUT_SKIP, MC_WIN_OUT_STORE, MC_WIN_OUT_SKIP, MC_WIN_OUT_STORE, MC_WIN_OUT_SKIP };
    mc_core_compute_commit_prefix(recs, 6, outc2, 3, 0, &cb, &ci);
    CHECK(cb == 0 && ci == 0); /* -> LP_CMD_RX_ABORT */

    /* Первый элемент SKIP: ведущие SKIP коммитятся даже если следующий STORE не записался */
    outc2[0] = MC_WIN_OUT_SKIP;
    mc_core_compute_commit_prefix(recs, 6, outc2, 3, 0, &cb, &ci);
    CHECK(cb == 40u + 120u && ci == 2); /* два ведущих SKIP перед первым STORE */

    /* Полный успех store: весь поток (все STORE + все SKIP) */
    outc2[0] = MC_WIN_OUT_STORE;
    mc_core_compute_commit_prefix(recs, 6, outc2, 3, 3, &cb, &ci);
    CHECK(cb == 560 && ci == 6);

    /* Все SKIP: коммитятся все без вызова store */
    for (int i = 0; i < 6; i++) outc2[i] = MC_WIN_OUT_SKIP;
    mc_core_compute_commit_prefix(recs, 6, outc2, 0, 0, &cb, &ci);
    CHECK(cb == 560 && ci == 6);

    g_suites++;
    printf("PASS test_commit_prefix_rules\n");
}

/* ---- Симуляция кольца и окна через реальные функции mc_ring_proto ---- */

#define SIM_MAX_DISKS 512
typedef struct {
    uint8_t used;
    uint64_t uid;
    uint32_t seq;
} sim_disk_rec_t;

static sim_disk_rec_t g_disk[SIM_MAX_DISKS];
static uint32_t g_disk_next_seq = 1;

static void sim_disk_reset(void)
{
    memset(g_disk, 0, sizeof(g_disk));
    g_disk_next_seq = 1;
}

static int sim_store_batch_idem(const uint8_t *win, const mc_win_rec_info_t *recs, uint16_t nrecs,
                                uint16_t fail_at_store_idx, uint16_t *out_processed_store_items,
                                uint8_t *out_outcomes, uint16_t *out_total_store_items)
{
    /* Модель store APPEND_BATCH: идёт по STORE элементам по порядку, пишет или находит дубль по record_uid.
     * Останавливается на первой локальной ошибке хранения (fail_at_store_idx). */
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    static const uint8_t salt4[4] = { 0x11, 0x22, 0x33, 0x44 };
    uint16_t sidx = 0;
    uint16_t done = 0;
    for (uint16_t i = 0; i < nrecs; i++) {
        out_outcomes[i] = MC_WIN_OUT_STORE;
        if (sidx == fail_at_store_idx) {
            break; /* останов на первой ошибке — дальше ничего не пишем */
        }
        uint8_t buf[4 + 8 + 255];
        memcpy(buf, salt4, 4);
        uint64_t t64 = recs[i].entry_ts64;
        for (int k = 0; k < 8; k++) buf[4 + k] = (uint8_t)(t64 >> (8 * k));
        memcpy(buf + 12, win + recs[i].raw_off, recs[i].raw_len);
        uint8_t sha[32];
        ops->sha256(buf, 12u + recs[i].raw_len, sha);
        uint64_t uid = 0;
        memcpy(&uid, sha, 8);
        if (uid == 0) uid = 1;

        /* Проверка уже существующего record_uid на "диске" (идемпотентность) */
        bool found = false;
        for (int d = 0; d < SIM_MAX_DISKS; d++) {
            if (g_disk[d].used && g_disk[d].uid == uid) { found = true; break; }
        }
        if (!found) {
            for (int d = 0; d < SIM_MAX_DISKS; d++) {
                if (!g_disk[d].used) {
                    g_disk[d].used = 1;
                    g_disk[d].uid = uid;
                    g_disk[d].seq = g_disk_next_seq++;
                    break;
                }
            }
        }
        done++; /* оба случая (новая запись или already_present) — успешно обработанный элемент */
        sidx++;
    }
    /* SKIP пометки выставляются вызывающим заранее (здесь все пакеты считаются STORE) */
    *out_processed_store_items = done;
    *out_total_store_items = nrecs;
    return (done < nrecs) ? -1 : 0;
}

static void check_disk_unique_count(int *out_unique_records)
{
    int total = 0;
    for (int d = 0; d < SIM_MAX_DISKS; d++) {
        if (g_disk[d].used) {
            total++;
            for (int j = 0; j < d; j++) if (g_disk[j].used && g_disk[j].uid == g_disk[d].uid) CHECK(0);
        }
    }
    *out_unique_records = total;
}

static void test_ring_wrap_window_and_reset_replay(void)
{
    /* Кольцо 2048 Б: помещаем туда пачку сообщений так, чтобы tail стоял близко к концу кольца (wrap-around) */
    static uint8_t ring[MC_MSG_BUFFER_SIZE];
    static uint8_t win[MC_DUMP_BUFFER_SIZE];
    const uint16_t ring_sz = MC_MSG_BUFFER_SIZE;

    for (int scenario = 0; scenario < 2; scenario++) {
        /* scenario 0: сбой store на середине окна -> частичный коммит префикса;
         * scenario 1: сброс HP после записи на диск, но ДО RX_COMMIT (tail не двигался) -> повторный PEEK без дублей */
        memset(ring, 0, sizeof(ring));
        sim_disk_reset();
        uint16_t tail = (uint16_t)(ring_sz - 180u); /* старт близко к концу -> первые записи пересекают wrap */
        uint16_t head = tail;
        uint32_t ts_base = 1700000000u;
        int total_enqueued = 0;
        uint64_t nonces[4] = { 0x11111111ULL, 0x22222222ULL, 0x33333333ULL, 0x44444444ULL }; /* смена nonce между reset */
        int nonce_idx = 0;
        (void)nonces;

        for (int batch = 0; batch < 4; batch++) {
            /* Заполняем кольцо 8 короткими пакетами (~8*50=400 Б <= 2048) */
            int added = 0;
            for (int j = 0; j < 8; j++) {
                uint8_t raw[32];
                uint8_t rlen = (uint8_t)(20 + (j % 4) * 3);
                for (int k = 0; k < rlen; k++) raw[k] = (uint8_t)(batch * 40 + j * 5 + k + 1);
                uint16_t wire = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + rlen);
                /* запись с циклическим wrap по модулю ring_sz */
                mc_buf_entry_hdr_t eh = { rlen, -7, (uint64_t)(ts_base + total_enqueued * 100ULL) };
                uint8_t entry[MC_BUF_ENTRY_HDR_SIZE + 255];
                memcpy(entry, &eh, MC_BUF_ENTRY_HDR_SIZE);
                memcpy(entry + MC_BUF_ENTRY_HDR_SIZE, raw, rlen);
                for (uint16_t k = 0; k < wire; k++) {
                    ring[(uint32_t)(head + k) % ring_sz] = entry[k];
                }
                head = (uint16_t)((head + wire) % ring_sz);
                total_enqueued++;
                added++;
            }
            (void)added;

            /* Транзакционный цикл drain до опустошения кольца */
            int guard = 0;
            while ((tail != head || scenario == 1) && guard++ < 50) {
                if (tail == head) break;
                uint16_t wmsgs = 0;
                bool corrupt = false;
                uint16_t dlen = mc_ram_peek_window(ring, tail, head, win, MC_DUMP_BUFFER_SIZE, &wmsgs, &corrupt);
                CHECK(!corrupt && dlen > 0);
                mc_win_rec_info_t recs[64];
                uint16_t nrecs = mc_core_parse_window_records(win, dlen, wmsgs, recs, 64);
                CHECK(nrecs == wmsgs && nrecs > 0);

                uint8_t outcomes[64];
                memset(outcomes, MC_WIN_OUT_STORE, sizeof(outcomes));
                uint16_t done_store = 0, tot_store = 0;
                uint16_t fail_idx = (scenario == 0 && batch == 0 && guard == 1) ? 1u : 0xFFFFu;
                sim_store_batch_idem(win, recs, nrecs, fail_idx, &done_store, outcomes, &tot_store);

                uint16_t cb = 0, ci = 0;
                mc_core_compute_commit_prefix(recs, nrecs, outcomes, tot_store, done_store, &cb, &ci);
                uint16_t validated_items = 0;
                CHECK(mc_window_validate_commit_bytes(win, dlen, cb, &validated_items) == 0);
                CHECK(validated_items == ci);

                if (scenario == 1 && batch == 0 && guard == 1) {
                    /* Моделируем сброс HP: НЕ коммитим (tail не меняется), RAM-таблица дедупа пуста,
                     * а на диске уже могли остаться записанные record_uid. LP nonce меняется. */
                    nonce_idx++;
                    /* Повторяем окно от неизменного tail: RX_PEEK вернёт ту же порцию */
                    uint8_t win2[MC_DUMP_BUFFER_SIZE];
                    uint16_t wm2 = 0;
                    uint16_t dl2 = mc_ram_peek_window(ring, tail, head, win2, MC_DUMP_BUFFER_SIZE, &wm2, NULL);
                    CHECK(dl2 == dlen && wm2 == wmsgs && memcmp(win2, win, dlen) == 0);
                    /* Повторная обработка той же партии с тем же record_uid (nonce не входит в формулу) */
                    uint16_t done2 = 0, tot2 = 0;
                    sim_store_batch_idem(win2, recs, nrecs, 0xFFFFu, &done2, outcomes, &tot2);
                    CHECK(done2 == tot2);
                    mc_core_compute_commit_prefix(recs, nrecs, outcomes, tot2, done2, &cb, &ci);
                    CHECK(cb == dlen && ci == nrecs);
                } else if (cb == 0) {
                    /* RX_ABORT: курсор не двигается (в этом тесте уберём ошибку, чтобы цикл завершился) */
                    (void)cb;
                }

                /* LP применяет RX_COMMIT: buf_tail двигается ТОЛЬКО на закоммиченные байты по модулю ring_sz */
                tail = (uint16_t)((tail + cb) % ring_sz);
                if (scenario == 1) scenario = 2; /* reset-модель применена один раз */
            }
        }

        /* Дренируем остаток без ошибок */
        int guard = 0;
        while (tail != head && guard++ < 100) {
            uint16_t wmsgs = 0;
            uint16_t dlen = mc_ram_peek_window(ring, tail, head, win, MC_DUMP_BUFFER_SIZE, &wmsgs, NULL);
            if (dlen == 0) break;
            mc_win_rec_info_t recs[64];
            uint16_t nrecs = mc_core_parse_window_records(win, dlen, wmsgs, recs, 64);
            uint8_t outcomes[64];
            memset(outcomes, MC_WIN_OUT_STORE, sizeof(outcomes));
            uint16_t done_store = 0, tot_store = 0;
            sim_store_batch_idem(win, recs, nrecs, 0xFFFFu, &done_store, outcomes, &tot_store);
            uint16_t cb = 0, ci = 0;
            mc_core_compute_commit_prefix(recs, nrecs, outcomes, tot_store, done_store, &cb, &ci);
            CHECK(cb == dlen);
            tail = (uint16_t)((tail + cb) % ring_sz);
        }
        CHECK(tail == head);
        int on_disk = 0;
        check_disk_unique_count(&on_disk);
        CHECK(on_disk == total_enqueued); /* ни потерь, ни дублей даже после reset с новым nonce */
    }

    /* Проверка независимости от buf_msg_count и wrap-around head<tail */
    CHECK(mc_ring_ram_used(10, MC_MSG_BUFFER_SIZE - 10) == 20u);
    CHECK(mc_core_ram_has_data(0, 0) == false);
    CHECK(mc_core_ram_has_data(MC_MSG_BUFFER_SIZE - 5, 100) == true);
    CHECK(mc_core_lp_has_pending(0, 0, MC_MSG_BUFFER_SIZE - 5, 100) == true);
    CHECK(mc_core_lp_has_pending(0, 0, 0, 0) == false);
    CHECK(mc_core_lp_has_pending(1, 0, 0, 0) == true);

    g_suites++;
    printf("PASS test_ring_wrap_window_and_reset_replay\n");
}


static void test_modes_and_retention_policy(void)
{
    /* Конечный автомат режимов 5.3 */
    CHECK(mc_core_mode_transition(MC_CORE_MODE_BOOT, MC_CORE_MEV_BOOT_SERVICE) == MC_CORE_MODE_HEADLESS_MAINT);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_BOOT_SERVICE) == MC_CORE_MODE_HEADLESS_MAINT);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_BOOT, MC_CORE_MEV_BOOT_USER) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_HEADLESS_MAINT, MC_CORE_MEV_SLEEP_BUTTON) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_HEADLESS_MAINT, MC_CORE_MEV_USER_ACTIVITY) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_HEADLESS_MAINT, MC_CORE_MEV_DRAIN_QUIET_OK) == MC_CORE_MODE_QUIESCING_SLEEP);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_DRAIN_QUIET_OK) == MC_CORE_MODE_QUIESCING_SLEEP);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_SLEEP_BUTTON) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_USER_ACTIVITY) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_SLEEP_PREP_FAILED) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_ACTIVE_USER, MC_CORE_MEV_DRAIN_QUIET_OK) == MC_CORE_MODE_ACTIVE_USER);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_ACTIVE_USER, MC_CORE_MEV_SLEEP_BEGIN) == MC_CORE_MODE_QUIESCING_SLEEP);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_SLEEP_BEGIN) == MC_CORE_MODE_QUIESCING_SLEEP);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_HEADLESS_MAINT, MC_CORE_MEV_SLEEP_BEGIN) == MC_CORE_MODE_QUIESCING_SLEEP);
    CHECK(mc_core_mode_transition(MC_CORE_MODE_QUIESCING_SLEEP, MC_CORE_MEV_SLEEP_PREP_FAILED) == MC_CORE_MODE_ACTIVE_USER);

    /* Предикат retention: решение зависит от уровня FRAM и позиций head/tail, а параметра buf_msg_count у функции нет */
    volatile uint8_t buf_msg_count_decoy = 0;
    for (uint8_t bmc = 0; bmc < 3; bmc++) {
        buf_msg_count_decoy = bmc;
        (void)buf_msg_count_decoy;
        CHECK(mc_core_retention_allowed(true, true, 0, 0, 0, 10, 10, false, false) == true);
        CHECK(mc_core_retention_allowed(true, true, 0, 0, 1, 10, 10, false, false) == false); /* fram_pending_drain */
        CHECK(mc_core_retention_allowed(true, true, 0, 2, 0, 10, 10, false, false) == false);  /* FRAM не пуст */
        CHECK(mc_core_retention_allowed(true, true, 0, 0, 0, 20, 10, false, false) == false);  /* RAM head != tail (wrap) */
        CHECK(mc_core_retention_allowed(true, true, 0, 0, 0, 0, 2040, false, false) == false); /* RAM wrap tail */
    }
    CHECK(mc_core_retention_allowed(true, true, 0, 0, 0, 10, 10, true, false) == false);  /* открытое окно */
    CHECK(mc_core_retention_allowed(true, true, 0, 0, 0, 10, 10, false, true) == false);  /* quiescing/sleep */
    CHECK(mc_core_retention_allowed(false, true, 0, 0, 0, 10, 10, false, false) == false); /* экран спит */
    CHECK(mc_core_retention_allowed(true, false, 0, 0, 0, 10, 10, false, false) == false); /* hp не активен */
    CHECK(mc_core_retention_allowed(true, true, 3, 0, 0, 10, 10, false, false) == false);  /* wakeup_reason != NONE */

    /* Этап 6: принудительный сон переводит несданные QUEUED в FAILED(REBOOT_OR_SLEEP), а RADIO/WAIT_ACK не трогает */
    {
        mc_tx_item_t it;
        mc_chat_key_t ck = mc_chat_key_channel(1);
        mc_tx_item_start(&it, ck, "hello", 1700000000u, 55u, true);
        CHECK(mc_tx_item_abort_for_sleep(&it) == MC_TEV_NONE); /* STORE_PENDING ещё не на SD */
        CHECK(mc_tx_item_on_initial_store_done(&it, true, 7u) == MC_TEV_EMIT_STORED);
        CHECK(it.state == MC_TX_ST_QUEUED);
        uint32_t af = mc_tx_item_abort_for_sleep(&it);
        CHECK((af & MC_TEV_STATUS_FLUSH) != 0u && (af & MC_TEV_EMIT_REQ_ERR) != 0u);
        CHECK(it.state == MC_TX_ST_TERMINAL && it.target_status == MC_MSG_STATUS_FAILED && it.reason == MC_MSG_REASON_REBOOT_OR_SLEEP);
        uint8_t st = 0, rsn = 0;
        CHECK(mc_tx_item_next_store_status(&it, &st, &rsn) && st == MC_MSG_STATUS_FAILED && rsn == MC_MSG_REASON_REBOOT_OR_SLEEP);
        uint32_t df = mc_tx_item_on_store_status_done(&it, true, st, 1700000001u);
        CHECK((df & MC_TEV_FREE_READY) != 0u);

        /* RADIO элемент продолжает ждать завершения передачи — abort его не переводит */
        it.used = true; it.state = MC_TX_ST_RADIO; it.target_status = MC_MSG_STATUS_PENDING; it.status_dirty = false;
        CHECK(mc_tx_item_abort_for_sleep(&it) == MC_TEV_NONE);
        CHECK(it.state == MC_TX_ST_RADIO);
    }

    g_suites++;
    printf("PASS test_modes_and_retention_policy\n");
}

int main(void)
{
    for (int i = 0; i < 32; i++) {
        g_self_pub[i] = (uint8_t)(0xA0 + i);
        g_secret[i] = (uint8_t)(0x31 + i * 3);
    }
    (void)g_scope;

    test_dm_happy_ack_and_multipart();
    test_dm_fail_and_watchdog();
    test_dm_no_ack_exact_attempts_and_disabled_retries();
    test_ack_race_with_slow_sent_store_write_and_queued_retry();
    test_commit_prefix_rules();
    test_ring_wrap_window_and_reset_replay();
    test_modes_and_retention_policy();

    printf("ALL MC_CORE_LOGIC HOST TESTS PASSED (%d suites)\n", g_suites);
    return 0;
}
