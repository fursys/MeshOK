#include "FontManager.h"

#include "esp_log.h"
#include "mc_fonts.h"
#include "nvs_flash.h"
#include "nvs.h"

namespace {

static const char *TAG = "FontManager";

static constexpr const char *MESHCORE_NVS_NAMESPACE = "meshcore";
static constexpr const char *MESHCORE_NVS_KEY_FONT_SIZE = "font_size";
static constexpr const char *MESHCORE_NVS_KEY_CONTACT_LIST_FONT_SIZE = "cont_font_sz";
static constexpr const char *MESHCORE_NVS_KEY_LIST_FONT_SIZE = "list_font_size";

static constexpr int FONT_SIZE_DEFAULT = 16;
static constexpr int LIST_FONT_SIZE_DEFAULT = 14;

} // namespace

FontManager &FontManager::instance()
{
    static FontManager manager;
    return manager;
}

const lv_font_t *FontManager::getTitleFont() const
{
    return &lv_font_montserrat_cyrillic_18;
}

const lv_font_t *FontManager::getChatNormalFont()
{
    return getFontBySize(getChatFontSize());
}

const lv_font_t *FontManager::getChatSmallFont()
{
    int size = getChatFontSize() - 2;
    if (size > 18) size = 18;
    if (size < 10) size = 10;
    return getFontBySize(size);
}

const lv_font_t *FontManager::getChatTinyFont()
{
    int size = getChatFontSize() - 4;
    if (size > 16) size = 16;
    if (size < 10) size = 10;
    return getFontBySize(size);
}

const lv_font_t *FontManager::getContactListNormalFont()
{
    return getFontBySize(getContactListFontSize());
}

const lv_font_t *FontManager::getContactListSmallFont()
{
    int size = getContactListFontSize() - 2;
    if (size < 10) size = 10;
    return getFontBySize(size);
}

const lv_font_t *FontManager::getListNormalFont()
{
    return getFontBySize(getListFontSize());
}

const lv_font_t *FontManager::getListSmallFont()
{
    int size = getListFontSize() - 2;
    if (size < 10) size = 10;
    return getFontBySize(size);
}

const lv_font_t *FontManager::getUiSmallFont() const
{
    return &lv_font_montserrat_cyrillic_14;
}

const lv_font_t *FontManager::getUiTinyFont() const
{
    return &lv_font_montserrat_cyrillic_12;
}

const lv_font_t *FontManager::getKeyboardFont() const
{
    return &lv_font_montserrat_cyrillic_24;
}

const lv_font_t *FontManager::getKeyboardSymbolFont() const
{
    return &lv_font_montserrat_cyrillic_24;
}

const lv_font_t *FontManager::getStarRegularFont() const
{
    return &lv_font_fa_regular_star_14;
}

const lv_font_t *FontManager::getStarSolidFont() const
{
    return &lv_font_fa_solid_star_14;
}

int FontManager::getChatFontSize()
{
    if (_cached_chat_font_size < 0) {
        _cached_chat_font_size = readFontSize(MESHCORE_NVS_KEY_FONT_SIZE, FONT_SIZE_DEFAULT, 10, 48);
    }
    return _cached_chat_font_size;
}

int FontManager::getContactListFontSize()
{
    if (_cached_contact_list_font_size < 0) {
        _cached_contact_list_font_size = readFontSize(MESHCORE_NVS_KEY_CONTACT_LIST_FONT_SIZE, getListFontSize(), 10, 24);
    }
    return _cached_contact_list_font_size;
}

int FontManager::getListFontSize()
{
    if (_cached_list_font_size < 0) {
        _cached_list_font_size = readFontSize(MESHCORE_NVS_KEY_LIST_FONT_SIZE, LIST_FONT_SIZE_DEFAULT, 10, 24);
    }
    return _cached_list_font_size;
}

bool FontManager::saveChatFontSize(int size_px)
{
    bool ok = writeFontSize(MESHCORE_NVS_KEY_FONT_SIZE, size_px, 10, 48);
    if (ok) _cached_chat_font_size = size_px;
    return ok;
}

bool FontManager::saveContactListFontSize(int size_px)
{
    bool ok = writeFontSize(MESHCORE_NVS_KEY_CONTACT_LIST_FONT_SIZE, size_px, 10, 24);
    if (ok) _cached_contact_list_font_size = size_px;
    return ok;
}

bool FontManager::saveListFontSize(int size_px)
{
    bool ok = writeFontSize(MESHCORE_NVS_KEY_LIST_FONT_SIZE, size_px, 10, 24);
    if (ok) {
        _cached_list_font_size = size_px;
        _cached_contact_list_font_size = -1;
    }
    return ok;
}

int FontManager::chatFontSizeToDropdownIndex(int size_px) const
{
    switch (size_px) {
        case 10: return 0;
        case 12: return 1;
        case 14: return 2;
        case 16: return 3;
        case 18: return 4;
        case 20: return 5;
        case 22: return 6;
        case 24: return 7;
        case 28: return 8;
        case 32: return 9;
        case 40: return 10;
        case 48: return 11;
        default: return 3;
    }
}

int FontManager::listFontSizeToDropdownIndex(int size_px) const
{
    switch (size_px) {
        case 10: return 0;
        case 12: return 1;
        case 14: return 2;
        case 16: return 3;
        case 18: return 4;
        case 20: return 5;
        case 22: return 6;
        case 24: return 7;
        default: return 2;
    }
}

int FontManager::chatDropdownIndexToFontSize(int dropdown_index) const
{
    switch (dropdown_index) {
        case 0: return 10;
        case 1: return 12;
        case 2: return 14;
        case 3: return 16;
        case 4: return 18;
        case 5: return 20;
        case 6: return 22;
        case 7: return 24;
        case 8: return 28;
        case 9: return 32;
        case 10: return 40;
        case 11: return 48;
        default: return FONT_SIZE_DEFAULT;
    }
}

int FontManager::listDropdownIndexToFontSize(int dropdown_index) const
{
    switch (dropdown_index) {
        case 0: return 10;
        case 1: return 12;
        case 2: return 14;
        case 3: return 16;
        case 4: return 18;
        case 5: return 20;
        case 6: return 22;
        case 7: return 24;
        default: return LIST_FONT_SIZE_DEFAULT;
    }
}

const lv_font_t *FontManager::getFontBySize(int size_px) const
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

bool FontManager::ensureNvsReady()
{
    if (_nvs_ready) {
        return true;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
        return false;
    }

    _nvs_ready = true;
    return true;
}

int FontManager::readFontSize(const char *key, int default_size, int min_size, int max_size)
{
    if (!ensureNvsReady()) {
        return default_size;
    }

    nvs_handle_t nvs_handle;
    int32_t font_size = default_size;

    esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err == ESP_OK) {
        err = nvs_get_i32(nvs_handle, key, &font_size);
        nvs_close(nvs_handle);
        if (err != ESP_OK || font_size < min_size || font_size > max_size) {
            font_size = default_size;
        }
    }

    return (int)font_size;
}

bool FontManager::writeFontSize(const char *key, int size_px, int min_size, int max_size)
{
    if (!ensureNvsReady()) {
        return false;
    }

    if (size_px < min_size || size_px > max_size) {
        ESP_LOGW(TAG, "Rejected out-of-range font size %d for key %s", size_px, key);
        return false;
    }

    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(MESHCORE_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed for %s: %s", key, esp_err_to_name(err));
        return false;
    }

    err = nvs_set_i32(nvs_handle, key, size_px);
    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }
    nvs_close(nvs_handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save %s: %s", key, esp_err_to_name(err));
        return false;
    }

    return true;
}
