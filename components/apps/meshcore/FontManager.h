#pragma once

#include "lvgl.h"

class FontManager {
public:
    static FontManager &instance();

    const lv_font_t *getTitleFont() const;
    const lv_font_t *getChatNormalFont();
    const lv_font_t *getChatSmallFont();
    const lv_font_t *getChatTinyFont();
    const lv_font_t *getContactListNormalFont();
    const lv_font_t *getContactListSmallFont();
    const lv_font_t *getListNormalFont();
    const lv_font_t *getListSmallFont();

    const lv_font_t *getUiSmallFont() const;
    const lv_font_t *getUiTinyFont() const;
    const lv_font_t *getKeyboardFont() const;
    const lv_font_t *getKeyboardSymbolFont() const;
    const lv_font_t *getStarRegularFont() const;
    const lv_font_t *getStarSolidFont() const;

    int getChatFontSize();
    int getContactListFontSize();
    int getListFontSize();
    bool saveChatFontSize(int size_px);
    bool saveContactListFontSize(int size_px);
    bool saveListFontSize(int size_px);

    int chatFontSizeToDropdownIndex(int size_px) const;
    int listFontSizeToDropdownIndex(int size_px) const;
    int chatDropdownIndexToFontSize(int dropdown_index) const;
    int listDropdownIndexToFontSize(int dropdown_index) const;

private:
    FontManager() = default;

    const lv_font_t *getFontBySize(int size_px) const;
    bool ensureNvsReady();
    int readFontSize(const char *key, int default_size, int min_size, int max_size);
    bool writeFontSize(const char *key, int size_px, int min_size, int max_size);

    bool _nvs_ready = false;
    int _cached_chat_font_size = -1;
    int _cached_contact_list_font_size = -1;
    int _cached_list_font_size = -1;
};
