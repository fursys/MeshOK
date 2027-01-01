#pragma once

#include "IDataSource.hpp"
#include "meshcore_client.h"

struct ChannelItem {
    int index = -1;                          /* source_index в снимке (0..39) */
    const mc_channel_view_t *data = nullptr; /* view внутри owned-массива; slot = data->slot */
};

enum ChannelListFilterMode {
    CHANNEL_LIST_FILTER_ALL = 0,
    CHANNEL_LIST_FILTER_HASHTAG,
    CHANNEL_LIST_FILTER_PRIVATE,
};

enum ChannelListSortMode {
    CHANNEL_LIST_SORT_INDEX = 0,
    CHANNEL_LIST_SORT_NAME,
    CHANNEL_LIST_SORT_UNREAD,
};

class ChannelSource : public IDataSource<ChannelItem> {
public:
    void setClient(mc_client_t *client) { _client = client; }
    void refreshFromClient(mc_client_t *client);

    int getCount() const override { return _count; }
    ChannelItem *getItem(int index) const override;

    void removeItem(int index) override;
    void removeItems(const int *indices, int count) override;

    void sort(int *indices, int count, int mode) override;
    bool filter(int index, int mode) const override;

    const mc_channel_view_t *viewPtr(int source_index) const;

private:
    mc_client_t *_client = nullptr;
    mc_channel_view_t _items[MC_CLIENT_MAX_CHANNELS] = {};
    int _count = 0;
    mutable ChannelItem _scratch_item;
};
