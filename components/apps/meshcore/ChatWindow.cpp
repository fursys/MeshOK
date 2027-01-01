/*
 * ChatWindow.cpp — Full chat screen implementation.
 *
 * Layout (top → bottom):
 *   ┌─────────────────────────────────────────────┐  ← 60 px header
 *   │  ← Back │ Channel / Contact Name │ 🗑 Clear │
 *   │         │ Region: ... (channels)          │
 *   ├─────────────────────────────────────────────┤
 *   │                                             │
 *   │   scrollable message bubbles area           │  ← remaining height
 *   │                                             │
 *   ├─────────────────────────────────────────────┤
 *   │  [  Type message...  ]  [↑ Send]            │  ← 52 px input bar
 *   └─────────────────────────────────────────────┘
 *   │  On-screen keyboard (hidden when not editing)│  ← 40 % of height
 */

#include "ChatWindow.h"
#include "ChatBubble.h"
#include "MeshCoreKeyboard.h"
#include "mc_fonts.h"
#include <string.h>
#include <stdio.h>
#include <stdint.h>

namespace {
constexpr int kHeaderHeight = 60;
constexpr int kRenderedMsgsHardLimit = 220;
constexpr int kRenderedMsgsTarget = 180;
constexpr lv_coord_t kInputMinHeight = 40;
constexpr int kInputGrowMaxLines = 5;
constexpr int kInputFixedLines = 4;

void styleTextareaCursor(lv_obj_t *ta)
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

}

/* ---- Constructor / Destructor ---- */

ChatWindow::ChatWindow()
    : _chat_screen(nullptr),
      _title_lbl(nullptr),
      _scope_lbl(nullptr),
      _clear_btn(nullptr),
      _menu_btn(nullptr),
      _chat_messages(nullptr),
      _chat_input(nullptr),
      _input_mode(InputMode::AutoGrow),
      _max_message_bytes(0),
      _input_counter_lbl(nullptr),
      _chat_send_btn(nullptr),
      _chat_input_bar(nullptr),
      _chat_keyboard(nullptr),
      _kb_visible(false),
      _jump_btn(nullptr),
      _jump_badge(nullptr),
      _jump_btn_wanted(false),
      _jump_has_badge(false),
      _on_jump(nullptr),
      _on_scroll(nullptr),
      _width(0),
      _height(0),
      _on_send(nullptr),
      _on_back(nullptr),
      _on_clear(nullptr),
      _on_path(nullptr),
      _on_load_more(nullptr),
      _on_menu(nullptr),
      _ctx(nullptr),
      _loading_indicator(nullptr),
      _isLoading(false),
      _unread_marker(nullptr),
      _top_load_armed(true),
    _bottom_load_armed(true),
    _load_more_pending(false),
    _pending_load_is_older(true)
{
    memset(&_theme, 0, sizeof(_theme));
}

void ChatWindow::createLoadingIndicator()
{
    if (!_chat_messages) return;

    _loading_indicator = lv_label_create(_chat_messages);
    lv_label_set_text(_loading_indicator, LV_SYMBOL_REFRESH " Loading messages...");
    lv_obj_set_style_text_color(_loading_indicator, _theme.colors.text, 0);
    lv_obj_set_style_text_font(_loading_indicator, _theme.fonts.small, 0);
    lv_obj_set_width(_loading_indicator, _width - 20);
    lv_obj_set_style_text_align(_loading_indicator, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(_loading_indicator, 8, 0);
    lv_obj_set_style_pad_bottom(_loading_indicator, 8, 0);
    lv_obj_set_style_bg_color(_loading_indicator, _theme.colors.surface, 0);
    lv_obj_set_style_bg_opa(_loading_indicator, LV_OPA_50, 0);
    lv_obj_set_style_radius(_loading_indicator, 8, 0);
    lv_obj_add_flag(_loading_indicator, LV_OBJ_FLAG_HIDDEN);
    _isLoading = false;
}

lv_obj_t *ChatWindow::getMessageChildByLogicalIndex(int msg_index) const
{
    if (!_chat_messages || msg_index < 0) return nullptr;

    uint32_t child_count = lv_obj_get_child_cnt(_chat_messages);
    int logical_idx = 0;
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) {
            continue;
        }
        if (logical_idx == msg_index) {
            return child;
        }
        logical_idx++;
    }

    return nullptr;
}

int ChatWindow::getLogicalMessageCount() const
{
    if (!_chat_messages) return 0;

    int logical_count = 0;
    uint32_t child_count = lv_obj_get_child_cnt(_chat_messages);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) {
            continue;
        }
        logical_count++;
    }
    return logical_count;
}

int ChatWindow::trimMessagesFromTop(int count)
{
    if (!_chat_messages || count <= 0) return 0;

    int removed = 0;
    while (removed < count) {
        lv_obj_t *child = getMessageChildByLogicalIndex(0);
        if (!child) break;
        lv_obj_del(child);
        removed++;
    }
    return removed;
}

int ChatWindow::trimMessagesFromBottom(int count)
{
    if (!_chat_messages || count <= 0) return 0;

    int removed = 0;
    while (removed < count) {
        int logical_count = getLogicalMessageCount();
        if (logical_count <= 0) break;
        lv_obj_t *child = getMessageChildByLogicalIndex(logical_count - 1);
        if (!child) break;
        lv_obj_del(child);
        removed++;
    }
    return removed;
}

ChatWindow::~ChatWindow()
{
    destroy();
}

/* ---- Build ---- */

void ChatWindow::build(lv_obj_t     *screen,
                       lv_coord_t    w,
                       lv_coord_t    h,
                       const char   *title,
                       const ChatTheme &theme,
                       SendCallback  on_send,
                       BackCallback  on_back,
                       ClearCallback on_clear,
                       PathCallback  on_path,
                       LoadMoreCallback on_load_more,
                       void         *ctx)
{
    _width   = w;
    _height  = h;
    _theme   = theme;
    _on_send = on_send;
    _on_back = on_back;
    _on_clear = on_clear;
    _on_path = on_path;
    _on_load_more = on_load_more;
    _ctx     = ctx;

    /* ---- Root overlay ---- */
    _chat_screen = lv_obj_create(screen);
    lv_obj_set_size(_chat_screen, w, h);
    lv_obj_align(_chat_screen, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(_chat_screen, theme.colors.bg, 0);
    lv_obj_set_style_border_width(_chat_screen, 0, 0);
    lv_obj_set_style_radius(_chat_screen, 0, 0);
    lv_obj_set_style_pad_all(_chat_screen, 0, 0);
    lv_obj_clear_flag(_chat_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_chat_screen, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(_chat_screen, evtGesture, LV_EVENT_GESTURE, this);

    /* ------------------------------------------------------------------ */
    /* Header                                                              */
    /* ------------------------------------------------------------------ */
    lv_obj_t *header = lv_obj_create(_chat_screen);
    lv_obj_set_size(header, w, kHeaderHeight);
    lv_obj_align(header, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(header, theme.colors.surface, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_radius(header, 0, 0);
    lv_obj_set_style_pad_all(header, 4, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    /* Back button */
    lv_obj_t *back_btn = lv_btn_create(header);
    lv_obj_set_size(back_btn, 40, 40);
    lv_obj_align(back_btn, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(back_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(back_btn, 0, 0);
    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(back_lbl, theme.colors.text, 0);
    lv_obj_set_style_text_font(back_lbl, theme.fonts.title, 0);
    lv_obj_center(back_lbl);
    lv_obj_add_event_cb(back_btn, evtBack, LV_EVENT_CLICKED, this);

    /* Title */
    _title_lbl = lv_label_create(header);
    lv_label_set_text(_title_lbl, title ? title : "Chat");
    lv_label_set_long_mode(_title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(_title_lbl, w - 148);
    lv_obj_set_style_text_color(_title_lbl, theme.colors.text, 0);
    lv_obj_set_style_text_font(_title_lbl, theme.fonts.title, 0);
    lv_obj_align(_title_lbl, LV_ALIGN_LEFT_MID, 48, 0);

    /* Scope label (informational only, channel chats only) */
    _scope_lbl = lv_label_create(header);
    lv_label_set_text(_scope_lbl, "");
    lv_label_set_long_mode(_scope_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(_scope_lbl, w - 148);
    lv_obj_set_style_text_color(_scope_lbl, theme.colors.accent, 0);
    lv_obj_set_style_text_font(_scope_lbl, &lv_font_montserrat_cyrillic_14, 0);
    lv_obj_align(_scope_lbl, LV_ALIGN_BOTTOM_LEFT, 48, -2);
    lv_obj_add_flag(_scope_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Clear (trash) button — shown in DM chats */
    _clear_btn = lv_btn_create(header);
    lv_obj_set_size(_clear_btn, 40, 40);
    lv_obj_align(_clear_btn, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_bg_color(_clear_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_bg_opa(_clear_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(_clear_btn, 0, 0);
    lv_obj_set_style_radius(_clear_btn, 8, 0);
    lv_obj_t *clear_icon = lv_label_create(_clear_btn);
    lv_label_set_text(clear_icon, LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(clear_icon, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(clear_icon, theme.fonts.ui_small, 0);
    lv_obj_center(clear_icon);
    lv_obj_add_event_cb(_clear_btn, evtClear, LV_EVENT_CLICKED, this);

    /* Three-dots menu button — shown in channel chats at clear button position */
    _menu_btn = lv_btn_create(header);
    lv_obj_set_size(_menu_btn, 40, 40);
    lv_obj_align(_menu_btn, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_bg_color(_menu_btn, theme.colors.primary, 0);
    lv_obj_set_style_bg_opa(_menu_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(_menu_btn, 0, 0);
    lv_obj_set_style_radius(_menu_btn, 8, 0);
    lv_obj_set_style_pad_all(_menu_btn, 0, 0);
    for (int d = -1; d <= 1; d++) {
        lv_obj_t *dot = lv_obj_create(_menu_btn);
        lv_obj_set_size(dot, 5, 5);
        lv_obj_align(dot, LV_ALIGN_CENTER, 0, d * 9);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, theme.colors.text, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_add_event_cb(_menu_btn, evtMenu, LV_EVENT_CLICKED, this);
    lv_obj_add_flag(_menu_btn, LV_OBJ_FLAG_HIDDEN);

    /* ------------------------------------------------------------------ */
    /* Messages area (scrollable flex-column)                              */
    /* ------------------------------------------------------------------ */
    _chat_messages = lv_obj_create(_chat_screen);
    lv_obj_set_size(_chat_messages, w, h - kHeaderHeight - 52 - 10);
    lv_obj_align(_chat_messages, LV_ALIGN_TOP_LEFT, 0, kHeaderHeight);
    lv_obj_set_style_bg_color(_chat_messages, theme.colors.bg, 0);
    lv_obj_set_style_border_width(_chat_messages, 0, 0);
    lv_obj_set_style_radius(_chat_messages, 0, 0);
    lv_obj_set_style_pad_all(_chat_messages, 8, 0);
    lv_obj_set_flex_flow(_chat_messages, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(_chat_messages, 6, 0);
    lv_obj_add_event_cb(_chat_messages, evtScroll, LV_EVENT_SCROLL, this);

    /* Loading indicator (hidden by default) */
    createLoadingIndicator();
    _unread_marker = nullptr;
    _top_load_armed = true;
    _bottom_load_armed = true;
    _load_more_pending = false;

    /* ------------------------------------------------------------------ */
    /* Input bar                                                           */
    /* ------------------------------------------------------------------ */
    _chat_input_bar = lv_obj_create(_chat_screen);
    lv_obj_set_size(_chat_input_bar, w, 52);
    lv_obj_align(_chat_input_bar, LV_ALIGN_BOTTOM_LEFT, 0, -10);
    lv_obj_set_style_bg_color(_chat_input_bar, theme.colors.surface, 0);
    lv_obj_set_style_border_width(_chat_input_bar, 0, 0);
    lv_obj_set_style_radius(_chat_input_bar, 0, 0);
    lv_obj_set_style_pad_all(_chat_input_bar, 6, 0);
    lv_obj_clear_flag(_chat_input_bar, LV_OBJ_FLAG_SCROLLABLE);

    /* Text input */
    _chat_input = lv_textarea_create(_chat_input_bar);
    lv_obj_set_size(_chat_input, w - 68, kInputMinHeight);
    lv_obj_align(_chat_input, LV_ALIGN_LEFT_MID, 0, 0);
    lv_textarea_set_placeholder_text(_chat_input, "Type message...");
    lv_obj_set_style_bg_color(_chat_input, theme.colors.bg, 0);
    lv_obj_set_style_text_color(_chat_input, theme.colors.text, 0);
    lv_obj_set_style_text_font(_chat_input, theme.fonts.normal, 0);
    lv_obj_set_style_border_color(_chat_input, theme.colors.primary, 0);
    styleTextareaCursor(_chat_input);
    lv_obj_add_event_cb(_chat_input, evtInputFocused,   LV_EVENT_FOCUSED,   this);
    lv_obj_add_event_cb(_chat_input, evtInputDefocused, LV_EVENT_DEFOCUSED, this);
    lv_obj_add_event_cb(_chat_input, evtInputChanged,   LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(_chat_input, evtInputInsert,    LV_EVENT_INSERT, this);

    /* Send button */
    _chat_send_btn = lv_btn_create(_chat_input_bar);
    lv_obj_set_size(_chat_send_btn, 48, 40);
    lv_obj_align(_chat_send_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(_chat_send_btn, theme.colors.accent, 0);
    lv_obj_set_style_radius(_chat_send_btn, 8, 0);
    lv_obj_t *send_icon = lv_label_create(_chat_send_btn);
    lv_label_set_text(send_icon, LV_SYMBOL_UP);
    lv_obj_set_style_text_color(send_icon, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(send_icon, theme.fonts.title, 0);
    lv_obj_center(send_icon);
    lv_obj_add_event_cb(_chat_send_btn, evtSend, LV_EVENT_CLICKED, this);

    /* Счётчик байт над правым краем поля ввода (не перекрывает текст). */
    _input_counter_lbl = lv_label_create(_chat_screen);
    lv_label_set_text(_input_counter_lbl, "0 B");
    lv_obj_set_style_text_color(_input_counter_lbl, theme.colors.text_dim, 0);
    lv_obj_set_style_text_font(_input_counter_lbl, theme.fonts.tiny, 0);

    /* ------------------------------------------------------------------ */
    /* Floating Telegram-style jump button (unread / bottom)               */
    /* ------------------------------------------------------------------ */
    _jump_btn = lv_btn_create(_chat_screen);
    lv_obj_set_size(_jump_btn, 44, 44);
    lv_obj_align(_jump_btn, LV_ALIGN_BOTTOM_RIGHT, -12, -72);
    lv_obj_set_style_radius(_jump_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(_jump_btn, theme.colors.surface, 0);
    lv_obj_set_style_bg_opa(_jump_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(_jump_btn, 1, 0);
    lv_obj_set_style_border_color(_jump_btn, theme.colors.primary, 0);
    lv_obj_set_style_shadow_width(_jump_btn, 8, 0);
    lv_obj_set_style_shadow_opa(_jump_btn, LV_OPA_30, 0);
    lv_obj_set_style_pad_all(_jump_btn, 0, 0);
    lv_obj_clear_flag(_jump_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *jump_icon = lv_label_create(_jump_btn);
    lv_label_set_text(jump_icon, LV_SYMBOL_DOWN);
    lv_obj_set_style_text_color(jump_icon, theme.colors.accent, 0);
    lv_obj_set_style_text_font(jump_icon, theme.fonts.title, 0);
    lv_obj_center(jump_icon);
    lv_obj_add_event_cb(_jump_btn, evtJump, LV_EVENT_CLICKED, this);
    lv_obj_add_flag(_jump_btn, LV_OBJ_FLAG_HIDDEN);

    _jump_badge = lv_label_create(_chat_screen);
    lv_label_set_text(_jump_badge, "");
    lv_obj_set_style_bg_color(_jump_badge, theme.colors.accent, 0);
    lv_obj_set_style_bg_opa(_jump_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(_jump_badge, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(_jump_badge, theme.fonts.small, 0);
    lv_obj_set_style_radius(_jump_badge, 8, 0);
    lv_obj_set_style_pad_top(_jump_badge, 1, 0);
    lv_obj_set_style_pad_bottom(_jump_badge, 1, 0);
    lv_obj_set_style_pad_left(_jump_badge, 5, 0);
    lv_obj_set_style_pad_right(_jump_badge, 5, 0);
    lv_obj_set_style_border_width(_jump_badge, 1, 0);
    lv_obj_set_style_border_color(_jump_badge, theme.colors.bg, 0);
    lv_obj_add_flag(_jump_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_jump_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_jump_badge, evtJump, LV_EVENT_CLICKED, this);
    lv_obj_add_flag(_jump_badge, LV_OBJ_FLAG_HIDDEN);
    _jump_btn_wanted = false;
    _jump_has_badge = false;

    /* ------------------------------------------------------------------ */
    /* On-screen keyboard (hidden initially)                               */
    /* ------------------------------------------------------------------ */
    _chat_keyboard = lv_keyboard_create(_chat_screen);
    lv_obj_set_size(_chat_keyboard, w, h * 40 / 100);
    lv_obj_align(_chat_keyboard, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    gboard_kb_apply(_chat_keyboard, theme.fonts.keyboard);
    lv_keyboard_set_textarea(_chat_keyboard, _chat_input);
    lv_obj_set_style_bg_color(_chat_keyboard, theme.colors.surface, 0);
    lv_obj_set_style_bg_color(_chat_keyboard, lv_color_hex(0x2A3A5E), LV_PART_ITEMS);
    lv_obj_set_style_text_color(_chat_keyboard, theme.colors.text, LV_PART_ITEMS);
    lv_obj_set_style_text_font(_chat_keyboard, theme.fonts.keyboard, 0);
    lv_obj_set_style_text_font(_chat_keyboard, theme.fonts.keyboard, LV_PART_ITEMS);
    lv_obj_set_style_border_width(_chat_keyboard, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(_chat_keyboard, theme.colors.primary, LV_PART_ITEMS);
    lv_obj_set_style_radius(_chat_keyboard, 6, LV_PART_ITEMS);
    lv_obj_add_event_cb(_chat_keyboard, evtKeyboard, LV_EVENT_READY,  this);
    lv_obj_add_event_cb(_chat_keyboard, evtKeyboard, LV_EVENT_CANCEL, this);
    lv_obj_add_flag(_chat_keyboard, LV_OBJ_FLAG_HIDDEN);
    _kb_visible = false;
    applyInputMode();
    updateInputCounter();
}

/* ---- Destroy ---- */

void ChatWindow::setScopeLabel(const char *text)
{
    if (!_scope_lbl || !_title_lbl) return;
    if (text && text[0]) {
        lv_label_set_text(_scope_lbl, text);
        lv_obj_clear_flag(_scope_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_font(_title_lbl, _theme.fonts.title, 0);
        lv_obj_align(_title_lbl, LV_ALIGN_TOP_LEFT, 48, 0);
    } else {
        lv_obj_add_flag(_scope_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_font(_title_lbl, _theme.fonts.title, 0);
        lv_obj_align(_title_lbl, LV_ALIGN_LEFT_MID, 48, 0);
    }
}

void ChatWindow::setChannelMenuMode(bool is_channel, MenuCallback cb)
{
    _on_menu = cb;
    if (_menu_btn && _clear_btn) {
        if (is_channel) {
            lv_obj_clear_flag(_menu_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(_clear_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(_menu_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(_clear_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ChatWindow::destroy()
{
    _kb_visible    = false;
    _title_lbl     = nullptr;
    _scope_lbl     = nullptr;
    _clear_btn     = nullptr;
    _menu_btn      = nullptr;
    _on_menu       = nullptr;
    _on_send       = nullptr;
    _on_back       = nullptr;
    _on_clear      = nullptr;
    _on_path       = nullptr;
    _on_load_more  = nullptr;
    _ctx           = nullptr;
    _chat_keyboard = nullptr;
    _chat_input_bar = nullptr;
    _chat_input    = nullptr;
    _input_counter_lbl = nullptr;
    _chat_send_btn = nullptr;
    _chat_messages = nullptr;
    _jump_btn = nullptr;
    _jump_badge = nullptr;
    _jump_btn_wanted = false;
    _jump_has_badge = false;
    _on_jump = nullptr;
    _on_scroll = nullptr;
    _loading_indicator = nullptr;
    _unread_marker = nullptr;
    _isLoading = false;
    _top_load_armed = true;
    _bottom_load_armed = true;
    _load_more_pending = false;

    if (_chat_screen) {
        lv_obj_del(_chat_screen);
        _chat_screen = nullptr;
    }
}

/* ---- Message management ---- */

void ChatWindow::addBubble(const mc_message_view_t *msg)
{
    if (!_chat_messages || !msg) return;
    lv_obj_t *bubble = chat_bubble_create(_chat_messages, msg, _width - 24, _theme, _on_path, _ctx);
    if (bubble) {
        lv_obj_set_user_data(bubble, (void *)(intptr_t)msg->seq);
    }
}

void ChatWindow::loadMessages(const mc_message_view_t *msgs, int count)
{
    if (!_chat_messages) return;

    clearUnreadMarker();

    if (count == 0) {
        lv_obj_t *empty = lv_label_create(_chat_messages);
        lv_label_set_text(empty, "No messages yet.\nSay hello!");
        lv_obj_set_style_text_color(empty, _theme.colors.text_dim, 0);
        lv_obj_set_style_text_font(empty, _theme.fonts.normal, 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(empty, _width - 40);
        lv_obj_set_style_pad_top(empty, 40, 0);
        return;
    }

    for (int i = 0; i < count; i++) {
        addBubble(&msgs[i]);
    }
}

void ChatWindow::scrollToBottom(bool animate)
{
    if (_chat_messages) {
        lv_obj_update_layout(_chat_messages);
        lv_obj_scroll_to_y(_chat_messages, LV_COORD_MAX,
                           animate ? LV_ANIM_ON : LV_ANIM_OFF);
    }
}

void ChatWindow::clearMessages()
{
    if (_chat_messages) {
        lv_obj_clean(_chat_messages);
        _unread_marker = nullptr;
        _loading_indicator = nullptr;
        createLoadingIndicator();
        _top_load_armed = true;
        _bottom_load_armed = true;
        _load_more_pending = false;
    }
}

void ChatWindow::prependMessages(const mc_message_view_t *msgs, int count, bool has_more,
                                 int *trimmed_from_bottom)
{
    if (!_chat_messages || count <= 0) return;
    if (trimmed_from_bottom) *trimmed_from_bottom = 0;

    /* Insert messages at the beginning while preserving chronological order. */
    for (int i = count - 1; i >= 0; i--) {
        lv_obj_t *bubble = chat_bubble_create(_chat_messages, &msgs[i], _width - 24, _theme, _on_path, _ctx);
        if (bubble) {
            lv_obj_set_user_data(bubble, (void *)(intptr_t)msgs[i].seq);
            lv_obj_move_to_index(bubble, 0);
        }
    }

    /* Keep reading flow smooth: show the newest message from loaded older page. */
    lv_obj_update_layout(_chat_messages);
    lv_obj_t *last_loaded = getMessageChildByLogicalIndex(count - 1);
    if (last_loaded) {
        lv_obj_scroll_to_y(_chat_messages, lv_obj_get_y(last_loaded), LV_ANIM_OFF);
    }

    /* Loading spinner is only for active fetch; always hide after load completes. */
    if (_isLoading) {
        hideLoadingIndicator();
    }

    int logical_count = getLogicalMessageCount();
    if (logical_count > kRenderedMsgsHardLimit) {
        int trim_count = logical_count - kRenderedMsgsTarget;
        int removed = trimMessagesFromBottom(trim_count);
        if (trimmed_from_bottom) {
            *trimmed_from_bottom = removed;
        }
    }

    _top_load_armed = has_more;
    _bottom_load_armed = true;
}

void ChatWindow::appendMessages(const mc_message_view_t *msgs, int count, bool has_more,
                                int *trimmed_from_top)
{
    if (!_chat_messages || count <= 0) return;
    if (trimmed_from_top) *trimmed_from_top = 0;

    lv_obj_update_layout(_chat_messages);
    int first_appended_logical_index = 0;
    uint32_t child_count_before = lv_obj_get_child_cnt(_chat_messages);
    for (uint32_t i = 0; i < child_count_before; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) {
            continue;
        }
        first_appended_logical_index++;
    }

    for (int i = 0; i < count; i++) {
        addBubble(&msgs[i]);
    }

    int removed_top = 0;
    int logical_count = getLogicalMessageCount();
    if (logical_count > kRenderedMsgsHardLimit) {
        int trim_count = logical_count - kRenderedMsgsTarget;
        removed_top = trimMessagesFromTop(trim_count);
        if (trimmed_from_top) {
            *trimmed_from_top = removed_top;
        }
    }

    first_appended_logical_index -= removed_top;
    if (first_appended_logical_index < 0) first_appended_logical_index = 0;

    lv_obj_update_layout(_chat_messages);
    lv_obj_t *first_loaded = getMessageChildByLogicalIndex(first_appended_logical_index);
    if (first_loaded) {
        /* Keep first message of new page at the bottom edge for sequential reading. */
        lv_coord_t msg_y = lv_obj_get_y(first_loaded);
        lv_coord_t msg_h = lv_obj_get_height(first_loaded);
        lv_coord_t view_h = lv_obj_get_height(_chat_messages);
        lv_coord_t target_y = msg_y - (view_h - msg_h - 8);
        if (target_y < 0) target_y = 0;
        lv_obj_scroll_to_y(_chat_messages, target_y, LV_ANIM_OFF);
    }

    if (_isLoading) {
        hideLoadingIndicator();
    }

    _bottom_load_armed = has_more;
    _top_load_armed = true;
}

void ChatWindow::scrollChildToTopMargin(lv_obj_t *child, lv_coord_t margin, bool animate)
{
    if (!_chat_messages || !child) return;

    lv_obj_update_layout(_chat_messages);
    lv_area_t view_area, child_area;
    lv_obj_get_coords(_chat_messages, &view_area);
    lv_obj_get_coords(child, &child_area);

    lv_coord_t dy = child_area.y1 - view_area.y1;
    lv_coord_t target_y = lv_obj_get_scroll_y(_chat_messages) + dy - margin;
    if (target_y < 0) target_y = 0;
    lv_obj_scroll_to_y(_chat_messages, target_y, animate ? LV_ANIM_ON : LV_ANIM_OFF);
}

void ChatWindow::scrollToMessage(int msg_index, bool animate)
{
    if (!_chat_messages || msg_index < 0) return;
    lv_obj_t *child = getMessageChildByLogicalIndex(msg_index);
    if (!child) return;
    scrollChildToTopMargin(child, _unread_marker ? 40 : 8, animate);
}

void ChatWindow::setJumpButtonCallbacks(JumpCallback on_jump, ScrollStateCallback on_scroll)
{
    _on_jump = on_jump;
    _on_scroll = on_scroll;
}

void ChatWindow::applyJumpButtonVisibility()
{
    if (!_jump_btn || !_jump_badge) return;
    bool show_btn = _jump_btn_wanted && !_kb_visible;
    if (show_btn) {
        lv_obj_clear_flag(_jump_btn, LV_OBJ_FLAG_HIDDEN);
        if (_chat_input_bar) {
            lv_obj_update_layout(_chat_input_bar);
            lv_obj_align_to(_jump_btn, _chat_input_bar, LV_ALIGN_OUT_TOP_RIGHT, -12, -8);
        }
    } else {
        lv_obj_add_flag(_jump_btn, LV_OBJ_FLAG_HIDDEN);
    }
    if (show_btn && _jump_has_badge) {
        lv_obj_clear_flag(_jump_badge, LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(_jump_btn);
        lv_obj_align_to(_jump_badge, _jump_btn, LV_ALIGN_OUT_TOP_LEFT, -2, -2);
    } else {
        lv_obj_add_flag(_jump_badge, LV_OBJ_FLAG_HIDDEN);
    }
}

void ChatWindow::setJumpButtonState(bool visible, int unread_count)
{
    _jump_btn_wanted = visible;
    if (!_jump_btn || !_jump_badge) return;

    if (unread_count > 0) {
        char btxt[12];
        if (unread_count > 99) snprintf(btxt, sizeof(btxt), "99+");
        else snprintf(btxt, sizeof(btxt), "%d", unread_count);
        lv_label_set_text(_jump_badge, btxt);
        _jump_has_badge = true;
    } else {
        lv_label_set_text(_jump_badge, "");
        _jump_has_badge = false;
    }
    applyJumpButtonVisibility();
}

bool ChatWindow::findFirstSeqAbove(uint32_t after_seq, uint32_t *out_seq, int *out_logical_idx) const
{
    if (!_chat_messages) return false;

    int logical_idx = 0;
    uint32_t child_count = lv_obj_get_child_cnt(_chat_messages);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) continue;
        uint32_t s = (uint32_t)(intptr_t)lv_obj_get_user_data(child);
        if (s > 0 && s > after_seq) {
            if (out_seq) *out_seq = s;
            if (out_logical_idx) *out_logical_idx = logical_idx;
            return true;
        }
        logical_idx++;
    }
    return false;
}

bool ChatWindow::scrollToSeq(uint32_t seq, bool animate)
{
    if (!_chat_messages || seq == 0) return false;
    uint32_t child_count = lv_obj_get_child_cnt(_chat_messages);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) continue;
        if ((uint32_t)(intptr_t)lv_obj_get_user_data(child) == seq) {
            scrollChildToTopMargin(child, _unread_marker ? 40 : 8, animate);
            return true;
        }
    }
    return false;
}

bool ChatWindow::isScrolledToTop() const
{
    if (!_chat_messages) return false;
    return lv_obj_get_scroll_y(_chat_messages) <= 0;
}

bool ChatWindow::isScrolledToBottom(lv_coord_t margin) const
{
    if (!_chat_messages) return false;

    /* LVGL reports remaining distance to bottom directly. */
    return lv_obj_get_scroll_bottom(_chat_messages) <= margin;
}

void ChatWindow::showLoadingIndicator(bool at_top)
{
    if (!_loading_indicator) return;

    lv_label_set_text(_loading_indicator,
                      at_top ? (LV_SYMBOL_REFRESH " Loading older messages...")
                             : (LV_SYMBOL_REFRESH " Loading newer messages..."));
    lv_obj_clear_flag(_loading_indicator, LV_OBJ_FLAG_HIDDEN);
    if (at_top) {
        lv_obj_move_to_index(_loading_indicator, 0);
    } else {
        uint32_t cnt = lv_obj_get_child_cnt(_chat_messages);
        int32_t last = (cnt == 0) ? 0 : ((int32_t)cnt - 1);
        lv_obj_move_to_index(_loading_indicator, last);

        /* Keep loader visible above the input bar boundary while loading newer page. */
        lv_obj_update_layout(_chat_messages);
        lv_coord_t ind_y = lv_obj_get_y(_loading_indicator);
        lv_coord_t ind_h = lv_obj_get_height(_loading_indicator);
        lv_coord_t view_h = lv_obj_get_height(_chat_messages);
        lv_coord_t target_y = ind_y - (view_h - ind_h - 8);
        if (target_y < 0) target_y = 0;
        lv_obj_scroll_to_y(_chat_messages, target_y, LV_ANIM_OFF);
    }
    lv_obj_invalidate(_chat_messages);
    _isLoading = true;
}

void ChatWindow::hideLoadingIndicator()
{
    if (!_loading_indicator) return;
    lv_obj_add_flag(_loading_indicator, LV_OBJ_FLAG_HIDDEN);
    _isLoading = false;
}

void ChatWindow::setUnreadMarkerAt(int msg_index)
{
    if (!_chat_messages) return;

    clearUnreadMarker();

    lv_obj_update_layout(_chat_messages);
    lv_obj_t *target = getMessageChildByLogicalIndex(msg_index);
    if (!target) return;

    _unread_marker = lv_label_create(_chat_messages);
    lv_label_set_text(_unread_marker, "---- New messages ----");
    lv_obj_set_width(_unread_marker, _width - 24);
    lv_obj_set_style_text_align(_unread_marker, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(_unread_marker, _theme.colors.accent, 0);
    lv_obj_set_style_text_font(_unread_marker, _theme.fonts.small, 0);
    lv_obj_set_style_pad_top(_unread_marker, 6, 0);
    lv_obj_set_style_pad_bottom(_unread_marker, 6, 0);
    lv_obj_move_to_index(_unread_marker, lv_obj_get_index(target));
}

void ChatWindow::clearUnreadMarker()
{
    if (_unread_marker) {
        lv_obj_del(_unread_marker);
        _unread_marker = nullptr;
    }
}

void ChatWindow::scrollToUnreadMarker(bool animate)
{
    if (!_chat_messages || !_unread_marker) return;
    scrollChildToTopMargin(_unread_marker, 6, animate);
}

int ChatWindow::getLastVisibleMessageIndex() const
{
    if (!_chat_messages) return -1;

    lv_obj_update_layout(_chat_messages);
    lv_area_t view_area;
    lv_obj_get_coords(_chat_messages, &view_area);

    int last_visible_msg_index = -1;
    uint32_t child_count = lv_obj_get_child_cnt(_chat_messages);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(_chat_messages, (int32_t)i);
        if (!child || child == _loading_indicator || child == _unread_marker) {
            continue;
        }

        lv_area_t child_area;
        lv_obj_get_coords(child, &child_area);

        lv_coord_t inter_left = (child_area.x1 > view_area.x1) ? child_area.x1 : view_area.x1;
        lv_coord_t inter_top = (child_area.y1 > view_area.y1) ? child_area.y1 : view_area.y1;
        lv_coord_t inter_right = (child_area.x2 < view_area.x2) ? child_area.x2 : view_area.x2;
        lv_coord_t inter_bottom = (child_area.y2 < view_area.y2) ? child_area.y2 : view_area.y2;
        bool visible = (inter_left <= inter_right) && (inter_top <= inter_bottom);
        if (!visible) {
            continue;
        }

        int msg_index = (int)(intptr_t)lv_obj_get_user_data(child);
        /* user_data хранит публичный seq (1..N); временные пузыри с seq=0 не считаются прочитанными */
        if (msg_index > 0 && msg_index > last_visible_msg_index) {
            last_visible_msg_index = msg_index;
        }
    }

    return last_visible_msg_index;
}

/* ---- Keyboard ---- */

void ChatWindow::showKeyboard()
{
    if (_kb_visible || !_chat_keyboard) return;
    _kb_visible = true;
    lv_obj_clear_flag(_chat_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(_chat_keyboard, _chat_input);
    updateInputLayout();
    scrollToBottom(true);
    applyJumpButtonVisibility();
}

void ChatWindow::hideKeyboard()
{
    if (!_kb_visible || !_chat_keyboard) return;
    _kb_visible = false;
    lv_obj_add_flag(_chat_keyboard, LV_OBJ_FLAG_HIDDEN);
    updateInputLayout();
    scrollToBottom(true);
    applyJumpButtonVisibility();
}

/* ---- Input helpers ---- */

void ChatWindow::setInputMode(InputMode mode)
{
    _input_mode = mode;
    if (_chat_input) applyInputMode();
}

void ChatWindow::applyInputMode()
{
    if (!_chat_input) return;
    const bool one_line = (_input_mode == InputMode::OneLineScroll);
    /* Toggle through the opposite value so LVGL updates the inner label width. */
    lv_textarea_set_one_line(_chat_input, !one_line);
    lv_textarea_set_one_line(_chat_input, one_line);
    lv_obj_scroll_to(_chat_input, 0, 0, LV_ANIM_OFF);
    updateInputLayout();
}

void ChatWindow::updateInputLayout()
{
    if (!_chat_input || !_chat_input_bar || !_chat_messages) return;

    const lv_coord_t bar_pad = lv_obj_get_style_pad_top(_chat_input_bar, 0) +
                               lv_obj_get_style_pad_bottom(_chat_input_bar, 0);
    const lv_coord_t ta_v_extra = lv_obj_get_style_pad_top(_chat_input, 0) +
                                  lv_obj_get_style_pad_bottom(_chat_input, 0) +
                                  2 * lv_obj_get_style_border_width(_chat_input, 0);

    lv_coord_t ta_h = kInputMinHeight;
    if (_input_mode != InputMode::OneLineScroll) {
        lv_obj_set_width(_chat_input, _width - 68);
        lv_obj_update_layout(_chat_input);

        lv_obj_t *label = lv_obj_get_child(_chat_input, 0);
        const lv_font_t *font = lv_obj_get_style_text_font(_chat_input, 0);
        const lv_coord_t line_h = lv_font_get_line_height(font) +
                                  (label ? lv_obj_get_style_text_line_space(label, 0) : 0);
        const lv_coord_t lbl_h = label ? lv_obj_get_height(label) : line_h;
        const int lines = (lbl_h > 0 && line_h > 0)
                          ? (int)((lbl_h + line_h - 1) / line_h) : 1;
        const int limit = (_input_mode == InputMode::AutoGrow) ? kInputGrowMaxLines : kInputFixedLines;
        const int clamped_lines = LV_CLAMP(1, lines, limit);
        ta_h = clamped_lines * line_h + ta_v_extra;
        if (ta_h < kInputMinHeight) ta_h = kInputMinHeight;
    }

    lv_coord_t counter_reserve = 0;
    if (_input_counter_lbl) {
        lv_obj_update_layout(_input_counter_lbl);
        counter_reserve = lv_obj_get_height(_input_counter_lbl) + 4;
    }

    const lv_coord_t bar_h = ta_h + bar_pad;
    const lv_coord_t bottom_off = _kb_visible ? (_height * 40 / 100) : 10;
    const lv_coord_t msg_h = _height - kHeaderHeight - bar_h - counter_reserve - bottom_off;


    if (lv_obj_get_height(_chat_input) != ta_h || lv_obj_get_width(_chat_input) != _width - 68) {
        lv_obj_set_size(_chat_input, _width - 68, ta_h);
    }

    lv_obj_update_layout(_chat_input);
    lv_obj_t *label = lv_obj_get_child(_chat_input, 0);
    if (label) {
        const lv_font_t *font = lv_obj_get_style_text_font(_chat_input, 0);
        const lv_coord_t font_h = lv_font_get_line_height(font);
        const lv_coord_t lbl_h = lv_obj_get_height(label);
        const lv_coord_t view_h = lv_obj_get_content_height(_chat_input);

        lv_point_t cur_pos;
        lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(_chat_input), &cur_pos);

        lv_coord_t target_top = lv_obj_get_scroll_top(_chat_input);
        if (cur_pos.y < target_top) {
            target_top = cur_pos.y;
        } else if (cur_pos.y + font_h > target_top + view_h) {
            target_top = cur_pos.y + font_h - view_h;
        }
        const lv_coord_t max_top = (lbl_h > view_h) ? (lbl_h - view_h) : 0;
        target_top = LV_CLAMP(0, target_top, max_top);

        lv_obj_scroll_to_y(_chat_input, target_top, LV_ANIM_OFF);
        lv_obj_scroll_to_x(_chat_input, 0, LV_ANIM_OFF);
    }
    if (lv_obj_get_height(_chat_input_bar) != bar_h || lv_obj_get_width(_chat_input_bar) != _width) {
        lv_obj_set_size(_chat_input_bar, _width, bar_h);
    }
    lv_obj_align(_chat_input_bar, LV_ALIGN_BOTTOM_LEFT, 0, -bottom_off);

    if (lv_obj_get_height(_chat_messages) != msg_h || lv_obj_get_width(_chat_messages) != _width) {
        lv_obj_set_size(_chat_messages, _width, msg_h);
    }
    if (_input_counter_lbl) {
        lv_obj_update_layout(_chat_input_bar);
        lv_obj_align_to(_input_counter_lbl, _chat_input, LV_ALIGN_OUT_TOP_RIGHT, 0, -2);
    }
    applyJumpButtonVisibility();
}

void ChatWindow::setMaxMessageBytes(int max_bytes)
{
    _max_message_bytes = max_bytes > 0 ? max_bytes : 0;
    updateInputCounter();
}

void ChatWindow::updateInputCounter(bool highlight_full)
{
    if (!_input_counter_lbl) return;
    const int cur_bytes = _chat_input ? (int)strlen(lv_textarea_get_text(_chat_input)) : 0;
    char buf[32];
    if (_max_message_bytes > 0) {
        snprintf(buf, sizeof(buf), "%d / %d B", cur_bytes, _max_message_bytes);
    } else {
        snprintf(buf, sizeof(buf), "%d B", cur_bytes);
    }
    lv_label_set_text(_input_counter_lbl, buf);
    const bool warn = _max_message_bytes > 0 && (highlight_full || cur_bytes >= _max_message_bytes);
    lv_obj_set_style_text_color(_input_counter_lbl,
                                warn ? lv_color_hex(0xEF5350) : _theme.colors.text_dim, 0);
}

const char *ChatWindow::getInputText() const
{
    return _chat_input ? lv_textarea_get_text(_chat_input) : nullptr;
}

void ChatWindow::clearInput()
{
    if (_chat_input)
        lv_textarea_set_text(_chat_input, "");
}

/* ---- Static event callbacks ---- */

void ChatWindow::evtBack(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw) return;
    cw->hideKeyboard();
    if (cw->_on_back) cw->_on_back(cw->_ctx);
}

void ChatWindow::evtMenu(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw || !cw->_on_menu) return;
    cw->_on_menu(cw->_ctx);
}

void ChatWindow::evtSend(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw || !cw->_on_send) return;
    const char *text = cw->getInputText();
    if (!text || !*text) return;
    cw->_on_send(cw->_ctx, text);
}

void ChatWindow::evtClear(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (cw && cw->_on_clear) cw->_on_clear(cw->_ctx);
}

void ChatWindow::evtInputFocused(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (cw) cw->showKeyboard();
}

void ChatWindow::evtInputDefocused(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (cw) cw->hideKeyboard();
}

void ChatWindow::evtInputChanged(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (cw) {
        cw->updateInputCounter();
        cw->updateInputLayout();
    }
}

static size_t utf8BytesFit(const char *s, size_t max_bytes)
{
    size_t used = 0;
    size_t i = 0;
    while (s[i] != '\0') {
        const unsigned char c = (unsigned char)s[i];
        size_t ch_len = 1;
        if ((c & 0xE0u) == 0xC0u) ch_len = 2;
        else if ((c & 0xF0u) == 0xE0u) ch_len = 3;
        else if ((c & 0xF8u) == 0xF0u) ch_len = 4;
        if (used + ch_len > max_bytes) break;
        used += ch_len;
        i += ch_len;
    }
    return used;
}

void ChatWindow::evtInputInsert(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw || cw->_max_message_bytes <= 0 || !cw->_chat_input) return;

    const char *ins = (const char *)lv_event_get_param(e);
    if (!ins || !*ins) return;
    /* lv_textarea_del_char внутри шлёт LV_EVENT_INSERT с LV_KEY_DEL — удаление не блокируем. */
    if ((ins[0] == LV_KEY_DEL || ins[0] == LV_KEY_BACKSPACE) && ins[1] == '\0') return;

    const size_t cur_bytes = strlen(lv_textarea_get_text(cw->_chat_input));
    const size_t limit_bytes = (size_t)cw->_max_message_bytes;
    const size_t room_bytes = (cur_bytes < limit_bytes) ? (limit_bytes - cur_bytes) : 0;

    const size_t ins_len = strlen(ins);
    if (ins_len <= room_bytes) return;

    const size_t fit = utf8BytesFit(ins, room_bytes);
    static char s_replacement[256];
    size_t n = fit;
    if (n >= sizeof(s_replacement)) n = sizeof(s_replacement) - 1;
    memcpy(s_replacement, ins, n);
    s_replacement[n] = '\0';

    lv_textarea_set_insert_replace(cw->_chat_input, s_replacement);
    cw->updateInputCounter(true);
}

void ChatWindow::evtKeyboard(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        /* Enter pressed → trigger send */
        const char *text = cw->getInputText();
        if (text && *text && cw->_on_send)
            cw->_on_send(cw->_ctx, text);
    } else {
        cw->hideKeyboard();
    }
}

void ChatWindow::evtGesture(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw) return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_LEFT) {
        cw->hideKeyboard();
        if (cw->_on_back) cw->_on_back(cw->_ctx);
    }
}

void ChatWindow::evtJump(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (cw && cw->_on_jump) cw->_on_jump(cw->_ctx);
}

void ChatWindow::evtScroll(lv_event_t *e)
{
    ChatWindow *cw = (ChatWindow *)lv_event_get_user_data(e);
    if (!cw || !cw->_chat_messages) return;
    if (cw->_on_scroll) cw->_on_scroll(cw->_ctx);
    if (!cw->_on_load_more || cw->_isLoading || cw->_load_more_pending) return;

    lv_coord_t scroll_y = lv_obj_get_scroll_y(cw->_chat_messages);
    lv_coord_t scroll_bottom = lv_obj_get_scroll_bottom(cw->_chat_messages);

    /* Re-arm top loader only after user leaves the top boundary. */
    if (scroll_y > 8) {
        cw->_top_load_armed = true;
    }

    /* Re-arm bottom loader only after user leaves the bottom boundary. */
    if (scroll_bottom > 8) {
        cw->_bottom_load_armed = true;
    }

    if (cw->isScrolledToTop() && cw->_top_load_armed) {
        cw->_top_load_armed = false;
        cw->_load_more_pending = true;
        cw->_pending_load_is_older = true;
        lv_async_call(asyncLoadMore, cw);
        return;
    }

    if (cw->isScrolledToBottom(2) && cw->_bottom_load_armed) {
        cw->_bottom_load_armed = false;
        cw->_load_more_pending = true;
        cw->_pending_load_is_older = false;
        lv_async_call(asyncLoadMore, cw);
    }
}

void ChatWindow::asyncLoadMore(void *user_data)
{
    ChatWindow *cw = (ChatWindow *)user_data;
    if (!cw) return;

    if (!cw->_chat_messages || !cw->_on_load_more || cw->_isLoading) {
        cw->_load_more_pending = false;
        return;
    }

    cw->_on_load_more(cw->_ctx, cw->_pending_load_is_older);
    cw->_load_more_pending = false;
}
