/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cmath>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#if CONFIG_APP_WIFI_BLE_ENABLE
#include "esp_wifi.h"
#endif
#include "esp_check.h"
#include "esp_memory_utils.h"
#include "esp_mac.h"
#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"
#include "nvs.h"

#include "ui/ui.h"
#include "Setting.hpp"
#include "app_sntp.h"
#include "sleep_manager.h"
#include "meshcore_platform.h"

#include "esp_brookesia_versions.h"

#define ENABLE_DEBUG_LOG                (0)

#define HOME_REFRESH_TASK_STACK_SIZE    (1024 * 4)
#define HOME_REFRESH_TASK_PRIORITY      (1)
#define HOME_REFRESH_TASK_PERIOD_MS     (2000)

#define WIFI_SCAN_TASK_STACK_SIZE       (1024 * 6)
#define WIFI_SCAN_TASK_PRIORITY         (1)
#define WIFI_SCAN_TASK_PERIOD_MS        (5 * 1000)

#define WIFI_CONNECT_TASK_STACK_SIZE    (1024 * 4)
#define WIFI_CONNECT_TASK_PRIORITY      (4)
#define WIFI_CONNECT_TASK_STACK_CORE    (0)
#define WIFI_CONNECT_UI_WAIT_TIME_MS    (1 * 1000)
#define WIFI_CONNECT_UI_PANEL_SIZE      (1 * 1000)
#define WIFI_CONNECT_RET_WAIT_TIME_MS   (10 * 1000)

#define SCREEN_BRIGHTNESS_MIN           (20)
#define SCREEN_BRIGHTNESS_MAX           (100)

#define NVS_STORAGE_NAMESPACE           "storage"
#define NVS_KEY_WIFI_ENABLE             "wifi_en"
#define NVS_KEY_BLE_ENABLE              "ble_en"
#define NVS_KEY_DISPLAY_BRIGHTNESS      "brightness"

#define UI_MAIN_ITEM_LEFT_OFFSET        (20)
#define UI_WIFI_LIST_UP_OFFSET          (20)
#define UI_WIFI_LIST_UP_PAD             (20)
#define UI_WIFI_LIST_DOWN_PAD           (20)
#define UI_WIFI_LIST_H_PERCENT          (75)
#define UI_WIFI_LIST_ITEM_H             (60)
#define UI_WIFI_LIST_ITEM_FONT          (&lv_font_montserrat_26)
#define UI_WIFI_KEYBOARD_H_PERCENT      (30)
#define UI_WIFI_ICON_LOCK_RIGHT_OFFSET       (-10)
#define UI_WIFI_ICON_SIGNAL_RIGHT_OFFSET     (-50)
#define UI_WIFI_ICON_CONNECT_RIGHT_OFFSET    (-90)

#define EXAMPLE_ADC_ATTEN           ADC_ATTEN_DB_12
 
#define EXAMPLE_ADC2_CHAN0          ADC_CHANNEL_4
static int adc_raw[2][10];
static int voltage[2][10];

using namespace std;

#define SCAN_LIST_SIZE      25

static const char TAG[] = "EUI_Setting";

TaskHandle_t wifi_scan_handle_task;

static EventGroupHandle_t s_wifi_event_group;

static char st_wifi_ssid[32];
static char st_wifi_password[64];

static uint8_t base_mac_addr[6] = {0};
static char mac_str[18] = {0};

static lv_obj_t* panel_wifi_btn[SCAN_LIST_SIZE];
static lv_obj_t* label_wifi_ssid[SCAN_LIST_SIZE];
static lv_obj_t* img_img_wifi_lock[SCAN_LIST_SIZE];
static lv_obj_t* wifi_image[SCAN_LIST_SIZE];
static lv_obj_t* wifi_connect[SCAN_LIST_SIZE];

static int brightness;

static const char *power_source_to_string(uint8_t source)
{
    switch (source) {
    case 0:
        return "AC-IN";
    case 1:
        return "USB";
    case 2:
        return "BAT";
    default:
        return "UNKNOWN";
    }
}

static void byte_to_binary_string(uint8_t value, char *buffer)
{
    for (int bit = 7; bit >= 0; --bit) {
        buffer[7 - bit] = (value & (1u << bit)) ? '1' : '0';
    }
    buffer[8] = '\0';
}

static void build_axp202_dump(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return;
    }

    size_t offset = 0;
    for (int row = 0; row < 16 && offset < buffer_size; ++row) {
        int written = snprintf(buffer + offset, buffer_size - offset, "%02X: ", row * 16);
        if (written < 0) {
            break;
        }
        if ((size_t)written >= buffer_size - offset) {
            offset = buffer_size - 1;
            break;
        }
        offset += (size_t)written;

        for (int col = 0; col < 16 && offset < buffer_size; ++col) {
            uint8_t reg = (uint8_t)(row * 16 + col);
            uint8_t value = 0xFF;
            esp_err_t err = meshcore_axp202_read_register(reg, &value);
            if (err != ESP_OK) {
                value = 0xFF;
            }
            written = snprintf(buffer + offset, buffer_size - offset, "%02X%s",
                               value, (col == 15) ? "" : " ");
            if (written < 0) {
                buffer[offset] = '\0';
                return;
            }
            if ((size_t)written >= buffer_size - offset) {
                offset = buffer_size - 1;
                break;
            }
            offset += (size_t)written;
        }

        if (offset + 1 < buffer_size) {
            buffer[offset++] = '\n';
            buffer[offset] = '\0';
        }
    }
}

LV_IMG_DECLARE(img_wifisignal_absent);
LV_IMG_DECLARE(img_wifisignal_wake);
LV_IMG_DECLARE(img_wifisignal_moderate);
LV_IMG_DECLARE(img_wifisignal_good);
LV_IMG_DECLARE(img_wifi_lock);
LV_IMG_DECLARE(img_wifi_connect_success);
LV_IMG_DECLARE(img_wifi_connect_fail);

typedef enum {
    WIFI_EVENT_CONNECTED = BIT(0),
    WIFI_EVENT_INIT_DONE = BIT(1),
    WIFI_EVENT_UI_INIT_DONE = BIT(2),
    WIFI_EVENT_SCANING = BIT(3)
} wifi_event_id_t;

LV_IMG_DECLARE(img_app_setting);
extern lv_obj_t *ui_Min;
extern lv_obj_t *ui_Hour;
extern lv_obj_t *ui_Sec;
extern lv_obj_t *ui_Date;
extern lv_obj_t *ui_Clock_Number;

AppSettings::AppSettings():
    ESP_Brookesia_PhoneApp("Settings", &img_app_setting, false),                  // auto_resize_visual_area
    _is_ui_resumed(false),
    _is_ui_del(true),
    _screen_index(UI_MAIN_SETTING_INDEX),
    _screen_list({nullptr}),
    _time_screen(nullptr),
    _time_hour_label(nullptr),
    _time_min_label(nullptr),
    _time_sec_label(nullptr),
    _time_year_label(nullptr),
    _time_month_label(nullptr),
    _time_day_label(nullptr),
    _time_hour(0),
    _time_min(0),
    _time_sec(0),
    _time_year(2026),
    _time_month(1),
    _time_day(1),
    _time_tz_label(nullptr),
    _time_tz_offset(10800),   /* default MSK (UTC+3) */
    _pm_screen(nullptr),
    _pm_status_label(nullptr),
    _pm_message_label(nullptr),
    _pm_regs_text(nullptr),
    _pm_reg_roller(nullptr),
    _pm_value_roller(nullptr),
    _pm_update_timer(nullptr)
{
}

AppSettings::~AppSettings()
{
}

bool AppSettings::run(void)
{
    _is_ui_del = false;

    // Initialize Squareline UI
    ui_setting_init();

    // Get MAC
    esp_read_mac(base_mac_addr, ESP_MAC_EFUSE_FACTORY);
    snprintf(mac_str, sizeof(mac_str), "%02X-%02X-%02X-%02X-%02X-%02X",
             base_mac_addr[0], base_mac_addr[1], base_mac_addr[2],
             base_mac_addr[3], base_mac_addr[4], base_mac_addr[5]);


    // Initialize custom UI
    extraUiInit();

    // Upate UI by NVS parametres
    updateUiByNvsParam();

    xEventGroupSetBits(s_wifi_event_group, WIFI_EVENT_UI_INIT_DONE);

    return true;
}

bool AppSettings::back(void)
{
    _is_ui_resumed = false;

    if (_screen_index == UI_WIFI_CONNECT_INDEX) {
        lv_scr_load(ui_ScreenSettingWiFi);
    } else if (_screen_index != UI_MAIN_SETTING_INDEX) {
        lv_scr_load(ui_ScreenSettingMain);
    } else {
        while(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING) {
            ESP_LOGI(TAG, "WiFi is scanning, please wait");
            vTaskDelay(pdMS_TO_TICKS(100));
            stopWifiScan();
        } 
        notifyCoreClosed();
    }

    return true;
}

bool AppSettings::close(void)
{
    while(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING) {
        ESP_LOGI(TAG, "WiFi is scanning, please wait");
        vTaskDelay(pdMS_TO_TICKS(100));
        stopWifiScan();
    } 
    
    _is_ui_del = true;
    
    return true;
}

bool AppSettings::init(void)
{
    ESP_Brookesia_Phone *phone = getPhone();
    ESP_Brookesia_PhoneHome& home = phone->getHome();
    status_bar = home.getStatusBar();
    backstage = home.getRecentsScreen();

    // Initialize NVS parameters (defaults)
    _nvs_param_map[NVS_KEY_WIFI_ENABLE] = false;
    _nvs_param_map[NVS_KEY_BLE_ENABLE] = false;
    _nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS] = brightness;
    _nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS] = max(min((int)_nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS], SCREEN_BRIGHTNESS_MAX), SCREEN_BRIGHTNESS_MIN);
    // Load NVS parameters if exist
    loadNvsParam();

    // Update System parameters
    bsp_display_brightness_set(_nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS]);

    // EventGroup must always exist: used by run()/back()/close() even without WiFi
    s_wifi_event_group = xEventGroupCreate();

    xTaskCreatePinnedToCore(euiRefresTask, "Home Refresh", HOME_REFRESH_TASK_STACK_SIZE, this, HOME_REFRESH_TASK_PRIORITY, NULL,1);
    xTaskCreatePinnedToCore(euiBatteryTask, "Battey Refresh", HOME_REFRESH_TASK_STACK_SIZE, this, HOME_REFRESH_TASK_PRIORITY, NULL,1);
#if CONFIG_APP_WIFI_BLE_ENABLE
    xTaskCreatePinnedToCore(wifiScanTask, "WiFi Scan", WIFI_SCAN_TASK_STACK_SIZE, this, WIFI_SCAN_TASK_PRIORITY, NULL,1);
#endif

    // Create auto-update timer for power management (5 seconds)
    _pm_update_timer = lv_timer_create(onPowerUpdateTimerCallback, 5000, this);

    return true;
}

bool AppSettings::pause(void)
{
    _is_ui_resumed = true;

    return true;
}

bool AppSettings::resume(void)
{
    _is_ui_resumed = false;

    return true;
}

void AppSettings::extraUiInit(void)
{
    /* Main */
    lv_label_set_text(ui_LabelPanelSettingMainContainer4Light, "Display");
    lv_obj_align_to(ui_LabelPanelSettingMainContainer1WiFi, ui_ImagePanelSettingMainContainer1WiFi, LV_ALIGN_OUT_RIGHT_MID,
                    UI_MAIN_ITEM_LEFT_OFFSET, 0);
    lv_obj_align_to(ui_LabelPanelSettingMainContainer2Blue, ui_ImagePanelSettingMainContainer2Blue, LV_ALIGN_OUT_RIGHT_MID,
                    UI_MAIN_ITEM_LEFT_OFFSET, 0);
    lv_obj_align_to(ui_LabelPanelSettingMainContainer4Light, ui_ImagePanelSettingMainContainer4Light, LV_ALIGN_OUT_RIGHT_MID,
                    UI_MAIN_ITEM_LEFT_OFFSET, 0);
    lv_obj_align_to(ui_LabelPanelSettingMainContainer5About, ui_ImagePanelSettingMainContainer5About, LV_ALIGN_OUT_RIGHT_MID,
                    UI_MAIN_ITEM_LEFT_OFFSET, 0);
    // Record the screen index and install the screen loaded event callback
    _screen_list[UI_MAIN_SETTING_INDEX] = ui_ScreenSettingMain;
    lv_obj_add_event_cb(ui_ScreenSettingMain, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* WiFi */
    // Switch
    lv_obj_add_event_cb(ui_SwitchPanelScreenSettingWiFiSwitch, onSwitchPanelScreenSettingWiFiSwitchValueChangeEventCallback,
                        LV_EVENT_VALUE_CHANGED, this);
    // List
    // lv_obj_clear_flag(ui_PanelScreenSettingWiFiList, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(ui_PanelScreenSettingWiFiList, LV_DIR_VER);
    lv_obj_set_height(ui_PanelScreenSettingWiFiList, lv_pct(UI_WIFI_LIST_H_PERCENT));
    lv_obj_align_to(ui_PanelScreenSettingWiFiList, ui_PanelScreenSettingWiFiSwitch, LV_ALIGN_OUT_BOTTOM_MID, 0,
                    UI_WIFI_LIST_UP_OFFSET);
    lv_obj_set_style_pad_all(ui_PanelScreenSettingWiFiList, 0, 0);
    lv_obj_set_style_pad_top(ui_PanelScreenSettingWiFiList, UI_WIFI_LIST_UP_PAD, 0);
    lv_obj_set_style_pad_bottom(ui_PanelScreenSettingWiFiList, UI_WIFI_LIST_DOWN_PAD, 0);
    for(int i = 0; i < SCAN_LIST_SIZE; i++) {
        panel_wifi_btn[i] = lv_obj_create(ui_PanelScreenSettingWiFiList);
        lv_obj_set_size(panel_wifi_btn[i], lv_pct(100), UI_WIFI_LIST_ITEM_H);
        lv_obj_set_style_radius(panel_wifi_btn[i], 0, 0);
        lv_obj_set_style_border_width(panel_wifi_btn[i], 0, 0);
        lv_obj_set_style_text_font(panel_wifi_btn[i], UI_WIFI_LIST_ITEM_FONT, 0);
        lv_obj_add_flag(panel_wifi_btn[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag( panel_wifi_btn[i], LV_OBJ_FLAG_SCROLLABLE );
        lv_obj_set_style_bg_color(panel_wifi_btn[i], lv_color_hex(0xCBCBCB), LV_PART_MAIN | LV_STATE_PRESSED );
        lv_obj_set_style_bg_opa(panel_wifi_btn[i], 255, LV_PART_MAIN| LV_STATE_DEFAULT);
        lv_obj_set_style_border_color(panel_wifi_btn[i], lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT );
        lv_obj_set_style_border_opa(panel_wifi_btn[i], 255, LV_PART_MAIN| LV_STATE_DEFAULT);

        label_wifi_ssid[i] = lv_label_create(panel_wifi_btn[i]);
        lv_obj_set_align(label_wifi_ssid[i], LV_ALIGN_LEFT_MID);

        img_img_wifi_lock[i] = lv_img_create(panel_wifi_btn[i]);
        lv_obj_align(img_img_wifi_lock[i], LV_ALIGN_RIGHT_MID, UI_WIFI_ICON_LOCK_RIGHT_OFFSET, 0);
        lv_obj_add_flag(img_img_wifi_lock[i], LV_OBJ_FLAG_HIDDEN);

        wifi_image[i] = lv_img_create(panel_wifi_btn[i]);
        lv_obj_align(wifi_image[i], LV_ALIGN_RIGHT_MID, UI_WIFI_ICON_SIGNAL_RIGHT_OFFSET, 0);

        wifi_connect[i] = lv_label_create(panel_wifi_btn[i]);
        lv_label_set_text(wifi_connect[i], LV_SYMBOL_OK);
        lv_obj_align(wifi_connect[i], LV_ALIGN_RIGHT_MID, UI_WIFI_ICON_CONNECT_RIGHT_OFFSET, 0);
        lv_obj_add_flag(wifi_connect[i], LV_OBJ_FLAG_HIDDEN);

        lv_obj_add_event_cb(panel_wifi_btn[i], onButtonWifiListClickedEventCallback, LV_EVENT_CLICKED, (void*)label_wifi_ssid[i]);
        if(!(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING)) {
            lv_obj_add_flag(ui_PanelScreenSettingWiFiList, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ui_SpinnerScreenSettingWiFi, LV_OBJ_FLAG_HIDDEN);
        }
    }
    lv_obj_add_flag(ui_ButtonScreenSettingWiFiReturn, LV_OBJ_FLAG_HIDDEN);
    // Connect
    lv_obj_add_flag(ui_SpinnerScreenSettingVerification, LV_OBJ_FLAG_HIDDEN);
    _panel_wifi_connect = lv_obj_create(ui_ScreenSettingVerification);
    lv_obj_set_size(_panel_wifi_connect, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(_panel_wifi_connect, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(_panel_wifi_connect, LV_OPA_50, 0);
    lv_obj_center(_panel_wifi_connect);
    _img_wifi_connect = lv_img_create(_panel_wifi_connect);
    lv_obj_center(_img_wifi_connect);
    _spinner_wifi_connect = lv_spinner_create(_panel_wifi_connect, 1000, 600);
    lv_obj_set_size(_spinner_wifi_connect, lv_pct(20), lv_pct(20));
    lv_obj_center(_spinner_wifi_connect);
    processWifiConnect(WIFI_CONNECT_HIDE);
    // Keyboard
    lv_textarea_set_password_mode(ui_TextAreaScreenSettingVerificationPassword, true);
    // lv_obj_set_size(ui_KeyboardScreenSettingVerification, lv_pct(100), lv_pct(UI_WIFI_KEYBOARD_H_PERCENT));
    // lv_obj_align(ui_KeyboardScreenSettingVerification, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_event_cb(ui_KeyboardScreenSettingVerification, onKeyboardScreenSettingVerificationClickedEventCallback,
                        LV_EVENT_CLICKED, this);
    // Record the screen index and install the screen loaded event callback
    lv_obj_add_flag(ui_ButtonScreenSettingBLEReturn, LV_OBJ_FLAG_HIDDEN);
    _screen_list[UI_WIFI_SCAN_INDEX] = ui_ScreenSettingWiFi;
    lv_obj_add_event_cb(ui_ScreenSettingWiFi, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);
    _screen_list[UI_WIFI_CONNECT_INDEX] = ui_ScreenSettingVerification;
    lv_obj_add_event_cb(ui_ScreenSettingVerification, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* Bluetooth */
    lv_obj_add_event_cb(ui_SwitchPanelScreenSettingBLESwitch, onSwitchPanelScreenSettingBLESwitchValueChangeEventCallback,
                        LV_EVENT_VALUE_CHANGED, this);
    // Record the screen index and install the screen loaded event callback
    _screen_list[UI_BLUETOOTH_SETTING_INDEX] = ui_ScreenSettingBLE;
    lv_obj_add_event_cb(ui_ScreenSettingBLE, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* Display */
    lv_slider_set_range(ui_SliderPanelScreenSettingLightSwitch1, SCREEN_BRIGHTNESS_MIN, SCREEN_BRIGHTNESS_MAX);
    lv_obj_add_event_cb(ui_SliderPanelScreenSettingLightSwitch1, onSliderPanelLightSwitchValueChangeEventCallback,
                        LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_flag(ui_ButtonScreenSettingLightReturn, LV_OBJ_FLAG_HIDDEN);
    // Record the screen index and install the screen loaded event callback
    _screen_list[UI_BRIGHTNESS_SETTING_INDEX] = ui_ScreenSettingLight;
    lv_obj_add_event_cb(ui_ScreenSettingLight, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* Power management */
    lv_obj_t *power_main_item = lv_obj_create(ui_PanelSettingMainContainer);
    lv_obj_set_height(power_main_item, 70);
    lv_obj_set_width(power_main_item, lv_pct(100));
    lv_obj_clear_flag(power_main_item, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(power_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(power_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(power_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(power_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(power_main_item, lv_color_hex(0xCBCBCB), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(power_main_item, 255, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_add_flag(power_main_item, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *power_main_lbl = lv_label_create(power_main_item);
    lv_label_set_text(power_main_lbl, LV_SYMBOL_POWER "  Power management");
    lv_obj_set_style_text_font(power_main_lbl, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(power_main_lbl, LV_ALIGN_LEFT_MID);
    lv_obj_set_x(power_main_lbl, UI_MAIN_ITEM_LEFT_OFFSET);
    lv_obj_t *power_main_arrow = lv_img_create(power_main_item);
    lv_img_set_src(power_main_arrow, &ui_img_arrow_png);
    lv_obj_set_align(power_main_arrow, LV_ALIGN_CENTER);
    lv_obj_set_x(power_main_arrow, lv_pct(49));
    lv_obj_add_event_cb(power_main_item, onPowerMainItemClickedEventCallback, LV_EVENT_CLICKED, this);

    // Audio settings were removed from the app-level Settings screen.
    lv_obj_add_flag(ui_PanelSettingMainContainerItem3, LV_OBJ_FLAG_HIDDEN);

    /* About */
    lv_label_set_text(ui_LabelPanelPanelScreenSettingAbout4, "ESP_Brookesia");
    lv_obj_add_flag(ui_ButtonScreenSettingAboutReturn, LV_OBJ_FLAG_HIDDEN);
    // Record the screen index and install the screen loaded event callback
    _screen_list[UI_ABOUT_SETTING_INDEX] = ui_ScreenSettingAbout;
    lv_obj_add_event_cb(ui_ScreenSettingAbout, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    lv_obj_add_flag(ui_PanelSettingMainContainerItem2, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(ui_LabelPanelPanelScreenSettingAbout3, mac_str);
    lv_label_set_text(ui_LabelPanelPanelScreenSettingAbout5, "v0.2.0");
    lv_label_set_text(ui_LabelPanelPanelScreenSettingAbout2, "ESP32-P4-Function-EV-Board");
    lv_obj_set_x( ui_LabelPanelPanelScreenSettingAbout2, 167 );

    char char_ui_version[20];
    snprintf(char_ui_version, sizeof(char_ui_version), "v%d.%d.%d", ESP_BROOKESIA_CONF_VER_MAJOR, ESP_BROOKESIA_CONF_VER_MINOR, ESP_BROOKESIA_CONF_VER_PATCH);
    lv_label_set_text(ui_LabelPanelPanelScreenSettingAbout6, char_ui_version);

    /* ---- Auto-Sleep Settings Screen ---- */
    _auto_sleep_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(_auto_sleep_screen, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(_auto_sleep_screen, 255, LV_PART_MAIN | LV_STATE_DEFAULT);

    // Return button
    lv_obj_t *aslp_ret_btn = lv_btn_create(_auto_sleep_screen);
    lv_obj_set_size(aslp_ret_btn, 60, 60);
    lv_obj_set_pos(aslp_ret_btn, 24, 22);
    lv_obj_set_style_bg_color(aslp_ret_btn, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(aslp_ret_btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(aslp_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(aslp_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(aslp_ret_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(aslp_ret_btn, onAutoSleepReturnButtonClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *aslp_ret_img = lv_img_create(aslp_ret_btn);
    lv_img_set_src(aslp_ret_img, &ui_img_return_png);
    lv_obj_center(aslp_ret_img);

    // Title
    lv_obj_t *aslp_title = lv_label_create(_auto_sleep_screen);
    lv_label_set_text(aslp_title, "Auto Sleep");
    lv_obj_set_style_text_font(aslp_title, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(aslp_title, 130, 32);

    // Settings panel
    lv_obj_t *aslp_panel = lv_obj_create(_auto_sleep_screen);
    lv_obj_set_width(aslp_panel, lv_pct(92));
    lv_obj_set_height(aslp_panel, LV_SIZE_CONTENT);
    lv_obj_set_align(aslp_panel, LV_ALIGN_TOP_MID);
    lv_obj_set_y(aslp_panel, 100);
    lv_obj_set_flex_flow(aslp_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(aslp_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(aslp_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_gap(aslp_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(aslp_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(aslp_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(aslp_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    // Row: Timeout value with +/- buttons
    lv_obj_t *row_timeout = lv_obj_create(aslp_panel);
    lv_obj_set_size(row_timeout, lv_pct(100), 82);
    lv_obj_clear_flag(row_timeout, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_color(row_timeout, lv_color_hex(0xF6F6F6), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *row_timeout_lbl = lv_label_create(row_timeout);
    lv_label_set_text(row_timeout_lbl, "Timeout (sec)");
    lv_obj_set_style_text_font(row_timeout_lbl, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(row_timeout_lbl, LV_ALIGN_LEFT_MID);
    lv_obj_set_x(row_timeout_lbl, 10);

    lv_obj_t *aslp_minus_btn = lv_btn_create(row_timeout);
    lv_obj_set_size(aslp_minus_btn, 56, 56);
    lv_obj_align(aslp_minus_btn, LV_ALIGN_RIGHT_MID, -155, 0);
    lv_obj_t *aslp_minus_lbl = lv_label_create(aslp_minus_btn);
    lv_label_set_text(aslp_minus_lbl, LV_SYMBOL_MINUS);
    lv_obj_center(aslp_minus_lbl);
    lv_obj_add_event_cb(aslp_minus_btn, onAutoSleepMinusClickedEventCallback, LV_EVENT_CLICKED, this);

    _auto_sleep_val_label = lv_label_create(row_timeout);
    {
        uint32_t cur_timeout = sleep_get_auto_timeout();
        char val_str[16];
        if (cur_timeout == 0) {
            snprintf(val_str, sizeof(val_str), "Off");
        } else {
            snprintf(val_str, sizeof(val_str), "%lu", (unsigned long)cur_timeout);
        }
        lv_label_set_text(_auto_sleep_val_label, val_str);
    }
    lv_obj_set_style_text_font(_auto_sleep_val_label, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(_auto_sleep_val_label, LV_ALIGN_RIGHT_MID, -78, 0);

    lv_obj_t *aslp_plus_btn = lv_btn_create(row_timeout);
    lv_obj_set_size(aslp_plus_btn, 56, 56);
    lv_obj_align(aslp_plus_btn, LV_ALIGN_RIGHT_MID, -5, 0);
    lv_obj_t *aslp_plus_lbl = lv_label_create(aslp_plus_btn);
    lv_label_set_text(aslp_plus_lbl, LV_SYMBOL_PLUS);
    lv_obj_center(aslp_plus_lbl);
    lv_obj_add_event_cb(aslp_plus_btn, onAutoSleepPlusClickedEventCallback, LV_EVENT_CLICKED, this);

    // Info row: description
    lv_obj_t *row_info = lv_obj_create(aslp_panel);
    lv_obj_set_size(row_info, lv_pct(100), 82);
    lv_obj_clear_flag(row_info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_color(row_info, lv_color_hex(0xF6F6F6), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *row_info_lbl = lv_label_create(row_info);
    lv_label_set_text(row_info_lbl, "0 = never auto-sleep");
    lv_obj_set_style_text_font(row_info_lbl, &lv_font_montserrat_20, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(row_info_lbl, lv_color_hex(0x888888), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(row_info_lbl, LV_ALIGN_LEFT_MID);
    lv_obj_set_x(row_info_lbl, 10);

    // Add Auto-Sleep item to main settings list
    lv_obj_t *aslp_main_item = lv_obj_create(ui_PanelSettingMainContainer);
    lv_obj_set_height(aslp_main_item, 70);
    lv_obj_set_width(aslp_main_item, lv_pct(100));
    lv_obj_clear_flag(aslp_main_item, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(aslp_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(aslp_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(aslp_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(aslp_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(aslp_main_item, lv_color_hex(0xCBCBCB), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(aslp_main_item, 255, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_add_flag(aslp_main_item, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *aslp_main_lbl = lv_label_create(aslp_main_item);
    lv_label_set_text(aslp_main_lbl, LV_SYMBOL_EYE_CLOSE "  Auto Sleep");
    lv_obj_set_style_text_font(aslp_main_lbl, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(aslp_main_lbl, LV_ALIGN_LEFT_MID);
    lv_obj_set_x(aslp_main_lbl, UI_MAIN_ITEM_LEFT_OFFSET);
    lv_obj_t *aslp_main_arrow = lv_img_create(aslp_main_item);
    lv_img_set_src(aslp_main_arrow, &ui_img_arrow_png);
    lv_obj_set_align(aslp_main_arrow, LV_ALIGN_CENTER);
    lv_obj_set_x(aslp_main_arrow, lv_pct(49));
    lv_obj_add_event_cb(aslp_main_item, onAutoSleepMainItemClickedEventCallback, LV_EVENT_CLICKED, this);

    // Register auto-sleep screen
    _screen_list[UI_AUTO_SLEEP_SETTING_INDEX] = _auto_sleep_screen;
    lv_obj_add_event_cb(_auto_sleep_screen, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* ---- Time Setting Screen ---- */
    // Initialize time fields from current system time
    {
        time_t now = time(NULL);
        struct tm t;
        localtime_r(&now, &t);
        _time_hour  = t.tm_hour;
        _time_min   = t.tm_min;
        _time_sec   = t.tm_sec;
        _time_year  = t.tm_year + 1900;
        _time_month = t.tm_mon + 1;
        _time_day   = t.tm_mday;
    }

    _time_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(_time_screen, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(_time_screen, 255, LV_PART_MAIN | LV_STATE_DEFAULT);

    // Return button
    lv_obj_t *time_ret_btn = lv_btn_create(_time_screen);
    lv_obj_set_size(time_ret_btn, 60, 60);
    lv_obj_set_pos(time_ret_btn, 24, 22);
    lv_obj_set_style_bg_color(time_ret_btn, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(time_ret_btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(time_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(time_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(time_ret_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(time_ret_btn, onTimeReturnButtonClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *time_ret_img = lv_img_create(time_ret_btn);
    lv_img_set_src(time_ret_img, &ui_img_return_png);
    lv_obj_center(time_ret_img);

    // Title
    lv_obj_t *time_title = lv_label_create(_time_screen);
    lv_label_set_text(time_title, "Set Time");
    lv_obj_set_style_text_font(time_title, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(time_title, 130, 32);

    // Main panel
    lv_obj_t *time_panel = lv_obj_create(_time_screen);
    lv_obj_set_width(time_panel, lv_pct(92));
    lv_obj_set_height(time_panel, LV_SIZE_CONTENT);
    lv_obj_set_align(time_panel, LV_ALIGN_TOP_MID);
    lv_obj_set_y(time_panel, 100);
    lv_obj_set_flex_flow(time_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(time_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(time_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_gap(time_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(time_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(time_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(time_panel, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    // Helper lambda to create a row with label, value label, minus/plus buttons
    // We use a static helper function instead
    auto make_time_row = [&](lv_obj_t *parent, const char *name, lv_obj_t **val_label_out,
                              lv_event_cb_t minus_cb, lv_event_cb_t plus_cb,
                              const char *init_val) -> lv_obj_t * {
        lv_obj_t *row = lv_obj_create(parent);
        lv_obj_set_size(row, lv_pct(100), 82);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_border_color(row, lv_color_hex(0xF6F6F6), LV_PART_MAIN | LV_STATE_DEFAULT);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, name);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_align(lbl, LV_ALIGN_LEFT_MID);
        lv_obj_set_x(lbl, 10);

        lv_obj_t *minus_btn = lv_btn_create(row);
        lv_obj_set_size(minus_btn, 56, 56);
        lv_obj_align(minus_btn, LV_ALIGN_RIGHT_MID, -145, 0);
        lv_obj_t *minus_lbl = lv_label_create(minus_btn);
        lv_label_set_text(minus_lbl, LV_SYMBOL_MINUS);
        lv_obj_center(minus_lbl);
        lv_obj_add_event_cb(minus_btn, minus_cb, LV_EVENT_CLICKED, this);

        lv_obj_t *val_lbl = lv_label_create(row);
        lv_label_set_text(val_lbl, init_val);
        lv_obj_set_style_text_font(val_lbl, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_align(val_lbl, LV_ALIGN_RIGHT_MID, -73, 0);
        if (val_label_out) *val_label_out = val_lbl;

        lv_obj_t *plus_btn = lv_btn_create(row);
        lv_obj_set_size(plus_btn, 56, 56);
        lv_obj_align(plus_btn, LV_ALIGN_RIGHT_MID, -5, 0);
        lv_obj_t *plus_lbl = lv_label_create(plus_btn);
        lv_label_set_text(plus_lbl, LV_SYMBOL_PLUS);
        lv_obj_center(plus_lbl);
        lv_obj_add_event_cb(plus_btn, plus_cb, LV_EVENT_CLICKED, this);

        return row;
    };

    char buf[8];
    snprintf(buf, sizeof(buf), "%02d", _time_hour);
    make_time_row(time_panel, "Hour",   &_time_hour_label,
                  onTimeHourMinusClickedEventCallback,   onTimeHourPlusClickedEventCallback,   buf);
    snprintf(buf, sizeof(buf), "%02d", _time_min);
    make_time_row(time_panel, "Minute", &_time_min_label,
                  onTimeMinuteMinusClickedEventCallback, onTimeMinutePlusClickedEventCallback, buf);
    snprintf(buf, sizeof(buf), "%02d", _time_sec);
    make_time_row(time_panel, "Second", &_time_sec_label,
                  onTimeSecondMinusClickedEventCallback, onTimeSecondPlusClickedEventCallback, buf);
    snprintf(buf, sizeof(buf), "%d", _time_year);
    make_time_row(time_panel, "Year",   &_time_year_label,
                  onTimeYearMinusClickedEventCallback,   onTimeYearPlusClickedEventCallback,   buf);
    snprintf(buf, sizeof(buf), "%02d", _time_month);
    make_time_row(time_panel, "Month",  &_time_month_label,
                  onTimeMonthMinusClickedEventCallback,  onTimeMonthPlusClickedEventCallback,  buf);
    snprintf(buf, sizeof(buf), "%02d", _time_day);
    make_time_row(time_panel, "Day",    &_time_day_label,
                  onTimeDayMinusClickedEventCallback,    onTimeDayPlusClickedEventCallback,    buf);

    /* Timezone row: shows "UTC+X" or "UTC-X", click to cycle common offsets */
    {
        lv_obj_t *row = lv_obj_create(time_panel);
        lv_obj_set_size(row, lv_pct(100), 82);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_border_color(row, lv_color_hex(0xF6F6F6), LV_PART_MAIN | LV_STATE_DEFAULT);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, "Timezone");
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_align(lbl, LV_ALIGN_LEFT_MID);
        lv_obj_set_x(lbl, 10);

        lv_obj_t *minus_btn = lv_btn_create(row);
        lv_obj_set_size(minus_btn, 56, 56);
        lv_obj_align(minus_btn, LV_ALIGN_RIGHT_MID, -145, 0);
        lv_obj_t *minus_lbl = lv_label_create(minus_btn);
        lv_label_set_text(minus_lbl, LV_SYMBOL_MINUS);
        lv_obj_center(minus_lbl);
        lv_obj_add_event_cb(minus_btn, onTimeTzMinusClickedEventCallback, LV_EVENT_CLICKED, this);

        char tz_buf[16];
        snprintf(tz_buf, sizeof(tz_buf), "UTC%+d", (int)(_time_tz_offset / 3600));
        _time_tz_label = lv_label_create(row);
        lv_label_set_text(_time_tz_label, tz_buf);
        lv_obj_set_style_text_font(_time_tz_label, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_align(_time_tz_label, LV_ALIGN_RIGHT_MID, -73, 0);

        lv_obj_t *plus_btn = lv_btn_create(row);
        lv_obj_set_size(plus_btn, 56, 56);
        lv_obj_align(plus_btn, LV_ALIGN_RIGHT_MID, -5, 0);
        lv_obj_t *plus_lbl = lv_label_create(plus_btn);
        lv_label_set_text(plus_lbl, LV_SYMBOL_PLUS);
        lv_obj_center(plus_lbl);
        lv_obj_add_event_cb(plus_btn, onTimeTzPlusClickedEventCallback, LV_EVENT_CLICKED, this);
    }

    // Apply button
    lv_obj_t *time_apply_btn = lv_btn_create(_time_screen);
    lv_obj_set_size(time_apply_btn, 200, 60);
    lv_obj_align(time_apply_btn, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_t *time_apply_lbl = lv_label_create(time_apply_btn);
    lv_label_set_text(time_apply_lbl, "Apply");
    lv_obj_set_style_text_font(time_apply_lbl, &lv_font_montserrat_24, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_center(time_apply_lbl);
    lv_obj_add_event_cb(time_apply_btn, onTimeApplyClickedEventCallback, LV_EVENT_CLICKED, this);

    // Add Time item to main settings list
    lv_obj_t *time_main_item = lv_obj_create(ui_PanelSettingMainContainer);
    lv_obj_set_height(time_main_item, 70);
    lv_obj_set_width(time_main_item, lv_pct(100));
    lv_obj_clear_flag(time_main_item, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(time_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(time_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(time_main_item, lv_color_hex(0xFFFFFF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(time_main_item, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(time_main_item, lv_color_hex(0xCBCBCB), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(time_main_item, 255, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_add_flag(time_main_item, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *time_main_lbl = lv_label_create(time_main_item);
    lv_label_set_text(time_main_lbl, LV_SYMBOL_REFRESH "  Set Time");
    lv_obj_set_style_text_font(time_main_lbl, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(time_main_lbl, LV_ALIGN_LEFT_MID);
    lv_obj_set_x(time_main_lbl, UI_MAIN_ITEM_LEFT_OFFSET);
    lv_obj_t *time_main_arrow = lv_img_create(time_main_item);
    lv_img_set_src(time_main_arrow, &ui_img_arrow_png);
    lv_obj_set_align(time_main_arrow, LV_ALIGN_CENTER);
    lv_obj_set_x(time_main_arrow, lv_pct(49));
    lv_obj_add_event_cb(time_main_item, onTimeMainItemClickedEventCallback, LV_EVENT_CLICKED, this);

    // Register time screen
    _screen_list[UI_TIME_SETTING_INDEX] = _time_screen;
    lv_obj_add_event_cb(_time_screen, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);

    /* ---- Power Management Screen ---- */
    _pm_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(_pm_screen, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(_pm_screen, 255, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *pm_ret_btn = lv_btn_create(_pm_screen);
    lv_obj_set_size(pm_ret_btn, 60, 60);
    lv_obj_set_pos(pm_ret_btn, 24, 22);
    lv_obj_set_style_bg_color(pm_ret_btn, lv_color_hex(0xE5F3FF), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(pm_ret_btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(pm_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(pm_ret_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(pm_ret_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(pm_ret_btn, onPowerReturnButtonClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *pm_ret_img = lv_img_create(pm_ret_btn);
    lv_img_set_src(pm_ret_img, &ui_img_return_png);
    lv_obj_center(pm_ret_img);

    lv_obj_t *pm_title = lv_label_create(_pm_screen);
    lv_label_set_text(pm_title, "Power management");
    lv_obj_set_style_text_font(pm_title, &lv_font_montserrat_30, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(pm_title, 130, 32);

    _pm_status_label = lv_label_create(_pm_screen);
    lv_obj_set_width(_pm_status_label, lv_pct(90));
    lv_obj_align(_pm_status_label, LV_ALIGN_TOP_MID, 0, 92);
    lv_label_set_long_mode(_pm_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(_pm_status_label, &lv_font_montserrat_18, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_label_set_text(_pm_status_label, "AXP202 snapshot loading...");

    _pm_message_label = lv_label_create(_pm_screen);
    lv_obj_set_width(_pm_message_label, lv_pct(90));
    lv_obj_align(_pm_message_label, LV_ALIGN_TOP_MID, 0, 128);
    lv_label_set_long_mode(_pm_message_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(_pm_message_label, &lv_font_montserrat_16, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(_pm_message_label, lv_color_hex(0xA04040), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_label_set_text(_pm_message_label, "");

    _pm_regs_text = lv_textarea_create(_pm_screen);
    lv_obj_set_size(_pm_regs_text, lv_pct(90), 250);
    lv_obj_align(_pm_regs_text, LV_ALIGN_TOP_MID, 0, 160);
    lv_textarea_set_text(_pm_regs_text, "Press Refresh to read AXP202 registers");
    lv_textarea_set_one_line(_pm_regs_text, false);
    lv_obj_set_style_text_font(_pm_regs_text, &lv_font_montserrat_14, LV_PART_MAIN | LV_STATE_DEFAULT);

    static char reg_options[1024];
    static char value_options[4096];
    size_t reg_offset = 0;
    size_t value_offset = 0;
    for (int i = 0; i < 256; ++i) {
        int written = snprintf(reg_options + reg_offset, sizeof(reg_options) - reg_offset,
                               "%02X%s", i, (i == 255) ? "" : "\n");
        if (written > 0 && reg_offset + (size_t)written < sizeof(reg_options)) {
            reg_offset += (size_t)written;
        }
        char binary_value[9];
        byte_to_binary_string((uint8_t)i, binary_value);
        written = snprintf(value_options + value_offset, sizeof(value_options) - value_offset,
                           "%02X  %s%s", i, binary_value, (i == 255) ? "" : "\n");
        if (written > 0 && value_offset + (size_t)written < sizeof(value_options)) {
            value_offset += (size_t)written;
        }
    }

    lv_obj_t *pm_reg_label = lv_label_create(_pm_screen);
    lv_label_set_text(pm_reg_label, "Register");
    lv_obj_set_style_text_font(pm_reg_label, &lv_font_montserrat_18, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(pm_reg_label, LV_ALIGN_TOP_LEFT, 38, 425);

    lv_obj_t *pm_value_label = lv_label_create(_pm_screen);
    lv_label_set_text(pm_value_label, "Value");
    lv_obj_set_style_text_font(pm_value_label, &lv_font_montserrat_18, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(pm_value_label, LV_ALIGN_TOP_LEFT, 222, 425);

    _pm_reg_roller = lv_roller_create(_pm_screen);
    lv_roller_set_options(_pm_reg_roller, reg_options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(_pm_reg_roller, 5);
    lv_obj_set_size(_pm_reg_roller, 140, 160);
    lv_obj_align(_pm_reg_roller, LV_ALIGN_TOP_LEFT, 24, 450);
    lv_roller_set_selected(_pm_reg_roller, 0, LV_ANIM_OFF);

    _pm_value_roller = lv_roller_create(_pm_screen);
    lv_roller_set_options(_pm_value_roller, value_options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(_pm_value_roller, 5);
    lv_obj_set_size(_pm_value_roller, 140, 160);
    lv_obj_align(_pm_value_roller, LV_ALIGN_TOP_LEFT, 208, 450);
    lv_roller_set_selected(_pm_value_roller, 0, LV_ANIM_OFF);

    lv_obj_t *pm_buttons = lv_obj_create(_pm_screen);
    lv_obj_set_size(pm_buttons, lv_pct(90), 62);
    lv_obj_align(pm_buttons, LV_ALIGN_TOP_MID, 0, 625);
    lv_obj_set_flex_flow(pm_buttons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pm_buttons, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(pm_buttons, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_gap(pm_buttons, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(pm_buttons, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(pm_buttons, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(pm_buttons, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *pm_refresh_btn = lv_btn_create(pm_buttons);
    lv_obj_set_size(pm_refresh_btn, 100, 56);
    lv_obj_add_event_cb(pm_refresh_btn, onPowerRefreshClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *pm_refresh_lbl = lv_label_create(pm_refresh_btn);
    lv_label_set_text(pm_refresh_lbl, "Refresh");
    lv_obj_center(pm_refresh_lbl);

    lv_obj_t *pm_read_btn = lv_btn_create(pm_buttons);
    lv_obj_set_size(pm_read_btn, 100, 56);
    lv_obj_add_event_cb(pm_read_btn, onPowerReadClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *pm_read_lbl = lv_label_create(pm_read_btn);
    lv_label_set_text(pm_read_lbl, "Read");
    lv_obj_center(pm_read_lbl);

    lv_obj_t *pm_write_btn = lv_btn_create(pm_buttons);
    lv_obj_set_size(pm_write_btn, 100, 56);
    lv_obj_add_event_cb(pm_write_btn, onPowerWriteClickedEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *pm_write_lbl = lv_label_create(pm_write_btn);
    lv_label_set_text(pm_write_lbl, "Write");
    lv_obj_center(pm_write_lbl);

    // Register power management screen
    _screen_list[UI_POWER_MANAGEMENT_SETTING_INDEX] = _pm_screen;
    lv_obj_add_event_cb(_pm_screen, onScreenLoadEventCallback, LV_EVENT_SCREEN_LOADED, this);
}

void AppSettings::processWifiConnect(WifiConnectState_t state)
{
    switch (state) {
    case WIFI_CONNECT_HIDE:
        lv_obj_add_flag(_panel_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_img_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_spinner_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        break;
    case WIFI_CONNECT_RUNNING:
        lv_obj_clear_flag(_panel_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_img_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_spinner_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        break;
    case WIFI_CONNECT_SUCCESS:
        lv_obj_clear_flag(_panel_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_img_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(_img_wifi_connect, &img_wifi_connect_success);
        lv_obj_add_flag(_spinner_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        break;
    case WIFI_CONNECT_FAIL:
        lv_obj_clear_flag(_panel_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_img_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(_img_wifi_connect, &img_wifi_connect_fail);
        lv_obj_add_flag(_spinner_wifi_connect, LV_OBJ_FLAG_HIDDEN);
        break;
    default:
        break;
    }
}

bool AppSettings::loadNvsParam(void)
{
    esp_err_t err = ESP_OK;
    nvs_handle_t nvs_handle;
    err = nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) opening NVS handle!", esp_err_to_name(err));
        return false;
    }

    for (auto& key_value : _nvs_param_map) {
        err = nvs_get_i32(nvs_handle, key_value.first.c_str(), &key_value.second);
        switch (err) {
        case ESP_OK:
            ESP_LOGI(TAG, "Load %s: %d", key_value.first.c_str(), key_value.second);
            break;
        case ESP_ERR_NVS_NOT_FOUND:
            err = nvs_set_i32(nvs_handle, key_value.first.c_str(), key_value.second);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Error (%s) setting %s", esp_err_to_name(err), key_value.first.c_str());
            }
            ESP_LOGW(TAG, "The value of %s is not initialized yet, set it to default value: %d", key_value.first.c_str(),
                     key_value.second);
            break;
        default:
            break;
        }
    }

    err = nvs_commit(nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) committing NVS changes", esp_err_to_name(err));
        return false;
    }
    nvs_close(nvs_handle);

    return true;
}

bool AppSettings::setNvsParam(std::string key, int value)
{
    esp_err_t err = ESP_OK;
    nvs_handle_t nvs_handle;
    err = nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) opening NVS handle!", esp_err_to_name(err));
        return false;
    }

    err = nvs_set_i32(nvs_handle, key.c_str(), value);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) setting %s", esp_err_to_name(err), key.c_str());
    }

    err = nvs_commit(nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) committing NVS changes", esp_err_to_name(err));
        return false;
    }
    nvs_close(nvs_handle);

    return true;
}

void AppSettings::updateUiByNvsParam(void)
{
    if (_nvs_param_map[NVS_KEY_WIFI_ENABLE]) {
        lv_obj_add_state(ui_SwitchPanelScreenSettingWiFiSwitch, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(ui_SwitchPanelScreenSettingWiFiSwitch, LV_STATE_CHECKED);
    }

    if (_nvs_param_map[NVS_KEY_BLE_ENABLE]) {
        lv_obj_add_state(ui_SwitchPanelScreenSettingBLESwitch, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(ui_SwitchPanelScreenSettingBLESwitch, LV_STATE_CHECKED);
    }

    lv_slider_set_value(ui_SliderPanelScreenSettingLightSwitch1, _nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS], LV_ANIM_OFF);

}

esp_err_t AppSettings::initWifi()
{
    xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_CONNECTED);
    xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_INIT_DONE);
    xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_SCANING);
    if(!(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_UI_INIT_DONE)) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_UI_INIT_DONE);
    }

#if CONFIG_APP_WIFI_BLE_ENABLE
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifiEventHandler,
                                                        this,
                                                        &instance_any_id));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    return ESP_OK;
#else
    ESP_LOGW(TAG, "WiFi/BLE disabled at compile time (ESP32-C6 in hardware reset)");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void AppSettings::startWifiScan(void)
{
    ESP_LOGI(TAG, "Start Wi-Fi scan");
    xEventGroupSetBits(s_wifi_event_group, WIFI_EVENT_SCANING);
    lv_obj_clear_flag(ui_SpinnerScreenSettingWiFi, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(ui_SwitchPanelScreenSettingWiFiSwitch, LV_OBJ_FLAG_CLICKABLE);
}

void AppSettings::stopWifiScan(void)
{
    ESP_LOGI(TAG, "Stop Wi-Fi scan");
    xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_SCANING);
    lv_obj_add_flag(ui_PanelScreenSettingWiFiList, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_SpinnerScreenSettingWiFi, LV_OBJ_FLAG_HIDDEN);
    deinitWifiListButton();
}

void AppSettings::scanWifiAndUpdateUi(void)
{
#if CONFIG_APP_WIFI_BLE_ENABLE
    bool psk_flag = false;

    uint16_t number = SCAN_LIST_SIZE;
    wifi_ap_record_t ap_info[SCAN_LIST_SIZE];
    uint16_t ap_count = 0;
    memset(ap_info, 0, sizeof(ap_info));

    esp_wifi_start();
    esp_wifi_scan_start(NULL, true);
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(&ap_count));
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&number, ap_info));
#if ENABLE_DEBUG_LOG
    ESP_LOGI(TAG, "Total APs scanned = %u", ap_count);
#endif

    bsp_display_lock(0);
    if(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING) {
        deinitWifiListButton();
    }
    bsp_display_unlock();

    for (int i = 0; (i < SCAN_LIST_SIZE) && (i < ap_count); i++) {
#if ENABLE_DEBUG_LOG
        ESP_LOGI(TAG, "SSID \t\t%s", ap_info[i].ssid);
        ESP_LOGI(TAG, "RSSI \t\t%d", ap_info[i].rssi);
        ESP_LOGI(TAG, "Channel \t\t%d", ap_info[i].primary);
#endif

        if(ap_info[i].authmode != WIFI_AUTH_OPEN && ap_info[i].authmode != WIFI_AUTH_OWE) {
            psk_flag = true;
        }
#if ENABLE_DEBUG_LOG
        ESP_LOGI(TAG, "psk_flag: %d", psk_flag);
#endif

        if(ap_info[i].rssi > -100 && ap_info[i].rssi <= -80) {
            _wifi_signal_strength_level = WIFI_SIGNAL_STRENGTH_WEAK;
        } else if(ap_info[i].rssi > -80 && ap_info[i].rssi <= -60) {
            _wifi_signal_strength_level = WIFI_SIGNAL_STRENGTH_MODERATE;
        } else if(ap_info[i].rssi > -60) {
            _wifi_signal_strength_level = WIFI_SIGNAL_STRENGTH_GOOD;
        } else {
            _wifi_signal_strength_level = WIFI_SIGNAL_STRENGTH_NONE;
        }
#if ENABLE_DEBUG_LOG
        ESP_LOGI(TAG, "signal_strength: %d", _wifi_signal_strength_level);
#endif

        bsp_display_lock(0);
        if(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING) {
            initWifiListButton(label_wifi_ssid[i], img_img_wifi_lock[i], wifi_image[i], wifi_connect[i],
                                ap_info[i].ssid, psk_flag, _wifi_signal_strength_level);     
        }
        bsp_display_unlock();
    }
#endif /* CONFIG_APP_WIFI_BLE_ENABLE */
}

void AppSettings::initWifiListButton(lv_obj_t* lv_label_ssid, lv_obj_t* lv_img_wifi_lock, lv_obj_t* lv_wifi_img,
                                     lv_obj_t *lv_wifi_connect, uint8_t* ssid, bool psk, WifiSignalStrengthLevel_t signal_strength)
{
    lv_label_set_text_fmt(lv_label_ssid, "%s", (const char*)ssid);

    if (strcmp((const char*)ssid, (const char*)st_wifi_ssid) == 0) {
        lv_obj_clear_flag(lv_wifi_connect, LV_OBJ_FLAG_HIDDEN);
    }

    if(psk) {
        lv_img_set_src(lv_img_wifi_lock, &img_wifi_lock);
        lv_obj_clear_flag(lv_img_wifi_lock, LV_OBJ_FLAG_HIDDEN);
    }

    if (signal_strength == WIFI_SIGNAL_STRENGTH_GOOD) {
        lv_img_set_src(lv_wifi_img, &img_wifisignal_good);
    } else if (signal_strength == WIFI_SIGNAL_STRENGTH_MODERATE) {
        lv_img_set_src(lv_wifi_img, &img_wifisignal_moderate);
    } else if (signal_strength == WIFI_SIGNAL_STRENGTH_WEAK) {
        lv_img_set_src(lv_wifi_img, &img_wifisignal_wake);
    } else {
        lv_img_set_src(lv_wifi_img, &img_wifisignal_absent);
    }
}

void AppSettings::deinitWifiListButton(void)
{
    for (int i = 0; i < SCAN_LIST_SIZE; i++) {
        lv_obj_add_flag(img_img_wifi_lock[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(wifi_connect[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void AppSettings::euiRefresTask(void *arg)
{
    AppSettings *app = (AppSettings *)arg;
    time_t now;
    struct tm timeinfo;
    bool is_time_pm = false;
    // char textBuf[50];
    uint16_t free_sram_size_kb = 0;
    uint16_t total_sram_size_kb = 0;
    uint16_t free_psram_size_kb = 0;
    uint16_t total_psram_size_kb = 0;

    if (app == NULL) {
        ESP_LOGE(TAG, "App instance is NULL");
        goto err;
    }

    while (1) {
        /* Update status bar */
        // time
        time(&now);
        localtime_r(&now, &timeinfo);
        is_time_pm = (timeinfo.tm_hour >= 12);

        bsp_display_lock(0);
        if(!app->status_bar->setClock(timeinfo.tm_hour, timeinfo.tm_min, is_time_pm)) {
            ESP_LOGE(TAG, "Set clock failed");
        }
        bsp_display_unlock();

        // Update WiFi icon state
        if((xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_CONNECTED)) {
            app_sntp_init();

            bsp_display_lock(0);
            if(app->_wifi_signal_strength_level == WIFI_SIGNAL_STRENGTH_NONE) {
                app->status_bar->setWifiIconState(0);
            } else if(app->_wifi_signal_strength_level == WIFI_SIGNAL_STRENGTH_WEAK) {
                app->status_bar->setWifiIconState(1);
            } else if(app->_wifi_signal_strength_level == WIFI_SIGNAL_STRENGTH_MODERATE) {
                app->status_bar->setWifiIconState(2);
            } else if (app->_wifi_signal_strength_level == WIFI_SIGNAL_STRENGTH_GOOD) {
                app->status_bar->setWifiIconState(3);
            }
            bsp_display_unlock();
        }

        /* Updte Smart Gadget app */
        // app->updateGadgetTime(timeinfo);

        // Update memory in backstage
        if(app->backstage->checkVisible()) {
            free_sram_size_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
            total_sram_size_kb = heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024;
            free_psram_size_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
            total_psram_size_kb = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024;
            ESP_LOGI(TAG, "Free sram size: %d KB, total sram size: %d KB, "
                        "free psram size: %d KB, total psram size: %d KB",
                        free_sram_size_kb, total_sram_size_kb, free_psram_size_kb, total_psram_size_kb);

            bsp_display_lock(0);
            if(!app->backstage->setMemoryLabel(free_sram_size_kb, total_sram_size_kb, free_psram_size_kb, total_psram_size_kb)) {
                ESP_LOGE(TAG, "Update memory usage failed");
            }
            bsp_display_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(HOME_REFRESH_TASK_PERIOD_MS));
    }

err:
    vTaskDelete(NULL);
}


void AppSettings::euiBatteryTask(void *arg)
{
    AppSettings *app = (AppSettings *)arg;
    while (1) {
        uint16_t voltage_mv = 0;
        bool charge_flag = false;
        meshcore_axp202_snapshot_t snap;
        if (meshcore_axp202_get_battery_voltage(&voltage_mv) == ESP_OK &&
            meshcore_platform_axp202_snapshot(&snap) == ESP_OK) {
            charge_flag = (snap.charging != 0);
        }

        // Convert voltage to percent (2.75..4.2 V range) for standard ESP-Brookesia status bar API
        float voltage_v = (float)voltage_mv / 1000.0f;
        if (voltage_v > 4.2f) voltage_v = 4.2f;
        if (voltage_v < 2.75f) voltage_v = 2.75f;
        int percent = (int)((voltage_v - 2.75f) / (4.2f - 2.75f) * 100.0f);

        bsp_display_lock(0);
        if (!app->status_bar->setBatteryPercent(charge_flag, percent)) {
            ESP_LOGE(TAG, "Set battery percent failed");
        }
        bsp_display_unlock();

        vTaskDelay(pdMS_TO_TICKS(60000));
    }

    vTaskDelete(NULL);
}

void AppSettings::refreshPowerManagementUi(void)
{
    if (!_pm_screen || !_pm_status_label || !_pm_message_label || !_pm_regs_text) {
        return;
    }

    refreshPowerManagementStatusOnly();

    meshcore_axp202_snapshot_t snap;
    if (meshcore_platform_axp202_snapshot(&snap) != ESP_OK) {
        return;
    }

    char dump[2048];
    build_axp202_dump(dump, sizeof(dump));
    lv_textarea_set_text(_pm_regs_text, dump);
}

void AppSettings::refreshPowerManagementStatusOnly(void)
{
    if (!_pm_screen || !_pm_status_label || !_pm_message_label) {
        return;
    }

    meshcore_axp202_snapshot_t snap;
    if (meshcore_platform_axp202_snapshot(&snap) != ESP_OK) {
        lv_label_set_text(_pm_status_label, "AXP202 telemetry is unavailable");
        lv_label_set_text(_pm_message_label, "");
        return;
    }

    char status[256];
    /* When charging (USB/ACIN present), show charge current;
     * when discharging (battery only), show discharge current with minus sign */
    if (snap.charging) {
        snprintf(status, sizeof(status),
                 "Ready: %s | PSU: %s | Charging: %s | Vbat: %u mV | Ibat: %u mA | Seq: %u",
                 snap.ready ? "yes" : "no",
                 power_source_to_string(snap.power_source),
                 snap.charging ? "yes" : "no",
                 snap.battery_mv,
                 snap.charge_ma,
                 snap.seq);
    } else {
        snprintf(status, sizeof(status),
                 "Ready: %s | PSU: %s | Charging: %s | Vbat: %u mV | Ibat: -%u mA | Seq: %u",
                 snap.ready ? "yes" : "no",
                 power_source_to_string(snap.power_source),
                 snap.charging ? "yes" : "no",
                 snap.battery_mv,
                 snap.discharge_ma,
                 snap.seq);
    }
    lv_label_set_text(_pm_status_label, status);

    char message[128];
    snprintf(message, sizeof(message), "Last result: 0x%02X | Error: 0x%02X",
             snap.result, snap.error);
    lv_label_set_text(_pm_message_label, message);
}

void AppSettings::wifiScanTask(void *arg)
{
    AppSettings *app = (AppSettings *)arg;
    esp_err_t ret = ESP_OK;

    if (app == NULL) {
        ESP_LOGE(TAG, "App instance is NULL");
        goto err;
    }

    ret = app->initWifi();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init Wi-Fi failed");
        goto err;
    }

    if (ret == ESP_OK) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_EVENT_INIT_DONE);
        ESP_LOGI(TAG, "wifi_init done");
    } else {
        ESP_LOGE(TAG, "wifi_init failed");
    }

    while (true) {
        if((xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_INIT_DONE) &&
           (xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_UI_INIT_DONE)){
            lv_obj_add_flag(ui_SwitchPanelScreenSettingWiFiSwitch, LV_OBJ_FLAG_CLICKABLE);
            xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_INIT_DONE);
            xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_UI_INIT_DONE);
        }

        if(xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING){
            app->scanWifiAndUpdateUi();
            vTaskDelay(pdMS_TO_TICKS(WIFI_SCAN_TASK_PERIOD_MS));
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

err:
    vTaskDelete(NULL);
}

void AppSettings::wifiConnectTask(void *arg)
{
    AppSettings *app = (AppSettings *)arg;
#if CONFIG_APP_WIFI_BLE_ENABLE
    wifi_config_t wifi_config = { 0 };

    esp_wifi_disconnect();
    app->status_bar->setWifiIconState(0);

    memcpy(st_wifi_ssid, lv_label_get_text(ui_LabelScreenSettingVerificationSSID), sizeof(wifi_config.sta.ssid));
    memcpy(st_wifi_password, lv_textarea_get_text(ui_TextAreaScreenSettingVerificationPassword), sizeof(wifi_config.sta.ssid));

    memcpy(wifi_config.sta.ssid, st_wifi_ssid, sizeof(wifi_config.sta.ssid));
    memcpy(wifi_config.sta.password, st_wifi_password, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );

    ESP_LOGI(TAG, "SSID:%s, password:%s.", wifi_config.sta.ssid, wifi_config.sta.password);
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_EVENT_CONNECTED,
            pdFALSE,
            pdFALSE,
            pdMS_TO_TICKS(WIFI_CONNECT_RET_WAIT_TIME_MS));

    if (bits & WIFI_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "Connected successfully");

        if (!app->_is_ui_del) {
            bsp_display_lock(0);
            app->processWifiConnect(WIFI_CONNECT_SUCCESS);
            bsp_display_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(WIFI_CONNECT_UI_WAIT_TIME_MS));

        if (!app->_is_ui_del) {
            bsp_display_lock(0);
            app->processWifiConnect(WIFI_CONNECT_HIDE);
            // lv_obj_clear_flag(ui_KeyboardScreenSettingVerification, LV_OBJ_FLAG_HIDDEN);
            lv_textarea_set_text(ui_TextAreaScreenSettingVerificationPassword, "");
            app->back();
            bsp_display_unlock();
        }

        // app->updateGadgetTime(timeinfo);
    } else {
        ESP_LOGI(TAG, "Connect failed");

        if (!app->_is_ui_del) {
            bsp_display_lock(0);
            app->processWifiConnect(WIFI_CONNECT_FAIL);
            bsp_display_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(WIFI_CONNECT_UI_WAIT_TIME_MS));

        if (!app->_is_ui_del) {
            bsp_display_lock(0);
            app->processWifiConnect(WIFI_CONNECT_HIDE);
            // lv_obj_clear_flag(ui_KeyboardScreenSettingVerification, LV_OBJ_FLAG_HIDDEN);
            lv_textarea_set_text(ui_TextAreaScreenSettingVerificationPassword, "");
            // app->back();
            bsp_display_unlock();
        }
    }

    // if (!app->_is_ui_del) {
    //     xEventGroupSetBits(s_wifi_event_group, WIFI_EVENT_SCANING);
    //     app->startWifiScan();
    // }

    vTaskDelete(NULL);
#else
    (void)app;
    vTaskDelete(NULL);
#endif
}

void AppSettings::wifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
#if CONFIG_APP_WIFI_BLE_ENABLE
    AppSettings *app = (AppSettings *)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_EVENT_CONNECTED);
        ESP_LOGI(TAG, "connected to ap SSID:%s, password:%s.", st_wifi_ssid, st_wifi_password);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_CONNECTED);
        ESP_LOGI(TAG, "disconnected from ap SSID:%s, password:%s.", st_wifi_ssid, st_wifi_password);
        memset(st_wifi_ssid, 0, sizeof(st_wifi_ssid));

        // app->back();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        if(lv_obj_has_flag(ui_PanelScreenSettingWiFiList, LV_OBJ_FLAG_HIDDEN) &&
           xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_SCANING) {
            if (!app->_is_ui_del) {
                bsp_display_lock(0);
                lv_obj_clear_flag(ui_PanelScreenSettingWiFiList, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(ui_SpinnerScreenSettingWiFi, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(ui_SwitchPanelScreenSettingWiFiSwitch, LV_OBJ_FLAG_CLICKABLE);
                app->status_bar->setWifiIconState(0);
                bsp_display_unlock();
            }
        }
    }
#endif /* CONFIG_APP_WIFI_BLE_ENABLE */
}

void AppSettings::onKeyboardScreenSettingVerificationClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    lv_obj_t *target = lv_event_get_target(e);

    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    lv_keyboard_set_textarea(target, ui_TextAreaScreenSettingVerificationPassword);

    if(lv_keyboard_get_selected_btn(target) == 39) {
        app->processWifiConnect(WIFI_CONNECT_RUNNING);
        // lv_obj_add_flag(ui_KeyboardScreenSettingVerification, LV_OBJ_FLAG_HIDDEN);

        app->stopWifiScan();

        xTaskCreatePinnedToCore(wifiConnectTask, "wifi Connect", WIFI_CONNECT_TASK_STACK_SIZE, app,
                                WIFI_CONNECT_TASK_PRIORITY, NULL, WIFI_CONNECT_TASK_STACK_CORE);
    }

end:
    return;
}

void AppSettings::onScreenLoadEventCallback( lv_event_t * e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    SettingScreenIndex_t last_scr_index = app->_screen_index;

    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    for (int i = 0; i < UI_MAX_INDEX; i++) {
        if (app->_screen_list[i] == lv_event_get_target(e)) {
            app->_screen_index = (SettingScreenIndex_t)i;
            break;
        }
    }

    if (last_scr_index == UI_WIFI_SCAN_INDEX) {
        app->stopWifiScan();
    }

    if ((app->_screen_index == UI_WIFI_SCAN_INDEX) && (app->_nvs_param_map[NVS_KEY_WIFI_ENABLE] == true)) {
        app->startWifiScan();
    }

    if (app->_screen_index == UI_POWER_MANAGEMENT_SETTING_INDEX) {
        esp_err_t err = meshcore_axp202_refresh_all();
        app->refreshPowerManagementUi();
        if (err != ESP_OK && app->_pm_message_label) {
            char err_text[96];
            snprintf(err_text, sizeof(err_text), "Refresh failed: %s", esp_err_to_name(err));
            lv_label_set_text(app->_pm_message_label, err_text);
        }
    }

end:
    return;
}

void AppSettings::onSwitchPanelScreenSettingWiFiSwitchValueChangeEventCallback( lv_event_t * e) {
    lv_state_t state = lv_obj_get_state(ui_SwitchPanelScreenSettingWiFiSwitch);

    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    if (state & LV_STATE_CHECKED) {
        app->_nvs_param_map[NVS_KEY_WIFI_ENABLE] = true;
        app->setNvsParam(NVS_KEY_WIFI_ENABLE, 1);
        if (app->_screen_index == UI_WIFI_SCAN_INDEX) {
            app->startWifiScan();
        }
    } else {
        app->_nvs_param_map[NVS_KEY_WIFI_ENABLE] = false;
        app->setNvsParam(NVS_KEY_WIFI_ENABLE, 0);
        if (app->_screen_index == UI_WIFI_SCAN_INDEX) {
            app->stopWifiScan();
            if (xEventGroupGetBits(s_wifi_event_group) & WIFI_EVENT_CONNECTED) {
#if CONFIG_APP_WIFI_BLE_ENABLE
                ESP_ERROR_CHECK(esp_wifi_disconnect());
                app->status_bar->setWifiIconState(0);
#endif
            }
        }
    }

end:
    return;
}

void AppSettings::onButtonWifiListClickedEventCallback(lv_event_t * e)
{
    lv_obj_t *label_wifi_ssid = (lv_obj_t*)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);
    lv_area_t btn_click_area;
    lv_point_t point;

    lv_obj_get_click_area(btn, &btn_click_area);
    lv_indev_get_point(lv_indev_get_act(), &point);
    if ((point.x < btn_click_area.x1) || (point.x > btn_click_area.x2) ||
        (point.y < btn_click_area.y1) || (point.y > btn_click_area.y2)) {
        return;
    }

    lv_scr_load(ui_ScreenSettingVerification);
    lv_label_set_text_fmt(ui_LabelScreenSettingVerificationSSID, "%s", lv_label_get_text(label_wifi_ssid));

    xEventGroupClearBits(s_wifi_event_group, WIFI_EVENT_SCANING);

#if CONFIG_APP_WIFI_BLE_ENABLE
    esp_wifi_scan_stop();
#endif
}

void AppSettings::onSwitchPanelScreenSettingBLESwitchValueChangeEventCallback( lv_event_t * e) {
    lv_state_t state = lv_obj_get_state(ui_SwitchPanelScreenSettingBLESwitch);

    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    if (state & LV_STATE_CHECKED) {
        app->_nvs_param_map[NVS_KEY_WIFI_ENABLE] = true;
        app->setNvsParam(NVS_KEY_BLE_ENABLE, 1);
    } else {
        app->_nvs_param_map[NVS_KEY_WIFI_ENABLE] = false;
        app->setNvsParam(NVS_KEY_BLE_ENABLE, 0);
    }

end:
    return;
}

void AppSettings::onSliderPanelVolumeSwitchValueChangeEventCallback( lv_event_t * e) {
    (void)e;
}

void AppSettings::onSliderPanelLightSwitchValueChangeEventCallback( lv_event_t * e) {
    brightness = lv_slider_get_value(ui_SliderPanelScreenSettingLightSwitch1);

    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    if (brightness != app->_nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS]) {
        // if ((bsp_display_brightness_set(brightness) != ESP_OK) && (bsp_display_brightness_get() != brightness)) {
        if (bsp_display_brightness_set(brightness) != ESP_OK) {
            ESP_LOGE(TAG, "Set brightness failed");
            lv_slider_set_value(ui_SliderPanelScreenSettingLightSwitch1, app->_nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS], LV_ANIM_OFF);
            return;
        }
        app->_nvs_param_map[NVS_KEY_DISPLAY_BRIGHTNESS] = brightness;
        app->setNvsParam(NVS_KEY_DISPLAY_BRIGHTNESS, brightness);
    }

end:
    return;
}

/* ------------------------------------------------------------------ */
/*  Auto-Sleep callbacks                                               */
/* ------------------------------------------------------------------ */

void AppSettings::onAutoSleepMainItemClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    lv_scr_load(app->_auto_sleep_screen);

end:
    return;
}

void AppSettings::onAutoSleepReturnButtonClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    lv_scr_load(ui_ScreenSettingMain);

end:
    return;
}

static void update_auto_sleep_label(lv_obj_t *label, uint32_t seconds)
{
    char val_str[16];
    if (seconds == 0) {
        snprintf(val_str, sizeof(val_str), "Off");
    } else {
        snprintf(val_str, sizeof(val_str), "%lu", (unsigned long)seconds);
    }
    lv_label_set_text(label, val_str);
}

void AppSettings::onAutoSleepMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    {
        uint32_t cur = sleep_get_auto_timeout();
        if (cur >= 30) {
            cur -= 30;  /* step = 30 seconds */
        } else {
            cur = 0;
        }
        sleep_set_auto_timeout(cur);
        update_auto_sleep_label(app->_auto_sleep_val_label, cur);
    }

end:
    return;
}

void AppSettings::onAutoSleepPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    {
        uint32_t cur = sleep_get_auto_timeout();
        cur += 30;  /* step = 30 seconds */
        if (cur > 600) cur = 600;  /* max 10 minutes */
        sleep_set_auto_timeout(cur);
        update_auto_sleep_label(app->_auto_sleep_val_label, cur);
    }

end:
    return;
}

/* ------------------------------------------------------------------ */
/*  Time Setting callbacks                                             */
/* ------------------------------------------------------------------ */

void AppSettings::onTimeMainItemClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    // Refresh fields from current system time
    {
        time_t now = time(NULL);
        struct tm t;
        localtime_r(&now, &t);
        app->_time_hour  = t.tm_hour;
        app->_time_min   = t.tm_min;
        app->_time_sec   = t.tm_sec;
        app->_time_year  = t.tm_year + 1900;
        app->_time_month = t.tm_mon + 1;
        app->_time_day   = t.tm_mday;
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d", app->_time_hour);  lv_label_set_text(app->_time_hour_label,  buf);
    snprintf(buf, sizeof(buf), "%02d", app->_time_min);   lv_label_set_text(app->_time_min_label,   buf);
    snprintf(buf, sizeof(buf), "%02d", app->_time_sec);   lv_label_set_text(app->_time_sec_label,   buf);
    snprintf(buf, sizeof(buf), "%d",  app->_time_year);   lv_label_set_text(app->_time_year_label,  buf);
    snprintf(buf, sizeof(buf), "%02d", app->_time_month); lv_label_set_text(app->_time_month_label, buf);
    snprintf(buf, sizeof(buf), "%02d", app->_time_day);   lv_label_set_text(app->_time_day_label,   buf);

    lv_scr_load(app->_time_screen);

end:
    return;
}

void AppSettings::onTimeReturnButtonClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    lv_scr_load(ui_ScreenSettingMain);

end:
    return;
}

void AppSettings::onTimeApplyClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");

    {
        /* User enters local time; convert to UTC epoch using tz_offset.
         * timegm() interprets struct tm as UTC, so we subtract tz_offset
         * to get the correct UTC epoch for the given local time. */
        struct tm t = {};
        t.tm_hour = app->_time_hour;
        t.tm_min  = app->_time_min;
        t.tm_sec  = app->_time_sec;
        t.tm_year = app->_time_year - 1900;
        t.tm_mon  = app->_time_month - 1;
        t.tm_mday = app->_time_day;
        t.tm_isdst = 0;
        time_t utc_epoch = timegm(&t) - app->_time_tz_offset;
        struct timeval tv = { .tv_sec = utc_epoch, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        app_time_save_to_nvs(&tv);

        /* Pass timezone offset to LP-core for display conversion */
        meshcore_set_tz_offset(app->_time_tz_offset);

        /* Update TZ environment variable so localtime_r() shows local time.
         * POSIX TZ format: "std offset" where offset sign is inverted.
         * E.g. UTC+3 → "UTC-3", UTC-5 → "UTC+5" */
        {
            int tz_hours = app->_time_tz_offset / 3600;
            char tz_str[16];
            if (tz_hours >= 0) {
                snprintf(tz_str, sizeof(tz_str), "UTC-%d", tz_hours);
            } else {
                snprintf(tz_str, sizeof(tz_str), "UTC+%d", -tz_hours);
            }
            setenv("TZ", tz_str, 1);
            tzset();
            app_tz_save_to_nvs(app->_time_tz_offset);
            ESP_LOGI(TAG, "TZ set to %s", tz_str);
        }

        ESP_LOGI(TAG, "Time set to %04d-%02d-%02d %02d:%02d:%02d (UTC, TZ=%+dh)",
                 app->_time_year, app->_time_month, app->_time_day,
                 app->_time_hour, app->_time_min, app->_time_sec,
                 (int)(app->_time_tz_offset / 3600));
    }

    lv_scr_load(ui_ScreenSettingMain);

end:
    return;
}

void AppSettings::onTimeHourMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_hour = (app->_time_hour + 23) % 24;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_hour);
    lv_label_set_text(app->_time_hour_label, buf);
end: return;
}

void AppSettings::onTimeHourPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_hour = (app->_time_hour + 1) % 24;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_hour);
    lv_label_set_text(app->_time_hour_label, buf);
end: return;
}

void AppSettings::onTimeMinuteMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_min = (app->_time_min + 59) % 60;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_min);
    lv_label_set_text(app->_time_min_label, buf);
end: return;
}

void AppSettings::onTimeMinutePlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_min = (app->_time_min + 1) % 60;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_min);
    lv_label_set_text(app->_time_min_label, buf);
end: return;
}

void AppSettings::onTimeSecondMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_sec = (app->_time_sec + 59) % 60;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_sec);
    lv_label_set_text(app->_time_sec_label, buf);
end: return;
}

void AppSettings::onTimeSecondPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_sec = (app->_time_sec + 1) % 60;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_sec);
    lv_label_set_text(app->_time_sec_label, buf);
end: return;
}

void AppSettings::onTimeYearMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    if (app->_time_year > 2020) app->_time_year--;
    char buf[8]; snprintf(buf, sizeof(buf), "%d", app->_time_year);
    lv_label_set_text(app->_time_year_label, buf);
end: return;
}

void AppSettings::onTimeYearPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    if (app->_time_year < 2099) app->_time_year++;
    char buf[8]; snprintf(buf, sizeof(buf), "%d", app->_time_year);
    lv_label_set_text(app->_time_year_label, buf);
end: return;
}

void AppSettings::onTimeMonthMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_month--; if (app->_time_month < 1) app->_time_month = 12;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_month);
    lv_label_set_text(app->_time_month_label, buf);
end: return;
}

void AppSettings::onTimeMonthPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_month++; if (app->_time_month > 12) app->_time_month = 1;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_month);
    lv_label_set_text(app->_time_month_label, buf);
end: return;
}

void AppSettings::onTimeDayMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_day--; if (app->_time_day < 1) app->_time_day = 31;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_day);
    lv_label_set_text(app->_time_day_label, buf);
end: return;
}

void AppSettings::onTimeDayPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_day++; if (app->_time_day > 31) app->_time_day = 1;
    char buf[4]; snprintf(buf, sizeof(buf), "%02d", app->_time_day);
    lv_label_set_text(app->_time_day_label, buf);
end: return;
}

void AppSettings::onTimeTzMinusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_tz_offset -= 3600;
    if (app->_time_tz_offset < -12 * 3600) app->_time_tz_offset = 14 * 3600;
    char tz_buf[16]; snprintf(tz_buf, sizeof(tz_buf), "UTC%+d", (int)(app->_time_tz_offset / 3600));
    lv_label_set_text(app->_time_tz_label, tz_buf);
end: return;
}

void AppSettings::onTimeTzPlusClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    app->_time_tz_offset += 3600;
    if (app->_time_tz_offset > 14 * 3600) app->_time_tz_offset = -12 * 3600;
    char tz_buf[16]; snprintf(tz_buf, sizeof(tz_buf), "UTC%+d", (int)(app->_time_tz_offset / 3600));
    lv_label_set_text(app->_time_tz_label, tz_buf);
end: return;
}

void AppSettings::onPowerMainItemClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    lv_scr_load(app->_pm_screen);
end:
    return;
}

void AppSettings::onPowerReturnButtonClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    ESP_BROOKESIA_CHECK_NULL_GOTO(app, end, "Invalid app pointer");
    lv_scr_load(ui_ScreenSettingMain);
end:
    return;
}

void AppSettings::onPowerRefreshClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    if (!app) {
        return;
    }

    esp_err_t err = meshcore_axp202_refresh_all();
    app->refreshPowerManagementUi();
    if (err != ESP_OK && app->_pm_message_label) {
        char err_text[96];
        snprintf(err_text, sizeof(err_text), "Refresh failed: %s", esp_err_to_name(err));
        lv_label_set_text(app->_pm_message_label, err_text);
    }
}

void AppSettings::onPowerUpdateTimerCallback(lv_timer_t *timer)
{
    AppSettings *app = (AppSettings *)timer->user_data;
    if (!app) {
        return;
    }

    if (app->_screen_index == UI_POWER_MANAGEMENT_SETTING_INDEX) {
        /* Request a refresh of metrics from LP-core.
         * Note: meshcore_axp202_refresh_all() actually refreshes just metrics 
         * in the current ULP implementation, which is efficient. */
        meshcore_axp202_refresh_all();
        app->refreshPowerManagementStatusOnly();
    }
}

void AppSettings::onPowerReadClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    if (!app || !app->_pm_reg_roller || !app->_pm_value_roller) {
        return;
    }

    uint8_t reg = (uint8_t)lv_roller_get_selected(app->_pm_reg_roller);
    uint8_t value = 0;
    esp_err_t err = meshcore_axp202_read_register(reg, &value);
    if (err == ESP_OK) {
        lv_roller_set_selected(app->_pm_value_roller, value, LV_ANIM_OFF);
        app->refreshPowerManagementUi();
    } else if (app->_pm_message_label) {
        char err_text[96];
        snprintf(err_text, sizeof(err_text), "Read 0x%02X failed: %s", reg, esp_err_to_name(err));
        lv_label_set_text(app->_pm_message_label, err_text);
    }
}

void AppSettings::onPowerWriteClickedEventCallback(lv_event_t *e)
{
    AppSettings *app = (AppSettings *)lv_event_get_user_data(e);
    if (!app || !app->_pm_reg_roller || !app->_pm_value_roller) {
        return;
    }

    uint8_t reg = (uint8_t)lv_roller_get_selected(app->_pm_reg_roller);
    uint8_t value = (uint8_t)lv_roller_get_selected(app->_pm_value_roller);
    esp_err_t err = meshcore_axp202_write_register(reg, value);
    if (err == ESP_OK) {
        app->refreshPowerManagementUi();
    } else if (app->_pm_message_label) {
        char err_text[96];
        snprintf(err_text, sizeof(err_text), "Write 0x%02X=0x%02X failed: %s",
                 reg, value, esp_err_to_name(err));
        lv_label_set_text(app->_pm_message_label, err_text);
    }
}
