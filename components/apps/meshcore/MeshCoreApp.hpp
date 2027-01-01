/*
 * MeshCoreApp.hpp — MeshCore mesh messenger UI на ESP32-P4 (LVGL 8.4).
 *
 * UI работает только через публичный клиентский API meshcore_client.h:
 *  - значения-копии DTO и owned-снимки контактов/каналов;
 *  - идентификатор чата mc_chat_key_t (pub_key[32] или channel slot), не позиция в массиве;
 *  - события разгребаются из lv_timer через mc_client_poll_event;
 *  - чтение истории — асинхронные страницы query_messages_page (без SD на UI task).
 */
#pragma once

#include <time.h>

#include "lvgl.h"
#include "esp_brookesia.hpp"
#include "meshcore_client.h"
#include "ChatWindow.h"
#include "PathWindow.h"
#include "ChatTheme.h"
#include "ContactsListModule.hpp"

class MeshCoreApp : public ESP_Brookesia_PhoneApp {
public:
    MeshCoreApp();
    ~MeshCoreApp();

    bool run(void);
    bool back(void);
    bool close(void);
    bool init(void) override;
    bool pause(void);
    bool resume(void);
    void onContactClickedFromModule(int contactIndex);

    void setContactsSortDirty(void) { _contacts_dirty = true; }
    mc_client_t *client(void) const { return _client; }
    uint32_t uiUnixTime(void) const;

    /* Ключ открытого чата и открытие по ключу (используется UI и аппаратными UI-тестами). */
    void openChatByKey(mc_chat_key_t key);
    mc_chat_key_t currentChatKey(void) const { return _chat_key; }
    bool isChatOpen(void) const { return _chat_is_open; }

private:
    friend class MeshCoreUiSelfTest;

    enum Screen { SCREEN_MAIN, SCREEN_CHAT, SCREEN_PATH, SCREEN_STUB };
    Screen _current_screen;

    /* ---- Клиент и жизненный цикл ---- */
    mc_client_t *_client;
    lv_timer_t *_event_pump_timer;   /* 120 мс: разбор mc_event_t и coalesced задачи UI */
    lv_timer_t *_refresh_timer;      /* 3 с: медленная сверка/страховка, без SD */
    lv_timer_t *_menu_deferred_timer;
    lv_timer_t *_toast_timer;
    lv_obj_t  *_toast_label;
    uint32_t   _last_contacts_refresh_ms;
    uint32_t   _last_channels_refresh_ms;
    bool       _paused;

    bool _contacts_dirty;
    bool _channels_dirty;
    bool _summary_dirty;

    mc_identity_view_t _identity_view;
    mc_settings_view_t _settings_view;
    mc_status_view_t   _status_view;
    mc_summary_view_t  _summary_view;
    mc_channel_view_t  _channels_view[MC_CLIENT_MAX_CHANNELS];
    uint8_t            _channels_view_count;
    char               _regions_cache[MC_CLIENT_MAX_KNOWN_REGIONS][MC_CLIENT_REGION_SIZE];
    uint8_t            _regions_count;

    /* ---- Чат по mc_chat_key_t ---- */
    mc_chat_key_t _chat_key;
    bool          _chat_is_open;
    uint32_t      _chat_last_read_seq;   /* последний seq, переданный в mark_chat_read_upto */
    uint16_t      _chat_view_unread;     /* кэш unread_count открытого чата (RAM-снимок) */

    mc_message_view_t *_page_buf;        /* PSRAM: MC_CLIENT_MAX_PAGE_SIZE view для take() */
    mc_contact_view_t *_contacts_buf;    /* PSRAM: kUiMaxContacts view для snapshot-резолвера */
    uint16_t           _app_contacts_count;

    uint32_t _chat_total_stored;
    uint32_t _chat_generation;
    uint32_t _chat_first_idx;            /* 0-based позиция старейшего загруженного в окне сообщения */
    uint32_t _chat_last_idx;             /* 0-based позиция самого нового из загруженных в окне */
    uint32_t _chat_loaded_count;         /* число реальных сообщений из store в окне (без placeholder) */
    bool     _isLoadingMore;
    bool     _chat_query_in_flight;
    bool     _chat_refresh_pending;
    uint8_t  _chat_stale_retries;

    enum ChatQueryPurpose {
        CHAT_Q_NONE = 0,
        CHAT_Q_INITIAL = 1,
        CHAT_Q_OLDER = 2,
        CHAT_Q_NEWER = 3,
        CHAT_Q_REFRESH = 4,
        CHAT_Q_STALE_RELOAD = 5,
        CHAT_Q_JUMP_SEARCH = 6,          /* бинарный поиск позиции первого seq > _jump_after_seq */
        CHAT_Q_JUMP_PAGE = 7             /* загрузка страницы с целью перехода (или хвоста) */
    };

    uint32_t _jump_after_seq;
    uint32_t _jump_lo;                   /* позиция от старейшего (0-based), ищем в [_jump_lo, _jump_hi) */
    uint32_t _jump_hi;
    uint32_t _jump_target_pos;
    uint8_t  _jump_steps;
    bool     _jump_to_bottom;

    struct {
        bool active;
        uint8_t purpose;
        uint32_t req_id;
        uint32_t req_off;
        uint16_t limit;
        uint32_t start_ms;
        bool at_bottom;
        lv_coord_t scroll_y;
    } _chat_q;

    /* ---- Optimistic UI отправки (привязка к request_id, seq=0 у временного пузыря) ---- */
    struct PendingSend {
        bool used;
        bool store_notified; /* MessageStored уже получен — пузырь рисуется только из записи store */
        bool timed_out;      /* 15 с без MessageStored: временный пузырь показывает FAILED/timeout */
        uint32_t request_id;
        mc_chat_key_t chat;
        uint32_t timestamp;
        uint32_t start_ms;
        char text[MC_CLIENT_MAX_TEXT];
    };
    static constexpr int kMaxPendingSends = 32;
    PendingSend _pending_sends[kMaxPendingSends];

    /* ---- Таблица отслеживаемых request_id команд (для toast/синхронизации по RequestCompleted) ---- */
    struct CmdTrack { uint32_t req_id; uint8_t kind; };
    CmdTrack _cmd_track[48];
    uint8_t _cmd_track_rr;
    uint32_t _pending_add_ch_req;
    uint32_t _pending_region_add_req;

    /* ---- Main screen widgets ---- */
    lv_obj_t *_tabview;
    lv_obj_t *_channels_list;
    lv_obj_t *_channels_add_btn;
    lv_obj_t *_channels_delete_btn;
    lv_obj_t *_settings_panel;

    /* ---- Chat window ---- */
    ChatWindow _chat_window;
    PathWindow _path_window;

    /* ---- Settings widgets ---- */
    lv_obj_t *_name_textarea;
    lv_obj_t *_pubkey_label;
    lv_obj_t *_freq_textarea;
    lv_obj_t *_sf_dropdown;
    lv_obj_t *_bw_dropdown;
    lv_obj_t *_cr_dropdown;
    lv_obj_t *_txpower_textarea;
    lv_obj_t *_hash_size_dropdown;
    lv_obj_t *_default_scope_dropdown;
    lv_obj_t *_region_mgr_overlay;
    lv_obj_t *_region_mgr_list;
    lv_obj_t *_region_add_ta;
    lv_obj_t *_region_mgr_kb;
    lv_obj_t *_ch_scope_overlay;
    lv_obj_t *_ch_scope_dropdown;
    lv_obj_t *_ch_scope_info_lbl;
    uint8_t  _ch_scope_slot;
    lv_obj_t *_ch_menu_overlay;
    int      _ch_menu_pending_action;
    lv_obj_t *_ch_settings_overlay;
    lv_obj_t *_ch_ret_dropdown;
    lv_obj_t *_ch_ret_info_lbl;
    uint8_t  _ch_settings_slot;
    lv_obj_t *_chat_font_size_dropdown;
    lv_obj_t *_list_font_size_dropdown;
    lv_obj_t *_status_label;
    lv_obj_t *_settings_keyboard;
    lv_obj_t *_promisc_sw;

    /* ---- Add-channel dialog widgets ---- */
    lv_obj_t *_add_ch_overlay;
    lv_obj_t *_add_ch_textarea;
    lv_obj_t *_add_ch_keyboard;

    /* ---- Contact settings dialog widgets ---- */
    lv_obj_t *_contact_settings_overlay;
    lv_obj_t *_auto_add_dropdown;
    lv_obj_t *_contact_font_size_dropdown;

    ContactsListModule *_contacts_module;

    bool      _channels_delete_mode;
    bool      _channels_delete_selected[MC_CLIENT_MAX_CHANNELS]; /* индекс = channel slot */

    uint16_t _width;
    uint16_t _height;

    lv_obj_t *_stub_overlay;

    /* ---- Client session / snapshots / helpers ---- */
    bool ensureClientSession(void);
    void closeClientSession(void);
    void stopClientTimers(void);
    void refreshCachedSnapshots(void);
    void reloadChannelsSnapshot(void);
    void loadRegionsCache(void);
    void syncLoraWidgetsFromCache(void);
    bool findChannelViewBySlot(uint8_t slot, mc_channel_view_t *out);
    void buildChannelEffectiveText(uint8_t slot, char *buf, size_t size);
    void refreshRegionsUiAfterChange(void);

    void trackCommand(uint32_t req_id, uint8_t kind);
    uint8_t takeCommandKind(uint32_t req_id);
    void handleRequestCompleted(const mc_event_t &ev);
    void showToast(const char *text, bool is_error);

    /* ---- Chat helpers ---- */
    void buildChatScreen(mc_chat_key_t key);
    ChatTheme buildChatTheme(void) const;
    bool startChatQuery(uint8_t purpose, uint32_t offset_from_newest, uint16_t limit, uint32_t expected_gen);
    void requestChatRefresh(void);
    void handleMessagesPageReady(uint32_t request_id);
    void processClientEvents(void);
    void checkPendingSendTimeouts(uint32_t now_ms);
    void resolvePathHopSnapshot(void);
    static bool resolveHopNameCb(void *cb_ctx, const uint8_t *id_bytes, uint8_t hash_size,
                                 char *out_name, size_t out_size);
    bool resolveHopName(const uint8_t *id_bytes, uint8_t hash_size, char *out_name, size_t out_size);
    uint32_t nowMs(void) const;

    void buildMainScreen(void);
    void buildChannelsTab(lv_obj_t *parent);
    void buildSettingsTab(lv_obj_t *parent);
    void refreshContactsList(void);
    void refreshChannelsList(void);
    void refreshStatus(void);

    void buildStubScreen(const mc_contact_view_t *contact);
    static void onStubBackClicked(lv_event_t *e);
    void destroyChatScreen(void);
    void updateChatReadProgress(void);
    void refreshChatUnreadBadgeCache(void);
    void updateChatJumpButton(void);
    void onChatJumpButton(void);
    bool submitJumpSearchProbe(void);
    void jumpToBottomOrLoad(uint32_t total);
    void openPathWindow(const mc_message_view_t *msg);
    void closePathWindow(void);

    void showAddChannelDialog(void);
    void doAddHashtagChannel(void);
    void rebuildDefaultScopeDropdown(void);
    void showRegionManagerDialog(void);
    void closeRegionManagerDialog(void);
    void rebuildRegionManagerList(void);
    void showChannelScopeDialog(uint8_t channel_slot);
    void closeChannelScopeDialog(void);
    void rebuildChannelScopeDropdown(void);
    void refreshChatScopeLabel(void);
    int  findKnownRegionIndex(const char *bare_name) const;
    void showChannelMenu(void);
    void closeChannelMenu(void);
    void showChannelSettingsDialog(uint8_t channel_slot);
    void closeChannelSettingsDialog(void);
    void refreshChannelRetentionInfo(void);
    void showContactSettingsDialog(void);
    void updateChannelsDeleteHeaderButtons(void);
    void updateChannelsDeleteWidgets(void);
    void clearChannelsDeleteSelection(void);
    int  getChannelsDeleteSelectedCount(void) const;
    void selectSingleChannelForDelete(int slot);
    void toggleChannelDeleteSelection(int slot);
    void applySelectedChannelsDeletion(void);

    /* ---- LVGL static callbacks ---- */
    static void onChannelClicked(lv_event_t *e);
    static void onChannelLongPressed(lv_event_t *e);
    static void onChannelDeleteCheckboxChanged(lv_event_t *e);
    static void onChannelsDeleteClicked(lv_event_t *e);
    static void onChatSend(void *ctx, const char *text);
    static void onChatBack(void *ctx);
    static void onChatClear(void *ctx);
    static void onChatPath(void *ctx, const mc_message_view_t *msg);
    static void onChatLoadMore(void *ctx, bool is_older);
    static void onChatJump(void *ctx);
    static void onChatScrollState(void *ctx);
    static void onSaveSettingsClicked(lv_event_t *e);
    static void onRefreshTimer(lv_timer_t *timer);
    static void onClientPumpTimer(lv_timer_t *timer);
    static void onToastTimer(lv_timer_t *timer);
    static void onSendAdvertClicked(lv_event_t *e);
    static void onSettingsTaFocused(lv_event_t *e);
    static void onSettingsKbEvent(lv_event_t *e);
    static void onAddChannelHeaderBtn(lv_event_t *e);
    static void onAddChannelBtnClicked(lv_event_t *e);
    static void onAddChannelCancelClicked(lv_event_t *e);
    static void onAddChannelTaFocused(lv_event_t *e);
    static void onAddChannelKbEvent(lv_event_t *e);
    static void onDefaultScopeChanged(lv_event_t *e);
    static void onManageRegionsClicked(lv_event_t *e);
    static void onRegionMgrClose(lv_event_t *e);
    static void onRegionAddClicked(lv_event_t *e);
    static void onRegionDeleteClicked(lv_event_t *e);
    static void onRegionAddTaFocused(lv_event_t *e);
    static void onRegionMgrKbEvent(lv_event_t *e);
    static void onChScopeDropdownChanged(lv_event_t *e);
    static void onChScopeManageRegions(lv_event_t *e);
    static void onChScopeClose(lv_event_t *e);
    static void onChatMenuClicked(void *ctx);
    static void onChannelMenuItemClicked(lv_event_t *e);
    static void onChannelMenuDismiss(lv_event_t *e);
    static void onChannelMenuActionDeferred(lv_timer_t *timer);
    static void onChRetentionChanged(lv_event_t *e);
    static void onChSettingsClose(lv_event_t *e);
    static void onPromiscToggled(lv_event_t *e);
    static void onContactSettingsClicked(lv_event_t *e);
    static void onClearContactsClicked(lv_event_t *e);
    static void onAutoAddChanged(lv_event_t *e);
    static void onContactFontSizeChanged(lv_event_t *e);
    static void onContactSettingsClose(lv_event_t *e);
};
