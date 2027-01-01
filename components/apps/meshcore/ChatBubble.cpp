/*
 * ChatBubble.cpp — LVGL message bubble factory implementation.
 *
 * Bubble structure (flex-column):
 *
 *   bubble
 *   ├── header_row (flex-row, rendered only when sender name or reply present)
 *   │    ├── sender_lbl   — sender name (incoming only, accent colour)
 *   │    └── reply_lbl    — @target     (when text starts with @Name, reply colour)
 *   ├── body_lbl          — remaining message text (normal colour, wrapped)
 *   └── time_lbl          — "dd.MM.yyyy hh:mm" (dimmed, right-aligned)
 */

#include "ChatBubble.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

/* ---- Internal helpers ---- */

/**
 * @brief Split a message into reply-target and body.
 *
 * If text starts with "@Name " (@ followed by non-space chars, then a space)
 * the function fills reply_to with "@Name" and body with the rest.
 * Otherwise reply_to is empty and body equals text.
 */
static void parse_reply(const char *text,
                         char *reply_to, size_t reply_to_sz,
                         char *body,     size_t body_sz)
{
    reply_to[0] = '\0';
    if (!text) { body[0] = '\0'; return; }

    /* Preferred format: @[user name] ... */
    if (text[0] == '@' && text[1] == '[') {
        const char *end_br = strchr(text + 2, ']');
        if (end_br) {
            size_t token_len = (size_t)(end_br - text + 1); /* include ']' */
            if (token_len < reply_to_sz) {
                memcpy(reply_to, text, token_len);
                reply_to[token_len] = '\0';
            }

            const char *rest = end_br + 1;
            if (*rest == ' ') rest++;  /* optional space after token */
            snprintf(body, body_sz, "%s", rest);
            return;
        }
    }

    /* Backward-compatible format: @Name ... */
    if (text[0] == '@') {
        /* Find first space after the @name token */
        const char *sp = strchr(text, ' ');
        /* Require at least one character between '@' and the space */
        if (sp && sp > text + 1) {
            size_t name_len = (size_t)(sp - text);
            if (name_len < reply_to_sz) {
                memcpy(reply_to, text, name_len);
                reply_to[name_len] = '\0';
            }
            /* Body is everything after the space */
            snprintf(body, body_sz, "%s", sp + 1);
            return;
        }
    }

    /* Not a reply — body is the whole text */
    snprintf(body, body_sz, "%s", text);
}

/**
 * @brief Split channel-formatted text "Sender: body" into sender/body.
 *
 * MeshCore GRP_TXT packets store incoming channel text in this format.
 * This helper is used only when msg->sender_name is empty.
 */
static void split_embedded_sender(const char *text,
                                  char *sender, size_t sender_sz,
                                  char *body,   size_t body_sz)
{
    sender[0] = '\0';
    body[0] = '\0';
    if (!text) return;

    const char *sep = strstr(text, ": ");
    if (!sep) {
        snprintf(body, body_sz, "%s", text);
        return;
    }

    size_t sender_len = (size_t)(sep - text);
    if (sender_len == 0 || sender_len >= sender_sz) {
        snprintf(body, body_sz, "%s", text);
        return;
    }

    memcpy(sender, text, sender_len);
    sender[sender_len] = '\0';
    snprintf(body, body_sz, "%s", sep + 2);
}

static void format_time_from_ts(uint32_t ts, char *buf, size_t len)
{
    time_t t = (time_t)ts;
    struct tm tmv;
    localtime_r(&t, &tmv);
    snprintf(buf, len, "%02d.%02d.%04d %02d:%02d",
             tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900,
             tmv.tm_hour, tmv.tm_min);
}

/* ---- Public factory ---- */

/* ---- Path-tap callback context (heap-allocated per tappable bubble) ---- */
struct PathEvtCtx {
    PathBubbleCb on_path;
    void *ctx;
    mc_message_view_t msg;
};

static void evtBubblePathClicked(lv_event_t *e)
{
    auto *pctx = static_cast<PathEvtCtx *>(lv_event_get_user_data(e));
    if (pctx && pctx->on_path) pctx->on_path(pctx->ctx, &pctx->msg);
}

static void evtBubblePathDelete(lv_event_t *e)
{
    delete static_cast<PathEvtCtx *>(lv_event_get_user_data(e));
}

lv_obj_t *chat_bubble_create(lv_obj_t *parent,
                              const mc_message_view_t *msg,
                              lv_coord_t parent_w,
                              const ChatTheme &theme,
                              PathBubbleCb on_path,
                              void *path_ctx)
{
    bool is_mine = msg->is_outgoing;

    char sender[MC_CLIENT_MAX_NAME + 1] = "";
    char content[MC_CLIENT_MAX_TEXT] = "";

    if (!is_mine && msg->sender_name[0] != '\0') {
        snprintf(sender, sizeof(sender), "%s", msg->sender_name);
        snprintf(content, sizeof(content), "%s", msg->text);
    } else if (!is_mine) {
        /* Incoming channel fallback: parse "Sender: body" from text */
        split_embedded_sender(msg->text, sender, sizeof(sender),
                              content, sizeof(content));
    } else {
        snprintf(content, sizeof(content), "%s", msg->text);
    }

    /* ---- Transparent wrapper row (full parent width) ---- */
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_width(row, parent_w);
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Parse reply target ---- */
    char reply_to[MC_CLIENT_MAX_NAME + 1] = "";
    char body[MC_CLIENT_MAX_TEXT]     = "";
    parse_reply(content, reply_to, sizeof(reply_to), body, sizeof(body));

    bool has_sender  = (!is_mine && sender[0] != '\0');
    bool has_reply   = (reply_to[0] != '\0');
    bool has_header  = (has_sender || has_reply);

    /* ---- Bubble geometry ---- */
    int max_w     = (int)parent_w * 75 / 100;
    int inner_w   = max_w - 20;   /* content width (10 px padding each side) */

    /* ---- Bubble container ---- */
    lv_obj_t *bubble = lv_obj_create(row);
    lv_obj_set_width(bubble, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(bubble, max_w, 0);
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(bubble,
                               is_mine ? theme.colors.bubble_my
                                       : theme.colors.bubble_in, 0);
    lv_obj_set_style_radius(bubble, 12, 0);
    lv_obj_set_style_pad_all(bubble, 10, 0);
    lv_obj_set_style_border_width(bubble, 0, 0);
    lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bubble, 3, 0);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

    if (is_mine)
        lv_obj_align(bubble, LV_ALIGN_RIGHT_MID, 0, 0);
    else
        lv_obj_align(bubble, LV_ALIGN_LEFT_MID, 0, 0);

    /* ---- Header row: sender name [space] @reply_target ---- */
    if (has_header) {
        lv_obj_t *hrow = lv_obj_create(bubble);
        lv_obj_set_width(hrow, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(hrow, inner_w, 0);
        lv_obj_set_height(hrow, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(hrow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(hrow, 0, 0);
        lv_obj_set_style_pad_all(hrow, 0, 0);
        lv_obj_set_flex_flow(hrow, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(hrow, 6, 0);
        lv_obj_set_style_flex_main_place(hrow, LV_FLEX_ALIGN_START, 0);
        lv_obj_clear_flag(hrow, LV_OBJ_FLAG_SCROLLABLE);

        /* Sender name (incoming only) */
        if (has_sender) {
            lv_obj_t *sl = lv_label_create(hrow);
            lv_label_set_text(sl, sender);
            lv_obj_set_style_text_color(sl, theme.colors.sender, 0);
            lv_obj_set_style_text_font(sl, theme.fonts.small, 0);
        }

        /* @reply_target (for both incoming and outgoing replies) */
        if (has_reply) {
            lv_obj_t *rl = lv_label_create(hrow);
            lv_label_set_text(rl, reply_to);
            lv_obj_set_style_text_color(rl, theme.colors.reply_target, 0);
            lv_obj_set_style_text_font(rl, theme.fonts.small, 0);
        }
    }

    /* ---- Message body ---- */
    lv_obj_t *txt = lv_label_create(bubble);
    /* Use the parsed body when this is a reply, otherwise the full text */
    lv_label_set_text(txt, has_reply ? body : content);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(txt, inner_w);
    lv_obj_set_style_text_color(txt, theme.colors.text, 0);
    lv_obj_set_style_text_font(txt, theme.fonts.normal, 0);

    /* ---- Timestamp + статус исходящего (обновляется при перерисовке из store) ---- */
    char ts[20];
    char ts_line[64];
    format_time_from_ts(msg->timestamp, ts, sizeof(ts));
    ts_line[0] = '\0';
    if (is_mine) {
        const char *st_txt = "";
        switch (msg->status) {
        case MC_MSG_STATUS_PENDING:   st_txt = "Sending..."; break;
        case MC_MSG_STATUS_SENT:      st_txt = "Sent"; break;
        case MC_MSG_STATUS_DELIVERED: st_txt = "Delivered"; break;
        case MC_MSG_STATUS_FAILED:    st_txt = "Failed"; break;
        default:                      st_txt = ""; break;
        }
        if (st_txt[0]) snprintf(ts_line, sizeof(ts_line), "%s  %s", ts, st_txt);
    }
    lv_obj_t *tl = lv_label_create(bubble);
    lv_label_set_text(tl, ts_line[0] ? ts_line : ts);
    lv_obj_set_style_text_color(tl, theme.colors.text_dim, 0);
    lv_obj_set_style_text_font(tl, theme.fonts.tiny, 0);
    lv_obj_set_width(tl, inner_w);
    lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_RIGHT, 0);

    /* Wire path-tap callback on the bubble if message is incoming with path data */
    if (on_path && !is_mine && msg->path_len_enc != 0) {
        lv_obj_add_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
        auto *pctx = new PathEvtCtx{on_path, path_ctx, *msg};
        lv_obj_add_event_cb(bubble, evtBubblePathClicked, LV_EVENT_CLICKED, pctx);
        lv_obj_add_event_cb(bubble, evtBubblePathDelete, LV_EVENT_DELETE, pctx);
        /* Highlight tappable bubbles with a subtle border indicator */
        lv_obj_set_style_border_width(bubble, 1, 0);
        lv_obj_set_style_border_color(bubble, lv_color_hex(0x4CAF50), 0);
    }

    return row;
}
