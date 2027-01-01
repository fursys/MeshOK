/*
 * ChatWindow.h — Self-contained LVGL chat screen.
 *
 * Encapsulates the entire chat UI (header, scrollable message area, input bar,
 * on-screen keyboard) and exposes a minimal API to the application layer.
 *
 * Usage:
 *   1. Construct: ChatWindow win;
 *   2. Open:      win.build(scr, w, h, "Alice", theme, onSend, onBack, onClear, ctx);
 *   3. Populate:  win.loadMessages(msgs, count);  win.scrollToBottom(false);
 *   4. Stream:    win.addBubble(&msg);
 *   5. Close:     win.destroy();  (also called from destructor)
 *
 * Both contact DM chats and channel group chats use the same ChatWindow.
 */
#pragma once

#include "lvgl.h"
#include "meshcore_types.h"
#include "ChatTheme.h"

class ChatWindow {
public:
    /* ---- Callback types ---- */

    /** Called when the user sends a message (send button or keyboard Enter). */
    using SendCallback  = void (*)(void *ctx, const char *text);

    /** Called when the user navigates back (back button or left swipe). */
    using BackCallback  = void (*)(void *ctx);

    /** Called when the user clears the chat history (trash button). */
    using ClearCallback = void (*)(void *ctx);

    /** Called when the user taps a message bubble to view its path. */
    using PathCallback  = void (*)(void *ctx, const mc_message_view_t *msg);

    /**
     * Called when the user reaches a chat edge and requests another page.
     * is_older=true  -> load older messages (scrolling up)
     * is_older=false -> load newer messages (scrolling down)
     */
    using LoadMoreCallback = void (*)(void *ctx, bool is_older);

    /** Called when the user taps the three-dots menu button in the chat header. */
    using MenuCallback = void (*)(void *ctx);

    /** Called when the user taps the floating Telegram-style jump button. */
    using JumpCallback = void (*)(void *ctx);

    /** Called on message area scroll (for jump button visibility updates). */
    using ScrollStateCallback = void (*)(void *ctx);

    /* ---- Lifecycle ---- */

    ChatWindow();
    ~ChatWindow();

    /**
     * @brief Build the chat UI as a child of @p screen.
     *
     * @param screen      Parent screen to attach the chat overlay to.
     * @param w           Available pixel width.
     * @param h           Available pixel height.
     * @param title       Header text (contact name or channel name).
     * @param theme       Visual theme (colours + font pointers).
     * @param on_send     Send callback (may be nullptr).
     * @param on_back     Back callback (may be nullptr).
     * @param on_clear    Clear callback (may be nullptr).
     * @param on_path     Path callback (may be nullptr).
     * @param on_load_more Callback when user scrolls to top (may be nullptr).
     * @param ctx         Opaque context pointer forwarded to every callback.
     */
    void build(lv_obj_t     *screen,
               lv_coord_t    w,
               lv_coord_t    h,
               const char   *title,
               const ChatTheme &theme,
               SendCallback  on_send,
               BackCallback  on_back,
               ClearCallback on_clear,
               PathCallback  on_path,
               LoadMoreCallback on_load_more,
               void         *ctx);

    /**
     * @brief Destroy all LVGL objects and reset internal state.
     *
     * Safe to call even if build() was never called.
     */
    void destroy();

    /* ---- Message management ---- */

    /** Append a single bubble to the messages area. */
    void addBubble(const mc_message_view_t *msg);

    /**
     * @brief Clear the messages area and render @p count messages.
     *
     * Shows an "empty" placeholder when count == 0.
     */
    void loadMessages(const mc_message_view_t *msgs, int count);

    /** Scroll the messages area to the very bottom. */
    void scrollToBottom(bool animate);

    /**
     * @brief Remove all child widgets from the messages area.
     *
     * Call this before calling loadMessages() with fresh data
     * (e.g. after clearing chat history).
     */
    void clearMessages();

    /**
     * @brief Prepend older messages to the top of the list.
     *
     * @param msgs        Array of older messages to prepend.
     * @param count       Number of messages in the array.
     * @param has_more    True if there are even older messages available.
     */
    void prependMessages(const mc_message_view_t *msgs, int count, bool has_more,
                         int *trimmed_from_bottom = nullptr);

    /**
     * @brief Append newer messages to the bottom of the list.
     *
     * @param msgs        Array of newer messages to append.
     * @param count       Number of messages in the array.
     * @param has_more    True if there are even newer messages available.
     */
    void appendMessages(const mc_message_view_t *msgs, int count, bool has_more,
                        int *trimmed_from_top = nullptr);

    /** Insert/remove unread marker before a logical message index. */
    void setUnreadMarkerAt(int msg_index);
    void clearUnreadMarker();
    void scrollToUnreadMarker(bool animate);

    /** Floating jump-to-unread / jump-to-bottom button (child of root, survives clearMessages). */
    void setJumpButtonCallbacks(JumpCallback on_jump, ScrollStateCallback on_scroll);
    void setJumpButtonState(bool visible, int unread_count);
    /** Find first rendered bubble with seq > after_seq (skips placeholders/marker). */
    bool findFirstSeqAbove(uint32_t after_seq, uint32_t *out_seq, int *out_logical_idx) const;
    /** Scroll directly to a rendered bubble with given seq (>0). */
    bool scrollToSeq(uint32_t seq, bool animate);
    /** Максимальный видимый seq (1..N); -1 если реальных записей не видно. */
    int getLastVisibleMessageIndex() const;

    /**
     * @brief Scroll to a specific message index.
     * @param msg_index   Index of the message to scroll to (0 = oldest loaded).
     * @param animate     Whether to animate the scroll.
     */
    void scrollToMessage(int msg_index, bool animate);

    /**
     * @brief Check if the user has scrolled to the top (to trigger load more).
     * @return True if scrolled to the very top.
     */
    bool isScrolledToTop() const;

    /**
     * @brief Check if the user is scrolled to the bottom (viewing latest messages).
     * @param margin  Pixel margin from bottom to consider as "at bottom" (default 50px).
     * @return True if scrolled near the bottom.
     */
    bool isScrolledToBottom(lv_coord_t margin = 50) const;

    /**
     * @brief Show/hide a loading indicator at the top.
     */
    void showLoadingIndicator(bool at_top = true);
    void hideLoadingIndicator();

    /**
     * @brief Get the messages container object (for external manipulation).
     */
    lv_obj_t *getMessagesContainer() const { return _chat_messages; }

    /** Число логических пузырей (без индикатора загрузки и маркера непрочитанных). */
    int renderedMessageCount(void) const { return getLogicalMessageCount(); }

    /* ---- Keyboard ---- */

    void showKeyboard();
    void hideKeyboard();
    bool isKbVisible() const { return _kb_visible; }

    /* ---- Input field ---- */

    /** Режим размера поля ввода (свойство поля, задаётся под конкретную задачу). */
    enum class InputMode : uint8_t {
        OneLineScroll,   /**< Одна строка фиксированной высоты, горизонтальный скролл. */
        MultiLineScroll, /**< Перенос строк, фиксированная многострочная высота, вертикальный скролл. */
        AutoGrow         /**< Перенос строк, рост высоты до лимита, затем вертикальный скролл. */
    };

    /** Задать режим поля ввода (можно вызывать до или после build). */
    void setInputMode(InputMode mode);
    InputMode getInputMode() const { return _input_mode; }

    /**
     * @brief Максимальная длина вводимого текста в БАЙТАХ UTF-8.
     * 0 — без ограничения; >0 — ограничить вводимый текст @p max_bytes байтами
     * (символ не разрывается: если символ целиком не влезает, он не вставляется).
     */
    void setMaxMessageBytes(int max_bytes);
    int getMaxMessageBytes() const { return _max_message_bytes; }

    /** Returns the current text in the input textarea (may be nullptr). */
    const char *getInputText() const;

    /** Clears the input textarea. */
    void clearInput();

    /* ---- Root widget access ---- */

    /** Returns the top-level chat screen object (nullptr if not built). */
    lv_obj_t *getRoot() const { return _chat_screen; }

    /** Show or hide the header scope label ("Region: ..."). When non-null, title moves up. */
    void setScopeLabel(const char *text);

    /** Channel chats show the three-dots menu button instead of the clear-chat button. */
    void setChannelMenuMode(bool is_channel, MenuCallback cb);

private:
    /* ---- LVGL widgets ---- */
    lv_obj_t *_chat_screen;
    lv_obj_t *_title_lbl;
    lv_obj_t *_scope_lbl;
    lv_obj_t *_clear_btn;
    lv_obj_t *_menu_btn;
    lv_obj_t *_chat_messages;
    lv_obj_t *_chat_input;
    InputMode _input_mode;
    int       _max_message_bytes;
    lv_obj_t *_input_counter_lbl;
    lv_obj_t *_chat_send_btn;
    lv_obj_t *_chat_input_bar;
    lv_obj_t *_chat_keyboard;
    bool      _kb_visible;
    lv_obj_t *_jump_btn;
    lv_obj_t *_jump_badge;
    bool      _jump_btn_wanted;
    bool      _jump_has_badge;
    JumpCallback _on_jump;
    ScrollStateCallback _on_scroll;

    /* ---- Geometry ---- */
    lv_coord_t _width;
    lv_coord_t _height;

    /* ---- Application callbacks ---- */
    SendCallback  _on_send;
    BackCallback  _on_back;
    ClearCallback _on_clear;
    PathCallback  _on_path;
    LoadMoreCallback _on_load_more;
    MenuCallback _on_menu;
    void         *_ctx;

    /* ---- Stored theme (needed when adding bubbles after build) ---- */
    ChatTheme _theme;

    /* ---- Loading indicator ---- */
    lv_obj_t *_loading_indicator;
    bool      _isLoading;
    lv_obj_t *_unread_marker;
    bool      _top_load_armed;
    bool      _bottom_load_armed;
    bool      _load_more_pending;
    bool      _pending_load_is_older;

    /* ---- Internal helpers ---- */
    void applyInputMode();
    void updateInputLayout();
    void updateInputCounter(bool highlight_full = false);
    void createLoadingIndicator();
    void applyJumpButtonVisibility();
    void scrollChildToTopMargin(lv_obj_t *child, lv_coord_t margin, bool animate);
    lv_obj_t *getMessageChildByLogicalIndex(int msg_index) const;
    int getLogicalMessageCount() const;
    int trimMessagesFromTop(int count);
    int trimMessagesFromBottom(int count);

    /* ---- Static LVGL event callbacks ---- */
    static void evtBack(lv_event_t *e);
    static void evtSend(lv_event_t *e);
    static void evtClear(lv_event_t *e);
    static void evtInputFocused(lv_event_t *e);
    static void evtInputDefocused(lv_event_t *e);
    static void evtInputChanged(lv_event_t *e);
    static void evtInputInsert(lv_event_t *e);
    static void evtKeyboard(lv_event_t *e);
    static void evtGesture(lv_event_t *e);
    static void evtScroll(lv_event_t *e);
    static void evtMenu(lv_event_t *e);
    static void evtJump(lv_event_t *e);
    static void asyncLoadMore(void *user_data);
};
