#include "ContactSource.hpp"

#include <algorithm>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_err.h"

ContactSource::ContactSource()
    : _client(nullptr), _items(nullptr), _count(0)
{
    _items = (mc_contact_view_t *)heap_caps_calloc(kUiMaxContacts, sizeof(mc_contact_view_t),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

ContactSource::~ContactSource()
{
    if (_items) {
        heap_caps_free(_items);
        _items = nullptr;
    }
    _count = 0;
}

void ContactSource::refreshFromClient(mc_client_t *client)
{
    _client = client;
    if (!_items) {
        _count = 0;
        return;
    }
    if (!client) {
        _count = 0;
        return;
    }
    uint16_t total = 0;
    uint32_t gen = 0;
    esp_err_t err = mc_client_get_contacts(client, nullptr, _items, kUiMaxContacts, &total, &gen);
    if (err != ESP_OK) {
        return; /* при временной ошибке оставляем предыдущий снимок */
    }
    _count = (total < (uint16_t)kUiMaxContacts) ? (int)total : kUiMaxContacts;
}

ContactItem *ContactSource::getItem(int index) const
{
    if (!_items || index < 0 || index >= _count) {
        return nullptr;
    }
    _scratch_item.index = index;
    _scratch_item.data = &_items[index];
    return &_scratch_item;
}

const mc_contact_view_t *ContactSource::viewPtr(int source_index) const
{
    if (!_items || source_index < 0 || source_index >= _count) return nullptr;
    return &_items[source_index];
}

bool ContactSource::viewAt(int source_index, mc_contact_view_t *out) const
{
    const mc_contact_view_t *p = viewPtr(source_index);
    if (!p || !out) return false;
    *out = *p;
    return true;
}

bool ContactSource::updateLocalFavorite(int source_index, bool favorite)
{
    mc_contact_view_t *p = const_cast<mc_contact_view_t *>(viewPtr(source_index));
    if (!p) return false;
    p->favorite = favorite ? 1 : 0;
    if (favorite) p->flags |= MC_CONTACT_FLAG_FAVORITE;
    else p->flags &= (uint8_t)~MC_CONTACT_FLAG_FAVORITE;
    return true;
}

void ContactSource::removeItem(int index)
{
    const mc_contact_view_t *v = viewPtr(index);
    if (_client && v) {
        uint32_t req_id = 0;
        mc_client_remove_contact(_client, v->id, &req_id);
    }
    notifyDataChanged();
}

void ContactSource::removeItems(const int *indices, int count)
{
    if (!indices || count <= 0) {
        return;
    }
    if (_client) {
        int n = (count > kUiMaxContacts) ? kUiMaxContacts : count;
        mc_contact_id_t *ids = (mc_contact_id_t *)heap_caps_malloc((size_t)n * sizeof(mc_contact_id_t),
                                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ids) {
            int actual = 0;
            for (int i = 0; i < n; i++) {
                const mc_contact_view_t *v = viewPtr(indices[i]);
                if (v) ids[actual++] = v->id;
            }
            if (actual > 0) {
                uint32_t req_id = 0;
                mc_client_remove_contacts(_client, ids, (uint16_t)actual, &req_id);
            }
            heap_caps_free(ids);
        }
    }
    notifyDataChanged();
}

void ContactSource::sort(int *indices, int count, int mode)
{
    if (!indices || count <= 1 || !_items) {
        return;
    }
    std::sort(indices, indices + count, [this, mode](int lhs, int rhs) {
        return mc_ui_compare_contact_views(&_items[lhs], &_items[rhs], mode) < 0;
    });
}

bool ContactSource::filter(int index, int mode) const
{
    const mc_contact_view_t *p = viewPtr(index);
    return p ? mc_ui_contact_passes_filter(p, mode) : false;
}

bool mc_ui_contact_passes_filter(const mc_contact_view_t *contact, int mode)
{
    if (!contact) return false;
    switch (mode) {
    case CONTACT_LIST_FILTER_FAVORITES:
        return (contact->flags & MC_CONTACT_FLAG_FAVORITE) != 0;
    case CONTACT_LIST_FILTER_CHAT:
        return contact->type == MC_CONTACT_CHAT;
    case CONTACT_LIST_FILTER_REPEATERS:
        return contact->type == MC_CONTACT_REPEATER;
    case CONTACT_LIST_FILTER_ROOMS:
        return contact->type == MC_CONTACT_ROOM;
    case CONTACT_LIST_FILTER_SENSORS:
        return contact->type == MC_CONTACT_SENSOR;
    case CONTACT_LIST_FILTER_ALL:
    default:
        return true;
    }
}

int mc_ui_compare_contact_views(const mc_contact_view_t *lhs, const mc_contact_view_t *rhs, int mode)
{
    if (!lhs || !rhs) return 0;
    bool lhs_fav = (lhs->flags & MC_CONTACT_FLAG_FAVORITE) != 0;
    bool rhs_fav = (rhs->flags & MC_CONTACT_FLAG_FAVORITE) != 0;
    if (lhs_fav != rhs_fav) {
        return lhs_fav ? -1 : 1;
    }
    switch (mode) {
    case CONTACT_LIST_SORT_NAME:
        return std::strncmp(lhs->name, rhs->name, MC_CLIENT_MAX_NAME);
    case CONTACT_LIST_SORT_TYPE:
        if (lhs->type != rhs->type) return (lhs->type < rhs->type) ? -1 : 1;
        if (lhs->last_seen != rhs->last_seen) return (lhs->last_seen > rhs->last_seen) ? -1 : 1;
        return std::strncmp(lhs->name, rhs->name, MC_CLIENT_MAX_NAME);
    case CONTACT_LIST_SORT_RECENT:
    default:
        if (lhs->last_seen != rhs->last_seen) return (lhs->last_seen > rhs->last_seen) ? -1 : 1;
        return std::strncmp(lhs->name, rhs->name, MC_CLIENT_MAX_NAME);
    }
}
