/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <array>
#include <map>
#include <string>
#include "freertos/semphr.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"

class AppSettings: public ESP_Brookesia_PhoneApp {
public:
    AppSettings();
    ~AppSettings();

    bool run(void);
    bool back(void);
    bool close(void);

    bool init(void) override;
    bool pause(void) override;
    bool resume(void) override;

private:
    typedef enum {
        UI_MAIN_SETTING_INDEX = 0,
        UI_WIFI_SCAN_INDEX,
        UI_WIFI_CONNECT_INDEX,
        UI_BLUETOOTH_SETTING_INDEX,
        UI_VOLUME_SETTING_INDEX,
        UI_BRIGHTNESS_SETTING_INDEX,
        UI_ABOUT_SETTING_INDEX,
        UI_AUTO_SLEEP_SETTING_INDEX,
        UI_TIME_SETTING_INDEX,
        UI_POWER_MANAGEMENT_SETTING_INDEX,
        UI_MAX_INDEX,
    } SettingScreenIndex_t;

    typedef enum {
        WIFI_SIGNAL_STRENGTH_NONE = 0,
        WIFI_SIGNAL_STRENGTH_WEAK = 1,
        WIFI_SIGNAL_STRENGTH_MODERATE = 2,
        WIFI_SIGNAL_STRENGTH_GOOD = 3,
    } WifiSignalStrengthLevel_t;

    typedef enum {
        WIFI_CONNECT_HIDE = 0,
        WIFI_CONNECT_RUNNING,
        WIFI_CONNECT_SUCCESS,
        WIFI_CONNECT_FAIL,
    } WifiConnectState_t;

    /* Operations */
    void extraUiInit(void);
    void processWifiConnect(WifiConnectState_t state);
    bool loadNvsParam(void);
    bool setNvsParam(std::string key, int value);
    void updateUiByNvsParam(void);
    esp_err_t initWifi();
    void startWifiScan(void);
    void stopWifiScan(void);
    void scanWifiAndUpdateUi(void);
    void initWifiListButton(lv_obj_t* lv_label_ssid, lv_obj_t* lv_img_wifi_lock, lv_obj_t* lv_wifi_img,
                            lv_obj_t *lv_wifi_connect, uint8_t* ssid, bool psk, WifiSignalStrengthLevel_t signal_strength);
    void deinitWifiListButton(void);
    static void euiRefresTask(void *arg);
    static void euiBatteryTask(void *arg);
    void refreshPowerManagementUi(void);
    void refreshPowerManagementStatusOnly(void);
    static void onPowerUpdateTimerCallback(lv_timer_t *timer);
    static void wifiScanTask(void *arg);
    static void wifiConnectTask(void *arg);
    static void wifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void onKeyboardScreenSettingVerificationClickedEventCallback(lv_event_t *e);
    static void onScreenLoadEventCallback(lv_event_t *e);
    static void onSwitchPanelScreenSettingWiFiSwitchValueChangeEventCallback(lv_event_t *e);
    static void onButtonWifiListClickedEventCallback(lv_event_t *e);
    static void onSwitchPanelScreenSettingBLESwitchValueChangeEventCallback(lv_event_t *e);
    static void onSliderPanelVolumeSwitchValueChangeEventCallback(lv_event_t *e);
    static void onSliderPanelLightSwitchValueChangeEventCallback(lv_event_t *e);
    // Auto-Sleep
    static void onAutoSleepMainItemClickedEventCallback(lv_event_t *e);
    static void onAutoSleepReturnButtonClickedEventCallback(lv_event_t *e);
    static void onAutoSleepMinusClickedEventCallback(lv_event_t *e);
    static void onAutoSleepPlusClickedEventCallback(lv_event_t *e);
    // Time Setting
    static void onTimeMainItemClickedEventCallback(lv_event_t *e);
    static void onTimeReturnButtonClickedEventCallback(lv_event_t *e);
    static void onTimeApplyClickedEventCallback(lv_event_t *e);
    static void onTimeHourMinusClickedEventCallback(lv_event_t *e);
    static void onTimeHourPlusClickedEventCallback(lv_event_t *e);
    static void onTimeMinuteMinusClickedEventCallback(lv_event_t *e);
    static void onTimeMinutePlusClickedEventCallback(lv_event_t *e);
    static void onTimeSecondMinusClickedEventCallback(lv_event_t *e);
    static void onTimeSecondPlusClickedEventCallback(lv_event_t *e);
    static void onTimeYearMinusClickedEventCallback(lv_event_t *e);
    static void onTimeYearPlusClickedEventCallback(lv_event_t *e);
    static void onTimeMonthMinusClickedEventCallback(lv_event_t *e);
    static void onTimeMonthPlusClickedEventCallback(lv_event_t *e);
    static void onTimeDayMinusClickedEventCallback(lv_event_t *e);
    static void onTimeDayPlusClickedEventCallback(lv_event_t *e);
    static void onTimeTzMinusClickedEventCallback(lv_event_t *e);
    static void onTimeTzPlusClickedEventCallback(lv_event_t *e);
    // Power management
    static void onPowerMainItemClickedEventCallback(lv_event_t *e);
    static void onPowerReturnButtonClickedEventCallback(lv_event_t *e);
    static void onPowerRefreshClickedEventCallback(lv_event_t *e);
    static void onPowerReadClickedEventCallback(lv_event_t *e);
    static void onPowerWriteClickedEventCallback(lv_event_t *e);

    bool _is_ui_resumed;
    bool _is_ui_del;
    SettingScreenIndex_t _screen_index;
    WifiSignalStrengthLevel_t _wifi_signal_strength_level;
    lv_obj_t *_panel_wifi_connect;
    lv_obj_t *_spinner_wifi_connect;
    lv_obj_t *_img_wifi_connect;
    std::array<lv_obj_t *, UI_MAX_INDEX> _screen_list;
    std::map<std::string, int32_t> _nvs_param_map;
    const ESP_Brookesia_StatusBar *status_bar; 
    const ESP_Brookesia_RecentsScreen *backstage;

    // Auto-Sleep settings UI
    lv_obj_t *_auto_sleep_screen;
    lv_obj_t *_auto_sleep_val_label;

    // Time settings UI
    lv_obj_t *_time_screen;
    lv_obj_t *_time_hour_label;
    lv_obj_t *_time_min_label;
    lv_obj_t *_time_sec_label;
    lv_obj_t *_time_year_label;
    lv_obj_t *_time_month_label;
    lv_obj_t *_time_day_label;
    int _time_hour;
    int _time_min;
    int _time_sec;
    int _time_year;       // e.g. 2025
    int _time_month;      // 1-12
    int _time_day;        // 1-31
    lv_obj_t *_time_tz_label;
    int _time_tz_offset;  // timezone offset in seconds (e.g. +10800 for MSK)

    // Power management settings UI
    lv_obj_t *_pm_screen;
    lv_obj_t *_pm_status_label;
    lv_obj_t *_pm_message_label;
    lv_obj_t *_pm_regs_text;
    lv_obj_t *_pm_reg_roller;
    lv_obj_t *_pm_value_roller;
    lv_timer_t *_pm_update_timer;
};
