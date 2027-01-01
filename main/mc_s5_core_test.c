#include "sdkconfig.h"

#if CONFIG_MESHOK_MC_TEST_FAULTS && CONFIG_MESHOK_MC_STAGE5_AUTOTEST

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "nvs.h"

#include "meshcore_client.h"
#include "meshcore_storage.h"
#include "meshcore_manager.h"
#include "meshcore_shared.h"
#include "sleep_manager.h"

#include "mc_s5_core_test.h"
#include "mc_core_service.h"
#include "mc_lp_gateway.h"
#include "mc_repository.h"
#include "mc_protocol.h"
#include "mc_crypto_esp.h"

static const char *TAG = "mc_s5_test";

#define S5_NVS_NS         "mc_s5st5"
#define S5_MAGIC          0x53353032u
#define S5_PER_ROUND      10u
#define S5_T12_CH_NAME    "s5t12"
#define S5_T09_CH_NAME    "s5t09"
#define S5_LAT_CH_NAME    "s5lat"

typedef struct {
    uint32_t magic;
    uint32_t round;       /* 0..24: сколько циклов рестарта уже завершено */
    uint32_t accepted;    /* сколько пакетов LP принял (st==1) суммарно */
    uint32_t misses;      /* число неудачных ожиданий точки (не должно быть) */
    uint32_t done;        /* 1 когда все фазы завершены */
    uint32_t phases_done; /* неребутные фазы уже выполнены (не повторять на финальной загрузке T12) */
    uint32_t pass_sum;
    uint32_t fail_sum;
} s5_nvs_state_t;

static s5_nvs_state_t s_st;
static mc_message_t *s_page_buf = NULL;       /* PSRAM 50 записей */
static mc_contact_t *s_contacts_buf = NULL;   /* PSRAM снимок контактов */
static int s_pass = 0, s_fail = 0;

static void report_s5(const char *name, bool ok, const char *detail)
{
    if (ok) {
        s_pass++;
        ESP_LOGW(TAG, "S5T %-38s PASS %s", name, detail ? detail : "");
    } else {
        s_fail++;
        ESP_LOGE(TAG, "S5T %-38s FAIL %s", name, detail ? detail : "");
    }
}

static void nvs_save_state(void)
{
    nvs_handle_t h;
    if (nvs_open(S5_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "state", &s_st, sizeof(s_st));
    nvs_commit(h);
    nvs_close(h);
}

static void nvs_load_or_reset(bool warm_sw_reset)
{
    memset(&s_st, 0, sizeof(s_st));
    bool loaded = false;
    nvs_handle_t h;
    if (nvs_open(S5_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_st);
        if (nvs_get_blob(h, "state", &s_st, &sz) == ESP_OK && sz == sizeof(s_st) && s_st.magic == S5_MAGIC) {
            loaded = true;
        }
        nvs_close(h);
    }
    if (!loaded || !warm_sw_reset || s_st.done) {
        memset(&s_st, 0, sizeof(s_st));
        s_st.magic = S5_MAGIC;
        nvs_save_state();
    }
}

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

/* Поиск channel по имени -> устойчивый slot (0..7) */
static int find_slot_by_name(const char *name)
{
    for (uint8_t s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
        mc_channel_t ch;
        if (mc_repo_find_channel(s, &ch) && strcmp(ch.name, name) == 0) return (int)s;
    }
    return -1;
}

static int ensure_temp_channel(const char *name, uint8_t psk_first_byte)
{
    int ex = find_slot_by_name(name);
    if (ex >= 0) return ex;
    uint8_t psk[16];
    for (int i = 0; i < 16; i++) psk[i] = (uint8_t)(psk_first_byte + i * 7 + i);
    int free_slot = -1;
    for (uint8_t s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
        mc_channel_t ch;
        if (!mc_repo_find_channel(s, &ch)) { free_slot = (int)s; break; }
    }
    if (free_slot < 0) return -1;
    meshcore_storage_set_channel((uint8_t)free_slot, name, psk, 16);
    int sl = find_slot_by_name(name);
    return sl;
}

static void remove_temp_channel_if_exists(const char *name)
{
    int sl = find_slot_by_name(name);
    if (sl >= 0) {
        meshcore_storage_remove_channel((uint8_t)sl);
    }
}

static bool lp_flush_to_fram(int *flushed_out)
{
    int32_t frc = -1;
    esp_err_t rc = mc_lp_gw_mc_test_sync(0x11, 0, NULL, 0, 10000, NULL, &frc, NULL, NULL);
    if (flushed_out) *flushed_out = (int)frc;
    return (rc == ESP_OK && frc >= 0);
}

static bool lp_inject_one(const uint8_t *pkt, uint8_t len)
{
    uint16_t st = 0;
    esp_err_t rc = mc_lp_gw_mc_test_sync(0x10, 0, pkt, len, 10000, &st, NULL, NULL, NULL);
    return (rc == ESP_OK && st == 1u);
}

/* Считает число сообщений в канале slot и сколько из них имеют text prefix (и проверяет уникальность текстов). */
static int count_channel_msgs_with_prefix(uint8_t slot, const char *text_prefix,
                                          uint32_t *out_total_stored, bool *out_all_unique,
                                          uint8_t *scratch50_msgs)
{
    (void)scratch50_msgs;
    uint32_t total = 0;
    uint32_t matched = 0;
    bool unique = true;

    uint64_t *hashes = (uint64_t *)heap_caps_calloc(512, sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!hashes) return -1;
    int nh = 0;

    for (uint32_t off = 0; ; off += MC_CLIENT_MAX_PAGE_SIZE) {
        uint32_t ts_tot = 0, ts_gen = 0;
        int n = meshcore_storage_query_chat_page_ex(false, NULL, slot, s_page_buf, MC_CLIENT_MAX_PAGE_SIZE,
                                                    off, 0, &ts_tot, &ts_gen, 15000);
        if (n < 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            n = meshcore_storage_query_chat_page_ex(false, NULL, slot, s_page_buf, MC_CLIENT_MAX_PAGE_SIZE,
                                                    off, 0, &ts_tot, &ts_gen, 20000);
        }
        if (n < 0) {
            free(hashes);
            return -1;
        }
        total = ts_tot;
        (void)ts_gen;
        for (int i = 0; i < n; i++) {
            const char *t = s_page_buf[i].text;
            if (text_prefix && strstr(t, text_prefix) == NULL) continue;
            uint64_t h = 1469598103934665603ULL;
            for (const unsigned char *p = (const unsigned char *)t; *p; p++) {
                h ^= (uint64_t)(*p);
                h *= 1099511628211ULL;
            }
            for (int k = 0; k < nh; k++) {
                if (hashes[k] == h) unique = false;
            }
            if (nh < 512) hashes[nh++] = h;
            matched++;
        }
        if ((uint32_t)n < MC_CLIENT_MAX_PAGE_SIZE || off + (uint32_t)n >= total) break;
    }
    free(hashes);
    if (out_total_stored) *out_total_stored = total;
    if (out_all_unique) *out_all_unique = unique;
    return (int)matched;
}

/* ---- T12: циклы рестарта HP в трёх контрольных точках транзакции окна ---- */

static void run_t12_round_or_continue(void)
{
    if ((int)s_st.round >= (int)CONFIG_MESHOK_MC_S5_T12_ROUNDS) return;

    if (s_st.round == 0) {
        remove_temp_channel_if_exists(S5_T12_CH_NAME);
        (void)mc_core_service_drain_full_sync(0);
        /* Очищаем LP очередь сообщений после сохранения в store, чтобы исключить хвосты прошлых прерванных запусков */
        mc_lp_gw_mc_test_sync(0x15, 0, NULL, 0, 10000, NULL, NULL, NULL, NULL);
    }
    int ch_slot = ensure_temp_channel(S5_T12_CH_NAME, 0x31);
    if (ch_slot < 0) {
        ESP_LOGE(TAG, "T12 cannot create temp channel — abort loop cleanly");
        s_st.misses += 10;
        s_st.round = (uint32_t)CONFIG_MESHOK_MC_S5_T12_ROUNDS;
        nvs_save_state();
        return;
    }
    mc_channel_t ch;
    mc_repo_find_channel((uint8_t)ch_slot, &ch);

    /* На время подготовки тестового окна приостанавливаем старт НОВЫХ PEEK в core (только тестовый флаг).
     * Дожидаемся закрытия текущего окна и сбрасываем RAM ring в энергонезависимую FRAM: штатный esp_restart()
     * на этом железе проходит через cold-branch загрузку LP binary, поэтому энергонезависимая переживаемость
     * проверяется на FRAM (а LP RAM-кольцо при перезагрузке бинарника LP очищается аппаратно/загрузчиком). */
    mc_core_service_test_set_rx_hold(true);
    uint64_t hold_w0 = now_ms();
    while (!mc_core_service_test_rx_idle() && (now_ms() - hold_w0) < 20000ULL) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    /* Закрываем возможное открытое окно LP без сдвига курсоров, чтобы flush_ram_to_fram был полным */
    (void)mc_lp_gw_simple_cmd_sync(LP_CMD_RX_ABORT, 0, 3000, NULL);

    /* Инжектируем 10 свежих GRP_TXT записей через LP штатный store_packet и переводим RAM→FRAM */
    char text[96];
    uint32_t inj_ok = 0;
    uint32_t base_tag = (s_st.round * 1000u) + (uint32_t)(mc_lp_gw_get_timestamp() & 0xFFu);
    for (uint32_t i = 0; i < S5_PER_ROUND; i++) {
        snprintf(text, sizeof(text), "S5T12 r%02lu m%lu tag%06lx",
                 (unsigned long)(s_st.round + 1), (unsigned long)i, (unsigned long)((base_tag + i * 37u) & 0xFFFFFFu));
        uint8_t pkt[220];
        int len = meshcore_tx_build_group_text(pkt, sizeof(pkt), &ch, text);
        if (len > 0 && len < 200 && lp_inject_one(pkt, (uint8_t)len)) {
            inj_ok++;
        } else {
            ESP_LOGW(TAG, "T12 inject failed at round=%lu i=%lu", (unsigned long)s_st.round, (unsigned long)i);
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    int flushed = 0;
    bool fl_ok = lp_flush_to_fram(&flushed);
    /* Повторный flush добирает остаток RAM, если первый проход обрезался по чанку/окну */
    for (int fi = 0; fi < 3; fi++) {
        meshcore_shared_t *shf = mc_lp_gw_shared();
        if (shf->buf_head == shf->buf_tail) break;
        int f2 = 0;
        lp_flush_to_fram(&f2);
        flushed += f2;
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    s_st.accepted += inj_ok;
    nvs_save_state();
    ESP_LOGW(TAG, "S5T12_INJECT round=%lu inj_ok=%lu flushed=%d fram_msgs=%u ram_used=%u",
             (unsigned long)(s_st.round + 1), (unsigned long)inj_ok, flushed,
             (unsigned)mc_lp_gw_shared()->fram_msg_count,
             (unsigned)((mc_lp_gw_shared()->buf_head - mc_lp_gw_shared()->buf_tail + MC_MSG_BUFFER_SIZE) % MC_MSG_BUFFER_SIZE));

    int target_pt = (int)(s_st.round % 3u);
    int point_code = (target_pt == 0) ? MC_CORE_TEST_PT_PEEK_COPIED
                    : (target_pt == 1) ? MC_CORE_TEST_PT_STORE_DONE
                                       : MC_CORE_TEST_PT_COMMIT_DONE;

    mc_core_service_test_freeze_at_point(point_code);
    mc_core_service_test_set_rx_hold(false);
    uint64_t t0 = now_ms();
    while (mc_core_service_test_get_reached_point() != point_code && (now_ms() - t0) < 45000ULL) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    int reached = mc_core_service_test_get_reached_point();
    if (reached != point_code) {
        ESP_LOGE(TAG, "S5T12_FAIL_POINT round=%lu expected_pt=%d reached=%d — rebooting to continue",
                 (unsigned long)(s_st.round + 1), point_code, reached);
        mc_core_service_test_disarm_freeze();
        mc_core_service_test_set_rx_hold(false);
        s_st.misses++;
    } else {
        ESP_LOGW(TAG, "S5T12_POINT_REACHED round=%lu pt=%d — esp_restart now",
                 (unsigned long)(s_st.round + 1), point_code);
    }

    s_st.round++;
    nvs_save_state();
    vTaskDelay(pdMS_TO_TICKS(200)); /* слив лога USB-JTAG на открытом fd */
    esp_restart();
}

static void run_t12_final_verify(void)
{
    bool drained_once = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        int n = mc_core_service_drain_full_sync(0);
        if (n >= 0) { drained_once = true; break; }
        ESP_LOGW(TAG, "T12 final drain attempt %d returned %d", attempt, n);
    }

    int slot = find_slot_by_name(S5_T12_CH_NAME);
    uint32_t tot = 0;
    bool uniq = false;
    int matched = -1;
    if (slot >= 0) {
        matched = count_channel_msgs_with_prefix((uint8_t)slot, "S5T12 ", &tot, &uniq, NULL);
    }
    char det[192];
    snprintf(det, sizeof(det), "accepted=%lu stored=%lu matched=%d unique=%d misses=%lu p3=%d",
             (unsigned long)s_st.accepted, (unsigned long)tot, matched, (int)uniq,
             (unsigned long)s_st.misses, (int)drained_once);
    bool ok = drained_once && slot >= 0 && tot == s_st.accepted && matched == (int)s_st.accepted &&
              uniq && s_st.misses == 0 && s_st.accepted > 0;
    report_s5("T12_reboots_3pts_no_loss_no_dup", ok, det);
    remove_temp_channel_if_exists(S5_T12_CH_NAME);
}

/* ---- Неребутные фазы приёмки ---- */

static void find_lars_or_old_contact(uint8_t lars_pk[32], bool *has_lars, uint8_t old_pk[32], char *old_name, size_t old_cap)
{
    *has_lars = false;
    lars_pk[0] = 0;
    old_pk[0] = 0;
    if (old_name && old_cap) old_name[0] = '\0';

    uint16_t tot = 0;
    int n = meshcore_storage_snapshot_contacts(s_contacts_buf, MC_STORE_MAX_CONTACTS, &tot, NULL, 2000);
    if (n < 0) return;
    uint32_t min_seen = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        const mc_contact_t *c = &s_contacts_buf[i];
        if (c->type == MC_CONTACT_CHAT && strcmp(c->name, "LarsonTest") == 0) {
            memcpy(lars_pk, c->pub_key, 32);
            *has_lars = true;
        }
    }
    for (int i = 0; i < n; i++) {
        const mc_contact_t *c = &s_contacts_buf[i];
        if (c->type != MC_CONTACT_CHAT || c->name[0] == '\0') continue;
        if (strncmp(c->name, "Larson", 6) == 0 || strcmp(c->name, "MeshOK") == 0) continue;
        uint8_t nz = 0;
        for (int b = 0; b < 32; b++) nz |= c->pub_key[b];
        if (!nz) continue;
        if (c->last_seen <= min_seen) {
            min_seen = c->last_seen;
            memcpy(old_pk, c->pub_key, 32);
            if (old_name && old_cap) {
                snprintf(old_name, old_cap, "%s", c->name);
            }
        }
    }
}

static int query_find_outgoing_by_text(bool is_dm, const uint8_t *pk, uint8_t ch_slot,
                                       const char *text, uint8_t *out_status, uint8_t *out_reason)
{
    for (int page = 0; page < 3; page++) {
        uint32_t tot = 0, gen = 0;
        int n = meshcore_storage_query_chat_page_ex(is_dm, pk, ch_slot, s_page_buf, 50,
                                                    (uint32_t)(page * 50), 0, &tot, &gen, 15000);
        if (n < 0) return -1;
        for (int i = 0; i < n; i++) {
            if (s_page_buf[i].is_outgoing && strcmp(s_page_buf[i].text, text) == 0) {
                if (out_status) *out_status = s_page_buf[i].status;
                if (out_reason) *out_reason = s_page_buf[i].reason;
                return (int)(s_page_buf[i].seq ? s_page_buf[i].seq : (s_page_buf[i].msg_index + 1u));
            }
        }
    }
    return 0;
}

static void phase_dm_ack_delivered_and_limit(void)
{
    uint8_t lars_pk[32], old_pk[32];
    char old_name[32];
    bool has_lars = false;
    find_lars_or_old_contact(lars_pk, &has_lars, old_pk, old_name, sizeof(old_name));

    if (!has_lars) {
        report_s5("DM_ACK_DELIVERED_from_LarsonTest", false, "LarsonTest not in contacts");
        report_s5("Text_wire_limit_rejected_sync", false, "no channel/contact baseline");
        return;
    }
    mc_contact_t lars_c;
    mc_repo_find_contact(lars_pk, &lars_c);

    mc_client_t *c = NULL;
    mc_client_config_t cfg = { .event_queue_len = 64, .query_timeout_ms = 15000 };
    if (mc_client_open(&c, &cfg) != ESP_OK || !c) {
        report_s5("DM_ACK_DELIVERED_from_LarsonTest", false, "mc_client_open failed");
        return;
    }

    char dm_txt[64];
    snprintf(dm_txt, sizeof(dm_txt), "S5 ACK probe %lu", (unsigned long)(now_ms() & 0xFFFFFFu));

    /* Диагностика побайтового совпадения builder'а v2 с legacy builder на тех же ключах/тексте/timestamp */
    {
        mc_channel_t unused_ch; (void)unused_ch;
        uint8_t legacy_p[220], proto_p[220];
        int llen = -1, prc = -1, eq = 0;
        uint16_t plen = 0;
        uint32_t ts0 = 0;
        for (int att = 0; att < 3; att++) {
            ts0 = mc_lp_gw_get_timestamp();
            llen = meshcore_tx_build_contact_text(legacy_p, sizeof(legacy_p), &lars_c, dm_txt);
            uint32_t ts1 = mc_lp_gw_get_timestamp();
            uint8_t dsec[32], expa[4];
            mc_repo_dm_shared_secret(lars_pk, dsec);
            uint8_t scope_k[16];
            meshcore_storage_get_flood_scope_key(scope_k);
            mc_identity_t idl; memset(&idl, 0, sizeof(idl));
            meshcore_storage_snapshot_identity(&idl);
            prc = mc_proto_build_txt(mc_crypto_esp_ops(), proto_p, sizeof(proto_p), &plen,
                                     lars_pk, idl.pub_key, dsec, dm_txt, ts0, 0, scope_k, expa);
            memset(&idl, 0, sizeof(idl));
            memset(dsec, 0, sizeof(dsec));
            eq = (prc == 0 && llen == (int)plen && memcmp(legacy_p, proto_p, (size_t)(llen > 0 ? llen : 0)) == 0) ? 1 : 0;
            if (eq || ts0 == ts1) break;
        }
        ESP_LOGW(TAG, "S5_DM_CODEC_CMP eq=%d llen=%d plen=%d prc=%d l0=%02X p0=%02X",
                 eq, llen, plen, prc, llen > 0 ? legacy_p[0] : 0, plen > 0 ? proto_p[0] : 0);
        (void)lars_c;
    }
    mc_contact_id_t to;
    memcpy(to.pub_key, lars_pk, 32);
    uint32_t req_id = 0;
    esp_err_t se = mc_client_send_contact_message(c, to, dm_txt, &req_id);

    bool got_stored = false, got_sent = false, got_delivered_ev = false;
    uint32_t seq = 0;
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < 35000ULL && !got_delivered_ev) {
        mc_event_t ev;
        if (!mc_client_poll_event(c, &ev, 200)) continue;
        if (ev.hdr.type == MC_EV_MESSAGE_STORED && ev.u.message_stored.request_id == req_id) {
            got_stored = (ev.u.message_stored.seq > 0);
            seq = ev.u.message_stored.seq;
        } else if (ev.hdr.type == MC_EV_MESSAGE_STATUS_CHANGED && ev.u.message_status.request_id == req_id) {
            if (ev.u.message_status.status == MC_MSG_STATUS_SENT) got_sent = true;
            if (ev.u.message_status.status == MC_MSG_STATUS_DELIVERED) got_delivered_ev = true;
        }
    }

    /* Даём незавершённым попыткам этого DM завершиться, чтобы не переносить хвост в следующие фазы */
    uint64_t w0 = now_ms();
    while (now_ms() - w0 < 30000ULL) {
        mc_core_service_stats_t ts;
        mc_core_service_get_stats(&ts);
        if (ts.active_tx_items == 0) break;
        mc_event_t ev;
        if (mc_client_poll_event(c, &ev, 200) && ev.hdr.type == MC_EV_MESSAGE_STATUS_CHANGED &&
            ev.u.message_status.status == MC_MSG_STATUS_DELIVERED && ev.u.message_status.seq == seq) {
            got_delivered_ev = true;
        }
    }

    uint8_t st = 0, rsn = 0xFF;
    int qseq = query_find_outgoing_by_text(true, lars_pk, 0, dm_txt, &st, &rsn);
    meshcore_shared_t *shd = mc_lp_gw_shared();
    ESP_LOGW(TAG, "S5_DM_STATS lars_pk0=%02X self_pk0=%02X sh_txlen=%u sh_txpkt0=%02X%02X%02X%02X%02X%02X%02X%02X",
             lars_pk[0], shd->self_pub_key[0], (unsigned)shd->tx_len,
             shd->tx_packet[0], shd->tx_packet[1], shd->tx_packet[2], shd->tx_packet[3],
             shd->tx_packet[4], shd->tx_packet[5], shd->tx_packet[6], shd->tx_packet[7]);
    char det[192];
    snprintf(det, sizeof(det), "req=%lu stored=%d sent_ev=%d deliv_ev=%d qseq=%d sd_status=%u sd_reason=%u",
             (unsigned long)req_id, (int)got_stored, (int)got_sent, (int)got_delivered_ev,
             qseq, (unsigned)st, (unsigned)rsn);
    report_s5("DM_ACK_DELIVERED_from_LarsonTest",
              (se == ESP_OK && req_id > 0 && got_stored && got_delivered_ev && qseq > 0 &&
               st == MC_MSG_STATUS_DELIVERED && rsn == 0), det);

    /* Честный лимит текста: 161 байт DM отклоняется синхронно до постановки и без записи на SD */
    char long_dm[MC_CLIENT_MAX_TEXT + 4];
    memset(long_dm, 'A', sizeof(long_dm));
    long_dm[MC_PROTO_MAX_TEXT_LEN] = 'B'; /* ровно 161 байт текста */
    long_dm[MC_PROTO_MAX_TEXT_LEN + 1] = '\0';
    uint32_t bad_req = 12345;
    esp_err_t le = mc_client_send_contact_message(c, to, long_dm, &bad_req);
    uint8_t lst = 0, lrsn = 0;
    int lseq = query_find_outgoing_by_text(true, lars_pk, 0, long_dm, &lst, &lrsn);
    report_s5("Text_wire_limit_rejected_sync", (le == ESP_ERR_INVALID_ARG && bad_req == 0 && lseq == 0), "");

    mc_client_close(c);
}

static void phase_no_ack_finite_attempts(void)
{
    uint8_t lars_pk[32], old_pk[32];
    char old_name[32];
    bool hl = false;
    find_lars_or_old_contact(lars_pk, &hl, old_pk, old_name, sizeof(old_name));
    mc_contact_t ctmp;
    if (!old_pk[0] || !mc_repo_find_contact(old_pk, &ctmp)) {
        report_s5("NO_ACK_finite_4_attempts", false, "no unreachable test contact candidate");
        return;
    }

    mc_client_t *c = NULL;
    mc_client_config_t cfg = { .event_queue_len = 64, .query_timeout_ms = 15000 };
    if (mc_client_open(&c, &cfg) != ESP_OK || !c) {
        report_s5("NO_ACK_finite_4_attempts", false, "mc_client_open failed");
        return;
    }

    for (int wi = 0; wi < 100; wi++) {
        mc_core_service_stats_t ts;
        mc_core_service_get_stats(&ts);
        if (ts.active_tx_items == 0) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    mc_core_service_stats_t st0, st1;
    mc_core_service_get_stats(&st0);
    char txt[64];
    snprintf(txt, sizeof(txt), "S5 NOACK probe %lu", (unsigned long)(now_ms() & 0xFFFFFFu));
    mc_contact_id_t to;
    memcpy(to.pub_key, old_pk, 32);
    uint32_t req_id = 0;
    uint64_t t_start = now_ms();
    esp_err_t se = mc_client_send_contact_message(c, to, txt, &req_id);

    bool got_failed_ev = false;
    uint8_t ev_reason = 0;
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < 45000ULL && !got_failed_ev) {
        mc_event_t ev;
        if (!mc_client_poll_event(c, &ev, 200)) continue;
        if (ev.hdr.type == MC_EV_MESSAGE_STATUS_CHANGED && ev.u.message_status.request_id == req_id &&
            ev.u.message_status.status == MC_MSG_STATUS_FAILED) {
            got_failed_ev = true;
            ev_reason = ev.u.message_status.reason;
        }
    }
    mc_client_close(c);

    /* Ждём ещё 5 с, чтобы доказать отсутствие повторов после финала */
    vTaskDelay(pdMS_TO_TICKS(5000));
    mc_core_service_get_stats(&st1);
    uint32_t attempts_delta = st1.tx_attempts_total - st0.tx_attempts_total;

    uint8_t st = 0, rsn = 0;
    int qseq = query_find_outgoing_by_text(true, old_pk, 0, txt, &st, &rsn);
    char det[192];
    snprintf(det, sizeof(det), "peer='%s' attempts=%lu (expected 4) failed_ev=%d ev_rsn=%u sd_st=%u sd_rsn=%u dur_ms=%lu active_tx=%u",
             old_name, (unsigned long)attempts_delta, (int)got_failed_ev, (unsigned)ev_reason,
             (unsigned)st, (unsigned)rsn, (unsigned long)(now_ms() - t_start), (unsigned)st1.active_tx_items);
    report_s5("NO_ACK_finite_4_attempts",
              (se == ESP_OK && got_failed_ev && ev_reason == MC_MSG_REASON_NO_ACK &&
               st == MC_MSG_STATUS_FAILED && rsn == MC_MSG_REASON_NO_ACK &&
               attempts_delta == MC_PROTO_DM_MAX_ATTEMPTS && qseq > 0 && st1.active_tx_items == 0), det);
}

static void phase_t20_latency_during_tx(void)
{
    remove_temp_channel_if_exists(S5_LAT_CH_NAME);
    int sl = ensure_temp_channel(S5_LAT_CH_NAME, 0x52);
    if (sl < 0) {
        report_s5("T20_core_responsive_during_tx", false, "no temp channel");
        return;
    }
    mc_client_t *c = NULL;
    mc_client_config_t cfg = { .event_queue_len = 64, .query_timeout_ms = 10000 };
    if (mc_client_open(&c, &cfg) != ESP_OK || !c) {
        report_s5("T20_core_responsive_during_tx", false, "mc_client_open failed");
        remove_temp_channel_if_exists(S5_LAT_CH_NAME);
        return;
    }

    mc_core_service_reset_max_gap();
    uint64_t t0 = now_ms();
    int submitted = 0;
    uint32_t max_ram_snap_ms = 0;
    for (int i = 0; i < 4; i++) {
        char txt[64];
        snprintf(txt, sizeof(txt), "S5 T20 msg %d tag%lu", i, (unsigned long)(t0 & 0xFFFFu));
        uint32_t rid = 0;
        if (mc_client_send_channel_message(c, (uint8_t)sl, txt, &rid) == ESP_OK) submitted++;

        uint64_t r0 = now_ms();
        mc_summary_view_t sum;
        mc_client_get_summary(c, &sum);
        uint32_t rms = (uint32_t)(now_ms() - r0);
        if (rms > max_ram_snap_ms) max_ram_snap_ms = rms;

        /* Во время передачи радио опрашиваем клиентские события */
        uint64_t until = now_ms() + 1800ULL;
        while (now_ms() < until) {
            mc_event_t ev;
            mc_client_poll_event(c, &ev, 20);
            mc_client_get_summary(c, &sum);
        }
    }
    uint64_t until = now_ms() + 3000ULL;
    while (now_ms() < until) {
        mc_event_t ev;
        mc_client_poll_event(c, &ev, 20);
    }
    mc_client_close(c);

    mc_core_service_stats_t st;
    mc_core_service_get_stats(&st);
    char det[160];
    snprintf(det, sizeof(det), "submitted=%d max_loop_gap_ms=%lu max_ram_snap_ms=%lu dur_ms=%lu",
             submitted, (unsigned long)st.max_loop_gap_ms, (unsigned long)max_ram_snap_ms,
             (unsigned long)(now_ms() - t0));
    report_s5("T20_core_responsive_during_tx",
              (submitted == 4 && st.max_loop_gap_ms < 250u && max_ram_snap_ms < 50u), det);
    remove_temp_channel_if_exists(S5_LAT_CH_NAME);
}

/* ---- T22/T25 конкуренция mailbox AXP202/RTC и команд LP ---- */

typedef struct {
    volatile bool stop;
    uint32_t axp_calls, axp_err;
    uint32_t rtc_calls, rtc_err;
    uint32_t snap_calls, snap_err;
} mbox_args_t;

static mbox_args_t s_mb_axp, s_mb_rtc, s_mb_snap;

static void worker_axp_loop(void *arg)
{
    mbox_args_t *a = (mbox_args_t *)arg;
    while (!a->stop) {
        uint16_t mv = 0;
        uint8_t reg = 0;
        esp_err_t e1 = meshcore_axp202_get_battery_voltage(&mv);
        esp_err_t e2 = meshcore_axp202_read_register(0x27, &reg);
        a->axp_calls += 2u;
        if (e1 != ESP_OK) a->axp_err++;
        if (e2 != ESP_OK) a->axp_err++;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelete(NULL);
}

static void worker_rtc_loop(void *arg)
{
    mbox_args_t *a = (mbox_args_t *)arg;
    while (!a->stop) {
        time_t ep = 0;
        esp_err_t e1 = meshcore_rtc_read_time(&ep);
        uint8_t r = 0;
        esp_err_t e2 = meshcore_axp202_read_register(0x28, &r);
        a->rtc_calls += 1u;
        a->axp_calls += 1u;
        if (e1 != ESP_OK) a->rtc_err++;
        if (e2 != ESP_OK) a->axp_err++;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelete(NULL);
}

static void worker_snap_loop(void *arg)
{
    mbox_args_t *a = (mbox_args_t *)arg;
    while (!a->stop) {
        mc_lora_config_t lc;
        uint8_t hs = 0, aa = 0;
        bool sa = false;
        bool ok1 = meshcore_get_lora_config_snapshot(&lc);
        bool ok2 = meshcore_storage_snapshot_settings_ram(&hs, &aa, NULL, 0, &sa);
        a->snap_calls += 2u;
        if (!ok1) a->snap_err++;
        if (!ok2) a->snap_err++;
        vTaskDelay(pdMS_TO_TICKS(4));
    }
    vTaskDelete(NULL);
}

static void phase_t22_t25_mailbox_contention(void)
{
    int sl = ensure_temp_channel(S5_LAT_CH_NAME, 0x52);
    memset(&s_mb_axp, 0, sizeof(s_mb_axp));
    memset(&s_mb_rtc, 0, sizeof(s_mb_rtc));
    memset(&s_mb_snap, 0, sizeof(s_mb_snap));

    xTaskCreate(worker_axp_loop, "s5_mb_axp", 4096, &s_mb_axp, 5, NULL);
    xTaskCreate(worker_rtc_loop, "s5_mb_rtc", 4096, &s_mb_rtc, 5, NULL);
    xTaskCreate(worker_snap_loop, "s5_mb_snap", 4096, &s_mb_snap, 5, NULL);

    /* Одновременно инжектируем LP RX окна (трафик PEEK/COMMIT через gateway) и несколько реальных TX команды */
    int injected = 0;
    (void)sl;
    mc_channel_t ch;
    bool have_ch = (sl >= 0 && mc_repo_find_channel((uint8_t)sl, &ch));
    uint64_t t0 = now_ms();
    int step = 0;
    while (now_ms() - t0 < 15000ULL) {
        if (have_ch) {
            char txt[80];
            snprintf(txt, sizeof(txt), "S5 MBOX inj %d", step);
            uint8_t pkt[200];
            int len = meshcore_tx_build_group_text(pkt, sizeof(pkt), &ch, txt);
            if (len > 0 && lp_inject_one(pkt, (uint8_t)len)) injected++;
        }
        step++;
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    s_mb_axp.stop = true;
    s_mb_rtc.stop = true;
    s_mb_snap.stop = true;
    vTaskDelay(pdMS_TO_TICKS(500));

    int left = meshcore_drain_buffer();
    (void)left;
    remove_temp_channel_if_exists(S5_LAT_CH_NAME);

    char det[224];
    snprintf(det, sizeof(det), "axp_calls=%lu axp_err=%lu rtc_calls=%lu rtc_err=%lu snap_calls=%lu snap_err=%lu inj=%d",
             (unsigned long)(s_mb_axp.axp_calls + s_mb_rtc.axp_calls),
             (unsigned long)(s_mb_axp.axp_err + s_mb_rtc.axp_err),
             (unsigned long)s_mb_rtc.rtc_calls, (unsigned long)s_mb_rtc.rtc_err,
             (unsigned long)s_mb_snap.snap_calls, (unsigned long)s_mb_snap.snap_err, injected);
    report_s5("T22_T25_mailbox_no_busy_err", (s_mb_axp.axp_calls > 100u && s_mb_rtc.rtc_calls > 50u &&
              s_mb_snap.snap_calls > 100u && (s_mb_axp.axp_err + s_mb_rtc.axp_err + s_mb_rtc.rtc_err) == 0u &&
              s_mb_snap.snap_err == 0u && injected >= 50), det);
}

static void phase_t09_slow_sd_backlog(void)
{
    remove_temp_channel_if_exists(S5_T09_CH_NAME);
    int sl = ensure_temp_channel(S5_T09_CH_NAME, 0xA1);
    if (sl < 0) {
        report_s5("T09_slow_SD_backlog_lossless", false, "no temp channel");
        return;
    }
    mc_channel_t ch;
    if (!mc_repo_find_channel((uint8_t)sl, &ch)) {
        remove_temp_channel_if_exists(S5_T09_CH_NAME);
        report_s5("T09_slow_SD_backlog_lossless", false, "temp channel lookup failed");
        return;
    }

    /* Убедимся, что LP буферы пусты до старта потока */
    (void)mc_core_service_drain_full_sync(0);

    const int N_INJ = 50;
    meshcore_storage_test_fault_set(0, 0, 200, false); /* 200 мс задержка SD write */
    mc_core_service_reset_max_gap();

    int injected = 0;
    uint64_t t0 = now_ms();
    for (int i = 0; i < N_INJ; i++) {
        char txt[80];
        snprintf(txt, sizeof(txt), "S5T09 m%02d tag%lu", i, (unsigned long)(t0 & 0xFFFFu));
        uint8_t pkt[200];
        int len = meshcore_tx_build_group_text(pkt, sizeof(pkt), &ch, txt);
        if (len > 0 && lp_inject_one(pkt, (uint8_t)len)) injected++;
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    /* Пока SD замедлена: проверяем, что LP копит backlog, UI RAM-снимок быстрый, а mc_core_task не блокируется на SD */
    meshcore_shared_t *sh = mc_lp_gw_shared();
    bool backlog_seen = (sh->fram_msg_count > 0 || sh->buf_head != sh->buf_tail || sh->fram_pending_drain != 0);
    vTaskDelay(pdMS_TO_TICKS(1500));

    mc_client_t *c = NULL;
    mc_client_config_t ccfg = {0};
    uint32_t ui_snap_ms = 99999;
    if (mc_client_open(&c, &ccfg) == ESP_OK && c) {
        uint64_t s0 = now_ms();
        mc_summary_view_t sv;
        mc_client_get_summary(c, &sv);
        ui_snap_ms = (uint32_t)(now_ms() - s0);
        mc_client_close(c);
    }

    /* Даём замедленному store поработать ещё 3 с под нагрузкой */
    vTaskDelay(pdMS_TO_TICKS(3000));
    meshcore_storage_test_fault_set(0, 0, 0, false); /* возвращаем нормальную скорость SD */

    bool p3_ok = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        int r = mc_core_service_drain_full_sync(0);
        if (r >= 0) { p3_ok = true; break; }
    }
    mc_core_service_stats_t st;
    mc_core_service_get_stats(&st);

    vTaskDelay(pdMS_TO_TICKS(300));
    uint32_t tot = 0;
    bool uniq = false;
    int matched = count_channel_msgs_with_prefix((uint8_t)sl, "S5T09 ", &tot, &uniq, NULL);
    bool lp_empty = (sh->fram_msg_count == 0 && !sh->fram_pending_drain && sh->buf_head == sh->buf_tail);

    char det[224];
    snprintf(det, sizeof(det), "inj=%d matched=%d stored=%lu uniq=%d backlog=%d lp_empty=%d ui_snap_ms=%lu max_gap_ms=%lu",
             injected, matched, (unsigned long)tot, (int)uniq, (int)backlog_seen, (int)lp_empty,
             (unsigned long)ui_snap_ms, (unsigned long)st.max_loop_gap_ms);
    report_s5("T09_slow_SD_backlog_lossless",
              (injected >= 30 && matched == injected && tot == (uint32_t)injected && uniq && p3_ok &&
               lp_empty && ui_snap_ms < 50u && st.max_loop_gap_ms < 300u && backlog_seen), det);

    remove_temp_channel_if_exists(S5_T09_CH_NAME);
}

static void run_nonreboot_phases_once(void)
{
    s_pass = 0;
    s_fail = 0;
    ESP_LOGW(TAG, "S5 non-reboot phases start");
    phase_dm_ack_delivered_and_limit();
    phase_no_ack_finite_attempts();
    phase_t20_latency_during_tx();
    phase_t22_t25_mailbox_contention();
    phase_t09_slow_sd_backlog();

    s_st.pass_sum += (uint32_t)s_pass;
    s_st.fail_sum += (uint32_t)s_fail;
    s_st.phases_done = 1;
    nvs_save_state();
    ESP_LOGW(TAG, "S5 non-reboot phases done: pass_sum=%lu fail_sum=%lu",
             (unsigned long)s_st.pass_sum, (unsigned long)s_st.fail_sum);
}

static void s5_test_task(void *arg)
{
    (void)arg;
    sleep_set_auto_timeout(0);
    if (esp_reset_reason() == ESP_RST_SW) vTaskDelay(pdMS_TO_TICKS(1000));
    else vTaskDelay(pdMS_TO_TICKS(8000)); /* время для открытия HP serial хостом после app-flash */

    int waits = 0;
    while ((!mc_core_service_is_running() || !meshcore_storage_is_inited()) && waits < 200) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waits++;
    }
    waits = 0;
    while (!mc_lp_gw_shared()->lp_initialized && waits < 80) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waits++;
    }

    bool warm_sw = (esp_reset_reason() == ESP_RST_SW);
    nvs_load_or_reset(warm_sw);

    s_page_buf = (mc_message_t *)heap_caps_calloc(MC_CLIENT_MAX_PAGE_SIZE, sizeof(mc_message_t),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_contacts_buf = (mc_contact_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_contact_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!s_st.phases_done) {
        run_nonreboot_phases_once();
    }

    const int rounds_lim = (int)CONFIG_MESHOK_MC_S5_T12_ROUNDS;
    if (rounds_lim <= 0) {
        s_st.done = 1;
        nvs_save_state();
        ESP_LOGW(TAG, "S5_SUMMARY pass=%d fail=%d", s_pass, s_fail);
        ESP_LOGW(TAG, "S5_DONE");
        vTaskDelete(NULL);
        return;
    }
    if ((int)s_st.round < rounds_lim) {
        ESP_LOGW(TAG, "S5 T12 loop boot: next round=%lu warm_sw=%d", (unsigned long)s_st.round, (int)warm_sw);
        run_t12_round_or_continue();
        vTaskDelete(NULL);
        return;
    }

    /* Финальная загрузка после 24 рестартов: сверка T12 и общая сводка */
    s_pass = (int)s_st.pass_sum;
    s_fail = (int)s_st.fail_sum;
    run_t12_final_verify();
    s_st.done = 1;
    nvs_save_state();
    ESP_LOGW(TAG, "S5_SUMMARY pass=%d fail=%d", s_pass, s_fail);
    ESP_LOGW(TAG, "S5_DONE");
    vTaskDelete(NULL);
}

void mc_s5_core_test_start(void)
{
    xTaskCreate(s5_test_task, "mc_s5_test", 16384, NULL, 4, NULL);
}

#endif /* CONFIG_MESHOK_MC_TEST_FAULTS && CONFIG_MESHOK_MC_STAGE5_AUTOTEST */
