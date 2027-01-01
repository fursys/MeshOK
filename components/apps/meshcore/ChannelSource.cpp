#include "ChannelSource.hpp"

#include <algorithm>
#include <cstring>

#include "esp_err.h"

void ChannelSource::refreshFromClient(mc_client_t *client)
{
    _client = client;
    if (!client) {
        _count = 0;
        return;
    }
    uint8_t total = 0;
    if (mc_client_get_channels(client, _items, MC_CLIENT_MAX_CHANNELS, &total) != ESP_OK) {
        return;
    }
    _count = (total < MC_CLIENT_MAX_CHANNELS) ? (int)total : MC_CLIENT_MAX_CHANNELS;
}

const mc_channel_view_t *ChannelSource::viewPtr(int source_index) const
{
    if (source_index < 0 || source_index >= _count) return nullptr;
    return &_items[source_index];
}

ChannelItem *ChannelSource::getItem(int index) const
{
    const mc_channel_view_t *ch = viewPtr(index);
    if (!ch) return nullptr;
    _scratch_item.index = index;
    _scratch_item.data = ch;
    return &_scratch_item;
}

void ChannelSource::removeItem(int index)
{
    const mc_channel_view_t *v = viewPtr(index);
    if (_client && v) {
        uint32_t req_id = 0;
        mc_client_remove_channel(_client, v->slot, &req_id);
    }
    notifyDataChanged();
}

void ChannelSource::removeItems(const int *indices, int count)
{
    if (!_client || !indices || count <= 0) {
        notifyDataChanged();
        return;
    }
    for (int i = 0; i < count; i++) {
        const mc_channel_view_t *v = viewPtr(indices[i]);
        if (v) {
            uint32_t req_id = 0;
            mc_client_remove_channel(_client, v->slot, &req_id);
        }
    }
    notifyDataChanged();
}

void ChannelSource::sort(int *indices, int count, int mode)
{
    if (!indices || count <= 1) {
        return;
    }
    std::sort(indices, indices + count, [this, mode](int lhs, int rhs) {
        const mc_channel_view_t *l = &_items[lhs];
        const mc_channel_view_t *r = &_items[rhs];
        switch (mode) {
        case CHANNEL_LIST_SORT_NAME:
            return std::strncmp(l->name, r->name, MC_CLIENT_MAX_NAME) < 0;
        case CHANNEL_LIST_SORT_UNREAD:
            if (l->unread_count != r->unread_count) return l->unread_count > r->unread_count;
            return std::strncmp(l->name, r->name, MC_CLIENT_MAX_NAME) < 0;
        case CHANNEL_LIST_SORT_INDEX:
        default:
            if (l->slot != r->slot) return l->slot < r->slot;
            return std::strncmp(l->name, r->name, MC_CLIENT_MAX_NAME) < 0;
        }
    });
}

bool ChannelSource::filter(int index, int mode) const
{
    const mc_channel_view_t *ch = viewPtr(index);
    if (!ch) return false;
    const bool is_hashtag = (ch->name[0] == '#');
    switch (mode) {
    case CHANNEL_LIST_FILTER_HASHTAG: return is_hashtag;
    case CHANNEL_LIST_FILTER_PRIVATE: return !is_hashtag;
    case CHANNEL_LIST_FILTER_ALL:
    default: return true;
    }
}
