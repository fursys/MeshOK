/*
 * MeshCoreApp.cpp – MeshCore mesh messenger for ESP32-P4.
 *
 * Full LVGL UI with three tabs (Contacts, Channels, Settings) and
 * chat screen. Все данные и команды — только через meshcore_client.h
 * (owned-снимки, mc_chat_key_t, request_id и очередь событий клиента).
 */

/* Favorite star codepoint from Font Awesome (U+F005). */
#define LV_SYMBOL_STAR_BASE "\xEF\x80\x85"

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "MeshCoreApp.hpp"
#include "FontManager.h"
#include "MeshCoreKeyboard.h"
#include "ChatWindow.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"
#include "mc_fonts.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char *TAG = "MeshCore";

enum UiCmdKind : uint8_t {
    CMDK_NONE = 0,
    CMDK_ID_NAME = 1,
    CMDK_LORA = 2,
    CMDK_HASH = 3,
    CMDK_PROMISC = 4,
    CMDK_DEF_SCOPE = 5,
    CMDK_ADD_REGION = 6,
    CMDK_REM_REGION = 7,
    CMDK_CH_SCOPE = 8,
    CMDK_CH_RET = 9,
    CMDK_UPSERT_CH = 10,
    CMDK_REMOVE_CH = 11,
    CMDK_FAV = 12,
    CMDK_REM_CONTACTS = 13,
    CMDK_CLEAR_CONTACTS = 14,
    CMDK_AUTO_ADD = 15,
    CMDK_CLEAR_CHAT = 16,
    CMDK_ADV = 17
};

/* NVS storage for font size setting */
#define MESHCORE_NVS_NAMESPACE "meshcore"
#define MESHCORE_NVS_KEY_FONT_SIZE "font_size"
#define MESHCORE_NVS_KEY_LIST_FONT_SIZE "list_font_size"

/* Default font sizes */
#define FONT_SIZE_DEFAULT 16
#define LIST_FONT_SIZE_DEFAULT 14

LV_IMG_DECLARE(img_app_meshcore);

/* ================= Color palette (dark theme) ================= */
#define COLOR_BG         lv_color_hex(0x1A1A2E)
#define COLOR_SURFACE    lv_color_hex(0x16213E)
#define COLOR_PRIMARY    lv_color_hex(0x0F3460)
#define COLOR_ACCENT     lv_color_hex(0x4CAF50)
#define COLOR_BUBBLE_MY  lv_color_hex(0x1565C0)
#define COLOR_BUBBLE_IN  lv_color_hex(0x37474F)
#define COLOR_TEXT       lv_color_hex(0xE0E0E0)
#define COLOR_TEXT_DIM   lv_color_hex(0x9E9E9E)
#define COLOR_SEARCH_BG  lv_color_hex(0x2A2A3E)
#define COLOR_DIVIDER    lv_color_hex(0x2A2A3E)
/* Channel-type avatar colors */
#define COLOR_CH_PUBLIC   lv_color_hex(0x4CAF50)
#define COLOR_CH_HASH     lv_color_hex(0x42A5F5)
#define COLOR_CH_PRIVATE  lv_color_hex(0x1565C0)

/* Fonts — Montserrat with Cyrillic glyphs (U+0400–U+04FF) */
#define FONT_TITLE   &lv_font_montserrat_cyrillic_18

/* Font size getters — returns pointer to font based on NVS setting */
static const lv_font_t *get_font(int size_px);
static int get_chat_font_size_from_nvs(void);
static int get_list_font_size_from_nvs(void);
static const lv_font_t *get_chat_font_normal(void);
static const lv_font_t *get_chat_font_small(void);
static const lv_font_t *get_chat_font_tiny(void);
static const lv_font_t *get_list_font_normal(void);

static void styleTextareaCursor(lv_obj_t *ta)
{
    const lv_style_selector_t sel = LV_PART_CURSOR | LV_STATE_FOCUSED;
    lv_obj_set_style_bg_opa(ta, LV_OPA_TRANSP, sel);
    lv_obj_set_style_border_color(ta, lv_color_hex(0xFFFFFF), sel);
    lv_obj_set_style_border_width(ta, 2, sel);
    lv_obj_set_style_border_side(ta, LV_BORDER_SIDE_LEFT, sel);
    lv_obj_set_style_border_opa(ta, LV_OPA_COVER, sel);
    lv_obj_set_style_pad_left(ta, -1, sel);
    lv_obj_set_style_anim_time(ta, 500, sel);
}

/* Лимит пользовательского текста в байтах UTF-8 (совпадает с mc_repo_max_user_text_for_chat):
 * DM: MC_PROTO_MAX_TEXT_LEN (160). Канал GRP_TXT: inner plaintext <= 176 Б =
 * 4 (timestamp) + 1 (TXT_TYPE) + strlen(sender_name) + 2 (": ") + текст, дополнительно min(..., 160). */
static int chatMaxMessageBytes(mc_client_t *client, const mc_chat_key_t &key)
{
    const int store_limit = MC_CLIENT_MAX_TEXT - 1;
    if (key.kind != MC_CHAT_CHANNEL) return store_limit;

    size_t name_len = 31;
    if (client) {
        mc_identity_view_t id{};
        if (mc_client_get_identity(client, &id) == ESP_OK) {
            name_len = strnlen(id.name, sizeof(id.name));
            if (name_len > 31) name_len = 31;
        }
    }
    const int room = 176 - 7 - (int)name_len;
    return room < store_limit ? room : store_limit;
}

static const lv_font_t *get_list_font_small(void);

#define FONT_NORMAL  get_chat_font_normal()
#define FONT_SMALL   get_chat_font_small()
#define FONT_TINY    get_chat_font_tiny()
#define LIST_FONT_NORMAL  get_list_font_normal()
#define LIST_FONT_SMALL   get_list_font_small()

/* Fixed fonts for UI elements (keyboard, icons, badges) */
#define FONT_SMALL_UI    (&lv_font_montserrat_cyrillic_14)
#define FONT_TINY_UI     (&lv_font_montserrat_cyrillic_12)
/* Keyboard uses 24px font for better visibility */
#define FONT_KB_UI       (&lv_font_montserrat_cyrillic_24)

/* Scaled fonts for content (chat messages, list items) */
#define FONT_SMALL_CONTENT  get_chat_font_small()
#define FONT_TINY_CONTENT   get_chat_font_tiny()
#define FONT_STAR_REGULAR   (&lv_font_fa_regular_star_14)
#define FONT_STAR_SOLID     (&lv_font_fa_solid_star_14)

/* ================= Font size getter implementation ================= */

/**
 * @brief Get font pointer by size in pixels
 * @param size_px Font size in pixels (10-48)
 * @return Pointer to lv_font_t or default font if not found
 */
static const lv_font_t *get_font(int size_px)
{
    switch (size_px) {
        case 10: return &lv_font_montserrat_cyrillic_10;
        case 12: return &lv_font_montserrat_cyrillic_12;
        case 14: return &lv_font_montserrat_cyrillic_14;
        case 16: return &lv_font_montserrat_cyrillic_16;
        case 18: return &lv_font_montserrat_cyrillic_18;
        case 20: return &lv_font_montserrat_cyrillic_20;
        case 22: return &lv_font_montserrat_cyrillic_22;
        case 24: return &lv_font_montserrat_cyrillic_24;
        case 28: return &lv_font_montserrat_cyrillic_28;
        case 32: return &lv_font_montserrat_cyrillic_32;
        case 40: return &lv_font_montserrat_cyrillic_40;
        case 48: return &lv_font_montserrat_cyrillic_48;
        default: return &lv_font_montserrat_cyrillic_16;
    }
}

/**
 * @brief Get current chat font size from NVS
 * @return Font size in pixels (10-48)
 */
static int get_chat_font_size_from_nvs(void)
{
    nvs_handle_t nvs_handle;
    int32_t font_size = FONT_SIZE_DEFAULT;
    static bool nvs_initialized = false;

    // Initialize NVS if not done yet
    if (!nvs_initialized) {
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            err = nvs_flash_erase();
            if (err == ESP_OK) {
                err = nvs_flash_init();
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
            return FONT_SIZE_DEFAULT;
        }
        nvs_initialized = true;
    }

    esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err == ESP_OK) {
        err = nvs_get_i32(nvs_handle, MESHCORE_NVS_KEY_FONT_SIZE, &font_size);
        nvs_close(nvs_handle);
        if (err != ESP_OK || font_size < 10 || font_size > 48) {
            font_size = FONT_SIZE_DEFAULT;
        }
    }
    return (int)font_size;
}

/**
 * @brief Get current list font size from NVS
 * @return Font size in pixels (10-24)
 */
static int get_list_font_size_from_nvs(void)
{
    nvs_handle_t nvs_handle;
    int32_t font_size = LIST_FONT_SIZE_DEFAULT;
    static bool nvs_initialized_list = false;

    // Initialize NVS if not done yet
    if (!nvs_initialized_list) {
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            err = nvs_flash_erase();
            if (err == ESP_OK) {
                err = nvs_flash_init();
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
            return LIST_FONT_SIZE_DEFAULT;
        }
        nvs_initialized_list = true;
    }

    esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err == ESP_OK) {
        err = nvs_get_i32(nvs_handle, MESHCORE_NVS_KEY_LIST_FONT_SIZE, &font_size);
        nvs_close(nvs_handle);
        if (err != ESP_OK || font_size < 10 || font_size > 24) {
            font_size = LIST_FONT_SIZE_DEFAULT;
        }
    }
    return (int)font_size;
}

static const lv_font_t *get_chat_font_normal(void)
{
    return get_font(get_chat_font_size_from_nvs());
}

static const lv_font_t *get_chat_font_small(void)
{
    int size = get_chat_font_size_from_nvs() - 2;
    /* Cap at 18px - the largest small font available */
    if (size > 18) size = 18;
    if (size < 10) size = 10;
    return get_font(size);
}

static const lv_font_t *get_chat_font_tiny(void)
{
    int size = get_chat_font_size_from_nvs() - 4;
    /* Cap at 16px - ensure we have the font available */
    if (size > 16) size = 16;
    if (size < 10) size = 10;
    return get_font(size);
}

static const lv_font_t *get_list_font_normal(void)
{
    return get_font(get_list_font_size_from_nvs());
}

static const lv_font_t *get_list_font_small(void)
{
    int size = get_list_font_size_from_nvs() - 2;
    if (size < 10) size = 10;
    return get_font(size);
}

/* ================= Constructor / Destructor ================= */

MeshCoreApp::MeshCoreApp()
    : ESP_Brookesia_PhoneApp("MeshCore", &img_app_meshcore, true),
      _current_screen(SCREEN_MAIN),
      _client(nullptr),
      _event_pump_timer(nullptr),
      _refresh_timer(nullptr),
      _menu_deferred_timer(nullptr),
      _toast_timer(nullptr),
      _toast_label(nullptr),
      _last_contacts_refresh_ms(0),
      _last_channels_refresh_ms(0),
      _paused(false),
      _contacts_dirty(true),
      _channels_dirty(true),
      _summary_dirty(true),
      _channels_view_count(0),
      _regions_count(0),
      _chat_is_open(false),
      _chat_last_read_seq(0),
      _chat_view_unread(0),
      _page_buf(nullptr),
      _contacts_buf(nullptr),
      _app_contacts_count(0),
      _chat_total_stored(0),
      _chat_generation(0),
      _chat_first_idx(0),
      _chat_last_idx(0),
      _chat_loaded_count(0),
      _isLoadingMore(false),
      _chat_query_in_flight(false),
      _chat_refresh_pending(false),
      _chat_stale_retries(0),
      _jump_after_seq(0),
      _jump_lo(0),
      _jump_hi(0),
      _jump_target_pos(0),
      _jump_steps(0),
      _jump_to_bottom(false),
      _cmd_track_rr(0),
      _pending_add_ch_req(0),
      _pending_region_add_req(0),
      _tabview(nullptr),
      _channels_list(nullptr),
      _channels_add_btn(nullptr),
      _channels_delete_btn(nullptr),
      _settings_panel(nullptr),
      _name_textarea(nullptr),
      _pubkey_label(nullptr),
      _freq_textarea(nullptr),
      _sf_dropdown(nullptr),
      _bw_dropdown(nullptr),
      _cr_dropdown(nullptr),
      _txpower_textarea(nullptr),
      _hash_size_dropdown(nullptr),
      _default_scope_dropdown(nullptr),
      _region_mgr_overlay(nullptr),
      _region_mgr_list(nullptr),
      _region_add_ta(nullptr),
      _region_mgr_kb(nullptr),
      _ch_scope_overlay(nullptr),
      _ch_scope_dropdown(nullptr),
      _ch_scope_info_lbl(nullptr),
      _ch_scope_slot(0),
      _ch_menu_overlay(nullptr),
      _ch_menu_pending_action(0),
      _ch_settings_overlay(nullptr),
      _ch_ret_dropdown(nullptr),
      _ch_ret_info_lbl(nullptr),
      _ch_settings_slot(0),
      _status_label(nullptr),
      _settings_keyboard(nullptr),
      _promisc_sw(nullptr),
      _add_ch_overlay(nullptr),
      _add_ch_textarea(nullptr),
      _add_ch_keyboard(nullptr),
      _contact_settings_overlay(nullptr),
      _auto_add_dropdown(nullptr),
      _contact_font_size_dropdown(nullptr),
      _contacts_module(nullptr),
      _channels_delete_mode(false),
      _width(0),
      _height(0),
      _stub_overlay(nullptr)
{
    _chat_key = mc_chat_key_channel(0);
    memset(&_chat_q, 0, sizeof(_chat_q));
    memset(&_identity_view, 0, sizeof(_identity_view)); /* фиктивно? — исправлено ниже */
}

MeshCoreApp::~MeshCoreApp()
{
    stopClientTimers();
    if (_client) {
        mc_client_close(_client);
        _client = nullptr;
    }
    if (_contacts_module) {
        delete _contacts_module;
        _contacts_module = nullptr;
    }
    if (_page_buf) { heap_caps_free(_page_buf); _page_buf = nullptr; }
    if (_contacts_buf) { heap_caps_free(_contacts_buf); _contacts_buf = nullptr; }
}

/* ================= App lifecycle ================= */

bool MeshCoreApp::init(void) { return true; }

uint32_t MeshCoreApp::nowMs(void) const
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

uint32_t MeshCoreApp::uiUnixTime(void) const
{
    if (_status_view.unix_time != 0) return _status_view.unix_time;
    return (uint32_t)time(nullptr);
}

bool MeshCoreApp::ensureClientSession(void)
{
    if (_client) return true;
    mc_client_config_t cfg;
    cfg.event_queue_len = 64;
    cfg._reserved = 0;
    cfg.query_timeout_ms = 15000;
    esp_err_t err = mc_client_open(&_client, &cfg);
    if (err != ESP_OK || !_client) {
        ESP_LOGE(TAG, "mc_client_open failed: err=0x%x", (unsigned)err);
        _client = nullptr;
        return false;
    }
    if (!_page_buf) {
        _page_buf = (mc_message_view_t *)heap_caps_calloc(MC_CLIENT_MAX_PAGE_SIZE, sizeof(mc_message_view_t),
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!_contacts_buf) {
        _contacts_buf = (mc_contact_view_t *)heap_caps_calloc(kUiMaxContacts, sizeof(mc_contact_view_t),
                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    memset(_pending_sends, 0, sizeof(_pending_sends));
    memset(_cmd_track, 0, sizeof(_cmd_track));
    _chat_query_in_flight = false;
    _chat_refresh_pending = false;
    _chat_q.active = false;
    return true;
}

void MeshCoreApp::stopClientTimers(void)
{
    if (_event_pump_timer) { lv_timer_del(_event_pump_timer); _event_pump_timer = nullptr; }
    if (_refresh_timer) { lv_timer_del(_refresh_timer); _refresh_timer = nullptr; }
    if (_menu_deferred_timer) { lv_timer_del(_menu_deferred_timer); _menu_deferred_timer = nullptr; }
    if (_toast_timer) { lv_timer_del(_toast_timer); _toast_timer = nullptr; }
    _ch_menu_pending_action = 0;
}

void MeshCoreApp::closeClientSession(void)
{
    stopClientTimers();
    if (_client) {
        /* mc_client_close сам синхронно снимает подписку и закрывает query-слоты клиента */
        mc_client_close(_client);
        _client = nullptr;
    }
    _chat_query_in_flight = false;
    _chat_refresh_pending = false;
    _chat_q.active = false;
    memset(_pending_sends, 0, sizeof(_pending_sends));
    memset(_cmd_track, 0, sizeof(_cmd_track));
    _pending_add_ch_req = 0;
    _pending_region_add_req = 0;
}

bool MeshCoreApp::run(void)
{
    lv_area_t area = getVisualArea();
    _width  = area.x2 - area.x1;
    _height = area.y2 - area.y1;
    ESP_LOGI(TAG, "MeshCore started, area: %dx%d", _width, _height);

    if (_contacts_module) {
        delete _contacts_module;
        _contacts_module = nullptr;
    }
    _paused = false;
    _current_screen = SCREEN_MAIN;
    _chat_is_open = false;

    if (!ensureClientSession()) return false;

    _contacts_module = new ContactsListModule();
    if (!_contacts_module) {
        closeClientSession();
        return false;
    }
    _contacts_module->init(this, _width, _height);

    refreshCachedSnapshots();
    reloadChannelsSnapshot();
    loadRegionsCache();
    buildMainScreen();

    if (!_event_pump_timer) _event_pump_timer = lv_timer_create(onClientPumpTimer, 120, this);
    if (!_refresh_timer) _refresh_timer = lv_timer_create(onRefreshTimer, 3000, this);
    return true;
}

bool MeshCoreApp::pause(void)
{
    if (_paused) return true;
    _paused = true;

    if (_chat_is_open) updateChatReadProgress();
    /* По Home Brookesia делает pause(): снимаем подписку и все таймеры, чтобы фоновое приложение
     * не удерживало ресурсы и не трогало виджеты после выгрузки экрана. LP/storage продолжают приём. */
    closeClientSession();
    if (_toast_label) { lv_obj_del(_toast_label); _toast_label = nullptr; }
    return true;
}

bool MeshCoreApp::resume(void)
{
    _paused = false;
    if (!ensureClientSession()) return false;
    if (!_event_pump_timer) _event_pump_timer = lv_timer_create(onClientPumpTimer, 120, this);
    if (!_refresh_timer) _refresh_timer = lv_timer_create(onRefreshTimer, 3000, this);

    /* Одна полная сверка снимков при возврате из фона (за время паузы приём шёл без UI). */
    refreshCachedSnapshots();
    reloadChannelsSnapshot();
    loadRegionsCache();
    if (_current_screen == SCREEN_CHAT && _chat_is_open) {
        _chat_refresh_pending = false;
        startChatQuery(CHAT_Q_REFRESH, 0, MC_CLIENT_MAX_PAGE_SIZE, 0);
        if (_chat_key.kind == MC_CHAT_CHANNEL) refreshChatScopeLabel();
    } else {
        refreshContactsList();
        refreshChannelsList();
        refreshStatus();
    }
    if (_region_mgr_overlay) rebuildRegionManagerList();
    if (_default_scope_dropdown) rebuildDefaultScopeDropdown();
    return true;
}

bool MeshCoreApp::back(void)
{
    if (_ch_settings_overlay) {
        closeChannelSettingsDialog();
        return true;
    }
    if (_ch_menu_overlay) {
        closeChannelMenu();
        return true;
    }
    if (_region_mgr_overlay) {
        closeRegionManagerDialog();
        return true;
    }
    if (_ch_scope_overlay) {
        closeChannelScopeDialog();
        return true;
    }
    if (_current_screen == SCREEN_PATH) {
        closePathWindow();
        return true;
    }
    if (_current_screen == SCREEN_STUB && _stub_overlay) {
        lv_obj_del(_stub_overlay);
        _stub_overlay = nullptr;
        _current_screen = SCREEN_MAIN;
        if (_tabview) lv_obj_clear_flag(_tabview, LV_OBJ_FLAG_HIDDEN);
        return true;
    }
    if (_current_screen == SCREEN_CHAT) {
        onChatBack(this);
        return true;
    }
    return notifyCoreClosed();
}

bool MeshCoreApp::close(void)
{
    if (_client && _chat_is_open) updateChatReadProgress();
    closeClientSession();
    if (_toast_label) { lv_obj_del(_toast_label); _toast_label = nullptr; }
    _paused = false;

    _path_window.destroy();
    closeChannelSettingsDialog();
    closeChannelMenu();
    closeRegionManagerDialog();
    closeChannelScopeDialog();
    destroyChatScreen();
    _current_screen = SCREEN_MAIN;

    if (_contacts_module) {
        _contacts_module->onAppClose();
        delete _contacts_module;
        _contacts_module = nullptr;
    }

    if (_stub_overlay) { lv_obj_del(_stub_overlay); _stub_overlay = nullptr; }
    if (_add_ch_overlay) { lv_obj_del(_add_ch_overlay); _add_ch_overlay = nullptr; }
    if (_contact_settings_overlay) { lv_obj_del(_contact_settings_overlay); _contact_settings_overlay = nullptr; }

    _toast_label = nullptr;
    _settings_keyboard = nullptr;
    _pubkey_label = nullptr;
    _name_textarea = nullptr;
    _freq_textarea = nullptr;
    _sf_dropdown = nullptr;
    _bw_dropdown = nullptr;
    _cr_dropdown = nullptr;
    _txpower_textarea = nullptr;
    _hash_size_dropdown = nullptr;
    _status_label = nullptr;
    _promisc_sw = nullptr;
    _region_mgr_list = nullptr;
    _region_add_ta = nullptr;
    _region_mgr_kb = nullptr;
    _ch_scope_dropdown = nullptr;
    _ch_scope_info_lbl = nullptr;
    _default_scope_dropdown = nullptr;
    _add_ch_textarea = nullptr;
    _add_ch_keyboard = nullptr;
    _auto_add_dropdown = nullptr;
    _contact_font_size_dropdown = nullptr;
    _channels_add_btn = nullptr;
    _channels_delete_btn = nullptr;
    _channels_list = nullptr;
    _channels_delete_mode = false;
    memset(_channels_delete_selected, 0, sizeof(_channels_delete_selected));
    return notifyCoreClosed();
}

/* ================= Main screen (tabs) ================= */

void MeshCoreApp::buildMainScreen(void)
{
    lv_obj_t *scr = lv_scr_act();

    _tabview = lv_tabview_create(scr, LV_DIR_TOP, 40);
    lv_obj_set_size(_tabview, _width, _height);
    lv_obj_align(_tabview, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(_tabview, COLOR_BG, 0);

    /* Remove default tabview content padding */
    lv_obj_set_style_pad_all(_tabview, 0, LV_PART_MAIN);

    lv_obj_t *tab_btns = lv_tabview_get_tab_btns(_tabview);
    lv_obj_set_style_bg_color(tab_btns, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(tab_btns, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(tab_btns, FONT_SMALL, 0);
    lv_obj_set_style_border_side(tab_btns, LV_BORDER_SIDE_BOTTOM,
                                  LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(tab_btns, COLOR_ACCENT,
                                   LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(tab_btns, 3,
                                   LV_PART_ITEMS | LV_STATE_CHECKED);

    lv_obj_t *tab_contacts = lv_tabview_add_tab(_tabview, LV_SYMBOL_LIST " Contacts");
    lv_obj_t *tab_channels = lv_tabview_add_tab(_tabview, "# Channels");
    lv_obj_t *tab_settings = lv_tabview_add_tab(_tabview, LV_SYMBOL_SETTINGS " Settings");

    lv_obj_set_style_bg_color(tab_contacts, COLOR_BG, 0);
    lv_obj_set_style_bg_color(tab_channels, COLOR_BG, 0);
    lv_obj_set_style_bg_color(tab_settings, COLOR_BG, 0);

    /* Remove default tab content padding */
    lv_obj_set_style_pad_left(tab_contacts, 0, 0);
    lv_obj_set_style_pad_right(tab_contacts, 0, 0);
    lv_obj_set_style_pad_top(tab_contacts, 0, 0);
    lv_obj_set_style_pad_bottom(tab_contacts, 0, 0);
    lv_obj_set_style_pad_row(tab_contacts, 0, 0);
    lv_obj_set_style_pad_column(tab_contacts, 0, 0);

    if (_contacts_module) {
        _contacts_module->buildContactsTab(tab_contacts);
    }
    buildChannelsTab(tab_channels);
    buildSettingsTab(tab_settings);
}

/* ================= Contacts tab ================= */

void MeshCoreApp::refreshContactsList(void)
{
    if (_contacts_module) {
        _contacts_module->refreshContactsList();
    }
}

/* ================= Channels (рабочий путь вкладки каналов без переключения на ChannelsListModule) ================= */

void MeshCoreApp::updateChannelsDeleteHeaderButtons(void)
{
    if (!_channels_delete_btn || !_channels_add_btn) {
        return;
    }
    int selected = getChannelsDeleteSelectedCount();
    bool show_delete = _channels_delete_mode && selected > 0;
    if (show_delete) lv_obj_clear_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
}

void MeshCoreApp::clearChannelsDeleteSelection(void)
{
    memset(_channels_delete_selected, 0, sizeof(_channels_delete_selected));
}

int MeshCoreApp::getChannelsDeleteSelectedCount(void) const
{
    int selected = 0;
    for (int i = 0; i < MC_CLIENT_MAX_CHANNELS; i++) {
        if (_channels_delete_selected[i]) selected++;
    }
    return selected;
}

void MeshCoreApp::updateChannelsDeleteWidgets(void)
{
    updateChannelsDeleteHeaderButtons();
    if (!_channels_list) return;

    uint32_t n = lv_obj_get_child_cnt(_channels_list);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *card = lv_obj_get_child(_channels_list, i);
        if (!card) continue;
        int slot = (int)(intptr_t)lv_obj_get_user_data(card);
        if (slot < 0 || slot >= MC_CLIENT_MAX_CHANNELS) continue;

        uint32_t cc = lv_obj_get_child_cnt(card);
        for (uint32_t j = 0; j < cc; j++) {
            lv_obj_t *ch = lv_obj_get_child(card, j);
            if (lv_obj_check_type(ch, &lv_checkbox_class)) {
                lv_obj_set_user_data(ch, (void *)(intptr_t)slot);
                bool sel = _channels_delete_selected[slot];
                if (sel != lv_obj_has_state(ch, LV_STATE_CHECKED)) {
                    if (sel) lv_obj_add_state(ch, LV_STATE_CHECKED);
                    else lv_obj_clear_state(ch, LV_STATE_CHECKED);
                }
                if (_channels_delete_mode) lv_obj_clear_flag(ch, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_add_flag(ch, LV_OBJ_FLAG_HIDDEN);
            } else if (j >= 4) {
                /* Необязательный бейдж непрочитанных (идёт после avatar/name/sub/cb). */
                if (_channels_delete_mode) lv_obj_add_flag(ch, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_clear_flag(ch, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

void MeshCoreApp::selectSingleChannelForDelete(int slot)
{
    if (slot < 0 || slot >= MC_CLIENT_MAX_CHANNELS) return;
    _channels_delete_mode = true;
    clearChannelsDeleteSelection();
    _channels_delete_selected[slot] = true;
    updateChannelsDeleteWidgets();
}

void MeshCoreApp::toggleChannelDeleteSelection(int slot)
{
    if (!_channels_delete_mode || slot < 0 || slot >= MC_CLIENT_MAX_CHANNELS) return;
    _channels_delete_selected[slot] = !_channels_delete_selected[slot];
    if (getChannelsDeleteSelectedCount() == 0) {
        _channels_delete_mode = false;
        clearChannelsDeleteSelection();
    }
    updateChannelsDeleteWidgets();
}

void MeshCoreApp::applySelectedChannelsDeletion(void)
{
    if (!_channels_delete_mode) return;

    uint8_t slots[MC_CLIENT_MAX_CHANNELS];
    int nslots = 0;
    for (int slot = 0; slot < MC_CLIENT_MAX_CHANNELS; slot++) {
        if (_channels_delete_selected[slot]) slots[nslots++] = (uint8_t)slot;
    }

    _channels_delete_mode = false;
    clearChannelsDeleteSelection();
    updateChannelsDeleteWidgets();

    for (int i = 0; i < nslots; i++) {
        uint32_t req_id = 0;
        if (mc_client_remove_channel(_client, slots[i], &req_id) == ESP_OK) {
            trackCommand(req_id, CMDK_REMOVE_CH);
        } else {
            showToast("Channel remove failed to queue", true);
        }
    }
    _channels_dirty = true;
}

/* ================= Channels tab ================= */

void MeshCoreApp::buildChannelsTab(lv_obj_t *parent)
{
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_set_style_pad_left(parent, 0, 0);
    lv_obj_set_style_pad_right(parent, 0, 0);
    lv_obj_set_style_pad_top(parent, 0, 0);
    lv_obj_set_style_pad_bottom(parent, 0, 0);
    lv_obj_set_style_pad_row(parent, 0, 0);
    lv_obj_set_style_pad_column(parent, 0, 0);
    lv_obj_set_style_pad_all(parent, 0, LV_PART_ITEMS);

    lv_obj_t *header = lv_obj_create(parent);
    lv_obj_set_size(header, lv_pct(100), 40);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_left(header, 8, 0);
    lv_obj_set_style_pad_right(header, 8, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "Channels");
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

    _channels_delete_btn = lv_btn_create(header);
    lv_obj_set_size(_channels_delete_btn, 40, 30);
    lv_obj_align(_channels_delete_btn, LV_ALIGN_RIGHT_MID, -56, 0);
    lv_obj_set_style_bg_color(_channels_delete_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_bg_opa(_channels_delete_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_channels_delete_btn, 8, 0);
    lv_obj_set_style_pad_all(_channels_delete_btn, 0, 0);
    lv_obj_add_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *delete_lbl = lv_label_create(_channels_delete_btn);
    lv_label_set_text(delete_lbl, LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(delete_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(delete_lbl, FONT_NORMAL, 0);
    lv_obj_center(delete_lbl);
    lv_obj_add_event_cb(_channels_delete_btn, onChannelsDeleteClicked, LV_EVENT_CLICKED, this);

    /* "+" Add Channel button */
    _channels_add_btn = lv_btn_create(header);
    lv_obj_set_size(_channels_add_btn, 40, 30);
    lv_obj_align(_channels_add_btn, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_bg_color(_channels_add_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(_channels_add_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_channels_add_btn, 8, 0);
    lv_obj_set_style_pad_all(_channels_add_btn, 0, 0);
    lv_obj_t *add_lbl = lv_label_create(_channels_add_btn);
    lv_label_set_text(add_lbl, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_color(add_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(add_lbl, FONT_TITLE, 0);
    lv_obj_center(add_lbl);
    lv_obj_add_event_cb(_channels_add_btn, onAddChannelHeaderBtn, LV_EVENT_CLICKED, this);

    _channels_list = lv_obj_create(parent);
    lv_obj_set_size(_channels_list, lv_pct(100), _height - 100);
    lv_obj_set_pos(_channels_list, 0, 44);
    lv_obj_set_style_bg_opa(_channels_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_channels_list, 0, 0);
    lv_obj_set_style_pad_left(_channels_list, 10, 0);
    lv_obj_set_style_pad_right(_channels_list, 10, 0);
    lv_obj_set_style_pad_top(_channels_list, 0, 0);
    lv_obj_set_style_pad_bottom(_channels_list, 0, 0);
    lv_obj_set_style_pad_row(_channels_list, 6, 0);
    lv_obj_set_flex_flow(_channels_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(_channels_list, LV_DIR_VER);
    lv_obj_clear_flag(_channels_list, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_clear_flag(_channels_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_add_flag(_channels_list, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);

    refreshChannelsList();
}

void MeshCoreApp::refreshChannelsList(void)
{
    if (!_channels_list) return;
    if (_client) reloadChannelsSnapshot();
    updateChannelsDeleteHeaderButtons();
    lv_obj_clean(_channels_list);

    uint8_t count = _channels_view_count;
    if (count == 0) {
        lv_obj_t *empty = lv_label_create(_channels_list);
        lv_label_set_text(empty, "No channels configured.\n\nAdd channels in Settings.");
        lv_obj_set_style_text_color(empty, COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(empty, LIST_FONT_NORMAL, 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(empty, lv_pct(100));
        lv_obj_set_style_pad_top(empty, 60, 0);
        return;
    }

    for (int i = 0; i < count; i++) {
        const mc_channel_view_t *ch = &_channels_view[i];
        uint8_t slot = ch->slot;

        lv_obj_t *card = lv_obj_create(_channels_list);
        lv_obj_set_size(card, lv_pct(100), 68);
        lv_obj_set_style_bg_color(card, COLOR_SURFACE, 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 12, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, COLOR_DIVIDER, 0);
        lv_obj_set_style_pad_all(card, 12, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *av = lv_obj_create(card);
        lv_obj_set_size(av, 44, 44);
        lv_obj_set_style_radius(av, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(av, 0, 0);
        lv_obj_set_style_pad_all(av, 0, 0);
        lv_obj_clear_flag(av, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(av, LV_OBJ_FLAG_CLICKABLE);

        bool is_hashtag = (ch->name[0] == '#');
        lv_color_t bg = is_hashtag ? COLOR_CH_HASH : COLOR_CH_PRIVATE;
        const char *icon = is_hashtag ? "#" : LV_SYMBOL_EYE_CLOSE;

        lv_obj_set_style_bg_color(av, bg, 0);
        lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);
        lv_obj_align(av, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *av_lbl = lv_label_create(av);
        lv_label_set_text(av_lbl, icon);
        lv_obj_set_style_text_color(av_lbl, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_font(av_lbl, FONT_TITLE, 0);
        lv_obj_center(av_lbl);

        lv_obj_t *name_lbl = lv_label_create(card);
        lv_label_set_text(name_lbl, ch->name[0] ? ch->name : "(unnamed)");
        lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name_lbl, _width - 204);
        lv_obj_set_style_text_color(name_lbl, COLOR_TEXT, 0);
        lv_obj_set_style_text_font(name_lbl, LIST_FONT_NORMAL, 0);
        lv_obj_align(name_lbl, LV_ALIGN_TOP_LEFT, 56, 2);

        const char *scope_short = "*";
        char scope_buf[MC_CLIENT_SCOPE_NAME_LEN];
        scope_buf[0] = '\0';
        if (ch->scope[0] == '*') {
            scope_short = "*";
        } else if (ch->scope[0] == '#') {
            scope_short = ch->scope + 1;
        } else {
            const char *def = _settings_view.flood_scope_name;
            if (def && def[0] == '#') {
                snprintf(scope_buf, sizeof(scope_buf), "%s (def)", def + 1);
                scope_short = scope_buf;
            } else {
                scope_short = "*";
            }
        }
        char sub[96];
        snprintf(sub, sizeof(sub), "Scope: %s (%u msgs)", scope_short, (unsigned)ch->message_count);
        lv_obj_t *sub_lbl = lv_label_create(card);
        lv_label_set_text(sub_lbl, sub);
        lv_obj_set_style_text_color(sub_lbl, COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(sub_lbl, LIST_FONT_SMALL, 0);
        lv_obj_align(sub_lbl, LV_ALIGN_BOTTOM_LEFT, 56, -2);

        lv_obj_t *cb = lv_checkbox_create(card);
        lv_checkbox_set_text(cb, "");
        lv_obj_align(cb, LV_ALIGN_RIGHT_MID, -8, 0);
        lv_obj_set_style_pad_all(cb, 0, LV_PART_MAIN);
        lv_obj_set_style_text_color(cb, COLOR_TEXT, 0);
        lv_obj_set_style_border_color(cb, COLOR_ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(cb, COLOR_SURFACE, LV_PART_INDICATOR);
        lv_obj_set_user_data(cb, (void *)(intptr_t)slot);
        if (_channels_delete_mode && slot < MC_CLIENT_MAX_CHANNELS && _channels_delete_selected[slot]) {
            lv_obj_add_state(cb, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(cb, LV_STATE_CHECKED);
        }
        if (!_channels_delete_mode) {
            lv_obj_add_flag(cb, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_add_event_cb(cb, onChannelDeleteCheckboxChanged, LV_EVENT_VALUE_CHANGED, this);

        if (ch->unread_count > 0) {
            lv_obj_t *badge = lv_obj_create(card);
            lv_obj_set_size(badge, 24, 24);
            lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(badge, COLOR_ACCENT, 0);
            lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(badge, 0, 0);
            lv_obj_set_style_pad_all(badge, 0, 0);
            lv_obj_align(badge, LV_ALIGN_RIGHT_MID, -12, 0);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);
            if (_channels_delete_mode) lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);

            char btxt[8];
            snprintf(btxt, sizeof(btxt), "%d", ch->unread_count);
            lv_obj_t *blbl = lv_label_create(badge);
            lv_label_set_text(blbl, btxt);
            lv_obj_set_style_text_color(blbl, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_font(blbl, FONT_TINY_UI, 0);
            lv_obj_center(blbl);
        }

        lv_obj_add_event_cb(card, onChannelClicked, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_add_event_cb(card, onChannelLongPressed, LV_EVENT_LONG_PRESSED, this);
        lv_obj_set_user_data(card, (void *)(intptr_t)slot);
    }
}

/* ================= Settings tab ================= */

void MeshCoreApp::buildSettingsTab(lv_obj_t *parent)
{
    _settings_panel = lv_obj_create(parent);
    lv_obj_set_size(_settings_panel, _width - 32, _height - 100);
    lv_obj_set_style_bg_color(_settings_panel, COLOR_BG, 0);
    lv_obj_set_style_border_width(_settings_panel, 0, 0);
    lv_obj_set_style_pad_all(_settings_panel, 12, 0);
    lv_obj_set_flex_flow(_settings_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(_settings_panel, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(_settings_panel, 8, 0);
    lv_obj_center(_settings_panel);

    int w = _width - 80;

    /* ---- Identity ---- */
    lv_obj_t *h1 = lv_label_create(_settings_panel);
    lv_label_set_text(h1, "Identity");
    lv_obj_set_style_text_color(h1, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(h1, FONT_TITLE, 0);

    lv_obj_t *name_lbl = lv_label_create(_settings_panel);
    lv_label_set_text(name_lbl, "Node Name:");
    lv_obj_set_style_text_color(name_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(name_lbl, FONT_SMALL, 0);

    _name_textarea = lv_textarea_create(_settings_panel);
    mc_identity_view_t id_view{};
    mc_client_get_identity(_client, &id_view);
    const mc_identity_view_t *id = &id_view;
    lv_textarea_set_text(_name_textarea, id ? id->name : "MeshCore-P4");
    lv_textarea_set_one_line(_name_textarea, true);
    lv_textarea_set_max_length(_name_textarea, 31);
    lv_obj_set_width(_name_textarea, w);
    lv_obj_set_style_bg_color(_name_textarea, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_name_textarea, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_name_textarea, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_name_textarea, COLOR_PRIMARY, 0);
    styleTextareaCursor(_name_textarea);
    lv_obj_add_event_cb(_name_textarea, onSettingsTaFocused, LV_EVENT_FOCUSED, this);
    lv_obj_add_event_cb(_name_textarea, onSettingsKbEvent, LV_EVENT_DEFOCUSED, this);

    /* Public key (read-only display) */
    lv_obj_t *pk_label_hdr = lv_label_create(_settings_panel);
    lv_label_set_text(pk_label_hdr, "Public Key (Ed25519, 32 bytes):");
    lv_obj_set_style_text_color(pk_label_hdr, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(pk_label_hdr, FONT_SMALL, 0);

    _pubkey_label = lv_label_create(_settings_panel);
    {
        /* Show 32-byte pub key as 4 lines × 8 bytes */
        char pk_hex[4 * 17 + 1] = "N/A";  /* 4 × (16 hex + newline) + NUL */
        if (id && id->pub_key[0] != 0) {
            int off = 0;
            for (int row = 0; row < 4; row++) {
                for (int col = 0; col < 8; col++)
                    off += snprintf(&pk_hex[off], sizeof(pk_hex) - off,
                                    "%02X", id->pub_key[row * 8 + col]);
                pk_hex[off++] = (row < 3) ? '\n' : '\0';
            }
        }
        lv_label_set_text(_pubkey_label, pk_hex);
    }
    lv_obj_set_style_text_color(_pubkey_label, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(_pubkey_label, FONT_SMALL, 0);

    /* ---- Radio Settings ---- */
    lv_obj_t *h2 = lv_label_create(_settings_panel);
    lv_label_set_text(h2, "Radio Settings");
    lv_obj_set_style_text_color(h2, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(h2, FONT_TITLE, 0);

    /* Frequency */
    lv_obj_t *fl = lv_label_create(_settings_panel);
    lv_label_set_text(fl, "Frequency (MHz):");
    lv_obj_set_style_text_color(fl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(fl, FONT_SMALL, 0);

    _freq_textarea = lv_textarea_create(_settings_panel);
    lv_textarea_set_one_line(_freq_textarea, true);
    lv_obj_set_width(_freq_textarea, w);
    lv_obj_set_style_bg_color(_freq_textarea, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_freq_textarea, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_freq_textarea, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_freq_textarea, COLOR_PRIMARY, 0);
    styleTextareaCursor(_freq_textarea);
    lv_obj_add_event_cb(_freq_textarea, onSettingsTaFocused, LV_EVENT_FOCUSED, this);
    lv_obj_add_event_cb(_freq_textarea, onSettingsKbEvent, LV_EVENT_DEFOCUSED, this);

    /* Read current config */
    mc_settings_view_t set_v{};
    bool have_cfg = (mc_client_get_settings(_client, &set_v) == ESP_OK);
    if (have_cfg) {
        char fbuf[16];
        snprintf(fbuf, sizeof(fbuf), "%.3f", set_v.lora.frequency_hz / 1e6);
        lv_textarea_set_text(_freq_textarea, fbuf);
    } else {
        lv_textarea_set_text(_freq_textarea, "906.875");
    }

    /* Spreading Factor */
    lv_obj_t *sfl = lv_label_create(_settings_panel);
    lv_label_set_text(sfl, "Spreading Factor:");
    lv_obj_set_style_text_color(sfl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(sfl, FONT_SMALL, 0);

    _sf_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_sf_dropdown, "SF7\nSF8\nSF9\nSF10\nSF11\nSF12");
    int sf_sel = have_cfg ? (set_v.lora.spreading_factor - 7) : 4; /* default SF11 */
    if (sf_sel < 0) sf_sel = 0;
    if (sf_sel > 5) sf_sel = 5;
    lv_dropdown_set_selected(_sf_dropdown, sf_sel);
    lv_obj_set_width(_sf_dropdown, w);
    lv_obj_set_style_bg_color(_sf_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_sf_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_sf_dropdown, COLOR_PRIMARY, 0);

    /* Bandwidth */
    lv_obj_t *bwl = lv_label_create(_settings_panel);
    lv_label_set_text(bwl, "Bandwidth:");
    lv_obj_set_style_text_color(bwl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(bwl, FONT_SMALL, 0);

    _bw_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_bw_dropdown,
        "7.8 kHz\n10.4 kHz\n15.6 kHz\n20.8 kHz\n"
        "31.25 kHz\n41.7 kHz\n62.5 kHz\n"
        "125.0 kHz\n250.0 kHz\n500.0 kHz");
    int bw_sel = have_cfg ? (int)set_v.lora.bandwidth : 8; /* default 250 kHz */
    if (bw_sel < 0 || bw_sel > 9) bw_sel = 8;
    lv_dropdown_set_selected(_bw_dropdown, (uint16_t)bw_sel);
    lv_obj_set_width(_bw_dropdown, w);
    lv_obj_set_style_bg_color(_bw_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_bw_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_bw_dropdown, COLOR_PRIMARY, 0);

    /* Coding Rate */
    lv_obj_t *crl = lv_label_create(_settings_panel);
    lv_label_set_text(crl, "Coding Rate:");
    lv_obj_set_style_text_color(crl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(crl, FONT_SMALL, 0);

    _cr_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_cr_dropdown, "4/5\n4/6\n4/7\n4/8");
    int cr_sel = have_cfg ? (set_v.lora.coding_rate - 1) : 2;
    if (cr_sel < 0) cr_sel = 0;
    if (cr_sel > 3) cr_sel = 3;
    lv_dropdown_set_selected(_cr_dropdown, cr_sel);
    lv_obj_set_width(_cr_dropdown, w);
    lv_obj_set_style_bg_color(_cr_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_cr_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_cr_dropdown, COLOR_PRIMARY, 0);

    /* TX Power */
    lv_obj_t *tpl = lv_label_create(_settings_panel);
    lv_label_set_text(tpl, "TX Power (dBm):");
    lv_obj_set_style_text_color(tpl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(tpl, FONT_SMALL, 0);

    _txpower_textarea = lv_textarea_create(_settings_panel);
    lv_textarea_set_one_line(_txpower_textarea, true);
    lv_obj_set_width(_txpower_textarea, w);
    lv_obj_set_style_bg_color(_txpower_textarea, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_txpower_textarea, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_txpower_textarea, COLOR_PRIMARY, 0);
    styleTextareaCursor(_txpower_textarea);
    char tp[8];
    snprintf(tp, sizeof(tp), "%d", have_cfg ? set_v.lora.tx_power : 22);
    lv_textarea_set_text(_txpower_textarea, tp);
    lv_obj_add_event_cb(_txpower_textarea, onSettingsTaFocused, LV_EVENT_FOCUSED, this);
    lv_obj_add_event_cb(_txpower_textarea, onSettingsKbEvent, LV_EVENT_DEFOCUSED, this);

    /* ---- Mesh Protocol Settings ---- */
    lv_obj_t *h_mesh = lv_label_create(_settings_panel);
    lv_label_set_text(h_mesh, "Mesh Protocol");
    lv_obj_set_style_text_color(h_mesh, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(h_mesh, FONT_TITLE, 0);

    lv_obj_t *hs_lbl = lv_label_create(_settings_panel);
    lv_label_set_text(hs_lbl, "Path Hash Size (MeshCore v1.11+):");
    lv_obj_set_style_text_color(hs_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(hs_lbl, FONT_SMALL, 0);

    _hash_size_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_hash_size_dropdown,
        "1 byte  (v1.0 compatible)\n"
        "2 bytes (fewer collisions)\n"
        "3 bytes (maximum)");
    uint8_t cur_hs = set_v.hash_size;
    if (cur_hs < 1 || cur_hs > 3) cur_hs = 1;
    lv_dropdown_set_selected(_hash_size_dropdown, (uint16_t)(cur_hs - 1));
    lv_obj_set_width(_hash_size_dropdown, w);
    lv_obj_set_style_bg_color(_hash_size_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_hash_size_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_hash_size_dropdown, COLOR_PRIMARY, 0);

    lv_obj_t *hs_hint = lv_label_create(_settings_panel);
    lv_label_set_text(hs_hint, "Tip: 2 bytes recommended for large regional networks");
    lv_obj_set_style_text_color(hs_hint, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(hs_hint, FONT_SMALL, 0);
    lv_obj_set_width(hs_hint, w);
    lv_label_set_long_mode(hs_hint, LV_LABEL_LONG_WRAP);

    /* Default Region Scope (global) */
    lv_obj_t *rs_lbl = lv_label_create(_settings_panel);
    lv_label_set_text(rs_lbl, "Default Region Scope (* = unscoped):");
    lv_obj_set_style_text_color(rs_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(rs_lbl, FONT_SMALL, 0);

    _default_scope_dropdown = lv_dropdown_create(_settings_panel);
    rebuildDefaultScopeDropdown();
    lv_obj_set_width(_default_scope_dropdown, w);
    lv_obj_set_style_bg_color(_default_scope_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_default_scope_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_default_scope_dropdown, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_default_scope_dropdown, COLOR_PRIMARY, 0);
    lv_obj_add_event_cb(_default_scope_dropdown, onDefaultScopeChanged,
                        LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t *rm_btn = lv_btn_create(_settings_panel);
    lv_obj_set_size(rm_btn, w, 40);
    lv_obj_set_style_bg_color(rm_btn, lv_color_hex(0x2471A3), 0);
    lv_obj_set_style_radius(rm_btn, 8, 0);
    lv_obj_t *rm_lbl = lv_label_create(rm_btn);
    lv_label_set_text(rm_lbl, LV_SYMBOL_LIST " Manage Regions");
    lv_obj_set_style_text_font(rm_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(rm_lbl, COLOR_TEXT, 0);
    lv_obj_center(rm_lbl);
    lv_obj_add_event_cb(rm_btn, onManageRegionsClicked, LV_EVENT_CLICKED, this);

    /* Chat font size dropdown */
    lv_obj_t *fs_lbl = lv_label_create(_settings_panel);
    lv_label_set_text(fs_lbl, "Chat Font Size:");
    lv_obj_set_style_text_color(fs_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(fs_lbl, FONT_SMALL, 0);

    _chat_font_size_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_chat_font_size_dropdown,
        "10 px (smallest)\n"
        "12 px\n"
        "14 px\n"
        "16 px (default)\n"
        "18 px\n"
        "20 px\n"
        "22 px\n"
        "24 px\n"
        "28 px\n"
        "32 px\n"
        "40 px\n"
        "48 px (largest)");
    int cur_fs = get_chat_font_size_from_nvs();
    int fs_sel = 0;
    switch (cur_fs) {
        case 10: fs_sel = 0; break;
        case 12: fs_sel = 1; break;
        case 14: fs_sel = 2; break;
        case 16: fs_sel = 3; break;
        case 18: fs_sel = 4; break;
        case 20: fs_sel = 5; break;
        case 22: fs_sel = 6; break;
        case 24: fs_sel = 7; break;
        case 28: fs_sel = 8; break;
        case 32: fs_sel = 9; break;
        case 40: fs_sel = 10; break;
        case 48: fs_sel = 11; break;
        default: fs_sel = 3; break;
    }
    lv_dropdown_set_selected(_chat_font_size_dropdown, fs_sel);
    lv_obj_set_width(_chat_font_size_dropdown, w);
    lv_obj_set_style_bg_color(_chat_font_size_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_chat_font_size_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_chat_font_size_dropdown, COLOR_PRIMARY, 0);

    /* Channel list font size dropdown */
    lv_obj_t *lfs_lbl = lv_label_create(_settings_panel);
    lv_label_set_text(lfs_lbl, "Channel List Font Size:");
    lv_obj_set_style_text_color(lfs_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(lfs_lbl, FONT_SMALL, 0);

    _list_font_size_dropdown = lv_dropdown_create(_settings_panel);
    lv_dropdown_set_options(_list_font_size_dropdown,
        "10 px (smallest)\n"
        "12 px\n"
        "14 px (default)\n"
        "16 px\n"
        "18 px\n"
        "20 px\n"
        "22 px\n"
        "24 px (largest)");
    int cur_lfs = get_list_font_size_from_nvs();
    int lfs_sel = 0;
    switch (cur_lfs) {
        case 10: lfs_sel = 0; break;
        case 12: lfs_sel = 1; break;
        case 14: lfs_sel = 2; break;
        case 16: lfs_sel = 3; break;
        case 18: lfs_sel = 4; break;
        case 20: lfs_sel = 5; break;
        case 22: lfs_sel = 6; break;
        case 24: lfs_sel = 7; break;
        default: lfs_sel = 2; break;
    }
    lv_dropdown_set_selected(_list_font_size_dropdown, lfs_sel);
    lv_obj_set_width(_list_font_size_dropdown, w);
    lv_obj_set_style_bg_color(_list_font_size_dropdown, COLOR_SURFACE, 0);
    lv_obj_set_style_text_color(_list_font_size_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_list_font_size_dropdown, COLOR_PRIMARY, 0);

    /* Save button */
    lv_obj_t *save_btn = lv_btn_create(_settings_panel);
    lv_obj_set_size(save_btn, w, 44);
    lv_obj_set_style_bg_color(save_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(save_btn, 8, 0);
    lv_obj_t *save_lbl = lv_label_create(save_btn);
    lv_label_set_text(save_lbl, "Save Settings");
    lv_obj_set_style_text_font(save_lbl, FONT_NORMAL, 0);
    lv_obj_center(save_lbl);
    lv_obj_add_event_cb(save_btn, onSaveSettingsClicked, LV_EVENT_CLICKED, this);

    /* Send Advert button */
    lv_obj_t *adv_btn = lv_btn_create(_settings_panel);
    lv_obj_set_size(adv_btn, w, 44);
    lv_obj_set_style_bg_color(adv_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(adv_btn, 8, 0);
    lv_obj_t *adv_lbl = lv_label_create(adv_btn);
    lv_label_set_text(adv_lbl, LV_SYMBOL_WIFI " Send Advertisement");
    lv_obj_set_style_text_font(adv_lbl, FONT_NORMAL, 0);
    lv_obj_center(adv_lbl);
    lv_obj_add_event_cb(adv_btn, onSendAdvertClicked, LV_EVENT_CLICKED, this);

    /* ---- Promiscuous RX toggle ---- */
    lv_obj_t *promisc_row = lv_obj_create(_settings_panel);
    lv_obj_set_size(promisc_row, w, 44);
    lv_obj_set_style_bg_opa(promisc_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(promisc_row, 0, 0);
    lv_obj_set_style_pad_all(promisc_row, 0, 0);
    lv_obj_clear_flag(promisc_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *promisc_lbl = lv_label_create(promisc_row);
    lv_label_set_text(promisc_lbl, LV_SYMBOL_EYE_OPEN " Promiscuous RX (debug)");
    lv_obj_set_style_text_color(promisc_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(promisc_lbl, FONT_SMALL, 0);
    lv_obj_align(promisc_lbl, LV_ALIGN_LEFT_MID, 0, 0);

    _promisc_sw = lv_switch_create(promisc_row);
    lv_obj_align(_promisc_sw, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(_promisc_sw, COLOR_ACCENT,
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (set_v.promisc)
        lv_obj_add_state(_promisc_sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(_promisc_sw, onPromiscToggled, LV_EVENT_VALUE_CHANGED, this);

    /* ---- Contact Settings button ---- */
    lv_obj_t *contacts_btn = lv_btn_create(_settings_panel);
    lv_obj_set_size(contacts_btn, w, 44);
    lv_obj_set_style_bg_color(contacts_btn, lv_color_hex(0x2471A3), 0);
    lv_obj_set_style_radius(contacts_btn, 8, 0);
    lv_obj_t *contacts_btn_lbl = lv_label_create(contacts_btn);
    lv_label_set_text(contacts_btn_lbl, LV_SYMBOL_LIST " Contact Settings");
    lv_obj_set_style_text_font(contacts_btn_lbl, FONT_NORMAL, 0);
    lv_obj_center(contacts_btn_lbl);
    lv_obj_add_event_cb(contacts_btn, onContactSettingsClicked, LV_EVENT_CLICKED, this);

    /* ---- Status section ---- */
    lv_obj_t *h3 = lv_label_create(_settings_panel);
    lv_label_set_text(h3, "Radio Status");
    lv_obj_set_style_text_color(h3, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(h3, FONT_TITLE, 0);

    _status_label = lv_label_create(_settings_panel);
    lv_obj_set_width(_status_label, w);
    lv_obj_set_style_text_color(_status_label, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_status_label, FONT_SMALL, 0);
    refreshStatus();

    /* ---- Settings keyboard (floats at screen bottom) ---- */
    _settings_keyboard = lv_keyboard_create(lv_scr_act());
    lv_obj_set_size(_settings_keyboard, _width, _height * 40 / 100);
    lv_obj_align(_settings_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    gboard_kb_apply(_settings_keyboard, FONT_KB_UI);
    lv_obj_set_style_bg_color(_settings_keyboard, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_color(_settings_keyboard, lv_color_hex(0x2A3A5E), LV_PART_ITEMS);
    lv_obj_set_style_text_color(_settings_keyboard, COLOR_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(_settings_keyboard, FONT_KB_UI, 0);
    lv_obj_set_style_text_font(_settings_keyboard, FONT_KB_UI, LV_PART_ITEMS);
    lv_obj_set_style_border_width(_settings_keyboard, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(_settings_keyboard, COLOR_PRIMARY, LV_PART_ITEMS);
    lv_obj_set_style_radius(_settings_keyboard, 6, LV_PART_ITEMS);
    lv_obj_add_event_cb(_settings_keyboard, onSettingsKbEvent, LV_EVENT_READY, this);
    lv_obj_add_event_cb(_settings_keyboard, onSettingsKbEvent, LV_EVENT_CANCEL, this);
    lv_obj_add_flag(_settings_keyboard, LV_OBJ_FLAG_HIDDEN);
}

void MeshCoreApp::refreshStatus(void)
{
    if (!_status_label || !_client) return;

    mc_status_view_t st{};
    mc_summary_view_t sum{};
    if (mc_client_get_status(_client, &st) != ESP_OK) {
        lv_label_set_text(_status_label, "LP-core not initialized");
        return;
    }
    _status_view = st;
    mc_client_get_summary(_client, &sum);
    _summary_view = sum;

    char buf[320];
    snprintf(buf, sizeof(buf),
             "LP-core: %s%s\n"
             "RX total: %u  CRC err: %u\n"
             "Matched:  %u  Dropped: %u\n"
             "FRAM msgs: %u SX err: 0x%02X\n"
             "IRQ: 0x%04X\n"
             "Contacts: %d  Channels: %d\n"
             "Unread: %d  Max drain: %lu",
             st.lp_initialized ? "Active" : "Initializing...",
             st.promisc ? "  [PROMISC]" : "",
             st.rx_packet_count,
             st.rx_crc_errors,
             st.filtered_count,
             st.rx_dropped,
             st.fram_msg_count,
             st.sx1262_error,
             st.lp_last_irq,
             sum.contact_count,
             sum.channel_count,
             (int)sum.total_unread,
             (unsigned long)st.max_drain_count);
    lv_label_set_text(_status_label, buf);
}

/* ================= Chat screen (ключ mc_chat_key_t + асинхронные страницы) ================= */

void MeshCoreApp::openChatByKey(mc_chat_key_t key)
{
    _current_screen = SCREEN_CHAT;
    buildChatScreen(key);
}

void MeshCoreApp::buildChatScreen(mc_chat_key_t key)
{
    _path_window.destroy();
    closeChannelSettingsDialog();
    closeChannelMenu();
    if (_region_mgr_overlay) closeRegionManagerDialog();
    if (_ch_scope_overlay) closeChannelScopeDialog();

    _chat_key = key;
    _chat_is_open = true;
    _chat_total_stored = 0;
    _chat_generation = 0;
    _chat_first_idx = 0;
    _chat_last_idx = 0;
    _chat_loaded_count = 0;
    _chat_last_read_seq = 0;
    _isLoadingMore = false;
    _chat_query_in_flight = false;
    _chat_refresh_pending = false;
    _chat_stale_retries = 0;
    _chat_q.active = false;
    _chat_q.req_id = 0;
    memset(_pending_sends, 0, sizeof(_pending_sends));

    char title_text[MC_CLIENT_MAX_NAME + 1] = "Chat";
    uint32_t initial_last_read_seq = 0;
    uint16_t initial_unread = 0;
    _jump_after_seq = 0;
    _jump_lo = 0;
    _jump_hi = 0;
    _jump_target_pos = 0;
    _jump_steps = 0;
    _jump_to_bottom = false;

    if (key.kind == MC_CHAT_CHANNEL) {
        reloadChannelsSnapshot();
        mc_channel_view_t cv;
        if (findChannelViewBySlot(key.u.channel_slot, &cv)) {
            snprintf(title_text, sizeof(title_text), "%s", cv.name[0] ? cv.name : "#channel");
            initial_last_read_seq = cv.last_read_seq;
            initial_unread = cv.unread_count;
        }
    } else {
        if (_contacts_buf && _client) {
            uint16_t total = 0;
            mc_client_get_contacts(_client, nullptr, _contacts_buf, kUiMaxContacts, &total, nullptr);
            _app_contacts_count = total < (uint16_t)kUiMaxContacts ? total : (uint16_t)kUiMaxContacts;
            for (uint16_t i = 0; i < _app_contacts_count; i++) {
                const mc_contact_view_t *c = &_contacts_buf[i];
                if (memcmp(c->id.pub_key, key.u.contact.pub_key, MC_CLIENT_PUB_KEY_SIZE) == 0) {
                    snprintf(title_text, sizeof(title_text), "%s", c->name[0] ? c->name : "(unknown)");
                    initial_last_read_seq = c->last_read_seq;
                    initial_unread = c->unread_count;
                    break;
                }
            }
        }
    }
    _chat_last_read_seq = initial_last_read_seq;
    _chat_view_unread = initial_unread;

    if (_tabview) lv_obj_add_flag(_tabview, LV_OBJ_FLAG_HIDDEN);

    ChatTheme theme = buildChatTheme();
    _chat_window.build(lv_scr_act(), _width, _height, title_text,
                       theme,
                       onChatSend, onChatBack, onChatClear, onChatPath,
                       onChatLoadMore,
                       this);
    _chat_window.setMaxMessageBytes(chatMaxMessageBytes(_client, key));
    bool is_channel = (key.kind == MC_CHAT_CHANNEL);
    _chat_window.setChannelMenuMode(is_channel, onChatMenuClicked);
    _chat_window.setJumpButtonCallbacks(onChatJump, onChatScrollState);
    updateChatJumpButton();
    if (is_channel) refreshChatScopeLabel();

    _chat_window.clearMessages();
    _chat_window.showLoadingIndicator(true);
    if (!startChatQuery(CHAT_Q_INITIAL, 0, MC_CLIENT_MAX_PAGE_SIZE, 0)) {
        _chat_window.hideLoadingIndicator();
        _chat_window.loadMessages(nullptr, 0);
    }
}

ChatTheme MeshCoreApp::buildChatTheme(void) const
{
    ChatTheme t;
    t.colors.bg           = COLOR_BG;
    t.colors.surface      = COLOR_SURFACE;
    t.colors.primary      = COLOR_PRIMARY;
    t.colors.accent       = COLOR_ACCENT;
    t.colors.bubble_my    = COLOR_BUBBLE_MY;
    t.colors.bubble_in    = COLOR_BUBBLE_IN;
    t.colors.text         = COLOR_TEXT;
    t.colors.text_dim     = COLOR_TEXT_DIM;
    t.colors.sender       = COLOR_ACCENT;
    t.colors.reply_target = lv_color_hex(0x29B6F6);
    t.fonts.title    = FONT_TITLE;
    t.fonts.normal   = FONT_NORMAL;
    t.fonts.small    = FONT_SMALL;
    t.fonts.tiny     = FONT_TINY_CONTENT;
    t.fonts.ui_small = FONT_SMALL_UI;
    t.fonts.keyboard = FONT_KB_UI;
    return t;
}

void MeshCoreApp::destroyChatScreen(void)
{
    closeChannelSettingsDialog();
    closeChannelMenu();
    if (_region_mgr_overlay) closeRegionManagerDialog();
    if (_ch_scope_overlay) closeChannelScopeDialog();
    if (_client && _chat_is_open && _current_screen != SCREEN_PATH) updateChatReadProgress();
    _path_window.destroy();
    _chat_window.destroy();
    if (_tabview) lv_obj_clear_flag(_tabview, LV_OBJ_FLAG_HIDDEN);
    _chat_is_open = false;
    _chat_key = mc_chat_key_channel(0);
    _chat_q.active = false;
    _chat_q.req_id = 0;
    _chat_query_in_flight = false;
    _chat_refresh_pending = false;
    _isLoadingMore = false;
    _chat_loaded_count = 0;
    _chat_total_stored = 0;
    _chat_view_unread = 0;
    _jump_hi = 0;
    _jump_lo = 0;
}

void MeshCoreApp::updateChatReadProgress(void)
{
    if (!_client || !_chat_is_open || _current_screen != SCREEN_CHAT || !_chat_window.getRoot()) return;

    int vis_seq = _chat_window.getLastVisibleMessageIndex(); /* это максимальный видимый seq (>0) */
    if (vis_seq <= 0) return;
    uint32_t visible_last = (uint32_t)vis_seq;
    if (visible_last <= _chat_last_read_seq) return;

    uint32_t req_id = 0;
    if (mc_client_mark_chat_read_upto(_client, _chat_key, visible_last, &req_id) == ESP_OK) {
        _chat_last_read_seq = visible_last;
        _summary_dirty = true;
    }
}

void MeshCoreApp::refreshChatUnreadBadgeCache(void)
{
    if (!_client || !_chat_is_open) return;

    if (_chat_key.kind == MC_CHAT_CHANNEL) {
        uint8_t cnt = 0;
        if (mc_client_get_channels(_client, _channels_view, MC_CLIENT_MAX_CHANNELS, &cnt) == ESP_OK) {
            _channels_view_count = (cnt < MC_CLIENT_MAX_CHANNELS) ? cnt : (uint8_t)MC_CLIENT_MAX_CHANNELS;
            for (uint8_t i = 0; i < _channels_view_count; i++) {
                if (_channels_view[i].slot == _chat_key.u.channel_slot) {
                    _chat_view_unread = _channels_view[i].unread_count;
                    return;
                }
            }
        }
        _chat_view_unread = 0;
    } else {
        uint16_t total = 0;
        if (!_contacts_buf || mc_client_get_contacts(_client, nullptr, _contacts_buf, kUiMaxContacts, &total, nullptr) != ESP_OK) {
            return;
        }
        uint16_t n = (total < (uint16_t)kUiMaxContacts) ? total : (uint16_t)kUiMaxContacts;
        for (uint16_t i = 0; i < n; i++) {
            if (memcmp(_contacts_buf[i].id.pub_key, _chat_key.u.contact.pub_key, MC_CLIENT_PUB_KEY_SIZE) == 0) {
                _chat_view_unread = _contacts_buf[i].unread_count;
                return;
            }
        }
        _chat_view_unread = 0;
    }
}

void MeshCoreApp::updateChatJumpButton(void)
{
    if (!_chat_is_open || !_chat_window.getRoot()) return;
    bool at_bottom = _chat_window.isScrolledToBottom(40);
    _chat_window.setJumpButtonState(!at_bottom || _chat_view_unread > 0, _chat_view_unread);
}

bool MeshCoreApp::submitJumpSearchProbe(void)
{
    uint32_t total = _chat_total_stored;
    if (total == 0) return false;
    if (_jump_hi > total) _jump_hi = total;
    if (_jump_lo >= _jump_hi) return false;

    uint32_t mid = _jump_lo + (_jump_hi - _jump_lo) / 2u;
    uint32_t probe_lim = (total - mid > (uint32_t)MC_CLIENT_MAX_PAGE_SIZE)
                         ? (uint32_t)MC_CLIENT_MAX_PAGE_SIZE : (total - mid);
    uint32_t req_off = total - mid - probe_lim;
    return startChatQuery(CHAT_Q_JUMP_SEARCH, req_off, (uint16_t)probe_lim, 0);
}

void MeshCoreApp::jumpToBottomOrLoad(uint32_t total)
{
    _chat_total_stored = total;
    if (total == 0 || (_chat_loaded_count > 0 && (uint64_t)_chat_last_idx + 1ULL >= total)) {
        _chat_window.scrollToBottom(true);
        updateChatJumpButton();
        return;
    }

    _jump_to_bottom = true;
    if (!startChatQuery(CHAT_Q_JUMP_PAGE, 0, MC_CLIENT_MAX_PAGE_SIZE, 0)) {
        _chat_window.scrollToBottom(true);
        updateChatJumpButton();
    }
}

void MeshCoreApp::onChatJumpButton(void)
{
    if (!_client || !_chat_is_open || _current_screen != SCREEN_CHAT) return;
    if (_chat_query_in_flight || _isLoadingMore) return;

    updateChatReadProgress();

    uint32_t cand_seq = 0;
    int cand_idx = -1;
    if (_chat_window.findFirstSeqAbove(_chat_last_read_seq, &cand_seq, &cand_idx)) {
        if (cand_idx > 0) {
            _chat_window.setUnreadMarkerAt(cand_idx);
            _chat_window.scrollToMessage(cand_idx, true);
            updateChatReadProgress();
            refreshChatUnreadBadgeCache();
            updateChatJumpButton();
            return;
        }
    } else if (_chat_view_unread == 0 && _chat_loaded_count > 0 &&
               (uint64_t)_chat_last_idx + 1ULL >= (uint64_t)_chat_total_stored) {
        _chat_window.scrollToBottom(true);
        updateChatJumpButton();
        return;
    }

    ESP_LOGI(TAG, "Chat jump button: unread_cache=%u read_seq=%lu total=%lu first=%lu last=%lu",
             (unsigned)_chat_view_unread, (unsigned long)_chat_last_read_seq,
             (unsigned long)_chat_total_stored, (unsigned long)_chat_first_idx,
             (unsigned long)_chat_last_idx);

    if (_chat_total_stored == 0) {
        _chat_window.scrollToBottom(true);
        updateChatJumpButton();
        return;
    }

    _jump_after_seq = _chat_last_read_seq;
    _jump_lo = 0;
    _jump_hi = _chat_total_stored;
    _jump_steps = 0;
    _jump_target_pos = 0;
    _jump_to_bottom = false;
    if (!submitJumpSearchProbe()) {
        jumpToBottomOrLoad(_chat_total_stored);
    }
    updateChatJumpButton();
}

void MeshCoreApp::onChatJump(void *ctx)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(ctx);
    if (app) app->onChatJumpButton();
}

void MeshCoreApp::onChatScrollState(void *ctx)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(ctx);
    if (app) app->updateChatJumpButton();
}

void MeshCoreApp::openPathWindow(const mc_message_view_t *msg)
{
    if (!msg) return;
    _path_window.destroy();
    resolvePathHopSnapshot();
    _path_window.setResolver(&MeshCoreApp::resolveHopNameCb, this);
    lv_obj_t *chat_root = _chat_window.getRoot();
    if (chat_root) lv_obj_add_flag(chat_root, LV_OBJ_FLAG_HIDDEN);

    ChatTheme theme = buildChatTheme();
    _path_window.build(lv_scr_act(), _width, _height, msg, theme,
                       [](void *ctx) {
                           static_cast<MeshCoreApp *>(ctx)->closePathWindow();
                       },
                       this);
    _current_screen = SCREEN_PATH;
}

void MeshCoreApp::closePathWindow(void)
{
    _path_window.destroy();
    lv_obj_t *chat_root = _chat_window.getRoot();
    if (chat_root) lv_obj_clear_flag(chat_root, LV_OBJ_FLAG_HIDDEN);
    _current_screen = _chat_is_open ? SCREEN_CHAT : SCREEN_MAIN;
}

void MeshCoreApp::onChatPath(void *ctx, const mc_message_view_t *msg)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(ctx);
    if (app) app->openPathWindow(msg);
}

bool MeshCoreApp::startChatQuery(uint8_t purpose, uint32_t offset_from_newest, uint16_t limit, uint32_t expected_gen)
{
    if (!_client || !_chat_is_open || _chat_query_in_flight || limit == 0 || limit > MC_CLIENT_MAX_PAGE_SIZE) {
        return false;
    }
    mc_page_params_t pg;
    pg.offset_from_newest = offset_from_newest;
    pg.limit = limit;
    pg.expected_generation = expected_gen;
    uint32_t req_id = 0;
    esp_err_t err = mc_client_query_messages_page(_client, _chat_key, &pg, &req_id);
    if (err != ESP_OK || req_id == 0) {
        if (purpose == CHAT_Q_OLDER || purpose == CHAT_Q_NEWER) {
            _isLoadingMore = false;
            _chat_window.hideLoadingIndicator();
        }
        ESP_LOGW(TAG, "query_messages_page submit failed err=0x%x", (unsigned)err);
        return false;
    }

    memset(&_chat_q, 0, sizeof(_chat_q));
    _chat_q.active = true;
    _chat_q.purpose = purpose;
    _chat_q.req_id = req_id;
    _chat_q.req_off = offset_from_newest;
    _chat_q.limit = limit;
    _chat_q.start_ms = nowMs();
    _chat_q.at_bottom = _chat_window.isScrolledToBottom(60);
    _chat_q.scroll_y = _chat_window.getMessagesContainer() ? lv_obj_get_scroll_y(_chat_window.getMessagesContainer()) : 0;
    _chat_query_in_flight = true;

    if (purpose == CHAT_Q_OLDER || purpose == CHAT_Q_NEWER) {
        _isLoadingMore = true;
        _chat_window.showLoadingIndicator(purpose == CHAT_Q_OLDER);
    }
    return true;
}

void MeshCoreApp::requestChatRefresh(void)
{
    /* Схлопывание серии событий в одну верхнюю страницу — не ставим query внутри обхода очереди */
    _chat_refresh_pending = true;
}

void MeshCoreApp::onChatLoadMore(void *ctx, bool is_older)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(ctx);
    if (!app || !app->_client || !app->_chat_is_open || app->_current_screen != SCREEN_CHAT ||
        app->_chat_query_in_flight || app->_isLoadingMore) {
        return;
    }

    if (is_older) {
        if (app->_chat_first_idx == 0 || app->_chat_total_stored == 0) return;
        uint32_t limit = (app->_chat_first_idx < MC_CLIENT_MAX_PAGE_SIZE)
                         ? app->_chat_first_idx : (uint32_t)MC_CLIENT_MAX_PAGE_SIZE;
        uint32_t req_off = (app->_chat_total_stored > app->_chat_first_idx)
                           ? (app->_chat_total_stored - app->_chat_first_idx) : 0;
        app->startChatQuery(CHAT_Q_OLDER, req_off, (uint16_t)limit, app->_chat_generation);
    } else {
        uint64_t last_idx1 = (uint64_t)app->_chat_last_idx + 1ULL;
        if ((uint64_t)app->_chat_total_stored <= last_idx1) return;
        uint64_t newer_cnt = (uint64_t)app->_chat_total_stored - last_idx1;
        uint32_t limit = (newer_cnt > MC_CLIENT_MAX_PAGE_SIZE) ? (uint32_t)MC_CLIENT_MAX_PAGE_SIZE
                                                               : (uint32_t)newer_cnt;
        uint32_t req_off = (app->_chat_total_stored > (uint32_t)(last_idx1 + limit))
                           ? (uint32_t)((uint64_t)app->_chat_total_stored - last_idx1 - limit) : 0u;
        app->startChatQuery(CHAT_Q_NEWER, req_off, (uint16_t)limit, app->_chat_generation);
    }
}

void MeshCoreApp::handleMessagesPageReady(uint32_t request_id)
{
    if (!_client || !_chat_query_in_flight || !_chat_q.active || request_id != _chat_q.req_id) return;

    uint8_t purpose = _chat_q.purpose;
    uint32_t req_off = _chat_q.req_off;
    bool at_bottom = _chat_q.at_bottom;
    lv_coord_t saved_scroll_y = _chat_q.scroll_y;

    _chat_q.active = false;
    _chat_q.req_id = 0;
    _chat_query_in_flight = false;

    mc_page_result_meta_t meta;
    meta.code = (int32_t)MC_CLIENT_ERR_INTERNAL;
    meta.count = 0;
    meta.total_stored = 0;
    meta.generation = 0;
    esp_err_t terr = mc_client_take_messages_page(_client, request_id, _page_buf, MC_CLIENT_MAX_PAGE_SIZE, &meta);

    if (terr != ESP_OK || meta.code != MC_CLIENT_OK) {
        if (meta.code == (int32_t)MC_CLIENT_ERR_CURSOR_STALE && _chat_stale_retries < 1 && _chat_is_open && _client) {
            _chat_stale_retries++;
            _chat_window.clearMessages();
            _chat_window.showLoadingIndicator(true);
            if (!startChatQuery(CHAT_Q_STALE_RELOAD, 0, MC_CLIENT_MAX_PAGE_SIZE, 0)) {
                _chat_window.hideLoadingIndicator();
                _isLoadingMore = false;
            }
            return;
        }
        _chat_window.hideLoadingIndicator();
        _isLoadingMore = false;
        if (purpose == CHAT_Q_INITIAL) {
            showToast("Chat load failed / timeout", true);
            _chat_window.clearMessages();
            _chat_window.loadMessages(nullptr, 0);
        } else if (purpose == CHAT_Q_JUMP_SEARCH || purpose == CHAT_Q_JUMP_PAGE) {
            updateChatJumpButton();
        }
        return;
    }

    if (!_chat_is_open) {
        _chat_window.hideLoadingIndicator();
        _isLoadingMore = false;
        return;
    }
    _chat_stale_retries = 0;

    uint32_t count = meta.count;
    if (count > MC_CLIENT_MAX_PAGE_SIZE) count = MC_CLIENT_MAX_PAGE_SIZE;
    uint32_t total = meta.total_stored;
    uint64_t end_off = (uint64_t)req_off + count;
    uint32_t skip = ((uint64_t)total > end_off) ? (uint32_t)((uint64_t)total - end_off) : 0;

    if (purpose == CHAT_Q_OLDER) {
        _chat_window.hideLoadingIndicator();
        _isLoadingMore = false;
        if (count > 0) {
            uint32_t old_last = _chat_last_idx;
            bool has_more = (skip > 0);
            int trimmed_bottom = 0;
            _chat_window.prependMessages(_page_buf, (int)count, has_more, &trimmed_bottom);
            _chat_first_idx = skip;
            _chat_last_idx = (trimmed_bottom <= (int)old_last) ? (old_last - (uint32_t)trimmed_bottom)
                                                              : _chat_first_idx + count - 1;
            if (_chat_last_idx < _chat_first_idx) _chat_last_idx = _chat_first_idx;
            _chat_loaded_count = (_chat_loaded_count + count > (uint32_t)trimmed_bottom)
                                 ? (_chat_loaded_count + count - (uint32_t)trimmed_bottom) : count;
            _chat_total_stored = total;
            _chat_generation = meta.generation;
        }
        updateChatReadProgress();
        refreshChatUnreadBadgeCache();
        updateChatJumpButton();
        return;
    }

    if (purpose == CHAT_Q_NEWER) {
        _chat_window.hideLoadingIndicator();
        _isLoadingMore = false;
        if (count > 0) {
            uint32_t old_first = _chat_first_idx;
            uint32_t new_last = skip + count - 1;
            bool has_more = (new_last < total - 1);
            int trimmed_top = 0;
            _chat_window.appendMessages(_page_buf, (int)count, has_more, &trimmed_top);
            _chat_first_idx = old_first + (uint32_t)trimmed_top;
            if (_chat_first_idx > new_last) _chat_first_idx = new_last;
            _chat_last_idx = new_last;
            /* Число реальных сообщений окна: last-first+1 */
            _chat_loaded_count = (_chat_last_idx >= _chat_first_idx) ? (_chat_last_idx - _chat_first_idx + 1) : count;
            _chat_total_stored = total;
            _chat_generation = meta.generation;
        }
        updateChatReadProgress();
        refreshChatUnreadBadgeCache();
        updateChatJumpButton();
        return;
    }

    if (purpose == CHAT_Q_JUMP_SEARCH) {
        uint32_t total_now = total;
        _chat_total_stored = total_now;
        _chat_generation = meta.generation;
        if (_jump_hi > total_now) _jump_hi = total_now;

        if (count > 0 && total_now > 0) {
            int found_i = -1;
            for (int i = 0; i < (int)count; i++) {
                if (_page_buf[i].seq > _jump_after_seq) { found_i = i; break; }
            }
            if (found_i >= 0) {
                uint32_t tpos = skip + (uint32_t)found_i;
                uint32_t page_limit = (uint32_t)MC_CLIENT_MAX_PAGE_SIZE;
                uint32_t desired_first = (tpos >= 5u) ? (tpos - 5u) : 0u;
                uint32_t page_off = (total_now > desired_first + page_limit)
                                    ? (total_now - desired_first - page_limit) : 0u;
                _jump_target_pos = tpos;
                _jump_to_bottom = false;
                ESP_LOGI(TAG, "Chat jump: found unread pos=%lu seq=%lu (of %lu)",
                         (unsigned long)tpos, (unsigned long)_page_buf[found_i].seq,
                         (unsigned long)total_now);
                if (startChatQuery(CHAT_Q_JUMP_PAGE, page_off, (uint16_t)page_limit, 0)) {
                    updateChatJumpButton();
                    return;
                }
            } else {
                uint32_t next_lo = skip + count;
                if (next_lo > _jump_lo) {
                    _jump_lo = next_lo;
                } else {
                    uint32_t mid = _jump_lo + (_jump_hi - _jump_lo) / 2u;
                    if (mid + 1u > _jump_lo) _jump_lo = mid + 1u;
                }
                if (_jump_lo < _jump_hi && ++_jump_steps < 24) {
                    if (submitJumpSearchProbe()) {
                        updateChatJumpButton();
                        return;
                    }
                }
            }
        }
        jumpToBottomOrLoad(total_now);
        updateChatJumpButton();
        return;
    }

    /* INITIAL / REFRESH / STALE_RELOAD / JUMP_PAGE — чистая перерисовка страницы из store */
    uint32_t last_read_at_open = _chat_last_read_seq;
    _chat_window.clearMessages();
    _chat_window.loadMessages(_page_buf, (int)count);

    for (int i = 0; i < kMaxPendingSends; i++) {
        PendingSend &ps = _pending_sends[i];
        if (!ps.used || ps.store_notified || !mc_chat_key_equal(&ps.chat, &_chat_key)) continue;
        mc_message_view_t tmp{};
        tmp.chat_key = ps.chat;
        tmp.timestamp = ps.timestamp;
        tmp.seq = 0;
        tmp.is_outgoing = 1;
        tmp.status = ps.timed_out ? MC_MSG_STATUS_FAILED : MC_MSG_STATUS_PENDING;
        snprintf(tmp.text, sizeof(tmp.text), "%s", ps.text);
        _chat_window.addBubble(&tmp);
    }

    _chat_total_stored = total;
    _chat_generation = meta.generation;
    _chat_loaded_count = count;
    _chat_first_idx = skip;
    _chat_last_idx = (count > 0) ? (skip + count - 1) : skip;

    if (purpose == CHAT_Q_JUMP_PAGE) {
        if (_jump_to_bottom || count == 0) {
            _chat_window.scrollToBottom(false);
        } else {
            uint32_t lt = (_jump_target_pos >= _chat_first_idx)
                          ? (_jump_target_pos - _chat_first_idx) : 0u;
            if (lt >= count) lt = count - 1;
            _chat_window.setUnreadMarkerAt((int)lt);
            _chat_window.scrollToUnreadMarker(false);
        }
    } else if (purpose == CHAT_Q_INITIAL) {
        int first_unread_pos = -1;
        if (last_read_at_open > 0) {
            for (int i = 0; i < (int)count; i++) {
                if (_page_buf[i].seq > last_read_at_open) { first_unread_pos = i; break; }
            }
        }
        if (first_unread_pos >= 0) {
            _chat_window.setUnreadMarkerAt(first_unread_pos);
            _chat_window.scrollToUnreadMarker(false);
        } else {
            _chat_window.scrollToBottom(false);
        }
    } else if (at_bottom) {
        _chat_window.scrollToBottom(false);
    } else if (_chat_window.getMessagesContainer()) {
        lv_obj_update_layout(_chat_window.getMessagesContainer());
        lv_obj_scroll_to_y(_chat_window.getMessagesContainer(), saved_scroll_y, LV_ANIM_OFF);
    }

    /* Освобождаем уже подтверждённые слоты отправок этого чата */
    for (int i = 0; i < kMaxPendingSends; i++) {
        if (_pending_sends[i].used && _pending_sends[i].store_notified) {
            _pending_sends[i].used = false;
        }
    }

    updateChatReadProgress();
    refreshChatUnreadBadgeCache();
    updateChatJumpButton();
}

void MeshCoreApp::checkPendingSendTimeouts(uint32_t now_ms_val)
{
    bool changed = false;
    for (int i = 0; i < kMaxPendingSends; i++) {
        PendingSend &ps = _pending_sends[i];
        if (!ps.used || ps.store_notified) continue;
        uint32_t age = (uint32_t)(now_ms_val - ps.start_ms);
        if (!ps.timed_out && age >= 15000u) {
            ps.timed_out = true; /* остаётся unconfirmed: рисуется явным FAILED placeholder */
            changed = true;
        } else if (ps.timed_out && age >= 60000u) {
            ps.used = false; /* снять устаревший placeholder при очередной сверке с диском */
            changed = true;
        }
    }
    if (changed && _chat_is_open) requestChatRefresh();
}

void MeshCoreApp::onChannelClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    lv_obj_t *obj = lv_event_get_target(e);
    int slot = (int)(intptr_t)lv_obj_get_user_data(obj); /* user_data хранит стабильный channel slot */

    if (app->_channels_delete_mode) {
        app->toggleChannelDeleteSelection(slot);
        return;
    }
    if (slot < 0 || slot >= MC_CLIENT_MAX_CHANNELS) return;

    ESP_LOGI(TAG, "Channel clicked: slot=%d", slot);
    app->openChatByKey(mc_chat_key_channel((uint8_t)slot));
}

void MeshCoreApp::onChannelLongPressed(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    lv_obj_t *obj = lv_event_get_target(e);
    int slot = (int)(intptr_t)lv_obj_get_user_data(obj);
    app->selectSingleChannelForDelete(slot);
}

void MeshCoreApp::onChannelDeleteCheckboxChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_channels_delete_mode) return;

    lv_obj_t *cb = lv_event_get_target(e);
    int slot = (int)(intptr_t)lv_obj_get_user_data(cb);
    app->toggleChannelDeleteSelection(slot);
}

void MeshCoreApp::onChannelsDeleteClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    app->applySelectedChannelsDeletion();
}

/* ---- ChatWindow callbacks ---- */

void MeshCoreApp::onChatSend(void *ctx, const char *text)
{
    MeshCoreApp *app = (MeshCoreApp *)ctx;
    if (!app || !app->_client || !app->_chat_is_open || !text || !*text) return;

    uint32_t req_id = 0;
    esp_err_t err;
    if (app->_chat_key.kind == MC_CHAT_CHANNEL) {
        err = mc_client_send_channel_message(app->_client, app->_chat_key.u.channel_slot, text, &req_id);
    } else {
        err = mc_client_send_contact_message(app->_client, app->_chat_key.u.contact, text, &req_id);
    }

    if (err != ESP_OK || req_id == 0) {
        ESP_LOGW(TAG, "Client send rejected at enqueue: err=0x%x", (unsigned)err);
        app->showToast("Send failed: cannot queue message", true);
        return;
    }

    int slot = -1;
    uint32_t oldest_ms = UINT32_MAX;
    for (int i = 0; i < kMaxPendingSends; i++) {
        if (!app->_pending_sends[i].used) { slot = i; break; }
        if (app->_pending_sends[i].start_ms < oldest_ms) {
            oldest_ms = app->_pending_sends[i].start_ms;
            slot = i;
        }
    }
    PendingSend &ps = app->_pending_sends[slot];
    memset(&ps, 0, sizeof(ps));
    ps.used = true;
    ps.request_id = req_id;
    ps.chat = app->_chat_key;
    ps.timestamp = app->uiUnixTime();
    ps.start_ms = app->nowMs();
    snprintf(ps.text, sizeof(ps.text), "%s", text);

    /* Один локальный временный пузырь с seq=0 и статусом PENDING; заменяется перерисовкой из store. */
    mc_message_view_t outmsg{};
    outmsg.chat_key = app->_chat_key;
    outmsg.timestamp = ps.timestamp;
    outmsg.seq = 0;
    outmsg.is_outgoing = 1;
    outmsg.status = MC_MSG_STATUS_PENDING;
    snprintf(outmsg.text, sizeof(outmsg.text), "%s", text);

    app->_chat_window.addBubble(&outmsg);
    app->_chat_window.scrollToBottom(true);
    app->_chat_window.clearInput();
    ESP_LOGI(TAG, "Client send queued: req=%lu (%s)", (unsigned long)req_id,
             app->_chat_key.kind == MC_CHAT_CHANNEL ? "channel" : "dm");
}

void MeshCoreApp::onChatBack(void *ctx)
{
    MeshCoreApp *app = (MeshCoreApp *)ctx;
    if (!app) return;
    if (app->_client && app->_chat_is_open && app->_current_screen == SCREEN_CHAT) {
        app->updateChatReadProgress();
    }
    app->destroyChatScreen();
    app->_current_screen = SCREEN_MAIN;
    /* Снимки — только RAM-копии (миллисекунды), поэтому синхронно и без лишних one-shot таймеров. */
    app->refreshContactsList();
    app->refreshChannelsList();
}

void MeshCoreApp::onChatClear(void *ctx)
{
    MeshCoreApp *app = (MeshCoreApp *)ctx;
    if (!app || !app->_client || !app->_chat_is_open) return;

    uint32_t req_id = 0;
    esp_err_t err = mc_client_clear_chat_history(app->_client, app->_chat_key, &req_id);
    if (err != ESP_OK || req_id == 0) {
        app->showToast("Clear chat failed to queue", true);
        return;
    }
    app->trackCommand(req_id, CMDK_CLEAR_CHAT);
    /* Очистка применится к _chat_key; экран обновится по RequestCompleted (генерация history изменится). */
}

void MeshCoreApp::onSaveSettingsClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);

    /* Save node name */
    const char *name = lv_textarea_get_text(app->_name_textarea);
    if (name && strlen(name) > 0) {
        uint32_t rn = 0;
        if (mc_client_set_identity_name(app->_client, name, &rn) == ESP_OK) app->trackCommand(rn, CMDK_ID_NAME);
        else app->showToast("Name change failed to queue", true);
    }

    /* Build new radio config */
    mc_lora_client_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    /* Frequency */
    const char *freq_str = lv_textarea_get_text(app->_freq_textarea);
    double freq_mhz = 868.731;
    if (freq_str) sscanf(freq_str, "%lf", &freq_mhz);
    cfg.frequency_hz = (uint32_t)(freq_mhz * 1e6);

    /* SF */
    cfg.spreading_factor = 7 + lv_dropdown_get_selected(app->_sf_dropdown);

    /* BW */
    cfg.bandwidth = lv_dropdown_get_selected(app->_bw_dropdown);

    /* CR */
    cfg.coding_rate = 1 + lv_dropdown_get_selected(app->_cr_dropdown);

    /* TX Power */
    const char *tp_str = lv_textarea_get_text(app->_txpower_textarea);
    int tp = 22;
    if (tp_str) sscanf(tp_str, "%d", &tp);
    cfg.tx_power = (int8_t)tp;

    /* Hash size (MeshCore v1.11+) */
    uint8_t hs = 1 + (uint8_t)lv_dropdown_get_selected(app->_hash_size_dropdown);
    if (hs < 1 || hs > 3) hs = 1;
    if (hs != app->_settings_view.hash_size) {
        uint32_t rh = 0;
        if (mc_client_set_hash_size(app->_client, hs, &rh) == ESP_OK) app->trackCommand(rh, CMDK_HASH);
        else app->showToast("Hash size save failed", true);
    }

    /* Chat font size (10-48) */
    int fs_sel = (int)lv_dropdown_get_selected(app->_chat_font_size_dropdown);
    int chat_font_size = 0;
    switch (fs_sel) {
        case 0: chat_font_size = 10; break;
        case 1: chat_font_size = 12; break;
        case 2: chat_font_size = 14; break;
        case 3: chat_font_size = 16; break;
        case 4: chat_font_size = 18; break;
        case 5: chat_font_size = 20; break;
        case 6: chat_font_size = 22; break;
        case 7: chat_font_size = 24; break;
        case 8: chat_font_size = 28; break;
        case 9: chat_font_size = 32; break;
        case 10: chat_font_size = 40; break;
        case 11: chat_font_size = 48; break;
        default: chat_font_size = 16; break;
    }
    {
        nvs_handle_t nvs_handle;
        esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
        if (err == ESP_OK) {
            err = nvs_set_i32(nvs_handle, MESHCORE_NVS_KEY_FONT_SIZE, chat_font_size);
            if (err == ESP_OK) {
                err = nvs_commit(nvs_handle);
            }
            nvs_close(nvs_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to save chat font size: %s", esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "Chat font size saved: %d px", chat_font_size);
            }
        }
    }

    /* List font size (10-24) */
    int lfs_sel = (int)lv_dropdown_get_selected(app->_list_font_size_dropdown);
    int list_font_size = 0;
    switch (lfs_sel) {
        case 0: list_font_size = 10; break;
        case 1: list_font_size = 12; break;
        case 2: list_font_size = 14; break;
        case 3: list_font_size = 16; break;
        case 4: list_font_size = 18; break;
        case 5: list_font_size = 20; break;
        case 6: list_font_size = 22; break;
        case 7: list_font_size = 24; break;
        default: list_font_size = 14; break;
    }
    {
        nvs_handle_t nvs_handle;
        esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
        if (err == ESP_OK) {
            err = nvs_set_i32(nvs_handle, MESHCORE_NVS_KEY_LIST_FONT_SIZE, list_font_size);
            if (err == ESP_OK) {
                err = nvs_commit(nvs_handle);
            }
            nvs_close(nvs_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to save list font size: %s", esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "List font size saved: %d px", list_font_size);
            }
        }
    }

    /* Preamble + sync word: keep defaults */
    cfg.preamble_length = 16;
    cfg.sync_word = 0x12;

    uint32_t rl = 0;
    esp_err_t lerr = mc_client_set_lora_config(app->_client, &cfg, &rl);
    if (lerr == ESP_OK && rl != 0) {
        app->trackCommand(rl, CMDK_LORA);
    } else {
        app->showToast("Invalid LoRa config (check freq/SF/BW/TX power)", true);
    }
    ESP_LOGI(TAG, "Settings saved: name=%s freq=%.3f SF%d BW%d CR%d TX%d",
             name, freq_mhz, cfg.spreading_factor, cfg.bandwidth,
             cfg.coding_rate, cfg.tx_power);

    /* Apply updated channel-list font size immediately to visible channels list. */
    app->refreshChannelsList();

    app->refreshStatus();
}

void MeshCoreApp::onSettingsTaFocused(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_settings_keyboard) return;
    lv_obj_t *ta = lv_event_get_target(e);
    lv_keyboard_set_textarea(app->_settings_keyboard, ta);
    lv_obj_clear_flag(app->_settings_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(app->_settings_keyboard);
}

void MeshCoreApp::onSettingsKbEvent(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_settings_keyboard) return;
    lv_obj_add_flag(app->_settings_keyboard, LV_OBJ_FLAG_HIDDEN);
}

void MeshCoreApp::onSendAdvertClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_client) return;
    uint32_t req_id = 0;
    if (mc_client_send_advert(app->_client, &req_id) == ESP_OK && req_id != 0) {
        app->trackCommand(req_id, CMDK_ADV);
        ESP_LOGI(TAG, "ADVERT requested via client: req=%lu", (unsigned long)req_id);
        app->showToast("Advert queued...", false);
    } else {
        app->showToast("Advert failed to queue", true);
    }
}

void MeshCoreApp::onPromiscToggled(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_client || !app->_promisc_sw) return;
    bool on = lv_obj_has_state(app->_promisc_sw, LV_STATE_CHECKED);
    uint32_t req_id = 0;
    if (mc_client_set_promisc(app->_client, on, &req_id) == ESP_OK) {
        app->trackCommand(req_id, CMDK_PROMISC);
    } else {
        app->showToast("Promisc toggle failed", true);
    }
    app->refreshStatus();
}

/* ================= Contact Settings dialog ================= */

void MeshCoreApp::showContactSettingsDialog(void)
{
    if (_client) mc_client_get_settings(_client, &_settings_view);
    /* Full-screen semi-transparent overlay */
    _contact_settings_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_contact_settings_overlay, _width, _height);
    lv_obj_set_pos(_contact_settings_overlay, 0, 0);
    lv_obj_set_style_bg_color(_contact_settings_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_contact_settings_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(_contact_settings_overlay, 0, 0);
    lv_obj_set_style_pad_all(_contact_settings_overlay, 0, 0);
    lv_obj_clear_flag(_contact_settings_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_contact_settings_overlay);

    int dlg_w = _width - 40;

    /* Dialog box */
    lv_obj_t *dlg = lv_obj_create(_contact_settings_overlay);
    lv_obj_set_size(dlg, dlg_w, 380);
    lv_obj_align(dlg, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    int cw = dlg_w - 32;   /* content width inside dialog */

    /* Title */
    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Contact Settings");
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    /* Auto-add label */
    lv_obj_t *aa_lbl = lv_label_create(dlg);
    lv_label_set_text(aa_lbl, "Auto-add contacts from Advert:");
    lv_obj_set_style_text_color(aa_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(aa_lbl, FONT_SMALL, 0);
    lv_obj_align(aa_lbl, LV_ALIGN_TOP_LEFT, 0, 38);

    /* Auto-add dropdown */
    _auto_add_dropdown = lv_dropdown_create(dlg);
    lv_dropdown_set_options(_auto_add_dropdown,
        "Disabled\n"
        "Add all contacts\n"
        "Add repeaters\n"
        "Add chat users");
    lv_dropdown_set_selected(_auto_add_dropdown,
        _settings_view.auto_add_mode);
    lv_obj_set_width(_auto_add_dropdown, cw);
    lv_obj_align(_auto_add_dropdown, LV_ALIGN_TOP_LEFT, 0, 62);
    lv_obj_set_style_bg_color(_auto_add_dropdown, COLOR_PRIMARY, 0);
    lv_obj_set_style_text_color(_auto_add_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_auto_add_dropdown, COLOR_ACCENT, 0);
    lv_obj_add_event_cb(_auto_add_dropdown, onAutoAddChanged,
                        LV_EVENT_VALUE_CHANGED, this);

    /* Contact list font size */
    lv_obj_t *font_lbl = lv_label_create(dlg);
    lv_label_set_text(font_lbl, "Contact List Font Size:");
    lv_obj_set_style_text_color(font_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(font_lbl, FONT_SMALL, 0);
    lv_obj_align(font_lbl, LV_ALIGN_TOP_LEFT, 0, 106);

    _contact_font_size_dropdown = lv_dropdown_create(dlg);
    lv_dropdown_set_options(_contact_font_size_dropdown,
        "10 px (smallest)\n"
        "12 px\n"
        "14 px (default)\n"
        "16 px\n"
        "18 px\n"
        "20 px\n"
        "22 px\n"
        "24 px (largest)");
    int cur_contact_lfs = FontManager::instance().getContactListFontSize();
    lv_dropdown_set_selected(_contact_font_size_dropdown,
                             (uint16_t)FontManager::instance().listFontSizeToDropdownIndex(cur_contact_lfs));
    lv_obj_set_width(_contact_font_size_dropdown, cw);
    lv_obj_align(_contact_font_size_dropdown, LV_ALIGN_TOP_LEFT, 0, 130);
    lv_obj_set_style_bg_color(_contact_font_size_dropdown, COLOR_PRIMARY, 0);
    lv_obj_set_style_text_color(_contact_font_size_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(_contact_font_size_dropdown, COLOR_ACCENT, 0);
    lv_obj_add_event_cb(_contact_font_size_dropdown, onContactFontSizeChanged,
                        LV_EVENT_VALUE_CHANGED, this);

    /* Divider */
    lv_obj_t *div = lv_obj_create(dlg);
    lv_obj_set_size(div, cw, 1);
    lv_obj_align(div, LV_ALIGN_TOP_LEFT, 0, 186);
    lv_obj_set_style_bg_color(div, COLOR_DIVIDER, 0);
    lv_obj_set_style_border_width(div, 0, 0);
    lv_obj_set_style_pad_all(div, 0, 0);

    /* Clear contacts button */
    lv_obj_t *clear_btn = lv_btn_create(dlg);
    lv_obj_set_size(clear_btn, cw, 44);
    lv_obj_align(clear_btn, LV_ALIGN_TOP_LEFT, 0, 196);
    lv_obj_set_style_bg_color(clear_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_radius(clear_btn, 8, 0);
    lv_obj_t *clear_lbl = lv_label_create(clear_btn);
    lv_label_set_text(clear_lbl, LV_SYMBOL_TRASH " Clear Contacts");
    lv_obj_set_style_text_color(clear_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(clear_lbl, FONT_NORMAL, 0);
    lv_obj_center(clear_lbl);
    lv_obj_add_event_cb(clear_btn, onClearContactsClicked, LV_EVENT_CLICKED, this);

    /* Close button */
    lv_obj_t *close_btn = lv_btn_create(dlg);
    lv_obj_set_size(close_btn, cw, 44);
    lv_obj_align(close_btn, LV_ALIGN_TOP_LEFT, 0, 252);
    lv_obj_set_style_bg_color(close_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(close_btn, 8, 0);
    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_set_style_text_color(close_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(close_lbl, FONT_NORMAL, 0);
    lv_obj_center(close_lbl);
    lv_obj_add_event_cb(close_btn, onContactSettingsClose, LV_EVENT_CLICKED, this);
}

void MeshCoreApp::onContactSettingsClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    if (app->_contact_settings_overlay) return;  /* prevent double-open */
    app->showContactSettingsDialog();
}

void MeshCoreApp::onClearContactsClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    uint32_t req_id = 0;
    if (app->_client && mc_client_clear_contacts(app->_client, &req_id) == ESP_OK) {
        app->trackCommand(req_id, CMDK_CLEAR_CONTACTS);
        app->_contacts_dirty = true;
    } else {
        app->showToast("Clear contacts failed to queue", true);
    }
    ESP_LOGI(TAG, "All contacts cleared by user");
}

void MeshCoreApp::onAutoAddChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_auto_add_dropdown) return;
    uint16_t sel = lv_dropdown_get_selected(app->_auto_add_dropdown);
    uint32_t req_id = 0;
    if (app->_client && mc_client_set_auto_add_mode(app->_client, (uint8_t)sel, &req_id) == ESP_OK) {
        app->trackCommand(req_id, CMDK_AUTO_ADD);
    } else {
        app->showToast("Auto-add save failed", true);
        if (app->_client) mc_client_get_settings(app->_client, &app->_settings_view);
        if (app->_auto_add_dropdown) lv_dropdown_set_selected(app->_auto_add_dropdown, app->_settings_view.auto_add_mode);
    }
}

void MeshCoreApp::onContactFontSizeChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_contact_font_size_dropdown) return;

    uint16_t sel = lv_dropdown_get_selected(app->_contact_font_size_dropdown);
    int size_px = FontManager::instance().listDropdownIndexToFontSize((int)sel);
    if (!FontManager::instance().saveContactListFontSize(size_px)) {
        ESP_LOGE(TAG, "Failed to save contact list font size: %d", size_px);
        return;
    }

    ESP_LOGI(TAG, "Contact list font size saved: %d px", size_px);
    if (app->_contacts_module) {
        app->_contacts_module->updateFontSize();
    }
}

void MeshCoreApp::onContactSettingsClose(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_contact_settings_overlay) return;
    lv_obj_del(app->_contact_settings_overlay);
    app->_contact_settings_overlay = nullptr;
    app->_auto_add_dropdown = nullptr;
    app->_contact_font_size_dropdown = nullptr;
}

/* ================= Callback from ContactsListModule ================= */

void MeshCoreApp::onContactClickedFromModule(int contactIndex)
{
    if (contactIndex < 0 || !_contacts_module) {
        return;
    }
    mc_contact_view_t cv{};
    if (!_contacts_module->getContactView(contactIndex, &cv)) {
        return;
    }
    ESP_LOGI(TAG, "Contact clicked from module: src_idx=%d name='%s'", contactIndex, cv.name);

    if (cv.type == MC_CONTACT_CHAT) {
        openChatByKey(mc_chat_key_dm(cv.id.pub_key));
    } else {
        _current_screen = SCREEN_STUB;
        buildStubScreen(&cv);
    }
}

void MeshCoreApp::buildStubScreen(const mc_contact_view_t *contact)
{
    const char *contact_name = (contact && contact->name[0]) ? contact->name : "Unknown";

    /* Скрываем табы */
    if (_tabview) lv_obj_add_flag(_tabview, LV_OBJ_FLAG_HIDDEN);

    /* Оверлей на весь экран */
    _stub_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_stub_overlay, _width, _height);
    lv_obj_set_pos(_stub_overlay, 0, 0);
    lv_obj_set_style_bg_color(_stub_overlay, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(_stub_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(_stub_overlay, 0, 0);
    lv_obj_set_style_pad_all(_stub_overlay, 0, 0);
    lv_obj_clear_flag(_stub_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_stub_overlay);

    /* Диалоговое окно */
    int dlg_w = _width - 40;
    lv_obj_t *dlg = lv_obj_create(_stub_overlay);
    lv_obj_set_size(dlg, dlg_w, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(dlg, _height - 120, 0);
    lv_obj_align(dlg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 20, 0);
    lv_obj_set_style_pad_row(dlg, 8, 0);
    lv_obj_set_style_pad_column(dlg, 8, 0);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dlg, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    /* Заголовок — имя контакта */
    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, contact_name);
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /* Иконка заглушки */
    lv_obj_t *icon = lv_label_create(dlg);
    lv_label_set_text(icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_color(icon, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_cyrillic_48, 0);

    /* Текст на английском */
    lv_obj_t *en_lbl = lv_label_create(dlg);
    lv_label_set_text(en_lbl, "This feature is not yet implemented.");
    lv_obj_set_style_text_color(en_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(en_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_align(en_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(en_lbl, dlg_w - 60);

    /* Текст на русском */
    lv_obj_t *ru_lbl = lv_label_create(dlg);
    lv_label_set_text(ru_lbl, "Данная функция пока не реализована в программе.");
    lv_obj_set_style_text_color(ru_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(ru_lbl, FONT_SMALL, 0);
    lv_obj_set_style_text_align(ru_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(ru_lbl, dlg_w - 60);

    /* Кнопка "Назад" */
    lv_obj_t *back_btn = lv_btn_create(dlg);
    lv_obj_set_size(back_btn, 120, 36);
    lv_obj_set_style_bg_color(back_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(back_btn, 8, 0);
    lv_obj_set_style_shadow_width(back_btn, 0, 0);
    lv_obj_add_event_cb(back_btn, onStubBackClicked, LV_EVENT_CLICKED, this);

    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT " Back");
    lv_obj_set_style_text_color(back_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(back_lbl, FONT_SMALL_UI, 0);
    lv_obj_center(back_lbl);
}

void MeshCoreApp::onStubBackClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;

    if (app->_stub_overlay) {
        lv_obj_del(app->_stub_overlay);
        app->_stub_overlay = nullptr;
    }
    app->_current_screen = SCREEN_MAIN;
    if (app->_tabview) lv_obj_clear_flag(app->_tabview, LV_OBJ_FLAG_HIDDEN);
}

void MeshCoreApp::onRefreshTimer(lv_timer_t *timer)
{
    MeshCoreApp *app = (MeshCoreApp *)timer->user_data;
    if (!app || !app->_client || app->_paused) return;

    /* Только RAM-снимки и dirty-флаги — никаких синхронных SD-запросов на LVGL потоке. */
    mc_client_get_status(app->_client, &app->_status_view);
    mc_client_get_summary(app->_client, &app->_summary_view);

    if (app->_current_screen == SCREEN_MAIN && app->_tabview) {
        uint32_t active_tab = lv_tabview_get_tab_act(app->_tabview);
        if (active_tab == 0) {
            bool scrolling = app->_contacts_module && app->_contacts_module->isScrolling();
            if (app->_contacts_dirty && !scrolling) {
                app->refreshContactsList();
                app->_contacts_dirty = false;
            }
        } else if (active_tab == 1) {
            if (app->_channels_dirty && !app->_channels_delete_mode) {
                app->refreshChannelsList();
                app->_channels_dirty = false;
            }
        } else if (active_tab == 2) {
            app->refreshStatus();
        }
    } else if (app->_current_screen == SCREEN_CHAT && app->_chat_is_open) {
        app->updateChatReadProgress();
        app->refreshChatUnreadBadgeCache();
        app->updateChatJumpButton();
    }
}

/* ================= Add-channel dialog ================= */

void MeshCoreApp::showAddChannelDialog(void)
{
    /* Full-screen semi-transparent overlay */
    _add_ch_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_add_ch_overlay, _width, _height);
    lv_obj_set_pos(_add_ch_overlay, 0, 0);
    lv_obj_set_style_bg_color(_add_ch_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_add_ch_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(_add_ch_overlay, 0, 0);
    lv_obj_set_style_pad_all(_add_ch_overlay, 0, 0);
    lv_obj_clear_flag(_add_ch_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_add_ch_overlay);

    /* Dialog box */
    lv_obj_t *dlg = lv_obj_create(_add_ch_overlay);
    lv_obj_set_size(dlg, _width - 40, 220);
    lv_obj_align(dlg, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    /* Title */
    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Add Hashtag Channel");
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    /* Subtitle */
    lv_obj_t *sub = lv_label_create(dlg);
    lv_label_set_text(sub, "Enter hashtag, e.g.: #connections");
    lv_obj_set_style_text_color(sub, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub, FONT_SMALL, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 0, 28);

    /* Textarea */
    _add_ch_textarea = lv_textarea_create(dlg);
    lv_textarea_set_placeholder_text(_add_ch_textarea, "#connections");
    lv_textarea_set_one_line(_add_ch_textarea, true);
    lv_textarea_set_max_length(_add_ch_textarea, 31);
    lv_obj_set_width(_add_ch_textarea, lv_pct(100));
    lv_obj_set_style_bg_color(_add_ch_textarea, COLOR_PRIMARY, 0);
    lv_obj_set_style_bg_opa(_add_ch_textarea, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(_add_ch_textarea, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_add_ch_textarea, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_add_ch_textarea, COLOR_ACCENT, 0);
    lv_obj_set_style_border_width(_add_ch_textarea, 2, LV_STATE_FOCUSED);
    styleTextareaCursor(_add_ch_textarea);
    lv_obj_align(_add_ch_textarea, LV_ALIGN_TOP_LEFT, 0, 58);
    lv_obj_add_event_cb(_add_ch_textarea, onAddChannelTaFocused,
                        LV_EVENT_FOCUSED, this);

    /* Buttons row */
    lv_obj_t *btn_cancel = lv_btn_create(dlg);
    lv_obj_set_size(btn_cancel, (_width - 72) / 2, 36);
    lv_obj_align(btn_cancel, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(btn_cancel, COLOR_PRIMARY, 0);
    lv_obj_set_style_bg_opa(btn_cancel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn_cancel, 8, 0);
    lv_obj_t *cancel_lbl = lv_label_create(btn_cancel);
    lv_label_set_text(cancel_lbl, "Cancel");
    lv_obj_set_style_text_color(cancel_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(cancel_lbl, FONT_NORMAL, 0);
    lv_obj_center(cancel_lbl);
    lv_obj_add_event_cb(btn_cancel, onAddChannelCancelClicked,
                        LV_EVENT_CLICKED, this);

    lv_obj_t *btn_add = lv_btn_create(dlg);
    lv_obj_set_size(btn_add, (_width - 72) / 2, 36);
    lv_obj_align(btn_add, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(btn_add, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(btn_add, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn_add, 8, 0);
    lv_obj_t *add_l = lv_label_create(btn_add);
    lv_label_set_text(add_l, LV_SYMBOL_OK " Add");
    lv_obj_set_style_text_color(add_l, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(add_l, FONT_NORMAL, 0);
    lv_obj_center(add_l);
    lv_obj_add_event_cb(btn_add, onAddChannelBtnClicked, LV_EVENT_CLICKED, this);

    /* On-screen keyboard docked to bottom of overlay */
    _add_ch_keyboard = lv_keyboard_create(_add_ch_overlay);
    lv_obj_set_size(_add_ch_keyboard, _width, _height * 40 / 100);
    lv_obj_align(_add_ch_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    gboard_kb_apply(_add_ch_keyboard, FONT_KB_UI);
    lv_obj_set_style_bg_color(_add_ch_keyboard, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(_add_ch_keyboard, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(_add_ch_keyboard, lv_color_hex(0x2A3A5E),
                              LV_PART_ITEMS);
    lv_obj_set_style_text_color(_add_ch_keyboard, COLOR_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(_add_ch_keyboard, FONT_KB_UI, 0);
    lv_obj_set_style_text_font(_add_ch_keyboard, FONT_KB_UI, LV_PART_ITEMS);
    lv_obj_set_style_border_width(_add_ch_keyboard, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(_add_ch_keyboard, COLOR_PRIMARY,
                                  LV_PART_ITEMS);
    lv_obj_set_style_radius(_add_ch_keyboard, 6, LV_PART_ITEMS);
    lv_keyboard_set_textarea(_add_ch_keyboard, _add_ch_textarea);
    lv_obj_add_event_cb(_add_ch_keyboard, onAddChannelKbEvent,
                        LV_EVENT_READY, this);
    lv_obj_add_event_cb(_add_ch_keyboard, onAddChannelKbEvent,
                        LV_EVENT_CANCEL, this);
}

void MeshCoreApp::doAddHashtagChannel(void)
{
    if (!_add_ch_textarea || !_client) return;
    const char *text = lv_textarea_get_text(_add_ch_textarea);
    if (!text || text[0] == '\0') return;

    char name[MC_CLIENT_MAX_NAME];
    if (text[0] == '#') snprintf(name, sizeof(name), "%s", text);
    else snprintf(name, sizeof(name), "#%s", text);

    int len = (int)strlen(name);
    while (len > 1 && (name[len - 1] == ' ' || name[len - 1] == '\n' || name[len - 1] == '\r')) {
        name[--len] = '\0';
    }

    uint8_t sha[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *)name, (size_t)len);
    mbedtls_sha256_finish(&ctx, sha);
    mbedtls_sha256_free(&ctx);
    uint8_t psk[16];
    memcpy(psk, sha, 16);

    reloadChannelsSnapshot();
    for (int i = 0; i < _channels_view_count; i++) {
        if (strcmp(_channels_view[i].name, name) == 0) {
            ESP_LOGW(TAG, "Channel '%s' already exists in slot %u", name, (unsigned)_channels_view[i].slot);
            showToast("Channel already exists", false);
            if (_add_ch_overlay) { lv_obj_del(_add_ch_overlay); _add_ch_overlay = nullptr; }
            _add_ch_textarea = nullptr;
            _add_ch_keyboard = nullptr;
            return;
        }
    }

    /* Сервис выбирает наименьший свободный slot и возвращает его в RequestCompleted.slot.
     * Хеши фильтра LP сервис обновляет сам — UI sync_channel_hashes не вызывает. */
    uint32_t req_id = 0;
    esp_err_t err = mc_client_upsert_channel(_client, MC_CHANNEL_SLOT_AUTO, name, psk, 16, &req_id);
    if (err != ESP_OK || req_id == 0) {
        showToast("Channel add failed to queue (list full?)", true);
        return;
    }
    _pending_add_ch_req = req_id;
    trackCommand(req_id, CMDK_UPSERT_CH);
    showToast("Adding channel...", false);
}

void MeshCoreApp::onAddChannelHeaderBtn(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    /* Don't open a second dialog if one is already open */
    if (app->_add_ch_overlay) return;
    app->showAddChannelDialog();
}

void MeshCoreApp::onAddChannelBtnClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    app->doAddHashtagChannel();
}

void MeshCoreApp::onAddChannelCancelClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_add_ch_overlay) return;
    lv_obj_del(app->_add_ch_overlay);
    app->_add_ch_overlay = nullptr;
    app->_add_ch_textarea = nullptr;
    app->_add_ch_keyboard = nullptr;
}

void MeshCoreApp::onAddChannelTaFocused(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_add_ch_keyboard) return;
    lv_obj_t *ta = lv_event_get_target(e);
    lv_keyboard_set_textarea(app->_add_ch_keyboard, ta);
    lv_obj_move_foreground(app->_add_ch_keyboard);
}

void MeshCoreApp::onAddChannelKbEvent(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        /* Enter key = confirm add */
        app->doAddHashtagChannel();
    } else if (code == LV_EVENT_CANCEL) {
        /* Back key = close dialog */
        if (app->_add_ch_overlay) {
            lv_obj_del(app->_add_ch_overlay);
            app->_add_ch_overlay = nullptr;
            app->_add_ch_textarea = nullptr;
            app->_add_ch_keyboard = nullptr;
        }
    }
}

/* ================= Region Scope UI ================= */

static void append_dd_opt(char *buf, size_t size, const char *opt)
{
    size_t cur = strlen(buf);
    if (cur >= size - 2) return;
    snprintf(buf + cur, size - cur, "%s%s", cur > 0 ? "\n" : "", opt);
}

bool MeshCoreApp::findChannelViewBySlot(uint8_t slot, mc_channel_view_t *out)
{
    for (uint8_t i = 0; i < _channels_view_count; i++) {
        if (_channels_view[i].slot == slot) {
            if (out) *out = _channels_view[i];
            return true;
        }
    }
    return false;
}

void MeshCoreApp::buildChannelEffectiveText(uint8_t slot, char *buf, size_t size)
{
    if (!buf || size == 0) return;
    mc_channel_view_t chv{};
    bool have_ch = false;
    if (_client) {
        reloadChannelsSnapshot();
        mc_channel_view_t tmp{};
        for (uint8_t i = 0; i < _channels_view_count; i++) {
            if (_channels_view[i].slot == slot) { tmp = _channels_view[i]; have_ch = true; break; }
        }
        if (have_ch) chv = tmp;
    }
    const char *eff = "* (unscoped flood)";
    char eff_buf[MC_CLIENT_SCOPE_NAME_LEN + 24];
    eff_buf[0] = '\0';

    if (have_ch && chv.scope[0] == '*') {
        eff = "* (unscoped flood)";
    } else if (have_ch && chv.scope[0] == '#') {
        snprintf(eff_buf, sizeof(eff_buf), "Region %s", chv.scope + 1);
        eff = eff_buf;
    } else {
        const char *def = _settings_view.flood_scope_name;
        if (def && def[0] == '#') {
            snprintf(eff_buf, sizeof(eff_buf), "Region %s (default)", def + 1);
        } else {
            snprintf(eff_buf, sizeof(eff_buf), "* (unscoped, default)");
        }
        eff = eff_buf;
    }
    snprintf(buf, size, "Effective scope: %s\nRouting only; receiving is unaffected.", eff);
}

int MeshCoreApp::findKnownRegionIndex(const char *bare_name) const
{
    if (!bare_name) return -1;
    for (int i = 0; i < _regions_count; i++) {
        if (strcmp(_regions_cache[i], bare_name) == 0) return i;
    }
    return -1;
}

void MeshCoreApp::rebuildDefaultScopeDropdown(void)
{
    if (!_default_scope_dropdown) return;
    if (_client) {
        loadRegionsCache();
        mc_client_get_settings(_client, &_settings_view);
    }

    char opts[1200] = {0};
    append_dd_opt(opts, sizeof(opts), "* (unscoped)");
    for (int i = 0; i < _regions_count; i++) {
        const char *r = _regions_cache[i];
        if (r[0]) append_dd_opt(opts, sizeof(opts), r);
    }
    lv_dropdown_set_options(_default_scope_dropdown, opts);

    uint16_t sel = 0;
    const char *cur = _settings_view.flood_scope_name;
    if (cur && cur[0] == '#') {
        int idx = findKnownRegionIndex(cur + 1);
        if (idx >= 0) sel = (uint16_t)(idx + 1);
    }
    lv_dropdown_set_selected(_default_scope_dropdown, sel);
}

void MeshCoreApp::onDefaultScopeChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_client || !app->_default_scope_dropdown) return;

    uint16_t sel = lv_dropdown_get_selected(app->_default_scope_dropdown);
    uint32_t req_id = 0;
    esp_err_t err = ESP_FAIL;
    if (sel == 0) {
        err = mc_client_set_flood_scope(app->_client, "*", &req_id);
    } else if (sel - 1 < app->_regions_count) {
        err = mc_client_set_flood_scope(app->_client, app->_regions_cache[sel - 1], &req_id);
    }
    if (err == ESP_OK && req_id != 0) {
        app->trackCommand(req_id, CMDK_DEF_SCOPE);
    } else {
        app->showToast("Default scope change failed", true);
        app->rebuildDefaultScopeDropdown();
    }
}


void MeshCoreApp::showRegionManagerDialog(void)
{
    if (_region_mgr_overlay) {
        lv_obj_move_foreground(_region_mgr_overlay);
        return;
    }

    _region_mgr_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_region_mgr_overlay, _width, _height);
    lv_obj_set_pos(_region_mgr_overlay, 0, 0);
    lv_obj_set_style_bg_color(_region_mgr_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_region_mgr_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(_region_mgr_overlay, 0, 0);
    lv_obj_set_style_pad_all(_region_mgr_overlay, 0, 0);
    lv_obj_clear_flag(_region_mgr_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_region_mgr_overlay);

    const int dlg_w = _width - 40;
    const int dlg_h = 430;
    const int cw = dlg_w - 32;

    lv_obj_t *dlg = lv_obj_create(_region_mgr_overlay);
    lv_obj_set_size(dlg, dlg_w, dlg_h);
    lv_obj_align(dlg, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Region Management");
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *sub = lv_label_create(dlg);
    lv_label_set_text(sub, "Known region names for Region Scope:");
    lv_obj_set_style_text_color(sub, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub, FONT_SMALL, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 0, 30);

    _region_add_ta = lv_textarea_create(dlg);
    lv_textarea_set_placeholder_text(_region_add_ta, "region (e.g. rdu)");
    lv_textarea_set_one_line(_region_add_ta, true);
    lv_textarea_set_max_length(_region_add_ta, MC_CLIENT_SCOPE_NAME_LEN - 1);
    lv_obj_set_size(_region_add_ta, cw - 84, 40);
    lv_obj_align(_region_add_ta, LV_ALIGN_TOP_LEFT, 0, 60);
    lv_obj_set_style_bg_color(_region_add_ta, COLOR_PRIMARY, 0);
    lv_obj_set_style_bg_opa(_region_add_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(_region_add_ta, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_region_add_ta, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_region_add_ta, COLOR_ACCENT, 0);
    styleTextareaCursor(_region_add_ta);
    lv_obj_add_event_cb(_region_add_ta, onRegionAddTaFocused, LV_EVENT_FOCUSED, this);

    lv_obj_t *add_btn = lv_btn_create(dlg);
    lv_obj_set_size(add_btn, 72, 40);
    lv_obj_align(add_btn, LV_ALIGN_TOP_RIGHT, 0, 60);
    lv_obj_set_style_bg_color(add_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(add_btn, 8, 0);
    lv_obj_t *add_lbl = lv_label_create(add_btn);
    lv_label_set_text(add_lbl, "Add");
    lv_obj_set_style_text_font(add_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(add_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(add_lbl);
    lv_obj_add_event_cb(add_btn, onRegionAddClicked, LV_EVENT_CLICKED, this);

    _region_mgr_list = lv_obj_create(dlg);
    lv_obj_set_size(_region_mgr_list, cw, 252);
    lv_obj_align(_region_mgr_list, LV_ALIGN_TOP_LEFT, 0, 110);
    lv_obj_set_style_bg_opa(_region_mgr_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_region_mgr_list, 0, 0);
    lv_obj_set_style_pad_all(_region_mgr_list, 0, 0);
    lv_obj_set_style_pad_row(_region_mgr_list, 6, 0);
    lv_obj_set_flex_flow(_region_mgr_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(_region_mgr_list, LV_DIR_VER);

    lv_obj_t *close_btn = lv_btn_create(dlg);
    lv_obj_set_size(close_btn, cw, 40);
    lv_obj_align(close_btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(close_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(close_btn, 8, 0);
    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_set_style_text_font(close_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(close_lbl, COLOR_TEXT, 0);
    lv_obj_center(close_lbl);
    lv_obj_add_event_cb(close_btn, onRegionMgrClose, LV_EVENT_CLICKED, this);

    _region_mgr_kb = lv_keyboard_create(_region_mgr_overlay);
    lv_obj_set_size(_region_mgr_kb, _width, _height * 40 / 100);
    lv_obj_align(_region_mgr_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    gboard_kb_apply(_region_mgr_kb, FONT_KB_UI);
    lv_obj_set_style_bg_color(_region_mgr_kb, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(_region_mgr_kb, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(_region_mgr_kb, lv_color_hex(0x2A3A5E), LV_PART_ITEMS);
    lv_obj_set_style_text_color(_region_mgr_kb, COLOR_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(_region_mgr_kb, FONT_KB_UI, 0);
    lv_obj_set_style_text_font(_region_mgr_kb, FONT_KB_UI, LV_PART_ITEMS);
    lv_obj_set_style_border_width(_region_mgr_kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(_region_mgr_kb, COLOR_PRIMARY, LV_PART_ITEMS);
    lv_obj_set_style_radius(_region_mgr_kb, 6, LV_PART_ITEMS);
    lv_keyboard_set_textarea(_region_mgr_kb, _region_add_ta);
    lv_obj_add_flag(_region_mgr_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_region_mgr_kb, onRegionMgrKbEvent, LV_EVENT_READY, this);
    lv_obj_add_event_cb(_region_mgr_kb, onRegionMgrKbEvent, LV_EVENT_CANCEL, this);

    rebuildRegionManagerList();
}

void MeshCoreApp::closeRegionManagerDialog(void)
{
    if (_region_mgr_overlay) {
        lv_obj_del(_region_mgr_overlay);
        _region_mgr_overlay = nullptr;
    }
    _region_mgr_list = nullptr;
    _region_add_ta = nullptr;
    _region_mgr_kb = nullptr;
    rebuildDefaultScopeDropdown();
    if (_ch_scope_overlay) rebuildChannelScopeDropdown();
    refreshChatScopeLabel();
}

void MeshCoreApp::rebuildRegionManagerList(void)
{
    if (!_region_mgr_list) return;
    if (_client) loadRegionsCache();
    lv_obj_clean(_region_mgr_list);

    if (_regions_count == 0) {
        lv_obj_t *empty = lv_label_create(_region_mgr_list);
        lv_label_set_text(empty, "No custom regions yet");
        lv_obj_set_style_text_color(empty, COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(empty, FONT_SMALL, 0);
        return;
    }

    for (int i = 0; i < _regions_count; i++) {
        const char *name = _regions_cache[i];
        lv_obj_t *row = lv_obj_create(_region_mgr_list);
        lv_obj_set_size(row, lv_pct(100), 42);
        lv_obj_set_style_bg_color(row, COLOR_PRIMARY, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 6, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, name);
        lv_obj_set_style_text_color(lbl, COLOR_TEXT, 0);
        lv_obj_set_style_text_font(lbl, FONT_NORMAL, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 4, 0);

        lv_obj_t *del_btn = lv_btn_create(row);
        lv_obj_set_size(del_btn, 52, 30);
        lv_obj_align(del_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(del_btn, lv_color_hex(0xC0392B), 0);
        lv_obj_set_style_radius(del_btn, 6, 0);
        lv_obj_t *del_lbl = lv_label_create(del_btn);
        lv_label_set_text(del_lbl, LV_SYMBOL_TRASH);
        lv_obj_set_style_text_font(del_lbl, FONT_SMALL, 0);
        lv_obj_set_style_text_color(del_lbl, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(del_lbl);
        lv_obj_set_user_data(del_btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(del_btn, onRegionDeleteClicked, LV_EVENT_CLICKED, this);
    }
}

void MeshCoreApp::onManageRegionsClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (app) app->showRegionManagerDialog();
}

void MeshCoreApp::onRegionMgrClose(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (app) app->closeRegionManagerDialog();
}

void MeshCoreApp::onRegionAddClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_client || !app->_region_add_ta) return;

    const char *txt = lv_textarea_get_text(app->_region_add_ta);
    if (txt && txt[0]) {
        uint32_t req_id = 0;
        if (mc_client_add_region(app->_client, txt, &req_id) == ESP_OK && req_id != 0) {
            app->trackCommand(req_id, CMDK_ADD_REGION);
            app->_pending_region_add_req = req_id;
        } else {
            app->showToast("Region name rejected", true);
        }
    }
}

void MeshCoreApp::onRegionDeleteClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_client || !app->_region_mgr_list) return;

    lv_obj_t *del_btn = lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(del_btn);
    if (idx < 0 || idx >= app->_regions_count) return;

    /* Копируем имя до команды; список перестроится по серверной правде на RequestCompleted. */
    char bname[MC_CLIENT_REGION_SIZE] = {0};
    snprintf(bname, sizeof(bname), "%s", app->_regions_cache[idx]);

    if (app->_client) mc_client_get_settings(app->_client, &app->_settings_view);
    const char *def = app->_settings_view.flood_scope_name;
    if (def && def[0] == '#' && strcmp(bname, def + 1) == 0) {
        uint32_t rs = 0;
        if (mc_client_set_flood_scope(app->_client, "*", &rs) == ESP_OK) app->trackCommand(rs, CMDK_DEF_SCOPE);
    }

    uint32_t req_id = 0;
    if (mc_client_remove_region(app->_client, bname, &req_id) == ESP_OK && req_id != 0) {
        app->trackCommand(req_id, CMDK_REM_REGION);
    } else {
        app->showToast("Region remove failed", true);
    }
}

void MeshCoreApp::onRegionAddTaFocused(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_region_mgr_kb) return;
    lv_obj_t *ta = lv_event_get_target(e);
    lv_keyboard_set_textarea(app->_region_mgr_kb, ta);
    lv_obj_clear_flag(app->_region_mgr_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(app->_region_mgr_kb);
}

void MeshCoreApp::onRegionMgrKbEvent(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        if (app->_region_add_ta) {
            const char *txt = lv_textarea_get_text(app->_region_add_ta);
            if (txt && txt[0] && app->_client) {
                uint32_t req_id = 0;
                if (mc_client_add_region(app->_client, txt, &req_id) == ESP_OK && req_id != 0) {
                    app->trackCommand(req_id, CMDK_ADD_REGION);
                    app->_pending_region_add_req = req_id;
                } else {
                    app->showToast("Region name rejected", true);
                }
            }
        }
    } else if (code == LV_EVENT_CANCEL) {
        if (app->_region_mgr_kb) lv_obj_add_flag(app->_region_mgr_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

void MeshCoreApp::showChannelScopeDialog(uint8_t channel_slot)
{
    if (_ch_scope_overlay) return;

    if (_client) reloadChannelsSnapshot();
    mc_channel_view_t chv{};
    if (!findChannelViewBySlot(channel_slot, &chv)) return;
    const mc_channel_view_t *ch = &chv;

    _ch_scope_slot = channel_slot;
    _ch_scope_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_ch_scope_overlay, _width, _height);
    lv_obj_set_pos(_ch_scope_overlay, 0, 0);
    lv_obj_set_style_bg_color(_ch_scope_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_ch_scope_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(_ch_scope_overlay, 0, 0);
    lv_obj_set_style_pad_all(_ch_scope_overlay, 0, 0);
    lv_obj_clear_flag(_ch_scope_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_ch_scope_overlay);

    const int dlg_w = _width - 40;
    const int dlg_h = 320;
    const int cw = dlg_w - 32;

    lv_obj_t *dlg = lv_obj_create(_ch_scope_overlay);
    lv_obj_set_size(dlg, dlg_w, dlg_h);
    lv_obj_align(dlg, LV_ALIGN_TOP_MID, 0, 110);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Set Region Scope");
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *sub = lv_label_create(dlg);
    lv_label_set_text(sub, ch->name);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub, cw);
    lv_obj_set_style_text_color(sub, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub, FONT_SMALL, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 0, 32);

    _ch_scope_dropdown = lv_dropdown_create(dlg);
    lv_obj_set_width(_ch_scope_dropdown, cw);
    lv_obj_align(_ch_scope_dropdown, LV_ALIGN_TOP_LEFT, 0, 62);
    lv_obj_set_style_bg_color(_ch_scope_dropdown, COLOR_BG, 0);
    lv_obj_set_style_text_color(_ch_scope_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_ch_scope_dropdown, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_ch_scope_dropdown, COLOR_PRIMARY, 0);
    rebuildChannelScopeDropdown();
    lv_obj_add_event_cb(_ch_scope_dropdown, onChScopeDropdownChanged,
                        LV_EVENT_VALUE_CHANGED, this);

    _ch_scope_info_lbl = lv_label_create(dlg);
    lv_obj_set_width(_ch_scope_info_lbl, cw);
    lv_label_set_long_mode(_ch_scope_info_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(_ch_scope_info_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(_ch_scope_info_lbl, FONT_SMALL, 0);
    lv_obj_align(_ch_scope_info_lbl, LV_ALIGN_TOP_LEFT, 0, 114);

    lv_obj_t *mgr_btn = lv_btn_create(dlg);
    lv_obj_set_size(mgr_btn, (cw - 12) / 2, 40);
    lv_obj_align(mgr_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(mgr_btn, lv_color_hex(0x2471A3), 0);
    lv_obj_set_style_radius(mgr_btn, 8, 0);
    lv_obj_t *mgr_lbl = lv_label_create(mgr_btn);
    lv_label_set_text(mgr_lbl, "Manage...");
    lv_obj_set_style_text_font(mgr_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(mgr_lbl, COLOR_TEXT, 0);
    lv_obj_center(mgr_lbl);
    lv_obj_add_event_cb(mgr_btn, onChScopeManageRegions, LV_EVENT_CLICKED, this);

    lv_obj_t *done_btn = lv_btn_create(dlg);
    lv_obj_set_size(done_btn, (cw - 12) / 2, 40);
    lv_obj_align(done_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(done_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(done_btn, 8, 0);
    lv_obj_t *done_lbl = lv_label_create(done_btn);
    lv_label_set_text(done_lbl, LV_SYMBOL_OK " Done");
    lv_obj_set_style_text_font(done_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(done_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(done_lbl);
    lv_obj_add_event_cb(done_btn, onChScopeClose, LV_EVENT_CLICKED, this);
}

void MeshCoreApp::rebuildChannelScopeDropdown(void)
{
    if (!_ch_scope_dropdown) return;
    if (_client) {
        reloadChannelsSnapshot();
        loadRegionsCache();
    }

    mc_channel_view_t chv{};
    bool have_ch = findChannelViewBySlot(_ch_scope_slot, &chv);
    const mc_channel_view_t *ch = have_ch ? &chv : nullptr;

    char opts[1200] = {0};
    char def_opt[64];
    const char *def = _settings_view.flood_scope_name;
    snprintf(def_opt, sizeof(def_opt), "Default (%s)",
             (def && def[0] == '#') ? def + 1 : "*");
    append_dd_opt(opts, sizeof(opts), def_opt);
    append_dd_opt(opts, sizeof(opts), "* (unscoped)");

    int n = _regions_count;
    for (int i = 0; i < n; i++) {
        const char *r = _regions_cache[i];
        if (r && r[0]) append_dd_opt(opts, sizeof(opts), r);
    }

    uint16_t sel = 0;
    if (ch && ch->scope[0] == '*') {
        sel = 1;
    } else if (ch && ch->scope[0] == '#') {
        int r = findKnownRegionIndex(ch->scope + 1);
        if (r >= 0) {
            sel = (uint16_t)(r + 2);
        } else {
            append_dd_opt(opts, sizeof(opts), ch->scope + 1);
            sel = (uint16_t)(n + 2);
        }
    }
    lv_dropdown_set_options(_ch_scope_dropdown, opts);
    lv_dropdown_set_selected(_ch_scope_dropdown, sel);

    if (_ch_scope_info_lbl) {
        char info[128];
        buildChannelEffectiveText(_ch_scope_slot, info, sizeof(info));
        lv_label_set_text(_ch_scope_info_lbl, info);
    }
}

void MeshCoreApp::closeChannelScopeDialog(void)
{
    if (_region_mgr_overlay) closeRegionManagerDialog();
    if (_ch_scope_overlay) {
        lv_obj_del(_ch_scope_overlay);
        _ch_scope_overlay = nullptr;
    }
    _ch_scope_dropdown = nullptr;
    _ch_scope_info_lbl = nullptr;
    refreshChatScopeLabel();
    refreshChannelsList();
}

void MeshCoreApp::refreshChatScopeLabel(void)
{
    if (!_client || !_chat_is_open || _chat_key.kind != MC_CHAT_CHANNEL || !_chat_window.getRoot()) return;
    reloadChannelsSnapshot();

    mc_channel_view_t ch{};
    if (!findChannelViewBySlot(_chat_key.u.channel_slot, &ch)) return;

    char buf[80];
    if (ch.scope[0] == '*') {
        snprintf(buf, sizeof(buf), "Region: * (unscoped)");
    } else if (ch.scope[0] == '#') {
        snprintf(buf, sizeof(buf), "Region: %s", ch.scope + 1);
    } else {
        const char *def = _settings_view.flood_scope_name;
        if (def && def[0] == '#') {
            snprintf(buf, sizeof(buf), "Region: %s (default)", def + 1);
        } else {
            snprintf(buf, sizeof(buf), "Region: * (default)");
        }
    }
    _chat_window.setScopeLabel(buf);
}

static const uint32_t kRetentionPeriodsSec[] = {
    0,          /* All */
    3600,       /* 1 hour */
    21600,      /* 6 hours */
    43200,      /* 12 hours */
    86400,      /* 1 day */
    259200,     /* 3 days */
    604800,     /* 7 days */
    2592000,    /* 30 days */
};
constexpr int kRetentionPeriodCount = sizeof(kRetentionPeriodsSec) / sizeof(kRetentionPeriodsSec[0]);

void MeshCoreApp::showChannelSettingsDialog(uint8_t channel_slot)
{
    if (_ch_settings_overlay) return;
    if (_client) reloadChannelsSnapshot();
    mc_channel_view_t chv{};
    if (!findChannelViewBySlot(channel_slot, &chv)) return;
    const mc_channel_view_t *ch = &chv;

    _ch_settings_slot = channel_slot;
    _ch_settings_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_ch_settings_overlay, _width, _height);
    lv_obj_set_pos(_ch_settings_overlay, 0, 0);
    lv_obj_set_style_bg_color(_ch_settings_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_ch_settings_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_width(_ch_settings_overlay, 0, 0);
    lv_obj_set_style_pad_all(_ch_settings_overlay, 0, 0);
    lv_obj_clear_flag(_ch_settings_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(_ch_settings_overlay);

    const int dlg_w = _width - 40;
    const int dlg_h = 380;
    const int cw = dlg_w - 32;

    lv_obj_t *dlg = lv_obj_create(_ch_settings_overlay);
    lv_obj_set_size(dlg, dlg_w, dlg_h);
    lv_obj_align(dlg, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Channel settings");
    lv_obj_set_style_text_color(title, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *sub = lv_label_create(dlg);
    lv_label_set_text(sub, ch->name);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub, cw);
    lv_obj_set_style_text_color(sub, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub, FONT_SMALL, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 0, 32);

    lv_obj_t *ret_hdr = lv_label_create(dlg);
    lv_label_set_text(ret_hdr, "Message Retention");
    lv_obj_set_style_text_color(ret_hdr, COLOR_ACCENT, 0);
    lv_obj_set_style_text_font(ret_hdr, FONT_NORMAL, 0);
    lv_obj_align(ret_hdr, LV_ALIGN_TOP_LEFT, 0, 68);

    _ch_ret_dropdown = lv_dropdown_create(dlg);
    lv_obj_set_width(_ch_ret_dropdown, cw);
    lv_obj_align(_ch_ret_dropdown, LV_ALIGN_TOP_LEFT, 0, 104);
    lv_obj_set_style_bg_color(_ch_ret_dropdown, COLOR_BG, 0);
    lv_obj_set_style_text_color(_ch_ret_dropdown, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(_ch_ret_dropdown, FONT_NORMAL, 0);
    lv_obj_set_style_border_color(_ch_ret_dropdown, COLOR_PRIMARY, 0);
    lv_dropdown_set_options(_ch_ret_dropdown,
        "All\n1 hour\n6 hours\n12 hours\n1 day\n3 days\n7 days\n30 days");

    uint32_t cur_ret = ch->retention_sec;
    uint16_t sel = 0;
    for (int i = 0; i < kRetentionPeriodCount; i++) {
        if (kRetentionPeriodsSec[i] == cur_ret) { sel = (uint16_t)i; break; }
    }
    lv_dropdown_set_selected(_ch_ret_dropdown, sel);
    lv_obj_add_event_cb(_ch_ret_dropdown, onChRetentionChanged, LV_EVENT_VALUE_CHANGED, this);

    _ch_ret_info_lbl = lv_label_create(dlg);
    lv_obj_set_width(_ch_ret_info_lbl, cw);
    lv_label_set_long_mode(_ch_ret_info_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(_ch_ret_info_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(_ch_ret_info_lbl, &lv_font_montserrat_cyrillic_14, 0);
    lv_obj_align(_ch_ret_info_lbl, LV_ALIGN_TOP_LEFT, 0, 158);
    refreshChannelRetentionInfo();

    lv_obj_t *done_btn = lv_btn_create(dlg);
    lv_obj_set_size(done_btn, cw, 44);
    lv_obj_align(done_btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(done_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(done_btn, 8, 0);
    lv_obj_t *done_lbl = lv_label_create(done_btn);
    lv_label_set_text(done_lbl, LV_SYMBOL_OK " Done");
    lv_obj_set_style_text_font(done_lbl, FONT_NORMAL, 0);
    lv_obj_set_style_text_color(done_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(done_lbl);
    lv_obj_add_event_cb(done_btn, onChSettingsClose, LV_EVENT_CLICKED, this);
}

void MeshCoreApp::closeChannelSettingsDialog(void)
{
    if (_ch_settings_overlay) {
        lv_obj_del(_ch_settings_overlay);
        _ch_settings_overlay = nullptr;
    }
    _ch_ret_dropdown = nullptr;
    _ch_ret_info_lbl = nullptr;
}

void MeshCoreApp::refreshChannelRetentionInfo(void)
{
    if (!_ch_ret_dropdown || !_ch_ret_info_lbl) return;
    uint16_t sel = lv_dropdown_get_selected(_ch_ret_dropdown);
    char info[180];
    if (sel == 0) {
        snprintf(info, sizeof(info),
                 "All messages are kept (no automatic deletion).\n"
                 "Cleanup runs in background only while screen is on.");
    } else {
        char opt[32] = {0};
        lv_dropdown_get_selected_str(_ch_ret_dropdown, opt, sizeof(opt));
        snprintf(info, sizeof(info),
                 "Messages older than %s are deleted automatically.\n"
                 "Cleanup runs in background only while screen is on.",
                 opt);
    }
    lv_label_set_text(_ch_ret_info_lbl, info);
}

void MeshCoreApp::onChRetentionChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_ch_ret_dropdown) return;
    uint16_t sel = lv_dropdown_get_selected(app->_ch_ret_dropdown);
    if (sel >= kRetentionPeriodCount) sel = 0;
    uint32_t req_id = 0;
    if (app->_client && mc_client_set_channel_retention(app->_client, app->_ch_settings_slot,
                                                        kRetentionPeriodsSec[sel], &req_id) == ESP_OK) {
        app->trackCommand(req_id, CMDK_CH_RET);
    } else {
        app->showToast("Retention save failed", true);
    }
    app->refreshChannelRetentionInfo();
}

void MeshCoreApp::onChSettingsClose(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (app) app->closeChannelSettingsDialog();
}

void MeshCoreApp::onChScopeDropdownChanged(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_ch_scope_dropdown) return;

    uint16_t sel = lv_dropdown_get_selected(app->_ch_scope_dropdown);
    if (!app->_client) return;
    uint32_t req_id = 0;
    esp_err_t err = ESP_FAIL;
    if (sel == 0) {
        err = mc_client_set_channel_scope(app->_client, app->_ch_scope_slot, "", &req_id);
    } else if (sel == 1) {
        err = mc_client_set_channel_scope(app->_client, app->_ch_scope_slot, "*", &req_id);
    } else {
        char name[MC_CLIENT_SCOPE_NAME_LEN] = {0};
        lv_dropdown_get_selected_str(app->_ch_scope_dropdown, name, sizeof(name));
        err = mc_client_set_channel_scope(app->_client, app->_ch_scope_slot, name, &req_id);
    }
    if (err == ESP_OK && req_id != 0) {
        app->trackCommand(req_id, CMDK_CH_SCOPE);
    } else {
        app->showToast("Channel scope rejected", true);
        app->rebuildChannelScopeDropdown();
    }
}

void MeshCoreApp::onChScopeManageRegions(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (app) app->showRegionManagerDialog();
}

void MeshCoreApp::onChScopeClose(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (app) app->closeChannelScopeDialog();
}

void MeshCoreApp::showChannelMenu(void)
{
    if (!_client || !_chat_is_open || _chat_key.kind != MC_CHAT_CHANNEL) return;
    if (_ch_menu_overlay) {
        closeChannelMenu();
        return;
    }
    if (_ch_scope_overlay) return;

    reloadChannelsSnapshot();
    mc_channel_view_t chv{};
    bool have_ch = findChannelViewBySlot(_chat_key.u.channel_slot, &chv);
    const mc_channel_view_t *ch = have_ch ? &chv : nullptr;

    _ch_menu_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(_ch_menu_overlay, _width, _height);
    lv_obj_set_pos(_ch_menu_overlay, 0, 0);
    lv_obj_set_style_bg_color(_ch_menu_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_ch_menu_overlay, LV_OPA_40, 0);
    lv_obj_set_style_border_width(_ch_menu_overlay, 0, 0);
    lv_obj_set_style_pad_all(_ch_menu_overlay, 0, 0);
    lv_obj_clear_flag(_ch_menu_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_ch_menu_overlay, onChannelMenuDismiss, LV_EVENT_CLICKED, this);
    lv_obj_move_foreground(_ch_menu_overlay);

    const int dlg_w = 280;
    const int dlg_h = 214;
    const int cw = dlg_w - 32;

    lv_obj_t *dlg = lv_obj_create(_ch_menu_overlay);
    lv_obj_set_size(dlg, dlg_w, dlg_h);
    lv_obj_align(dlg, LV_ALIGN_TOP_RIGHT, -8, 66);
    lv_obj_set_style_bg_color(dlg, COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, COLOR_PRIMARY, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_set_style_radius(dlg, 12, 0);
    lv_obj_set_style_pad_all(dlg, 16, 0);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(dlg, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *title = lv_label_create(dlg);
    lv_label_set_text(title, "Channel menu");
    lv_obj_set_style_text_color(title, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_cyrillic_14, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    /* 1. Set region */
    lv_obj_t *region_btn = lv_btn_create(dlg);
    lv_obj_set_size(region_btn, cw, 48);
    lv_obj_align(region_btn, LV_ALIGN_TOP_LEFT, 0, 28);
    lv_obj_set_style_bg_color(region_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(region_btn, 8, 0);
    lv_obj_set_style_pad_all(region_btn, 0, 0);
    lv_obj_t *region_lbl = lv_label_create(region_btn);
    lv_label_set_text(region_lbl, "Set region");
    lv_obj_set_style_text_color(region_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(region_lbl, &lv_font_montserrat_cyrillic_16, 0);
    lv_obj_align(region_lbl, LV_ALIGN_LEFT_MID, 14, 0);

    char scope_short[MC_CLIENT_SCOPE_NAME_LEN] = "default";
    if (ch && ch->scope[0] == '*') {
        snprintf(scope_short, sizeof(scope_short), "*");
    } else if (ch && ch->scope[0] == '#') {
        snprintf(scope_short, sizeof(scope_short), "%s", ch->scope + 1);
    }
    lv_obj_t *val_lbl = lv_label_create(region_btn);
    lv_label_set_text(val_lbl, scope_short);
    lv_label_set_long_mode(val_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(val_lbl, cw - 130);
    lv_obj_set_style_text_color(val_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(val_lbl, &lv_font_montserrat_cyrillic_14, 0);
    lv_obj_align(val_lbl, LV_ALIGN_RIGHT_MID, -12, 0);

    lv_obj_set_user_data(region_btn, (void *)(intptr_t)1);
    lv_obj_add_event_cb(region_btn, onChannelMenuItemClicked, LV_EVENT_CLICKED, this);

    /* 2. Channel settings (stub for future settings) */
    lv_obj_t *settings_btn = lv_btn_create(dlg);
    lv_obj_set_size(settings_btn, cw, 48);
    lv_obj_align(settings_btn, LV_ALIGN_TOP_LEFT, 0, 84);
    lv_obj_set_style_bg_color(settings_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(settings_btn, 8, 0);
    lv_obj_set_style_pad_all(settings_btn, 0, 0);
    lv_obj_t *settings_lbl = lv_label_create(settings_btn);
    lv_label_set_text(settings_lbl, "Channel settings");
    lv_obj_set_style_text_color(settings_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(settings_lbl, &lv_font_montserrat_cyrillic_16, 0);
    lv_obj_align(settings_lbl, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_set_user_data(settings_btn, (void *)(intptr_t)2);
    lv_obj_add_event_cb(settings_btn, onChannelMenuItemClicked, LV_EVENT_CLICKED, this);

    /* 3. Clear chat (clears messages of this channel) */
    lv_obj_t *clear_btn = lv_btn_create(dlg);
    lv_obj_set_size(clear_btn, cw, 48);
    lv_obj_align(clear_btn, LV_ALIGN_TOP_LEFT, 0, 140);
    lv_obj_set_style_bg_color(clear_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_radius(clear_btn, 8, 0);
    lv_obj_set_style_pad_all(clear_btn, 0, 0);
    lv_obj_t *clear_lbl = lv_label_create(clear_btn);
    lv_label_set_text(clear_lbl, "Clear chat");
    lv_obj_set_style_text_color(clear_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(clear_lbl, &lv_font_montserrat_cyrillic_16, 0);
    lv_obj_align(clear_lbl, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_set_user_data(clear_btn, (void *)(intptr_t)3);
    lv_obj_add_event_cb(clear_btn, onChannelMenuItemClicked, LV_EVENT_CLICKED, this);
}

void MeshCoreApp::closeChannelMenu(void)
{
    _ch_menu_pending_action = 0;
    if (_ch_menu_overlay) {
        lv_obj_del(_ch_menu_overlay);
        _ch_menu_overlay = nullptr;
    }
}

void MeshCoreApp::onChatMenuClicked(void *ctx)
{
    MeshCoreApp *app = (MeshCoreApp *)ctx;
    if (app) app->showChannelMenu();
}

void MeshCoreApp::onChannelMenuItemClicked(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_ch_menu_overlay) return;

    int action = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    app->_ch_menu_pending_action = action;
    if (app->_menu_deferred_timer) { lv_timer_del(app->_menu_deferred_timer); app->_menu_deferred_timer = nullptr; }
    lv_timer_t *t = lv_timer_create(onChannelMenuActionDeferred, 1, app);
    if (t) {
        lv_timer_set_repeat_count(t, 1);
        app->_menu_deferred_timer = t;
    }
}

void MeshCoreApp::onChannelMenuDismiss(lv_event_t *e)
{
    MeshCoreApp *app = (MeshCoreApp *)lv_event_get_user_data(e);
    if (!app || !app->_ch_menu_overlay) return;

    app->_ch_menu_pending_action = 0;
    if (app->_menu_deferred_timer) { lv_timer_del(app->_menu_deferred_timer); app->_menu_deferred_timer = nullptr; }
    lv_timer_t *t = lv_timer_create(onChannelMenuActionDeferred, 1, app);
    if (t) {
        lv_timer_set_repeat_count(t, 1);
        app->_menu_deferred_timer = t;
    }
}

void MeshCoreApp::onChannelMenuActionDeferred(lv_timer_t *timer)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(timer ? timer->user_data : nullptr);
    if (!app) return;
    app->_menu_deferred_timer = nullptr;

    int action = app->_ch_menu_pending_action;
    app->_ch_menu_pending_action = 0;
    app->closeChannelMenu();

    if (action == 1) {
        if (app->_chat_is_open && app->_chat_key.kind == MC_CHAT_CHANNEL) {
            app->showChannelScopeDialog(app->_chat_key.u.channel_slot);
        }
    } else if (action == 2) {
        if (app->_chat_is_open && app->_chat_key.kind == MC_CHAT_CHANNEL) {
            app->showChannelSettingsDialog(app->_chat_key.u.channel_slot);
        }
    } else if (action == 3) {
        if (app->_chat_is_open && app->_chat_key.kind == MC_CHAT_CHANNEL) {
            onChatClear(app);
        }
    }
}

/* ================= Клиентский мост: снимки, команды, toast и event pump ================= */

void MeshCoreApp::refreshCachedSnapshots(void)
{
    if (!_client) return;
    mc_client_get_identity(_client, &_identity_view);
    mc_client_get_settings(_client, &_settings_view);
    mc_client_get_status(_client, &_status_view);
    mc_client_get_summary(_client, &_summary_view);
}

void MeshCoreApp::reloadChannelsSnapshot(void)
{
    if (!_client) { _channels_view_count = 0; return; }
    uint8_t cnt = 0;
    if (mc_client_get_channels(_client, _channels_view, MC_CLIENT_MAX_CHANNELS, &cnt) == ESP_OK) {
        _channels_view_count = (cnt < MC_CLIENT_MAX_CHANNELS) ? cnt : (uint8_t)MC_CLIENT_MAX_CHANNELS;
    }
    mc_client_get_settings(_client, &_settings_view);
}

void MeshCoreApp::loadRegionsCache(void)
{
    _regions_count = 0;
    if (!_client) return;
    char tmp[MC_CLIENT_MAX_KNOWN_REGIONS][MC_CLIENT_REGION_SIZE];
    uint8_t total = 0;
    if (mc_client_get_regions(_client, tmp, MC_CLIENT_MAX_KNOWN_REGIONS, &total) != ESP_OK) return;
    uint8_t n = (total < MC_CLIENT_MAX_KNOWN_REGIONS) ? total : (uint8_t)MC_CLIENT_MAX_KNOWN_REGIONS;
    for (uint8_t i = 0; i < n; i++) {
        memcpy(_regions_cache[i], tmp[i], MC_CLIENT_REGION_SIZE);
        _regions_cache[i][MC_CLIENT_REGION_SIZE - 1] = '\0';
    }
    _regions_count = n;
}

void MeshCoreApp::syncLoraWidgetsFromCache(void)
{
    if (_client) mc_client_get_settings(_client, &_settings_view);
    const mc_lora_client_cfg_t &lc = _settings_view.lora;
    if (_freq_textarea) {
        char fb[16];
        snprintf(fb, sizeof(fb), "%.3f", lc.frequency_hz / 1e6);
        lv_textarea_set_text(_freq_textarea, fb);
    }
    if (_sf_dropdown) {
        int v = (int)lc.spreading_factor - 7;
        lv_dropdown_set_selected(_sf_dropdown, (uint16_t)(v < 0 ? 0 : (v > 5 ? 5 : v)));
    }
    if (_bw_dropdown) lv_dropdown_set_selected(_bw_dropdown, (lc.bandwidth <= 9) ? lc.bandwidth : 8);
    if (_cr_dropdown) {
        int v = (int)lc.coding_rate - 1;
        lv_dropdown_set_selected(_cr_dropdown, (uint16_t)(v < 0 ? 0 : (v > 3 ? 3 : v)));
    }
    if (_txpower_textarea) {
        char tb[8];
        snprintf(tb, sizeof(tb), "%d", (int)lc.tx_power);
        lv_textarea_set_text(_txpower_textarea, tb);
    }
    if (_hash_size_dropdown) {
        uint8_t hs = (_settings_view.hash_size >= 1 && _settings_view.hash_size <= 3) ? _settings_view.hash_size : 1;
        lv_dropdown_set_selected(_hash_size_dropdown, (uint16_t)(hs - 1));
    }
}

void MeshCoreApp::refreshRegionsUiAfterChange(void)
{
    if (_client) mc_client_get_settings(_client, &_settings_view);
    loadRegionsCache();
    rebuildDefaultScopeDropdown();
    if (_region_mgr_overlay) rebuildRegionManagerList();
    if (_ch_scope_overlay) rebuildChannelScopeDropdown();
    refreshChatScopeLabel();
    _channels_dirty = true;
    if (_channels_list && _tabview && lv_tabview_get_tab_act(_tabview) == 1) refreshChannelsList();
}

void MeshCoreApp::trackCommand(uint32_t req_id, uint8_t kind)
{
    if (req_id == 0 || kind == CMDK_NONE) return;
    int free_idx = -1;
    for (int i = 0; i < 48; i++) {
        if (_cmd_track[i].req_id == req_id) { free_idx = i; break; }
        if (_cmd_track[i].req_id == 0 && free_idx < 0) free_idx = i;
    }
    if (free_idx < 0) {
        free_idx = (int)(_cmd_track_rr % 48);
        _cmd_track_rr++;
    }
    _cmd_track[free_idx].req_id = req_id;
    _cmd_track[free_idx].kind = kind;
}

uint8_t MeshCoreApp::takeCommandKind(uint32_t req_id)
{
    for (int i = 0; i < 48; i++) {
        if (_cmd_track[i].req_id == req_id && req_id != 0) {
            uint8_t k = _cmd_track[i].kind;
            _cmd_track[i].req_id = 0;
            _cmd_track[i].kind = CMDK_NONE;
            return k;
        }
    }
    return CMDK_NONE;
}

void MeshCoreApp::showToast(const char *text, bool is_error)
{
    if (!text || !*text || _paused || !lv_scr_act()) return;

    if (_toast_timer) { lv_timer_del(_toast_timer); _toast_timer = nullptr; }
    if (_toast_label) { lv_obj_del(_toast_label); _toast_label = nullptr; }

    lv_obj_t *lbl = lv_label_create(lv_scr_act());
    lv_label_set_text(lbl, text);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, _width - 48);
    lv_obj_set_style_bg_color(lbl, is_error ? lv_color_hex(0xB03030) : lv_color_hex(0x245A8D), 0);
    lv_obj_set_style_bg_opa(lbl, LV_OPA_90, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, FONT_SMALL, 0);
    lv_obj_set_style_pad_all(lbl, 10, 0);
    lv_obj_set_style_radius(lbl, 8, 0);
    lv_obj_set_style_border_width(lbl, 0, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_move_foreground(lbl);

    _toast_label = lbl;
    _toast_timer = lv_timer_create(onToastTimer, 3000, this);
    if (_toast_timer) lv_timer_set_repeat_count(_toast_timer, 1);
}

void MeshCoreApp::onToastTimer(lv_timer_t *timer)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(timer ? timer->user_data : nullptr);
    if (!app) return;
    app->_toast_timer = nullptr; /* LVGL сам удалит one-shot таймер после возврата */
    if (app->_toast_label) {
        lv_obj_del(app->_toast_label);
        app->_toast_label = nullptr;
    }
}

void MeshCoreApp::handleRequestCompleted(const mc_event_t &ev)
{
    const auto &rc = ev.u.request_completed;
    uint8_t kind = takeCommandKind(rc.request_id);
    if (kind == CMDK_NONE) return; /* неотслеживаемая команда (например TX message — их ведёт pending-таблица) */

    bool ok = (rc.code == (int32_t)MC_CLIENT_OK);
    char msg[128];

    switch (kind) {
    case CMDK_ADV:
        showToast(ok ? "Advert sent (radio OK)" : "Advert radio TX failed", !ok);
        break;
    case CMDK_LORA:
        mc_client_get_settings(_client, &_settings_view);
        if (!ok) {
            snprintf(msg, sizeof(msg), "LoRa reconfig failed — kept previous (code=%ld)", (long)rc.code);
            showToast(msg, true);
            syncLoraWidgetsFromCache();
        } else {
            syncLoraWidgetsFromCache();
            showToast("LoRa settings applied", false);
        }
        refreshStatus();
        break;
    case CMDK_HASH:
        mc_client_get_settings(_client, &_settings_view);
        if (!ok) {
            showToast("Hash size save failed", true);
            syncLoraWidgetsFromCache();
        }
        break;
    case CMDK_ID_NAME:
        mc_client_get_identity(_client, &_identity_view);
        if (!ok) showToast("Identity name save failed", true);
        else if (_name_textarea) lv_textarea_set_text(_name_textarea, _identity_view.name);
        refreshStatus();
        break;
    case CMDK_PROMISC:
        if (!ok) showToast("Promisc toggle failed", true);
        if (_promisc_sw) {
            if (mc_client_get_settings(_client, &_settings_view) == ESP_OK) {
                if (_settings_view.promisc) lv_obj_add_state(_promisc_sw, LV_STATE_CHECKED);
                else lv_obj_clear_state(_promisc_sw, LV_STATE_CHECKED);
            }
        }
        refreshStatus();
        break;
    case CMDK_DEF_SCOPE:
        if (!ok) showToast("Default scope change failed — reverted", true);
        refreshRegionsUiAfterChange();
        refreshStatus();
        break;
    case CMDK_ADD_REGION:
        if (rc.request_id == _pending_region_add_req) {
            _pending_region_add_req = 0;
            if (ok && _region_add_ta) lv_textarea_set_text(_region_add_ta, "");
        }
        if (!ok) showToast("Region name rejected or list full", true);
        refreshRegionsUiAfterChange();
        break;
    case CMDK_REM_REGION:
        if (!ok) showToast("Region remove failed", true);
        refreshRegionsUiAfterChange();
        break;
    case CMDK_CH_SCOPE:
        if (!ok) showToast("Channel scope rejected — reverted", true);
        if (_ch_scope_overlay) rebuildChannelScopeDropdown();
        refreshChatScopeLabel();
        _channels_dirty = true;
        break;
    case CMDK_CH_RET: {
        if (!ok) showToast("Retention save failed — reverted", true);
        reloadChannelsSnapshot();
        mc_channel_view_t cv{};
        if (findChannelViewBySlot(_ch_settings_slot, &cv) && _ch_ret_dropdown) {
            uint16_t sel = 0;
            for (int i = 0; i < kRetentionPeriodCount; i++) {
                if (kRetentionPeriodsSec[i] == cv.retention_sec) { sel = (uint16_t)i; break; }
            }
            lv_dropdown_set_selected(_ch_ret_dropdown, sel);
            refreshChannelRetentionInfo();
        }
        break;
    }
    case CMDK_UPSERT_CH:
        reloadChannelsSnapshot();
        if (ok && rc.has_slot) {
            if (rc.request_id == _pending_add_ch_req) _pending_add_ch_req = 0;
            snprintf(msg, sizeof(msg), "Channel added in slot %u", (unsigned)rc.slot);
            showToast(msg, false);
            ESP_LOGI(TAG, "Channel upsert OK, assigned slot=%u", (unsigned)rc.slot);
            if (_add_ch_overlay) { lv_obj_del(_add_ch_overlay); _add_ch_overlay = nullptr; }
            _add_ch_textarea = nullptr;
            _add_ch_keyboard = nullptr;
            refreshChannelsList();
        } else if (!ok) {
            showToast("Add channel failed (no free slot?)", true);
        }
        break;
    case CMDK_REMOVE_CH:
        if (!ok) showToast("Channel remove failed", true);
        reloadChannelsSnapshot();
        if (_channels_list) refreshChannelsList();
        break;
    case CMDK_CLEAR_CONTACTS:
        if (!ok) showToast("Clear contacts failed", true);
        _contacts_dirty = true;
        if (_current_screen == SCREEN_MAIN) refreshContactsList();
        refreshStatus();
        break;
    case CMDK_CLEAR_CHAT:
        if (!ok) showToast("Clear chat failed", true);
        else if (_chat_is_open && _current_screen == SCREEN_CHAT) requestChatRefresh();
        _contacts_dirty = true;
        _channels_dirty = true;
        break;
    default:
        if (!ok) showToast("Command failed", true);
        break;
    }
}

void MeshCoreApp::processClientEvents(void)
{
    if (!_client || _paused) return;

    for (int n = 0; n < 32; n++) {
        mc_event_t ev;
        if (!mc_client_poll_event(_client, &ev, 0)) break;

        switch (ev.hdr.type) {
        case MC_EV_RESYNC_REQUIRED:
            refreshCachedSnapshots();
            reloadChannelsSnapshot();
            loadRegionsCache();
            refreshContactsList();
            refreshChannelsList();
            refreshStatus();
            if (_chat_is_open && _current_screen == SCREEN_CHAT && !_chat_query_in_flight) {
                _chat_refresh_pending = false;
                startChatQuery(CHAT_Q_REFRESH, 0, MC_CLIENT_MAX_PAGE_SIZE, 0);
            }
            break;
        case MC_EV_CONTACTS_CHANGED:
            _contacts_dirty = true;
            _summary_dirty = true;
            break;
        case MC_EV_CHANNELS_CHANGED:
            _channels_dirty = true;
            _summary_dirty = true;
            break;
        case MC_EV_SUMMARY_CHANGED:
            _summary_dirty = true;
            _channels_dirty = true;
            break;
        case MC_EV_MESSAGE_STORED:
            if (ev.u.message_stored.request_id != 0) {
                for (int i = 0; i < kMaxPendingSends; i++) {
                    PendingSend &ps = _pending_sends[i];
                    if (ps.used && ps.request_id == ev.u.message_stored.request_id &&
                        mc_chat_key_equal(&ps.chat, &ev.u.message_stored.chat_key)) {
                        ps.store_notified = true;
                        ps.timed_out = false;
                    }
                }
            } else {
                _contacts_dirty = true;
            }
            if (_chat_is_open && _current_screen == SCREEN_CHAT &&
                mc_chat_key_equal(&ev.u.message_stored.chat_key, &_chat_key)) {
                requestChatRefresh();
            }
            _summary_dirty = true;
            break;
        case MC_EV_MESSAGE_STATUS_CHANGED:
            if (ev.u.message_status.request_id != 0 &&
                _chat_is_open && _current_screen == SCREEN_CHAT &&
                mc_chat_key_equal(&ev.u.message_status.chat_key, &_chat_key)) {
                /* Статус уже сохранён в записи store — перерисовываем страницу, пузыри не дублируются */
                requestChatRefresh();
            }
            break;
        case MC_EV_MESSAGES_PAGE_READY:
            handleMessagesPageReady(ev.u.messages_page_ready.request_id);
            break;
        case MC_EV_REQUEST_COMPLETED:
            handleRequestCompleted(ev);
            break;
        default:
            break;
        }
    }
}

void MeshCoreApp::onClientPumpTimer(lv_timer_t *timer)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(timer ? timer->user_data : nullptr);
    if (!app || app->_paused || !app->_client) return;

    app->processClientEvents();
    app->checkPendingSendTimeouts(app->nowMs());

    /* Страховочный hard-timeout клиентского query (основной таймаут уже внутри mc_client_core). */
    if (app->_chat_query_in_flight &&
        (uint32_t)(app->nowMs() - app->_chat_q.start_ms) > 20000u) {
        mc_client_cancel_query(app->_client, app->_chat_q.req_id);
        app->_chat_q.active = false;
        app->_chat_q.req_id = 0;
        app->_chat_query_in_flight = false;
        app->_isLoadingMore = false;
        app->_chat_window.hideLoadingIndicator();
        app->showToast("Chat load timed out", true);
    }

    if (app->_chat_refresh_pending) {
        if (app->_chat_is_open && app->_current_screen == SCREEN_CHAT && !app->_chat_query_in_flight) {
            app->_chat_refresh_pending = false;
            app->startChatQuery(CHAT_Q_REFRESH, 0, MC_CLIENT_MAX_PAGE_SIZE, 0);
        } else if (!app->_chat_is_open || app->_current_screen != SCREEN_CHAT) {
            app->_chat_refresh_pending = false;
        }
    }

    if (app->_current_screen == SCREEN_MAIN && app->_tabview) {
        uint32_t active_tab = lv_tabview_get_tab_act(app->_tabview);
        if (active_tab == 0) {
            bool scrolling = app->_contacts_module && app->_contacts_module->isScrolling();
            if (app->_contacts_dirty && !scrolling &&
                lv_tick_elaps(app->_last_contacts_refresh_ms) >= 400) {
                app->refreshContactsList();
                app->_contacts_dirty = false;
                app->_last_contacts_refresh_ms = lv_tick_get();
            }
        } else if (active_tab == 1) {
            if (app->_channels_dirty && !app->_channels_delete_mode &&
                lv_tick_elaps(app->_last_channels_refresh_ms) >= 500) {
                app->refreshChannelsList();
                app->_channels_dirty = false;
                app->_last_channels_refresh_ms = lv_tick_get();
            }
        } else if (active_tab == 2) {
            if (app->_summary_dirty) {
                app->refreshStatus();
                app->_summary_dirty = false;
            }
        }
    }

    if (app->_current_screen == SCREEN_CHAT && app->_chat_is_open) {
        if (app->_summary_dirty || app->_contacts_dirty || app->_channels_dirty) {
            app->refreshChatUnreadBadgeCache();
        }
        app->updateChatJumpButton();
    }
}

/* ================= Резолвер имён hop для PathWindow (по снимку контактов) ================= */

void MeshCoreApp::resolvePathHopSnapshot(void)
{
    _app_contacts_count = 0;
    if (!_client || !_contacts_buf) return;
    uint16_t total = 0;
    if (mc_client_get_contacts(_client, nullptr, _contacts_buf, kUiMaxContacts, &total, nullptr) == ESP_OK) {
        _app_contacts_count = total < (uint16_t)kUiMaxContacts ? total : (uint16_t)kUiMaxContacts;
    }
}

bool MeshCoreApp::resolveHopNameCb(void *cb_ctx, const uint8_t *id_bytes, uint8_t hash_size,
                                   char *out_name, size_t out_size)
{
    MeshCoreApp *app = static_cast<MeshCoreApp *>(cb_ctx);
    return app ? app->resolveHopName(id_bytes, hash_size, out_name, out_size) : false;
}

bool MeshCoreApp::resolveHopName(const uint8_t *id_bytes, uint8_t hash_size,
                                 char *out_name, size_t out_size)
{
    if (!id_bytes || !out_name || out_size == 0 || hash_size == 0 || hash_size > MC_CLIENT_PUB_KEY_SIZE) {
        return false;
    }
    for (uint16_t i = 0; i < _app_contacts_count; i++) {
        const mc_contact_view_t *c = &_contacts_buf[i];
        if (memcmp(c->id.pub_key, id_bytes, hash_size) == 0) {
            snprintf(out_name, out_size, "%s", c->name);
            return true;
        }
    }
    return false;
}
