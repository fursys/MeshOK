#include "ContactRenderer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "FontManager.h"
#include <ctime>

/* Favorite star codepoint from Font Awesome (U+F005) */
#define LV_SYMBOL_STAR_BASE "\xEF\x80\x85"

static const lv_color_t COLOR_TEXT = lv_color_hex(0xE0E0E0);
static const lv_color_t COLOR_TEXT_DIM = lv_color_hex(0x9E9E9E);
static const lv_color_t COLOR_DIVIDER = lv_color_hex(0x2A2A3E);
static const lv_color_t COLOR_ACCENT = lv_color_hex(0x4CAF50);
static const lv_color_t COLOR_SURFACE = lv_color_hex(0x16213E);
static const lv_color_t COLOR_AV_CHAT = lv_color_hex(0x2196F3);
static const lv_color_t COLOR_AV_REPEATER = lv_color_hex(0xF57C00);
static const lv_color_t COLOR_AV_ROOM = lv_color_hex(0x7B1FA2);
static const lv_color_t COLOR_AV_SENSOR = lv_color_hex(0x009688);

enum ContactChildIndex {
    CHILD_AVATAR = 0,
    CHILD_NAME,
    CHILD_ID,
    CHILD_SUB,
    CHILD_FAV_BTN,
    CHILD_CHECKBOX,
    CHILD_BADGE,
    CHILD_COUNT
};

static void set_label_text_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || std::strcmp(cur, txt) != 0) {
        lv_label_set_text(lbl, txt);
    }
}

static void set_label_font_if_changed(lv_obj_t *lbl, const lv_font_t *font)
{
    if (!lbl || !font) return;
    if (lv_obj_get_style_text_font(lbl, LV_PART_MAIN) != font) {
        lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
    }
}

static void format_ago(uint32_t seen_sec, uint32_t now, char *buf, size_t len)
{
    if (seen_sec == 0 || seen_sec > now) {
        std::snprintf(buf, len, "?");
        return;
    }
    uint32_t delta = now - seen_sec;
    if (delta < 60) {
        std::snprintf(buf, len, "now");
    } else if (delta < 3600) {
        std::snprintf(buf, len, "%dm ago", (int)(delta / 60));
    } else if (delta < 86400) {
        std::snprintf(buf, len, "%dh ago", (int)(delta / 3600));
    } else {
        std::snprintf(buf, len, "%dd ago", (int)(delta / 86400));
    }
}

/* Анимация прокрутки имени справа налево */
static void name_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_translate_x((lv_obj_t *)var, v, 0);
}

static void stop_name_scroll(lv_obj_t *name_label)
{
    if (!name_label) return;
    lv_anim_del(name_label, name_anim_cb);
    if (lv_obj_get_style_translate_x(name_label, LV_PART_MAIN) != 0) {
        lv_obj_set_style_translate_x(name_label, 0, 0);
    }
}

static void start_name_scroll(lv_obj_t *name_label, int32_t label_width, int32_t text_w)
{
    int32_t scroll_distance = label_width - text_w;
    uint32_t duration = (uint32_t)((scroll_distance * 1000) / 50);
    if (duration < 1000) duration = 1000;

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, name_label);
    lv_anim_set_values(&anim, 0, -scroll_distance);
    lv_anim_set_delay(&anim, 1200);
    lv_anim_set_time(&anim, duration);
    lv_anim_set_playback_delay(&anim, 500);
    lv_anim_set_playback_time(&anim, duration);
    lv_anim_set_repeat_delay(&anim, 1000);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&anim, name_anim_cb);
    lv_anim_start(&anim);
}

lv_obj_t *ContactRenderer::createWidget(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), calcHeight());
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, COLOR_DIVIDER, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* 0: Avatar */
    lv_obj_t *av = lv_obj_create(row);
    lv_obj_set_size(av, 44, 44);
    lv_obj_set_style_radius(av, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(av, 0, 0);
    lv_obj_set_style_pad_all(av, 0, 0);
    lv_obj_clear_flag(av, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);

    lv_obj_t *av_symbol = lv_label_create(av);
    lv_obj_set_style_text_color(av_symbol, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(av_symbol, FontManager::instance().getUiSmallFont(), 0);
    lv_obj_center(av_symbol);

    /* 1: Name */
    lv_obj_t *name_lbl = lv_label_create(row);
    lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_CLIP);

    /* 2: Identifier + Last seen */
    lv_obj_t *id_lbl = lv_label_create(row);
    lv_obj_set_style_text_color(id_lbl, lv_color_hex(0x78909C), 0);

    /* 3: Type + hops */
    lv_obj_t *sub_lbl = lv_label_create(row);
    lv_obj_set_style_text_color(sub_lbl, COLOR_TEXT_DIM, 0);

    /* 4: Favorite button */
    lv_obj_t *fav_btn = lv_btn_create(row);
    lv_obj_set_style_bg_color(fav_btn, lv_color_hex(0x1A2A4A), 0);
    lv_obj_set_style_bg_opa(fav_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(fav_btn, 0, 0);
    lv_obj_set_style_radius(fav_btn, 6, 0);
    lv_obj_set_style_shadow_width(fav_btn, 0, 0);
    lv_obj_set_style_pad_all(fav_btn, 0, 0);

    lv_obj_t *fav_lbl = lv_label_create(fav_btn);
    lv_label_set_text(fav_lbl, LV_SYMBOL_STAR_BASE);
    lv_obj_set_style_transform_zoom(fav_lbl, 320, 0);
    lv_obj_center(fav_lbl);
    lv_obj_add_event_cb(fav_btn, onFavoriteClicked, LV_EVENT_CLICKED, this);

    /* 5: Delete-mode checkbox */
    lv_obj_t *cb = lv_checkbox_create(row);
    lv_checkbox_set_text(cb, "");
    lv_obj_set_style_pad_all(cb, 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(cb, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(cb, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(cb, COLOR_SURFACE, LV_PART_INDICATOR);
    lv_obj_add_event_cb(cb, onSelectionChanged, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_flag(cb, LV_OBJ_FLAG_HIDDEN);

    /* 6: Unread badge */
    lv_obj_t *badge = lv_obj_create(row);
    lv_obj_set_size(badge, 24, 24);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *badge_lbl = lv_label_create(badge);
    lv_obj_set_style_text_color(badge_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(badge_lbl, FontManager::instance().getUiTinyFont(), 0);
    lv_obj_center(badge_lbl);

    return row;
}

void ContactRenderer::updateWidget(lv_obj_t *widget, ContactItem *item, int index)
{
    if (!widget || !item || !item->data) {
        return;
    }
    if (lv_obj_get_child_cnt(widget) < CHILD_COUNT) {
        return;
    }

    lv_obj_t *av = lv_obj_get_child(widget, CHILD_AVATAR);
    lv_obj_t *name_lbl = lv_obj_get_child(widget, CHILD_NAME);
    lv_obj_t *id_lbl = lv_obj_get_child(widget, CHILD_ID);
    lv_obj_t *sub_lbl = lv_obj_get_child(widget, CHILD_SUB);
    lv_obj_t *fav_btn = lv_obj_get_child(widget, CHILD_FAV_BTN);
    lv_obj_t *cb = lv_obj_get_child(widget, CHILD_CHECKBOX);
    lv_obj_t *badge = lv_obj_get_child(widget, CHILD_BADGE);
    if (!av || !name_lbl || !id_lbl || !sub_lbl || !fav_btn || !cb || !badge) {
        return;
    }
    lv_obj_t *av_symbol = lv_obj_get_child(av, 0);
    lv_obj_t *fav_lbl = lv_obj_get_child(fav_btn, 0);
    lv_obj_t *badge_lbl = lv_obj_get_child(badge, 0);

    FontManager &fm = FontManager::instance();
    const lv_font_t *name_font = fm.getContactListNormalFont();
    const lv_font_t *small_font = fm.getChatTinyFont();
    const lv_font_t *sub_font = fm.getContactListSmallFont();

    int name_h = lv_font_get_line_height(name_font);
    int id_h = lv_font_get_line_height(small_font);
    int sub_h = lv_font_get_line_height(sub_font);

    int top_pad = 8;
    int name_to_id_gap = 6;
    int id_to_sub_gap = 6;
    int name_y = top_pad;
    int id_y = name_y + name_h + name_to_id_gap;
    int sub_y = id_y + id_h + id_to_sub_gap;

    int row_w = lv_obj_get_width(widget);
    lv_obj_t *parent = lv_obj_get_parent(widget);
    if (parent) {
        int pw = lv_obj_get_content_width(parent);
        if (pw > 0) row_w = pw;
    }
    if (row_w <= 0) row_w = 480;

    int right_block_size = id_h + id_to_sub_gap + sub_h;
    int right_block_gap = 8;
    int right_block_x = row_w - 8 - right_block_size;
    int right_block_y = id_y;
    int text_x = 56;
    int text_w = row_w - text_x - right_block_size - right_block_gap - 8;
    if (text_w < 80) text_w = 80;

    /* Avatar: update only when type changed (icon string identifies type) */
    const char *icon;
    lv_color_t bg;
    switch (item->data->type) {
    case MC_CONTACT_REPEATER:
        bg = COLOR_AV_REPEATER; icon = LV_SYMBOL_WIFI; break;
    case MC_CONTACT_ROOM:
        bg = COLOR_AV_ROOM; icon = LV_SYMBOL_LIST; break;
    case MC_CONTACT_SENSOR:
        bg = COLOR_AV_SENSOR; icon = LV_SYMBOL_CHARGE; break;
    default:
        bg = COLOR_AV_CHAT; icon = LV_SYMBOL_ENVELOPE; break;
    }
    if (av_symbol && (!lv_label_get_text(av_symbol) || std::strcmp(lv_label_get_text(av_symbol), icon) != 0)) {
        lv_obj_set_style_bg_color(av, bg, 0);
        lv_label_set_text(av_symbol, icon);
        lv_obj_center(av_symbol);
    }
    lv_obj_align(av, LV_ALIGN_LEFT_MID, 0, 0);

    /* Line 1: Name */
    bool has_real_name = item->data->name[0] && item->data->name[0] != '<';
    const char *name_txt = has_real_name ? item->data->name : "(unknown)";
    bool name_changed = (std::strcmp(lv_label_get_text(name_lbl), name_txt) != 0);
    if (lv_obj_get_width(name_lbl) != text_w || lv_obj_get_height(name_lbl) != name_h) {
        lv_obj_set_size(name_lbl, text_w, name_h);
    }
    lv_obj_align(name_lbl, LV_ALIGN_TOP_LEFT, text_x, name_y);
    set_label_font_if_changed(name_lbl, name_font);
    set_label_text_if_changed(name_lbl, name_txt);

    lv_color_t name_color = has_real_name ? COLOR_TEXT : COLOR_TEXT_DIM;
    lv_color_t cur_name_color = lv_obj_get_style_text_color(name_lbl, LV_PART_MAIN);
    if (cur_name_color.full != name_color.full) {
        lv_obj_set_style_text_color(name_lbl, name_color, 0);
    }

    if (name_changed) {
        stop_name_scroll(name_lbl);
        int32_t text_px_w = lv_txt_get_width(name_txt, std::strlen(name_txt), name_font, 0, LV_TEXT_FLAG_NONE);
        if (text_px_w > text_w) {
            start_name_scroll(name_lbl, text_px_w, text_w);
        }
    }

    /* Line 2: Identifier + Last seen */
    char id_str[20];
    std::snprintf(id_str, sizeof(id_str), "%02x%02x%02x%02x%02x%02x",
                  item->data->pub_key_prefix[0], item->data->pub_key_prefix[1],
                  item->data->pub_key_prefix[2], item->data->pub_key_prefix[3],
                  item->data->pub_key_prefix[4], item->data->pub_key_prefix[5]);

    char ago[16];
    uint32_t now_sec = _unix_time_provider ? _unix_time_provider() : (uint32_t)time(nullptr);
    format_ago(item->data->last_seen, now_sec, ago, sizeof(ago));

    char line2[48];
    std::snprintf(line2, sizeof(line2), "%s  \xe2\x80\xa2  %s", id_str, ago);

    if (lv_obj_get_width(id_lbl) != text_w) {
        lv_obj_set_width(id_lbl, text_w);
    }
    lv_obj_align(id_lbl, LV_ALIGN_TOP_LEFT, text_x, id_y);
    set_label_font_if_changed(id_lbl, small_font);
    set_label_text_if_changed(id_lbl, line2);

    /* Line 3: Type + hops */
    const char *type_str = (item->data->type == MC_CONTACT_REPEATER) ? "Repeater" :
                           (item->data->type == MC_CONTACT_ROOM) ? "Room" :
                           (item->data->type == MC_CONTACT_SENSOR) ? "Sensor" : "Chat";
    char sub[48];
    if (item->data->path_length < 0) {
        std::snprintf(sub, sizeof(sub), "%s \xe2\x80\xa2 Flood", type_str);
    } else if (item->data->path_length == 0) {
        std::snprintf(sub, sizeof(sub), "%s \xe2\x80\xa2 Direct", type_str);
    } else {
        std::snprintf(sub, sizeof(sub), "%s \xe2\x80\xa2 %d hops", type_str, (int)item->data->path_length);
    }

    lv_obj_align(sub_lbl, LV_ALIGN_TOP_LEFT, text_x, sub_y);
    set_label_font_if_changed(sub_lbl, sub_font);
    set_label_text_if_changed(sub_lbl, sub);

    /* Right block: Favorite button OR Delete checkbox */
    bool delete_mode = _is_delete_mode ? _is_delete_mode() : false;
    lv_obj_set_size(fav_btn, right_block_size, right_block_size);
    lv_obj_align(fav_btn, LV_ALIGN_TOP_LEFT, right_block_x, right_block_y);
    lv_obj_set_size(cb, right_block_size, right_block_size);
    lv_obj_align(cb, LV_ALIGN_TOP_LEFT, right_block_x, right_block_y);

    if (delete_mode) {
        lv_obj_add_flag(fav_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(cb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_user_data(cb, reinterpret_cast<void *>(static_cast<intptr_t>(index)));
        bool sel = _is_selected ? _is_selected(index) : false;
        if (sel != lv_obj_has_state(cb, LV_STATE_CHECKED)) {
            if (sel) lv_obj_add_state(cb, LV_STATE_CHECKED);
            else lv_obj_clear_state(cb, LV_STATE_CHECKED);
        }
    } else {
        lv_obj_add_flag(cb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(fav_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_user_data(fav_btn, reinterpret_cast<void *>(static_cast<intptr_t>(index)));

        if (fav_lbl) {
            bool is_fav = (item->data->favorite != 0);
            const lv_font_t *star_font = is_fav ? fm.getStarSolidFont() : fm.getStarRegularFont();
            lv_color_t star_color = is_fav ? lv_color_hex(0xFFD700) : lv_color_hex(0xFFFFFF);
            set_label_font_if_changed(fav_lbl, star_font);
            if (lv_obj_get_style_text_color(fav_lbl, LV_PART_MAIN).full != star_color.full) {
                lv_obj_set_style_text_color(fav_lbl, star_color, 0);
            }
        }
    }

    /* Unread badge (same size as channels: 24x24) */
    lv_obj_set_size(badge, 24, 24);
    int badge_x = right_block_x - right_block_gap - 24;
    int badge_y = right_block_y + (right_block_size - 24) / 2;
    lv_obj_align(badge, LV_ALIGN_TOP_LEFT, badge_x, badge_y);
    if (item->data->unread_count > 0) {
        if (badge_lbl) {
            char btxt[8];
            std::snprintf(btxt, sizeof(btxt), "%d", item->data->unread_count);
            set_label_text_if_changed(badge_lbl, btxt);
            lv_obj_center(badge_lbl);
        }
        lv_obj_clear_flag(badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
    }
}

int ContactRenderer::calcHeight()
{
    FontManager &fm = FontManager::instance();
    const lv_font_t *name_font = fm.getContactListNormalFont();
    const lv_font_t *small_font = fm.getChatTinyFont();
    const lv_font_t *sub_font = fm.getContactListSmallFont();

    int name_h = lv_font_get_line_height(name_font);
    int id_h = lv_font_get_line_height(small_font);
    int sub_h = lv_font_get_line_height(sub_font);

    return 8 + name_h + 6 + id_h + 6 + sub_h + 8;
}

int ContactRenderer::getHeight(ContactItem *item) const
{
    (void)item;
    return calcHeight();
}

void ContactRenderer::onFavoriteClicked(lv_event_t *e)
{
    ContactRenderer *self = static_cast<ContactRenderer *>(lv_event_get_user_data(e));
    if (!self || !self->_toggle_favorite) {
        return;
    }

    lv_obj_t *obj = lv_event_get_target(e);
    int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    self->_toggle_favorite(index);
}

void ContactRenderer::onSelectionChanged(lv_event_t *e)
{
    ContactRenderer *self = static_cast<ContactRenderer *>(lv_event_get_user_data(e));
    if (!self || !self->_toggle_selection) {
        return;
    }

    lv_obj_t *obj = lv_event_get_target(e);
    int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    self->_toggle_selection(index);
}
