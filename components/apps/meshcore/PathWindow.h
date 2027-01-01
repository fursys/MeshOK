/*
 * PathWindow.h — Self-contained LVGL screen for displaying a message's
 * repeater path (list of hops).
 *
 * Shows:
 *   • A header with a back button (← symbol) and title "Message Path".
 *   • A summary card: sender name, time, reported path length.
 *   • A scrollable list of hop cards: hop number, repeater name/ID.
 *
 * Navigation:
 *   • Back button in the header.
 *   • Right-edge swipe (LV_DIR_LEFT gesture) — same as ChatWindow.
 *
 * Multi-byte hash support:
 *   The hop byte size is determined from the path_len_enc field of the
 *   stored message (MeshCore v1.11+ encoding, bits [7:6] = size code).
 *   When matching a hop prefix to known contacts, the first hash_size
 *   bytes of the hop identifier are compared to the first hash_size bytes
 *   of the contact's public key.
 *
 * Usage:
 *   1. PathWindow pw;
 *   2. pw.build(scr, w, h, &msg, theme, onBack, ctx);
 *   3. pw.destroy();   (also called from destructor)
 */
#pragma once

#include "lvgl.h"
#include "meshcore_types.h"
#include "ChatTheme.h"

static inline uint8_t mc_ui_path_hash_count(uint8_t path_len) { return (uint8_t)(path_len & 0x3F); }
static inline uint8_t mc_ui_path_hash_size(uint8_t path_len) { return (uint8_t)(((path_len >> 6) & 0x03) + 1); }

#include <stdio.h>
#include <time.h>
#include <string.h>

class PathWindow {
public:
    /** Called when the user navigates back (back button or left swipe). */
    using BackCallback = void (*)(void *ctx);
    using ResolveHopCb = bool (*)(void *cb_ctx, const uint8_t *id_bytes, uint8_t hash_size,
                                  char *out_name, size_t out_size);

    PathWindow();
    ~PathWindow();

    /**
     * @brief Build the path screen as a child of @p screen.
     *
     * @param screen   Parent screen to attach the overlay to.
     * @param w        Available pixel width.
     * @param h        Available pixel height.
     * @param msg      Message whose path to display. The pointer (and the
     *                 mc_contact data in storage) must remain valid for the
     *                 lifetime of the PathWindow.
     * @param theme    Visual theme (colours + font pointers).
     * @param on_back  Back callback (may be nullptr).
     * @param ctx      Opaque context pointer forwarded to on_back.
     */
    void build(lv_obj_t         *screen,
               lv_coord_t        w,
               lv_coord_t        h,
               const mc_message_view_t *msg,
               const ChatTheme  &theme,
               BackCallback      on_back,
               void             *ctx);

    /**
     * @brief Destroy all LVGL objects and reset internal state.
     *
     * Safe to call even if build() was never called.
     */
    void destroy();

    /** Returns the top-level overlay object (nullptr if not built). */
    lv_obj_t *getRoot() const { return _root; }

    /** Передать snapshot-резолвер имён hop (вызывается синхронно в build()). */
    void setResolver(ResolveHopCb cb, void *cb_ctx) { _resolve_cb = cb; _resolve_ctx = cb_ctx; }

private:
    lv_obj_t   *_root;
    lv_coord_t  _width;
    lv_coord_t  _height;
    BackCallback _on_back;
    void        *_ctx;
    ResolveHopCb _resolve_cb = nullptr;
    void        *_resolve_ctx = nullptr;

    /* ---- Helpers ---- */
    void buildHopList(lv_obj_t *container, const mc_message_view_t *msg,
                      const ChatTheme &theme);

    /* ---- Static LVGL event callbacks ---- */
    static void evtBack(lv_event_t *e);
    static void evtGesture(lv_event_t *e);
};

#define PATH_WINDOW_HEADER_H 48

inline PathWindow::PathWindow()
    : _root(nullptr), _width(0), _height(0), _on_back(nullptr), _ctx(nullptr)
{
}

inline PathWindow::~PathWindow()
{
    destroy();
}

inline void PathWindow::build(lv_obj_t *screen,
                              lv_coord_t w,
                              lv_coord_t h,
                              const mc_message_view_t *msg,
                              const ChatTheme &theme,
                              BackCallback on_back,
                              void *ctx)
{
    _width = w;
    _height = h;
    _on_back = on_back;
    _ctx = ctx;

    _root = lv_obj_create(screen);
    lv_obj_set_size(_root, w, h);
    lv_obj_align(_root, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(_root, theme.colors.bg, 0);
    lv_obj_set_style_border_width(_root, 0, 0);
    lv_obj_set_style_radius(_root, 0, 0);
    lv_obj_set_style_pad_all(_root, 0, 0);
    lv_obj_clear_flag(_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_root, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(_root, evtGesture, LV_EVENT_GESTURE, this);

    lv_obj_t *header = lv_obj_create(_root);
    lv_obj_set_size(header, w, PATH_WINDOW_HEADER_H);
    lv_obj_align(header, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(header, theme.colors.surface, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_radius(header, 0, 0);
    lv_obj_set_style_pad_all(header, 4, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back_btn = lv_btn_create(header);
    lv_obj_set_size(back_btn, 40, 36);
    lv_obj_align(back_btn, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(back_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(back_btn, 0, 0);
    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(back_lbl, theme.colors.text, 0);
    lv_obj_set_style_text_font(back_lbl, theme.fonts.title, 0);
    lv_obj_center(back_lbl);
    lv_obj_add_event_cb(back_btn, evtBack, LV_EVENT_CLICKED, this);

    lv_obj_t *title_lbl = lv_label_create(header);
    lv_label_set_text(title_lbl, "Message Path");
    lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title_lbl, w - 60);
    lv_obj_set_style_text_color(title_lbl, theme.colors.text, 0);
    lv_obj_set_style_text_font(title_lbl, theme.fonts.title, 0);
    lv_obj_align(title_lbl, LV_ALIGN_LEFT_MID, 48, 0);

    lv_obj_t *scroll = lv_obj_create(_root);
    lv_obj_set_size(scroll, w, h - PATH_WINDOW_HEADER_H);
    lv_obj_align(scroll, LV_ALIGN_TOP_LEFT, 0, PATH_WINDOW_HEADER_H);
    lv_obj_set_style_bg_color(scroll, theme.colors.bg, 0);
    lv_obj_set_style_border_width(scroll, 0, 0);
    lv_obj_set_style_pad_all(scroll, 12, 0);
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(scroll, 10, 0);

    lv_obj_t *card = lv_obj_create(scroll);
    lv_obj_set_width(card, w - 24);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, theme.colors.surface, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 4, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card_title = lv_label_create(card);
    lv_label_set_text(card_title, "Message details");
    lv_obj_set_style_text_color(card_title, theme.colors.text, 0);
    lv_obj_set_style_text_font(card_title, theme.fonts.small, 0);

    auto add_row = [&](const char *label, const char *value) {
        lv_obj_t *row = lv_obj_create(card);
        lv_obj_set_width(row, w - 44);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, label);
        lv_obj_set_width(lbl, 80);
        lv_obj_set_style_text_color(lbl, theme.colors.text_dim, 0);
        lv_obj_set_style_text_font(lbl, theme.fonts.tiny, 0);

        lv_obj_t *val = lv_label_create(row);
        lv_label_set_text(val, value);
        lv_obj_set_style_text_color(val, theme.colors.text, 0);
        lv_obj_set_style_text_font(val, theme.fonts.small, 0);
        lv_label_set_long_mode(val, LV_LABEL_LONG_CLIP);
        lv_obj_set_flex_grow(val, 1);
    };

    add_row("From:", (msg->sender_name[0] != '\0') ? msg->sender_name : "(unknown)");

    char ts_buf[16];
    time_t t = (time_t)msg->timestamp;
    struct tm tmv;
    localtime_r(&t, &tmv);
    snprintf(ts_buf, sizeof(ts_buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    add_row("Time:", ts_buf);

    uint8_t hash_count = mc_ui_path_hash_count(msg->path_len_enc);
    uint8_t hash_size = mc_ui_path_hash_size(msg->path_len_enc);
    char path_buf[32];
    if (hash_count == 0) {
        snprintf(path_buf, sizeof(path_buf), "Direct / no hops");
    } else {
        snprintf(path_buf, sizeof(path_buf), "%d hop%s (%d-byte ID)",
                 (int)hash_count, hash_count == 1 ? "" : "s", (int)hash_size);
    }
    add_row("Path:", path_buf);

    lv_obj_t *hops_title = lv_label_create(scroll);
    lv_label_set_text(hops_title, "Repeater hops");
    lv_obj_set_style_text_color(hops_title, theme.colors.text, 0);
    lv_obj_set_style_text_font(hops_title, theme.fonts.small, 0);

    buildHopList(scroll, msg, theme);
}

inline void PathWindow::buildHopList(lv_obj_t *container,
                                     const mc_message_view_t *msg,
                                     const ChatTheme &theme)
{
    uint8_t hash_count = mc_ui_path_hash_count(msg->path_len_enc);
    uint8_t hash_size = mc_ui_path_hash_size(msg->path_len_enc);

    if (hash_count == 0 || hash_size < 1 || hash_size > 3) {
        lv_obj_t *empty = lv_label_create(container);
        lv_label_set_text(empty, "No hop data recorded for this message.");
        lv_obj_set_style_text_color(empty, theme.colors.text_dim, 0);
        lv_obj_set_style_text_font(empty, theme.fonts.small, 0);
        return;
    }

    for (int hop = 0; hop < (int)hash_count; hop++) {
        if ((hop + 1) * hash_size > MC_CLIENT_MAX_PATH) break;
        const uint8_t *hop_id = msg->path_bytes + (hop * hash_size);
        char hop_name[MC_CLIENT_MAX_NAME] = {0};
        bool matched = _resolve_cb && _resolve_cb(_resolve_ctx, hop_id, hash_size,
                                                  hop_name, sizeof(hop_name));

        char id_hex[16] = "";
        int written = 0;
        for (int b = 0; b < (int)hash_size && b < 3; b++) {
            written += snprintf(id_hex + written, sizeof(id_hex) - written, "%02X", hop_id[b]);
        }
        if (hash_size > 3) {
            snprintf(id_hex + written, sizeof(id_hex) - written, "...");
        }

        lv_obj_t *hop_card = lv_obj_create(container);
        lv_obj_set_width(hop_card, _width - 24);
        lv_obj_set_height(hop_card, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(hop_card, theme.colors.surface, 0);
        lv_obj_set_style_radius(hop_card, 8, 0);
        lv_obj_set_style_border_width(hop_card, 0, 0);
        lv_obj_set_style_pad_all(hop_card, 10, 0);
        lv_obj_clear_flag(hop_card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *av = lv_obj_create(hop_card);
        lv_obj_set_size(av, 32, 32);
        lv_obj_align(av, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(av, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(av, theme.colors.primary, 0);
        lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(av, 0, 0);
        lv_obj_set_style_pad_all(av, 0, 0);
        lv_obj_clear_flag(av, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *av_lbl = lv_label_create(av);
        char hop_num[4];
        snprintf(hop_num, sizeof(hop_num), "%d", hop + 1);
        lv_label_set_text(av_lbl, hop_num);
        lv_obj_set_style_text_color(av_lbl, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_font(av_lbl, theme.fonts.tiny, 0);
        lv_obj_center(av_lbl);

        const char *disp_name = (matched && hop_name[0] != '\0') ? hop_name : "Unknown repeater";
        lv_obj_t *name_lbl = lv_label_create(hop_card);
        lv_label_set_text(name_lbl, disp_name);
        lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name_lbl, _width - 24 - 32 - 20);
        lv_obj_set_style_text_color(name_lbl, matched ? theme.colors.text : theme.colors.text_dim, 0);
        lv_obj_set_style_text_font(name_lbl, theme.fonts.normal, 0);
        lv_obj_align(name_lbl, LV_ALIGN_TOP_LEFT, 42, 0);

        char id_line[32];
        snprintf(id_line, sizeof(id_line), "ID: %s", id_hex);
        lv_obj_t *id_lbl = lv_label_create(hop_card);
        lv_label_set_text(id_lbl, id_line);
        lv_obj_set_style_text_color(id_lbl, theme.colors.text_dim, 0);
        lv_obj_set_style_text_font(id_lbl, theme.fonts.tiny, 0);
        lv_obj_align(id_lbl, LV_ALIGN_TOP_LEFT, 42, 20);
    }
}

inline void PathWindow::destroy()
{
    if (_root) {
        lv_obj_del(_root);
        _root = nullptr;
    }
    _on_back = nullptr;
    _ctx = nullptr;
}

inline void PathWindow::evtBack(lv_event_t *e)
{
    PathWindow *pw = static_cast<PathWindow *>(lv_event_get_user_data(e));
    if (pw && pw->_on_back) {
        pw->_on_back(pw->_ctx);
    }
}

inline void PathWindow::evtGesture(lv_event_t *e)
{
    PathWindow *pw = static_cast<PathWindow *>(lv_event_get_user_data(e));
    if (!pw) return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    if (lv_indev_get_gesture_dir(indev) == LV_DIR_LEFT && pw->_on_back) {
        pw->_on_back(pw->_ctx);
    }
}
