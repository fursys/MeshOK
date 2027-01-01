#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_memory_utils.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "bsp_board_extra.h"

#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "driver/gpio.h"
#include "ulp_lp_core.h"
#include "sleep_manager.h"
#include "meshcore_manager.h"
#include "meshcore/mc_lp_gateway.h"
#include "meshcore/mc_core_service.h"
#include "meshcore/mc_sleep_coordinator.h"
#include <time.h>
#include "meshcore_storage.h"
#include "mc_sd_backup.h"
#include "mc_diag.h"
#include "mc_ui_selftest.h"
#include "mc_s4_store_test.h"
#include "freertos/task.h"
#include "../components/apps/setting/app_sntp.h"

#include "esp_brookesia.hpp"
#include "stylesheets_480_800/stylesheet.h"
#include "app_examples/phone/squareline/src/phone_app_squareline.hpp"
#include "apps.h"
#include "../pins_config.h"

static const char *TAG = "main";

extern "C" uint8_t ulp_meshcore_shared[];
#if CONFIG_MESHOK_MC_STAGE6_SD_TEST
extern "C" void mc_s6_sd_cycle_test_run(void);
#endif
#if CONFIG_MESHOK_MC_STAGE6_LP_FAULT_TEST
extern "C" void mc_s6_lp_fault_test_start(void);
#endif
#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
extern "C" void mc_s6_stage6_autotest_boot_hook(void);
#endif
#if CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST
extern "C" void mc_s6_p3_stress_test_start(void);
#endif

/* Boot-снимок причин пробуждения и уровней буферов LP — снимается ДО установки hp_core_active=1
 * и ДО любой очистки wakeup_reason (R9/P1). */
typedef struct {
    esp_sleep_wakeup_cause_t esp_cause;
    uint8_t shared_wakeup_reason;
    uint8_t sleep_button_pending;
    uint32_t lp_session_nonce;
    uint16_t fram_msg_count;
    uint8_t fram_pending_drain;
    uint16_t buf_head;
    uint16_t buf_tail;
    uint8_t pending_ecdh_count;
    uint8_t lp_initialized;
} mc_boot_snapshot_t;

static mc_boot_snapshot_t s_boot;
static bool s_ui_started_once = false;
static ESP_Brookesia_Phone *s_phone = nullptr;

static void capture_boot_snapshot(mc_boot_snapshot_t *out, esp_sleep_wakeup_cause_t cause)
{
    const volatile meshcore_shared_t *sh =
        reinterpret_cast<const volatile meshcore_shared_t *>(&ulp_meshcore_shared);
    memset(&s_boot, 0, sizeof(s_boot));
    s_boot.esp_cause = cause;
    s_boot.shared_wakeup_reason = sh->wakeup_reason;
    s_boot.sleep_button_pending = sh->sleep_button_pending;
    s_boot.lp_session_nonce = sh->lp_session_nonce;
    s_boot.fram_msg_count = sh->fram_msg_count;
    s_boot.fram_pending_drain = sh->fram_pending_drain;
    s_boot.buf_head = sh->buf_head;
    s_boot.buf_tail = sh->buf_tail;
    s_boot.pending_ecdh_count = sh->pending_ecdh_count;
    s_boot.lp_initialized = sh->lp_initialized;
    if (out) *out = s_boot;
}

static int32_t restore_tz_from_nvs_early(void)
{
    int32_t tz_off = 10800; /* default MSK UTC+3 */
    app_tz_restore_from_nvs(&tz_off);
    int tz_hours = tz_off / 3600;
    char tz_str[16];
    if (tz_hours >= 0) {
        snprintf(tz_str, sizeof(tz_str), "UTC-%d", tz_hours);
    } else {
        snprintf(tz_str, sizeof(tz_str), "UTC+%d", -tz_hours);
    }
    setenv("TZ", tz_str, 1);
    tzset();
    return tz_off;
}

static void restore_system_time_from_rtc(void)
{
    time_t rtc_epoch = 0;
    if (meshcore_rtc_read_time(&rtc_epoch) == ESP_OK) {
        struct timeval tv = { .tv_sec = rtc_epoch, .tv_usec = 0 };
        if (settimeofday(&tv, NULL) == 0) {
            struct tm tmv;
            localtime_r(&rtc_epoch, &tmv);
            char buf[64];
            strftime(buf, sizeof(buf), "%c", &tmv);
            ESP_LOGI(TAG, "DS3231M RTC read on boot: %s (epoch=%ld)", buf, (long)rtc_epoch);
        } else {
            ESP_LOGW(TAG, "DS3231M RTC read: failed to set system time");
        }
    } else {
        ESP_LOGW(TAG, "Failed to read DS3231M RTC via LP-core on boot");
    }
}

/* ------------------------------------------------------------------ */
/* ECDH обработка pending_ecdh через сериализованный gateway и единый   */
/* аллокатор ACL слотов. Не сбрасывает флаги сна и не уходит в сон сам. */
/* ------------------------------------------------------------------ */
typedef meshcore_shared_t::mc_pending_ecdh_entry pend_item_t;

typedef struct {
    int processed;
    uint8_t keep_left;
    bool compacted;
} pend_batch_result_t;

static pend_batch_result_t process_pending_ecdh_batch(bool load_identity_from_nvs)
{
    pend_batch_result_t res = { 0, 0, false };
    meshcore_shared_t *shared = mc_lp_gw_shared();
    if (!shared || !shared->lp_acl_initialized) return res;

    if (load_identity_from_nvs) {
        if (!meshcore_storage_load_identity_only()) {
            ESP_LOGW(TAG, "ECDH: no identity in NVS");
            return res;
        }
    }
    const mc_identity_t *me = meshcore_storage_get_identity();
    uint8_t self_pub[MC_PUB_KEY_SIZE];
    memcpy(self_pub, me->pub_key, sizeof(self_pub));
    mc_lp_gw_set_self_identity(self_pub);

    uint8_t count = shared->pending_ecdh_count;
    if (count > MC_ACL_PENDING_ECDH_SIZE) count = MC_ACL_PENDING_ECDH_SIZE;
    if (count == 0) return res;

    static pend_item_t s_snap[MC_ACL_PENDING_ECDH_SIZE];
    static pend_item_t s_keep[MC_ACL_PENDING_ECDH_SIZE];
    uint8_t keep = 0;

    memcpy(s_snap, (const void *)&shared->pending_ecdh[0], (size_t)count * sizeof(pend_item_t));

    for (uint8_t i = 0; i < count; i++) {
        const uint8_t *pub_key = s_snap[i].pub_key;
        uint8_t prefix = pub_key[0];

        if (memcmp(pub_key, self_pub, MC_PUB_KEY_SIZE) == 0) continue;
        if (shared->lp_acl_index[prefix] != 0xFFFF) continue;

        uint16_t slot = MC_ACL_MAX_CONTACTS;
        if (mc_lp_gw_acl_alloc_slot_for_pub(pub_key, true, &slot) != ESP_OK) {
            slot = MC_ACL_MAX_CONTACTS;
        }
        if (slot >= MC_ACL_MAX_CONTACTS) {
            ESP_LOGW(TAG, "ECDH: ACL slot pool exhausted — keep remaining %u pending", (unsigned)(count - i));
            for (uint8_t j = i; j < count; j++) {
                s_keep[keep++] = s_snap[j];
            }
            break;
        }

        uint8_t secret[32];
        meshcore_storage_shared_secret(secret, pub_key);
        uint8_t enc_secret[32];
        meshcore_storage_encrypt_master_secret(enc_secret, secret);
        memset(secret, 0, sizeof(secret));

        esp_err_t err = mc_lp_gw_acl_write_sync(slot, pub_key, enc_secret, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);
        if (err == ESP_OK) {
            res.processed++;
            ESP_LOGI(TAG, "ECDH: prefix=%02X -> slot=%u", prefix, (unsigned)slot);
        } else {
            ESP_LOGW(TAG, "ECDH: LP write failed for slot=%u (err=%d)", (unsigned)slot, (int)err);
            s_keep[keep++] = s_snap[i];
        }
        memset(enc_secret, 0, sizeof(enc_secret));
    }

    /* Компактим только если LP за время обработки не добавил новые записи в хвост. */
    if (shared->pending_ecdh_count == count) {
        if (keep > 0) {
            memcpy((void *)&shared->pending_ecdh[0], s_keep, (size_t)keep * sizeof(pend_item_t));
        }
        shared->pending_ecdh_count = keep;
        res.compacted = true;
    }
    res.keep_left = keep;
    ESP_LOGI(TAG, "ECDH batch done: processed=%d count=%u remaining=%u compacted=%d",
             res.processed, (unsigned)count, (unsigned)shared->pending_ecdh_count, (int)res.compacted);
    return res;
}

static void push_lp_filters_and_config(bool include_lora_reconfig, bool is_wake_up)
{
    const mc_identity_t *id = meshcore_storage_get_identity();
    meshcore_set_self_identity(id->pub_key);
    meshcore_set_default_hash_size(meshcore_storage_get_hash_size());
    meshcore_storage_sync_channel_hashes();
    mc_lp_gw_set_auto_add_mode(meshcore_storage_get_auto_add_mode());
    meshcore_storage_sync_acl_all();
    ESP_LOGI(TAG, "LP config/filters synced: identity hash=0x%02X, hash_size=%u",
             id->identity_hash, (unsigned)meshcore_storage_get_hash_size());

    if (include_lora_reconfig && is_wake_up) {
        mc_lora_config_t cur_cfg;
        if (meshcore_get_lora_config_snapshot(&cur_cfg)) {
            esp_err_t rc = meshcore_lora_reconfig_checked(&cur_cfg, 3000);
            ESP_LOGW(TAG, "LP RAM recovery reconfig result: %s", esp_err_to_name(rc));
        }
    }
}

/* Стадия C-headless: обслуживание ключей/ACL и полный дренаж FRAM+RAM БЕЗ SPIFFS/UI/LVGL/SNTP/retention.
 * Возвращает true, только если пользователь запросил открытие UI (кнопка SLEEP) и нужно перейти в C-user
 * в этом же HP-сеансе без перезагрузки HP и без перезагрузки LP RAM. В противном случае HP уходит в deep sleep. */
static bool run_headless_service_until_sleep_or_user(bool is_wake_up, bool &lp_cfg_reapply_io)
{
    if (lp_cfg_reapply_io) {
        push_lp_filters_and_config(true, is_wake_up);
        lp_cfg_reapply_io = false;
    } else {
        const mc_identity_t *id = meshcore_storage_get_identity();
        mc_lp_gw_set_self_identity(id->pub_key);
    }

    ESP_ERROR_CHECK(mc_core_service_start(true)); /* MODE_HEADLESS_MAINT */
    mc_core_service_post_mode_event(MC_CORE_MEV_BOOT_SERVICE);

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_HEADLESS_STARTS], 1u, __ATOMIC_RELAXED);
#endif
    ESP_LOGI(TAG, "S6_HEADLESS_START mode=%u fram=%u fp=%u head=%u tail=%u p4_streak=%lu",
             (unsigned)mc_core_service_get_mode(),
             (unsigned)mc_lp_gw_shared()->fram_msg_count, (unsigned)mc_lp_gw_shared()->fram_pending_drain,
             (unsigned)mc_lp_gw_shared()->buf_head, (unsigned)mc_lp_gw_shared()->buf_tail,
             (unsigned long)mc_sleep_p4_backoff_streak());

    for (;;) {
        /* P4 backoff: пока окно ожидания не истекло и кнопка не нажата — не долбим SD, спим до таймера. */
        uint32_t p4_rem_s = mc_sleep_p4_backoff_remaining_s(mc_lp_gw_get_timestamp());
        if (p4_rem_s > 0u) {
            mc_sleep_report_t rep;
            (void)mc_sleep_coordinate_deep_sleep(MC_SLEEP_FLAG_HEADLESS | MC_SLEEP_FLAG_SKIP_DRAIN,
                                                 (uint64_t)p4_rem_s * 1000000ULL, &rep);
            if (rep.result == MC_SLEEP_RES_ABORT_BUTTON) {
                ESP_LOGI(TAG, "S6_HEADLESS_TO_USER (button during P4 backoff)");
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        int total_drained = 0;
        int ecdh_pass = 0;
        bool p4_failed = false;
        for (;;) {
            if (mc_lp_gw_hp_consume_button_pending()) {
                mc_core_service_post_mode_event(MC_CORE_MEV_SLEEP_BUTTON);
                ESP_LOGI(TAG, "S6_HEADLESS_TO_USER (button press in headless loop)");
                return true;
            }
            if (mc_core_service_get_mode() == MC_CORE_MODE_ACTIVE_USER) {
                ESP_LOGI(TAG, "S6_HEADLESS_TO_USER (mode became ACTIVE_USER)");
                return true;
            }

            meshcore_shared_t *sh = mc_lp_gw_shared();
            if (sh && sh->pending_ecdh_count > 0 && ecdh_pass < 4) {
                pend_batch_result_t br = process_pending_ecdh_batch(false);
                ecdh_pass++;
                ESP_LOGI(TAG, "headless ECDH pass=%d processed=%d keep=%u", ecdh_pass, br.processed, br.keep_left);
            }

            int n = mc_core_service_drain_full_sync(1000);
            if (n >= 0) {
                total_drained += n;
                uint8_t p2 = mc_lp_gw_shared() ? mc_lp_gw_shared()->pending_ecdh_count : 0;
                if (p2 > 0 && ecdh_pass < 4) {
                    pend_batch_result_t br = process_pending_ecdh_batch(false);
                    ecdh_pass++;
                    if (br.processed > 0) continue;
                }
                break; /* P3 тихое окно достигнуто, ключи обслужены */
            }
            if (n == -2) {
                continue; /* P3: никакого общего лимита времени дренажа */
            }
            p4_failed = true; /* P4 RETRY_STORAGE после ограниченных попыток */
            break;
        }

        if (p4_failed) {
            uint32_t delay_s = mc_sleep_p4_note_failure(mc_lp_gw_get_timestamp());
            ESP_LOGW(TAG, "S6_HEADLESS_P4_FAIL drained=%d next_retry_s=%lu — deep sleep with LP tail",
                     total_drained, (unsigned long)delay_s);
            mc_sleep_report_t rep;
            (void)mc_sleep_coordinate_deep_sleep(MC_SLEEP_FLAG_HEADLESS | MC_SLEEP_FLAG_SKIP_DRAIN, (uint64_t)delay_s * 1000000ULL, &rep);
            if (rep.result == MC_SLEEP_RES_ABORT_BUTTON) {
                ESP_LOGI(TAG, "S6_HEADLESS_TO_USER (button after P4 failure)");
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        mc_sleep_p4_note_success();
        meshcore_shared_t *sh = mc_lp_gw_shared();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        if (sh) sh->s6_diag[S6D_HEADLESS_SLEEP_RET] = sh->s6_diag[S6D_HEADLESS_SLEEP_RET] + 1u;
#endif
        ESP_LOGI(TAG, "S6_HEADLESS_DONE_RETURN_TO_SLEEP drained=%d fram=%u fp=%u head=%u tail=%u",
                 total_drained, sh ? (unsigned)sh->fram_msg_count : 0u,
                 sh ? (unsigned)sh->fram_pending_drain : 0u,
                 sh ? (unsigned)sh->buf_head : 0u, sh ? (unsigned)sh->buf_tail : 0u);

        mc_sleep_report_t rep;
        (void)mc_sleep_coordinate_deep_sleep(MC_SLEEP_FLAG_HEADLESS, 0, &rep);
        if (rep.result == MC_SLEEP_RES_ABORT_BUTTON) {
            ESP_LOGI(TAG, "S6_HEADLESS_TO_USER (button at sleep handoff)");
            return true;
        }
        ESP_LOGW(TAG, "headless sleep returned non-button result=%d — continuing headless loop", (int)rep.result);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* ------------------------------------------------------------------ */
/* Стадия C-user: SPIFFS, дисплей/LVGL/Brookesia и приложения.           */
/* ------------------------------------------------------------------ */
static bool s_early_display_ready = false;
static lv_obj_t *s_wait_root = NULL;

static void wait_root_delete_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_DELETE && lv_event_get_target(e) == s_wait_root) {
        s_wait_root = NULL;
    }
}

LV_IMG_DECLARE(img_app_meshcore);

#define SPLASH_BG_HEX 0x182831

static void early_display_backlight_start(void)
{
    if (s_early_display_ready) return;

    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_V_RES,
        .double_buffer = true,
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .sw_rotate = false,
        }
    };
    cfg.lvgl_port_cfg.task_stack = 16384;

    ESP_LOGI(TAG, "Early display backlight start");
    ESP_ERROR_CHECK(bsp_display_brightness_init());
    ESP_ERROR_CHECK(bsp_display_power_on());
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_DISPLAY_PWR_CALLS], 1u, __ATOMIC_RELAXED);
#endif
    vTaskDelay(pdMS_TO_TICKS(20));
    bsp_display_start_with_config(&cfg);

    /* Сначала заливаем кадр фоном и отправляем его в панель, и только потом даём свет —
     * без белой вспышки на неинициализированной GRAM. */
    if (bsp_display_lock(2000)) {
        lv_obj_t *scr = lv_scr_act();
        lv_obj_set_style_bg_color(scr, lv_color_hex(SPLASH_BG_HEX), 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
        lv_refr_now(NULL);
        bsp_display_unlock();
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    bsp_display_backlight_on();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_BACKLIGHT_CALLS], 1u, __ATOMIC_RELAXED);
#endif
    sleep_manager_set_screen_awake(true);
    s_early_display_ready = true;
}

static void early_splash_logo_show(void)
{
    if (!s_early_display_ready || !bsp_display_lock(2000)) return;

    s_wait_root = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_wait_root);
    lv_obj_set_size(s_wait_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_wait_root, lv_color_hex(SPLASH_BG_HEX), 0);
    lv_obj_set_style_bg_opa(s_wait_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_wait_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_wait_root, wait_root_delete_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *logo = lv_img_create(s_wait_root);
    lv_img_set_src(logo, &img_app_meshcore);
    lv_obj_align(logo, LV_ALIGN_CENTER, 0, -35);

    lv_obj_t *title = lv_label_create(s_wait_root);
    lv_label_set_text(title, "MeshOK");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 65);

    lv_obj_t *sub = lv_label_create(s_wait_root);
    lv_label_set_text(sub, "Starting...");
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x9AA4B2), 0);
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 110);

    bsp_display_unlock();
}

static void start_user_ui_session(bool sd_ok)
{
    if (s_ui_started_once) return;
    s_ui_started_once = true;

    if (!s_early_display_ready) {
        bsp_display_cfg_t cfg = {
            .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
            .buffer_size = BSP_LCD_H_RES * BSP_LCD_V_RES,
            .double_buffer = true,
            .flags = {
                .buff_dma = false,
                .buff_spiram = true,
                .sw_rotate = false,
            }
        };
        cfg.lvgl_port_cfg.task_stack = 16384;

        ESP_ERROR_CHECK(bsp_display_brightness_init());
        ESP_ERROR_CHECK(bsp_display_power_on());
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_DISPLAY_PWR_CALLS], 1u, __ATOMIC_RELAXED);
#endif
        vTaskDelay(pdMS_TO_TICKS(20));
        bsp_display_start_with_config(&cfg);
        bsp_display_backlight_on();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_BACKLIGHT_CALLS], 1u, __ATOMIC_RELAXED);
#endif
        sleep_manager_set_screen_awake(true);
        s_early_display_ready = true;
    }

    ESP_LOGI(TAG, "S6_USER_UI_START");
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_USER_UI_STARTS], 1u, __ATOMIC_RELAXED);
#endif

    ESP_ERROR_CHECK(sleep_monitor_init());

    bsp_display_lock(0);

    s_phone = new ESP_Brookesia_Phone();
    ESP_Brookesia_Phone *phone = s_phone;
    assert(phone != nullptr && "Failed to create phone");

    ESP_Brookesia_PhoneStylesheet_t *phone_stylesheet = new ESP_Brookesia_PhoneStylesheet_t ESP_BROOKESIA_PHONE_480_800_DARK_STYLESHEET();
    ESP_BROOKESIA_CHECK_NULL_EXIT(phone_stylesheet, "Create phone stylesheet failed");
    ESP_BROOKESIA_CHECK_FALSE_EXIT(phone->addStylesheet(*phone_stylesheet), "Add phone stylesheet failed");
    ESP_BROOKESIA_CHECK_FALSE_EXIT(phone->activateStylesheet(*phone_stylesheet), "Activate phone stylesheet failed");

    assert(phone->begin() && "Failed to begin phone");

#ifdef CONFIG_APP_ENABLE_SQUARELINE
    PhoneAppSquareline *smart_gadget = new PhoneAppSquareline();
    assert(smart_gadget != nullptr && "Failed to create phone app squareline");
    assert((phone->installApp(smart_gadget) >= 0) && "Failed to install phone app squareline");
#endif

#ifdef CONFIG_APP_ENABLE_CALCULATOR
    Calculator *calculator = new Calculator();
    assert(calculator != nullptr && "Failed to create calculator");
    assert((phone->installApp(calculator) >= 0) && "Failed to begin calculator");
#endif

#ifdef CONFIG_APP_ENABLE_SETTINGS
    AppSettings *app_settings = new AppSettings();
    assert(app_settings != nullptr && "Failed to create app_settings");
    assert((phone->installApp(app_settings) >= 0) && "Failed to begin app_settings");
#endif

#ifdef CONFIG_APP_ENABLE_CAMERA
    Camera *camera = new Camera(1288, 728);
    assert(camera != nullptr && "Failed to create camera");
    assert((phone->installApp(camera) >= 0) && "Failed to begin camera");
    if (camera->get_camera_ctlr_handle() < 0)
    {
        assert((phone->uninstallApp(camera) >= 0) && "Failed to begin camera");
    }
#endif

#ifdef CONFIG_APP_ENABLE_MESHCORE
    MeshCoreApp *meshcore = new MeshCoreApp();
    assert(meshcore != nullptr && "Failed to create meshcore");
    assert((phone->installApp(meshcore) >= 0) && "Failed to install meshcore");
#if CONFIG_MESHOK_MC_TEST_FAULTS
    mc_ui_selftest_register(meshcore, phone);
#endif
#endif

    uint16_t free_sram_size_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    uint16_t total_sram_size_kb = heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024;
    uint16_t free_psram_size_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    uint16_t total_psram_size_kb = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024;
    ESP_LOGI(TAG, "Free sram size: %d KB, total sram size: %d KB, "
                  "free psram size: %d KB, total psram size: %d KB",
             free_sram_size_kb, total_sram_size_kb, free_psram_size_kb, total_psram_size_kb);

#ifdef CONFIG_APP_ENABLE_VIDEO_PLAYER
    if (sd_ok)
    {
        ESP_LOGW(TAG, "Using Video Player example requires inserting the SD card in advance and saving an MJPEG format video on the SD card");
        AppVideoPlayer *app_video_player = new AppVideoPlayer();
        assert(app_video_player != nullptr && "Failed to create app_video_player");
        assert((phone->installApp(app_video_player) >= 0) && "Failed to begin app_video_player");
    }
#endif

    if (s_wait_root) {
        lv_obj_del(s_wait_root);
        s_wait_root = NULL;
    }
    ESP_LOGI(TAG, "setup done");
    bsp_display_unlock();
}

extern "C" void app_main(void)
{
    meshcore_manager_early_mutex_init();

    /* C6_CHIP_PU (GPIO54 -> CHIP_PU C6) активен высоким: 0 держит C6 в аппаратном сбросе при выключенных WiFi/BLE.
     * На несущей плате линия подтянута через 10K к GND — во сне без hold уровень остаётся LOW. */
#if !CONFIG_APP_WIFI_BLE_ENABLE
    {
        gpio_config_t c6_rst_cfg = {
            .pin_bit_mask = (1ULL << PIN_C6_RESET),
            .mode         = GPIO_MODE_OUTPUT,
            .pull_up_en   = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        gpio_set_level((gpio_num_t)PIN_C6_RESET, 0);
        gpio_config(&c6_rst_cfg);
        gpio_set_level((gpio_num_t)PIN_C6_RESET, 0);
    }
#endif

    /* ---- Стадия A: минимальный запуск без SPIFFS/SD/UI ---- */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    esp_sleep_wakeup_cause_t wakeup_cause = esp_sleep_get_wakeup_cause();
#pragma GCC diagnostic pop
    bool is_wake_up = (wakeup_cause != ESP_SLEEP_WAKEUP_UNDEFINED);
    bool woke_from_ulp = (wakeup_cause == ESP_SLEEP_WAKEUP_ULP);

    if (is_wake_up) {
        ESP_LOGI(TAG, "Woke up from sleep (cause: %d)", (int)wakeup_cause);
    } else {
        ESP_LOGI(TAG, "Normal startup (cold boot)");
    }

    /* Снимок причин до записи hp_core_active=1, NVS и meshcore_manager_init (читает только LP shared RAM). */
    capture_boot_snapshot(&s_boot, wakeup_cause);
    bool lp_ptr_invalid = is_wake_up &&
        (s_boot.buf_head >= MC_MSG_BUFFER_SIZE || s_boot.buf_tail >= MC_MSG_BUFFER_SIZE);

    /* Фазовый переход HP в активную фазу через gateway (hp_core_active=1 + fence, wakeup_reason сохраняется). */
    mc_lp_gw_hp_phase_set_active();

    /* На пользовательском пути сразу (до NVS/SD/manager) включаем подсветку на залитом фоне,
     * затем отдельным шагом выводим логотип MeshCore. */
    if (!is_wake_up || s_boot.sleep_button_pending != 0 || s_boot.shared_wakeup_reason == WAKEUP_REASON_SLEEP_BUTTON) {
        early_display_backlight_start();
        early_splash_logo_show();
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS init failed (0x%x) — performing standard nvs_flash_erase recovery", (unsigned)err);
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    int32_t tz_off = restore_tz_from_nvs_early();

    /* Быстрый путь ECDH при NEW_CONTACT — до монтирования SD/SPIFFS/UI (~100 мс ACK turnaround).
     * В отличие от старого обработчика, он НЕ уходит сразу в сон без дренажа FRAM+RAM: после ECDH
     * устройство переходит в стадию C-headless и выкачивает оба буфера перед сном по P3. */
    if (woke_from_ulp && s_boot.shared_wakeup_reason == WAKEUP_REASON_NEW_CONTACT && s_boot.sleep_button_pending == 0) {
        ESP_LOGI(TAG, "NEW_CONTACT early ECDH path: pending_ecdh=%u (LP acl_init checked inside)", (unsigned)s_boot.pending_ecdh_count);
        process_pending_ecdh_batch(true);
    }

    ESP_ERROR_CHECK(meshcore_manager_init());
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    __atomic_add_fetch(&mc_lp_gw_shared()->s6_diag[S6D_HP_BOOTS], 1u, __ATOMIC_RELAXED);
#endif
    meshcore_set_tz_offset(tz_off);
    ESP_LOGI(TAG, "Boot snapshot: cause=%d shared_reason=%u sbp=%u nonce=0x%08lx fram=%u fp=%u head=%u tail=%u ecdh=%u",
             (int)s_boot.esp_cause, (unsigned)s_boot.shared_wakeup_reason, (unsigned)s_boot.sleep_button_pending,
             (unsigned long)s_boot.lp_session_nonce, (unsigned)s_boot.fram_msg_count,
             (unsigned)s_boot.fram_pending_drain, (unsigned)s_boot.buf_head, (unsigned)s_boot.buf_tail,
             (unsigned)s_boot.pending_ecdh_count);

    bool lp_cfg_reapply = meshcore_lp_config_reapply_consume() || lp_ptr_invalid;
    if (lp_ptr_invalid) {
        ESP_LOGW(TAG, "LP ring pointers invalid on wake (head=%u tail=%u) — full LP config restore needed",
                 (unsigned)s_boot.buf_head, (unsigned)s_boot.buf_tail);
    }

    /* Решение режима ДО монтирования SD / SPIFFS / UI по снимку причин и уровню работы. */
    bool user_session = !is_wake_up ||
                        s_boot.sleep_button_pending != 0 ||
                        s_boot.shared_wakeup_reason == WAKEUP_REASON_SLEEP_BUTTON;

    /* P4 backoff: раннее сервисное пробуждение внутри окна ожидания (не таймер и не кнопка) —
     * возвращаем HP обратно в сон на остаток интервала вообще без монтирования SD и storage_init. */
    if (!user_session && woke_from_ulp && s_boot.shared_wakeup_reason != WAKEUP_REASON_NEW_CONTACT) {
        uint32_t rem_s = mc_sleep_p4_backoff_remaining_s(mc_lp_gw_get_timestamp());
        if (rem_s > 0u) {
            ESP_LOGW(TAG, "P4 backoff active: early service wake skipped, remaining=%lu s — straight back to deep sleep",
                     (unsigned long)rem_s);
            mc_sleep_report_t rep;
            (void)mc_sleep_coordinate_deep_sleep(MC_SLEEP_FLAG_HEADLESS | MC_SLEEP_FLAG_SKIP_DRAIN,
                                                 (uint64_t)rem_s * 1000000ULL, &rep);
            if (rep.result == MC_SLEEP_RES_ABORT_BUTTON) {
                user_session = true;
            }
        }
    }

    if (!user_session) {
        /* Стадия B-headless: монтирование SD через store (storage_task), минимальный сервисный контекст. */
        meshcore_storage_init();
#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
        mc_s6_stage6_autotest_boot_hook();
#endif
#if CONFIG_MESHOK_MC_STAGE6_SD_TEST
        mc_s6_sd_cycle_test_run();
#endif
        restore_system_time_from_rtc();
        bool open_user = run_headless_service_until_sleep_or_user(is_wake_up, lp_cfg_reapply);
        if (!open_user) {
            /* По контракту run_headless... не возвращает false без сна; на всякий случай не включаем экран молча. */
            for (;;) vTaskDelay(pdMS_TO_TICKS(5000));
        }
        user_session = true;
        ESP_LOGI(TAG, "Seamless headless -> C-user transition (no HP reboot, no LP RAM reload)");
    }

    /* ---- Стадия B-user / C-user ---- */
    meshcore_storage_init();
#if CONFIG_MESHOK_MC_STAGE6_AUTOTEST || CONFIG_MESHOK_MC_STAGE6_GATE_HOOKS
    mc_s6_stage6_autotest_boot_hook();
#endif
    bool sd_ok = meshcore_storage_sd_is_mounted();
    if (!sd_ok) {
        meshcore_storage_mount_sd(CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
        sd_ok = meshcore_storage_sd_is_mounted();
    }
#if CONFIG_MESHOK_MC_STAGE6_SD_TEST
    mc_s6_sd_cycle_test_run();
#endif
#if CONFIG_MESHOK_SD_STAGE0_BACKUP
    mc_sd_stage0_backup_once();
#endif
#if CONFIG_MESHOK_MC_TEST_FAULTS
    mc_s4_store_test_boot_hook();
#endif

    restore_system_time_from_rtc();

    /* SPIFFS нужен только пользовательской сессии/UI — монтируем здесь, а не на headless-путях. */
    ESP_ERROR_CHECK(bsp_spiffs_mount());
    ESP_LOGI(TAG, "SPIFFS mount successfully (C-user)");

    if (!is_wake_up || lp_cfg_reapply) {
        push_lp_filters_and_config(true, is_wake_up);
    }

    meshcore_notify_active(); /* hp_core_active=1 (уже 1), очистка wakeup_reason/sbp в активной фазе через gateway */
    meshcore_start_drain_task();
    mc_core_service_post_mode_event(MC_CORE_MEV_BOOT_USER);

    start_user_ui_session(sd_ok);
#if CONFIG_MESHOK_MC_STAGE6_LP_FAULT_TEST
    mc_s6_lp_fault_test_start();
#endif
#if CONFIG_MESHOK_MC_STAGE6_P3_STRESS_TEST
    mc_s6_p3_stress_test_start();
#endif
}
