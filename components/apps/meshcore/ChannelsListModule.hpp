#pragma once

#include <functional>

#include "lvgl.h"
#include "meshcore_client.h"
#include "ListCore.hpp"
#include "ChannelSource.hpp"
#include "ChannelRenderer.hpp"

class ChannelsListModule {
public:
    using OpenChannelChatCallback = std::function<void(int index)>;
    using AddChannelCallback = std::function<void()>;

    ChannelsListModule();
    ~ChannelsListModule();

    void init(uint16_t width, uint16_t height);
    void setClient(mc_client_t *client) { _client = client; }
    void destroy();

    void buildChannelsTab(lv_obj_t *parent);
    void refreshChannelsList();

    void updateDeleteHeaderButtons();
    void clearDeleteSelection();
    int getDeleteSelectedCount() const;
    void selectSingleForDelete(int index);
    void toggleDeleteSelection(int index);
    void applySelectedDeletion();

    void setOpenChannelChatCallback(OpenChannelChatCallback cb) { _open_chat_cb = cb; }
    void setAddChannelCallback(AddChannelCallback cb) { _add_channel_cb = cb; }

    bool isDeleteMode() const { return _channels_delete_mode; }

    static void onChannelClicked(lv_event_t *e);
    static void onChannelLongPressed(lv_event_t *e);
    static void onChannelsDeleteClicked(lv_event_t *e);
    static void onAddChannelClicked(lv_event_t *e);

private:
    uint16_t _width;
    uint16_t _height;

    lv_obj_t *_channels_list;
    lv_obj_t *_channels_add_btn;
    lv_obj_t *_channels_delete_btn;

    mc_client_t *_client = nullptr;
    bool _channels_delete_mode;
    bool _channels_delete_selected[MC_CLIENT_MAX_CHANNELS];

    ListCore<ChannelItem> *_list_core;
    ChannelSource *_source;
    ChannelRenderer *_renderer;

    OpenChannelChatCallback _open_chat_cb;
    AddChannelCallback _add_channel_cb;
};
