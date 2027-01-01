#include "ChannelRenderer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "FontManager.h"

static const lv_color_t COLOR_TEXT = lv_color_hex(0xE0E0E0);
static const lv_color_t COLOR_TEXT_DIM = lv_color_hex(0x9E9E9E);
static const lv_color_t COLOR_DIVIDER = lv_color_hex(0x2A2A3E);
static const lv_color_t COLOR_ACCENT = lv_color_hex(0x4CAF50);
static const lv_color_t COLOR_SURFACE = lv_color_hex(0x16213E);
static const lv_color_t COLOR_CH_HASH = lv_color_hex(0x00897B);
static const lv_color_t COLOR_CH_PRIVATE = lv_color_hex(0x455A64);

enum ChannelChildIndex {
    CH_CHILD_AVATAR = 0,
    CH_CHILD_NAME,
    CH_CHILD_SUB,
    CH_CHILD_CHECKBOX,
    CH_CHILD_BADGE,
    CH_CHILD_COUNT
};

static void set_label_text_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || std::strcmp(cur, txt) != 0) {
        lv_label_set_text(lbl, txt);
    }
}

lv_obj_t *ChannelRenderer::createWidget(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), 74);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, COLOR_DIVIDER, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_left(row, 2, 0);
    lv_obj_set_style_pad_right(row, 8, 0);
    lv_obj_set_style_pad_top(row, 8, 0);
    lv_obj_set_style_pad_bottom(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *av = lv_obj_create(row);
    lv_obj_set_size(av, 38, 38);
    lv_obj_set_style_radius(av, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(av, 0, 0);
    lv_obj_set_style_pad_all(av, 0, 0);
    lv_obj_clear_flag(av, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);

    lv_obj_t *av_lbl = lv_label_create(av);
    lv_obj_set_style_text_color(av_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(av_lbl, FontManager::instance().getTitleFont(), 0);

    lv_obj_t *name_lbl = lv_label_create(row);
    lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name_lbl, lv_pct(100));
    lv_obj_set_style_text_color(name_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(name_lbl, FontManager::instance().getContactListNormalFont(), 0);

    lv_obj_t *sub_lbl = lv_label_create(row);
    lv_obj_set_style_text_color(sub_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sub_lbl, FontManager::instance().getContactListSmallFont(), 0);

    lv_obj_t *cb = lv_checkbox_create(row);
    lv_checkbox_set_text(cb, "");
    lv_obj_set_style_pad_all(cb, 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(cb, COLOR_TEXT, 0);
    lv_obj_set_style_border_color(cb, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(cb, COLOR_SURFACE, LV_PART_INDICATOR);
    lv_obj_add_event_cb(cb, onSelectionChanged, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_flag(cb, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *badge = lv_obj_create(row);
    lv_obj_set_size(badge, 24, 24);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *blbl = lv_label_create(badge);
    lv_obj_set_style_text_color(blbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(blbl, FontManager::instance().getUiTinyFont(), 0);

    return row;
}

void ChannelRenderer::updateWidget(lv_obj_t *widget, ChannelItem *item, int index)
{
    if (!widget || !item || !item->data) {
        return;
    }
    if (lv_obj_get_child_cnt(widget) < CH_CHILD_COUNT) {
        return;
    }

    lv_obj_t *av = lv_obj_get_child(widget, CH_CHILD_AVATAR);
    lv_obj_t *av_lbl = lv_obj_get_child(av, 0);
    lv_obj_t *name_lbl = lv_obj_get_child(widget, CH_CHILD_NAME);
    lv_obj_t *sub_lbl = lv_obj_get_child(widget, CH_CHILD_SUB);
    lv_obj_t *cb = lv_obj_get_child(widget, CH_CHILD_CHECKBOX);
    lv_obj_t *badge = lv_obj_get_child(widget, CH_CHILD_BADGE);
    lv_obj_t *blbl = lv_obj_get_child(badge, 0);

    const mc_channel_view_t *ch = item->data;
    const bool is_hashtag = (ch->name[0] == '#');
    const char *icon = is_hashtag ? "#" : LV_SYMBOL_EYE_CLOSE;

    lv_obj_set_style_bg_color(av, is_hashtag ? COLOR_CH_HASH : COLOR_CH_PRIVATE, 0);
    set_label_text_if_changed(av_lbl, icon);
    lv_obj_center(av_lbl);
    lv_obj_align(av, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_set_style_text_font(name_lbl, FontManager::instance().getContactListNormalFont(), 0);
    set_label_text_if_changed(name_lbl, ch->name[0] ? ch->name : "(unnamed)");
    lv_obj_align(name_lbl, LV_ALIGN_TOP_LEFT, 48, 2);

    char sub[40];
    std::snprintf(sub, sizeof(sub), "Slot %d %s %d msgs", ch->slot,
                  "\xE2\x80\xA2", ch->message_count);
    lv_obj_set_style_text_font(sub_lbl, FontManager::instance().getContactListSmallFont(), 0);
    set_label_text_if_changed(sub_lbl, sub);
    lv_obj_align(sub_lbl, LV_ALIGN_BOTTOM_LEFT, 48, -2);

    bool delete_mode = _is_delete_mode ? _is_delete_mode() : false;
    if (delete_mode) {
        lv_obj_align(cb, LV_ALIGN_RIGHT_MID, -8, 0);
        lv_obj_set_user_data(cb, reinterpret_cast<void *>(static_cast<intptr_t>(index)));
        bool sel = _is_selected ? _is_selected(index) : false;
        if (sel != lv_obj_has_state(cb, LV_STATE_CHECKED)) {
            if (sel) lv_obj_add_state(cb, LV_STATE_CHECKED);
            else lv_obj_clear_state(cb, LV_STATE_CHECKED);
        }
        lv_obj_clear_flag(cb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(cb, LV_OBJ_FLAG_HIDDEN);
        if (ch->unread_count > 0) {
            lv_obj_align(badge, LV_ALIGN_RIGHT_MID, -8, 0);
            char btxt[8];
            std::snprintf(btxt, sizeof(btxt), "%d", ch->unread_count);
            set_label_text_if_changed(blbl, btxt);
            lv_obj_center(blbl);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

int ChannelRenderer::getHeight(ChannelItem *item) const
{
    (void)item;
    return 74;
}

void ChannelRenderer::onSelectionChanged(lv_event_t *e)
{
    ChannelRenderer *self = static_cast<ChannelRenderer *>(lv_event_get_user_data(e));
    if (!self || !self->_toggle_selection) {
        return;
    }

    lv_obj_t *obj = lv_event_get_target(e);
    int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    self->_toggle_selection(index);
}
