/*
 * Этап 6 — on-target тестовые сценарии (только в тестовых сборках; в релизе все Kconfig флаги ниже = n):
 *  - MESHOK_MC_STAGE6_LP_FAULT_TEST: залипание команды LP и восстановление watchdog без перезагрузки HP.
 *  - MESHOK_MC_STAGE6_AUTOTEST: обработчик FTDI кодов 7/8 (персистентная ошибка записи SD через NVS,
 *    переживает deep sleep HP) и аудит истории канала s6gate на холодном старте HP.
 *  - MESHOK_MC_STAGE6_P3_STRESS_TEST: одна P3-сессия дренажа с замедленной SD >20 с и >200 окнами
 *    (пакеты подаются конкурентно через штатный LP store_packet, HP всё время бодрствует).
 */

#include "sdkconfig.h"

#if CONFIG_MESHOK_MC_STAGE6_LP_FAULT_TEST || CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "nvs.h"

#include "meshcore_shared.h"
#include "meshcore_manager.h"
#include "meshcore_storage.h"
#include "meshcore/mc_lp_gateway.h"
#include "meshcore/mc_sleep_coordinator.h"

static __attribute__((unused)) uint32_t now_ms_u32(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}
#endif

#if CONFIG_MESHOK_MC_STAGE6_LP_FAULT_TEST || CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
#include "meshcore/mc_repository.h"
#include "meshcore/mc_protocol.h"
#include "meshcore/mc_crypto_esp.h"
#include "meshcore_types.h"

#define S6_GATE_NAME  "s6gate"
#define S6_NVS_NS     "mc_s6t"
#define S6_NVS_SD_FAIL "sd_fail"

static const char *TAG6 = "s6_test";

static void s6_gate_psk16(uint8_t out[16])
{
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(0x3B + i * 5);
}

static int s6_find_channel_index_by_name(const char *name)
{
    for (uint8_t s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
        mc_channel_t ch;
        if (mc_repo_find_channel(s, &ch) && strcmp(ch.name, name) == 0) return (int)ch.index;
    }
    return -1;
}

static int s6_ensure_gate_channel(void)
{
    uint8_t psk16[16];
    s6_gate_psk16(psk16);
    int idx = s6_find_channel_index_by_name(S6_GATE_NAME);
    if (idx >= 0) {
        meshcore_storage_set_channel((uint8_t)idx, S6_GATE_NAME, psk16, 16);
        return idx;
    }
    int free_slot = -1;
    for (int s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
        mc_channel_t ch;
        if (!mc_repo_find_channel((uint8_t)s, &ch)) { free_slot = s; break; }
    }
    if (free_slot < 0) return -1;
    meshcore_storage_set_channel((uint8_t)free_slot, S6_GATE_NAME, psk16, 16);
    return s6_find_channel_index_by_name(S6_GATE_NAME);
}

/* Подсчёт сообщений с prefix и их точной уникальности по числовому seq сразу после prefix.
 * Текст формата "<sender>: <prefix><seq> ..." — strstr находит "<prefix>", далее strtoul(seq). */
static bool s6_audit_channel_prefix(const char *name, const char *prefix, uint32_t seq_space,
                                    int *out_matched, uint32_t *out_unique, uint32_t *out_max_seq,
                                    uint32_t *out_total_stored)
{
    int slot = s6_find_channel_index_by_name(name);
    if (slot < 0) return false;
    size_t bm_bytes = (seq_space + 7u) / 8u;
    uint8_t *bm = (uint8_t *)heap_caps_calloc(1, bm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bm) return false;
    mc_message_t *page = (mc_message_t *)heap_caps_malloc(sizeof(mc_message_t) * MC_CLIENT_MAX_PAGE_SIZE,
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!page) { heap_caps_free(bm); return false; }

    int matched = 0;
    uint32_t unique = 0, max_seq = 0, total_stored = 0;
    bool ok = true;

    for (uint32_t off = 0; ; off += MC_CLIENT_MAX_PAGE_SIZE) {
        uint32_t ts_tot = 0, ts_gen = 0;
        int n = meshcore_storage_query_chat_page_ex(false, NULL, (uint8_t)slot, page,
                                                    MC_CLIENT_MAX_PAGE_SIZE, off, 0,
                                                    &ts_tot, &ts_gen, 20000);
        if (n < 0) { ok = false; break; }
        total_stored = ts_tot;
        for (int i = 0; i < n; i++) {
            const char *p = strstr(page[i].text, prefix);
            if (!p) continue;
            p += strlen(prefix);
            uint32_t seq = 0;
            while (*p >= '0' && *p <= '9') { seq = seq * 10u + (uint32_t)(*p - '0'); p++; }
            matched++;
            if (seq < seq_space) {
                uint8_t mask = (uint8_t)(1u << (seq & 7u));
                uint8_t *cell = &bm[seq >> 3];
                if (!(*cell & mask)) { *cell |= mask; unique++; }
            }
            if (seq > max_seq) max_seq = seq;
        }
        if ((uint32_t)n == 0 || off + (uint32_t)n >= ts_tot) break;
    }

    heap_caps_free(page);
    heap_caps_free(bm);
    if (!ok) return false;
    if (out_matched) *out_matched = matched;
    if (out_unique) *out_unique = unique;
    if (out_max_seq) *out_max_seq = max_seq;
    if (out_total_stored) *out_total_stored = total_stored;
    return true;
}
#endif


#if CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
#include "sleep_manager.h"
#include "meshcore/mc_core_service.h"
#include "meshcore_client.h"

/* Ненагрузочная пользовательская активность для гейта 100 циклов сна/бодрствования:
 * опрос батареи/RTC через mailbox gateway, чтение страниц чата на store, RAM-настройки и не чаще
 * одного DM в 120 с к LarsonTest (суммарно доли процента эфирного времени за весь прогон).
 * Не работает вне ACTIVE_USER с активным экраном и повторно проверяет фазу после каждого блокирующего вызова. */
static bool s6_gate_ui_active_now(void)
{
    return (mc_core_service_get_mode() == MC_CORE_MODE_ACTIVE_USER) &&
           sleep_manager_is_screen_awake() && meshcore_storage_sd_is_mounted() &&
           (mc_lp_gw_shared()->hp_core_active != 0);
}

static void s6_gate_user_activity_task(void *arg)
{
    (void)arg;
    mc_client_t *cli = NULL;
    mc_client_config_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    uint8_t *page_mem = (uint8_t *)heap_caps_malloc(sizeof(mc_message_t) * 16u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mc_message_t *page = (mc_message_t *)page_mem;
    static uint8_t s_larson_pk[32];
    static bool s_larson_tried = false, s_larson_found = false;
    uint32_t last_dm_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    uint32_t step = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2500));
        if (!s6_gate_ui_active_now()) continue;

        step++;
        uint16_t mv = 0;
        (void)meshcore_axp202_get_battery_voltage(&mv);
        if (!s6_gate_ui_active_now()) continue;

        if (step % 2u == 0u) {
            time_t epoch = 0;
            (void)meshcore_rtc_read_time(&epoch);
        }
        if (!s6_gate_ui_active_now()) continue;

        if (page && step % 3u == 0u) {
            int slot = s6_find_channel_index_by_name(S6_GATE_NAME);
            if (slot >= 0) {
                uint32_t tot = 0, gen = 0;
                (void)meshcore_storage_query_chat_page_ex(false, NULL, (uint8_t)slot, page, 16, 0, 0,
                                                          &tot, &gen, 3000);
            }
        }

        if (!s6_gate_ui_active_now()) continue;
        if (step % 4u == 0u) {
            int slot = s6_find_channel_index_by_name(S6_GATE_NAME);
            mc_channel_t ch;
            if (slot >= 0 && mc_repo_find_channel((uint8_t)slot, &ch)) {
                /* RAM-only сеттер с тем же значением retention: путь настроек без изменения поведения */
                meshcore_storage_set_channel_retention_ram(ch.index, ch.retention_sec);
            }
        }

        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        if ((now_ms - last_dm_ms) >= 120000u) {
            last_dm_ms = now_ms;
            if (!s_larson_tried) {
                s_larson_tried = true;
                mc_contact_t *snap = (mc_contact_t *)heap_caps_malloc(sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS,
                                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (snap) {
                    uint16_t tot = 0, cnt = 0;
                    int n = meshcore_storage_snapshot_contacts(snap, MC_STORE_MAX_CONTACTS, &tot, NULL, 3000);
                    if (n < 0) n = 0;
                    cnt = (uint16_t)(n > tot ? tot : n);
                    for (uint16_t i = 0; i < cnt && i < MC_STORE_MAX_CONTACTS; i++) {
                        if (strcmp(snap[i].name, "LarsonTest") == 0) {
                            memcpy(s_larson_pk, snap[i].pub_key, 32);
                            s_larson_found = true;
                            break;
                        }
                    }
                    heap_caps_free(snap);
                }
            }
            if (s_larson_found && s6_gate_ui_active_now()) {
                if (!cli) (void)mc_client_open(&cli, &ccfg);
                if (cli) {
                    mc_contact_id_t to;
                    memcpy(to.pub_key, s_larson_pk, 32);
                    char txt[48];
                    snprintf(txt, sizeof(txt), "S6 gate test %lu", (unsigned long)(now_ms / 1000u));
                    uint32_t req_id = 0;
                    esp_err_t serr = mc_client_send_contact_message(cli, to, txt, &req_id);
                    ESP_LOGI(TAG6, "S6_ACT_DM submit err=%d req=%lu", (int)serr, (unsigned long)req_id);
                }
            }
        }
    }
}
#endif

/* ---- Общий nvs флаг sd_fail (для AUTOTEST) ---- */
#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST
static uint8_t s6_nvs_get_sd_fail(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(S6_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, S6_NVS_SD_FAIL, &v);
        nvs_close(h);
    }
    return v;
}

static void s6_nvs_set_sd_fail(uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(S6_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, S6_NVS_SD_FAIL, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void s6_apply_sd_fault_state(bool enable)
{
    meshcore_storage_test_set_persistent_write_fault(enable);
    ESP_LOGW(TAG6, "S6_SD_FAULT state -> %s (write/fflush/rename %s)", enable ? "ARMED" : "CLEARED",
             enable ? "fail every call" : "normal");
}

static void s6_ctrl_poll_task(void *arg)
{
    (void)arg;
    meshcore_shared_t *sh = mc_lp_gw_shared();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        uint32_t req = __atomic_load_n(&sh->s6_diag[8], __ATOMIC_ACQUIRE);
        if (req == 1u) {
            __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
            s6_nvs_set_sd_fail(1);
            s6_apply_sd_fault_state(true);
        } else if (req == 2u) {
            __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
            s6_nvs_set_sd_fail(0);
            s6_apply_sd_fault_state(false);
        } else if (req == 3u) {
            __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
            mc_sleep_p4_note_success();
        }
    }
}

#endif

#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
static void s6_cold_boot_audit_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(35000)); /* ждём полного старта storage/UI после холодного сброса */
    int matched = 0;
    uint32_t unique = 0, max_seq = 0, tot = 0;
    #if CONFIG_MESHOK_MC_STAGE6_AUTOTEST
    bool ok = s6_audit_channel_prefix(S6_GATE_NAME, "S6P4 ", 131072u, &matched, &unique, &max_seq, &tot);
#else
    bool ok = s6_audit_channel_prefix(S6_GATE_NAME, "S6C ", 131072u, &matched, &unique, &max_seq, &tot);
#endif
    ESP_LOGI(TAG6, "S6_STORE_AUDIT_JSON {\"ok\":%d,\"matched\":%d,\"unique\":%lu,\"duplicates\":%d,"
             "\"max_seq\":%lu,\"slot_total_stored\":%lu}",
             (int)ok, matched, (unsigned long)unique, matched - (int)unique,
             (unsigned long)max_seq, (unsigned long)tot);
    vTaskDelete(NULL);
}
#endif

#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
void mc_s6_stage6_autotest_boot_hook(void)
{
    static bool s_hook_done = false;
    if (s_hook_done) return;
    s_hook_done = true;

    if (meshcore_storage_sd_is_mounted()) {
        s6_ensure_gate_channel();
    }

#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST
    meshcore_shared_t *sh = mc_lp_gw_shared();
    uint32_t req = __atomic_load_n(&sh->s6_diag[8], __ATOMIC_ACQUIRE);
    if (req == 2u) {
        __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
        s6_nvs_set_sd_fail(0);
    } else if (req == 1u) {
        __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
        s6_nvs_set_sd_fail(1);
    } else if (req == 3u) {
        __atomic_store_n(&sh->s6_diag[8], 0u, __ATOMIC_RELEASE);
        mc_sleep_p4_note_success();
    }
    if (s6_nvs_get_sd_fail()) {
        s6_apply_sd_fault_state(true);
        ESP_LOGW(TAG6, "S6_SD_FAULT re-armed from NVS after HP restart");
    }
    xTaskCreate(s6_ctrl_poll_task, "s6_ctrl", 4096, NULL, 3, NULL);
#endif
#if CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
    xTaskCreate(s6_gate_user_activity_task, "s6_act", 6144, NULL, 3, NULL);
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
#pragma GCC diagnostic pop
#if !CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST
    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        xTaskCreate(s6_cold_boot_audit_task, "s6_audit", 8192, NULL, 3, NULL);
    }
#endif
}
#endif

/* ---- LP watchdog fault test ---- */
#if CONFIG_MESHOK_MC_STAGE6_LP_FAULT_TEST
static const char *TAG = "s6_lp_fault";

static void s6_lp_fault_test_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));

    meshcore_shared_t *sh = mc_lp_gw_shared();
    uint32_t boots0 = sh->s6_diag[S6D_HP_BOOTS];
    uint32_t rec0 = sh->s6_diag[S6D_LP_RECOVERIES];
    uint32_t nonce0 = sh->lp_session_nonce;
    uint32_t fram0 = sh->fram_msg_count;

    ESP_LOGW(TAG, "S6_LP_FAULT_INJECT: command <- LP_CMD_RX_PEEK without SW IRQ (rec0=%lu)",
             (unsigned long)rec0);
    uint32_t t_start_ms = now_ms_u32();
    mc_lp_gw_test_inject_stuck_cmd(LP_CMD_RX_PEEK);

    bool recovered = false;
    uint32_t rec_ms = 0;
    for (int i = 0; i < 120; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (sh->s6_diag[S6D_LP_RECOVERIES] > rec0) {
            recovered = true;
            rec_ms = now_ms_u32() - t_start_ms;
            break;
        }
    }

    bool lp_answered = false;
    for (int j = 0; j < 40; j++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (sh->command == LP_CMD_NONE && sh->lp_initialized && sh->lp_tx_step == 0) {
            if (mc_lp_gw_simple_cmd_sync(LP_CMD_RX_ABORT, 0, 2000, NULL) == ESP_OK) {
                lp_answered = true;
                break;
            }
        }
    }
    vTaskDelay(pdMS_TO_TICKS(2000));

    uint8_t pkt[255];
    int plen = meshcore_tx_build_advert(pkt, (int)sizeof(pkt));
    esp_err_t tx_rc = (plen > 0) ? mc_lp_gw_tx_sync(pkt, (uint8_t)(plen > 255 ? 255 : plen), 8000) : ESP_ERR_INVALID_SIZE;
    uint8_t tx_res_after = sh->tx_result;
    esp_err_t cmd2_rc = mc_lp_gw_simple_cmd_sync(LP_CMD_RX_ABORT, 0, 3000, NULL);

    bool hp_same_boot = (sh->s6_diag[S6D_HP_BOOTS] == boots0);
    bool nonce_same = (sh->lp_session_nonce == nonce0);
    bool cmd_idle = (sh->command == LP_CMD_NONE);
    mc_lora_config_t lc;
    bool lc_ok = meshcore_get_lora_config_snapshot(&lc) && lc.frequency_hz > 800000000u;

    bool ok = recovered && rec_ms >= 18000u && hp_same_boot && nonce_same && cmd_idle && lp_answered &&
              (tx_rc == ESP_OK) && (cmd2_rc == ESP_OK) && lc_ok;
    ESP_LOGI(TAG, "S6_LP_FAULT_TEST_JSON {\"ok\":%d,\"recovered\":%d,\"rec_delay_ms\":%lu,\"lp_answered\":%d,\"hp_boots_same\":%d,"
             "\"nonce_same\":%d,\"cmd_idle\":%d,\"tx_after_recovery\":%d,\"tx_rc\":%d,\"tx_result\":%u,"
             "\"lora_cfg_ok\":%d,\"cmd2_ok\":%d,\"fram_count_before\":%lu,\"fram_count_after\":%u,"
             "\"lp_recoveries\":%lu}",
             (int)ok, (int)recovered, (unsigned long)rec_ms, (int)lp_answered, (int)hp_same_boot, (int)nonce_same, (int)cmd_idle,
             (int)(tx_rc == ESP_OK), (int)tx_rc, (unsigned)tx_res_after, (int)lc_ok, (int)(cmd2_rc == ESP_OK),
             (unsigned long)fram0, (unsigned)sh->fram_msg_count, (unsigned long)sh->s6_diag[S6D_LP_RECOVERIES]);
    vTaskDelete(NULL);
}

void mc_s6_lp_fault_test_start(void)
{
    xTaskCreate(s6_lp_fault_test_task, "s6_lp_fault", 6144, NULL, 4, NULL);
}
#endif

/* ---- P3 stress: >20 с slow SD и >200 окон за одну P3-сессию ---- */
#if CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST
#include "meshcore/mc_core_service.h"

static volatile bool s_p3_feed_stop = false;
static volatile bool s_p3_feeder_done = false;
static volatile uint32_t s_p3_injected_ok = 0;
static uint32_t s_p3_seq = 0;
static uint32_t s_p3_base_windows = 0;

static void s6_p3_feeder_task(void *arg)
{
    (void)arg;
    uint64_t t_start = (uint64_t)(esp_timer_get_time() / 1000ULL);
    uint32_t attempts = 0;

    uint8_t psk32[32];
    memset(psk32, 0, sizeof(psk32));
    s6_gate_psk16(psk32);
    uint8_t chan_hash = 0;
    for (uint8_t s = 0; s < MC_STORE_MAX_CHANNELS; s++) {
        mc_channel_t ch;
        if (mc_repo_find_channel(s, &ch) && strcmp(ch.name, S6_GATE_NAME) == 0) { chan_hash = ch.hash; break; }
    }
    static const uint8_t zero_scope[16] = {0};

    while (!s_p3_feed_stop) {
        mc_core_service_stats_t st;
        mc_core_service_get_stats(&st);
        if ((st.rx_commits_ok - s_p3_base_windows) >= 216u) break;
        if (++attempts > 30000u) break;
        if (((uint64_t)(esp_timer_get_time() / 1000ULL) - t_start) > 420000ULL) break;

        char text[156];
        int seq = (int)s_p3_seq;
        snprintf(text, sizeof(text), "S6P %05u 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                 (unsigned)seq);
        text[sizeof(text) - 1] = '\0';

        uint8_t pkt[200];
        uint16_t plen = 0;
        int prc = mc_proto_build_grp(mc_crypto_esp_ops(), pkt, sizeof(pkt), &plen, chan_hash, psk32,
                                     "S6P", text, mc_lp_gw_get_timestamp(), 1, zero_scope, true);
        if (prc != MC_PROTO_OK || plen == 0 || plen > 200u) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        uint16_t st16 = 0;
        esp_err_t rc = mc_lp_gw_mc_test_sync(0x10, 0, pkt, plen, 5000, &st16, NULL, NULL, NULL);
        if (rc == ESP_OK && st16 == 1u) {
            s_p3_seq++; /* номер выдаём только принятому LP пакету — принятые seq идут подряд 0..N-1 */
            __atomic_add_fetch(&s_p3_injected_ok, 1u, __ATOMIC_RELAXED);
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vTaskDelay(pdMS_TO_TICKS(3));
    }

    __atomic_store_n(&s_p3_feeder_done, true, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}

static void s6_p3_stress_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(25000));

    int old_slot = s6_find_channel_index_by_name(S6_GATE_NAME);
    if (old_slot >= 0) {
        meshcore_storage_remove_channel((uint8_t)old_slot);
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    int slot = s6_ensure_gate_channel();
    if (slot < 0) {
        ESP_LOGI(TAG6, "S6_P3_STRESS_JSON {\"ok\":0,\"err\":\"no_channel\"}");
        vTaskDelete(NULL);
        return;
    }

    /* Дождаться отсутствия активного окна перед стартом и начать с чистых курсоров LP */
    (void)mc_core_service_drain_full_sync(0);
    mc_core_service_stats_t st0;
    mc_core_service_get_stats(&st0);
    s_p3_base_windows = st0.rx_commits_ok;
    meshcore_shared_t *sh = mc_lp_gw_shared();
    uint32_t hp_boots0 = sh->s6_diag[S6D_HP_BOOTS];

    /* Замедляем каждую операцию write и rename на storage_task на 15 мс (fault injection) */
    meshcore_storage_test_fault_set(0, 0, 15, false);
    mc_core_service_reset_max_gap();

    uint32_t t0 = now_ms_u32();
    s_p3_feed_stop = false;
    s_p3_feeder_done = false;
    s_p3_injected_ok = 0;
    s_p3_seq = 0;
    xTaskCreate(s6_p3_feeder_task, "s6_p3_feed", 6144, NULL, 5, NULL);

    /* Одна единая P3-сессия дренажа — timeout_ms=0 (без общего лимита времени и числа окон) */
    int drained = mc_core_service_drain_full_sync(0);
    uint32_t elapsed_ms = now_ms_u32() - t0;

    s_p3_feed_stop = true;
    for (int i = 0; i < 100 && !__atomic_load_n(&s_p3_feeder_done, __ATOMIC_ACQUIRE); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    meshcore_storage_test_fault_set(0, 0, 0, false); /* возвращаем нормальную скорость SD */
    mc_core_service_get_stats(&st0); /* st0 переиспользуем для after-статистики ниже */
    mc_core_service_stats_t st_after;
    mc_core_service_get_stats(&st_after);
    uint32_t win_delta = st_after.rx_commits_ok - s_p3_base_windows;

    vTaskDelay(pdMS_TO_TICKS(500));
    int matched = 0;
    uint32_t unique = 0, max_seq = 0, slot_total = 0;
    bool audit_ok = s6_audit_channel_prefix(S6_GATE_NAME, "S6P ", 65536u, &matched, &unique, &max_seq, &slot_total);

    uint32_t injected = __atomic_load_n(&s_p3_injected_ok, __ATOMIC_RELAXED);
    bool lp_empty = (sh->fram_msg_count == 0 && !sh->fram_pending_drain && sh->buf_tail == sh->buf_head);
    bool hp_same_boot = (sh->s6_diag[S6D_HP_BOOTS] == hp_boots0);

    meshcore_storage_remove_channel((uint8_t)slot);

    bool ok = (drained >= 0) && (elapsed_ms > 20000u) && (win_delta > 200u) &&
              audit_ok && (matched == (int)injected) && ((int)unique == (int)injected) &&
              (max_seq + 1u == injected) && (slot_total == (uint32_t)injected) &&
              lp_empty && hp_same_boot;

    ESP_LOGI(TAG6, "S6_P3_STRESS_JSON {\"ok\":%d,\"drain_ret\":%d,\"elapsed_ms\":%lu,\"windows_committed\":%lu,"
             "\"injected_ok\":%lu,\"matched_on_sd\":%d,\"unique_on_sd\":%lu,\"max_seq\":%lu,"
             "\"slot_total_on_sd\":%lu,\"lp_empty\":%d,\"hp_boots_same\":%d,\"max_loop_gap_ms\":%lu}",
             (int)ok, drained, (unsigned long)elapsed_ms, (unsigned long)win_delta,
             (unsigned long)injected, matched, (unsigned long)unique, (unsigned long)max_seq,
             (unsigned long)slot_total, (int)lp_empty, (int)hp_same_boot,
             (unsigned long)st_after.max_loop_gap_ms);
    vTaskDelete(NULL);
}
#endif

#if CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST
void mc_s6_p3_stress_test_start(void)
{
    xTaskCreate(s6_p3_stress_task, "s6_p3_stress", 8192, NULL, 4, NULL);
}
#endif
