/*
 * ChatBubble.h — Factory function for a single LVGL chat message bubble.
 *
 * Handles:
 *   • Incoming / outgoing alignment
 *   • Highlighted sender name (incoming only)
 *   • Reply detection: if message text starts with "@[user name]" (or legacy
 *     "@Name") the target part is displayed on the same line as sender name,
 *     both highlighted.
 *   • Message body on a new line within the bubble
 *   • Timestamp footer (dd.MM.yyyy hh:mm)
 */
#pragma once

#include "lvgl.h"
#include "meshcore_types.h"
#include "ChatTheme.h"

/**
 * Callback invoked when the user taps a message bubble to view its path.
 * @param ctx   Opaque user context passed to chat_bubble_create.
 * @param msg   Pointer to the tapped message (stable for the chat session).
 */
using PathBubbleCb = void (*)(void *ctx, const mc_message_view_t *msg);

/**
 * @brief Create one message bubble inside a flex-column parent container.
 *
 * @param parent      The LVGL flex-column messages container.
 * @param msg         Pointer to the message data.
 * @param parent_w    Pixel width of the parent container (used to size
 *                    the bubble to at most 75 % of it).
 * @param theme       Visual theme (colours + fonts).
 * @return            The outer row wrapper lv_obj_t* that was added to parent.
 */
lv_obj_t *chat_bubble_create(lv_obj_t *parent,
                              const mc_message_view_t *msg,
                              lv_coord_t parent_w,
                              const ChatTheme &theme,
                              PathBubbleCb on_path = nullptr,
                              void *path_ctx = nullptr);
