#pragma once

#include "IDataSource.hpp"
#include "meshcore_client.h"

constexpr int kUiMaxContacts = 500;

struct ContactItem {
    int index = -1;                          /* source_index в owned-снимке (для ListCore) */
    const mc_contact_view_t *data = nullptr; /* указывает внутрь owned-массива ContactSource */
};

enum ContactListFilterMode {
    CONTACT_LIST_FILTER_ALL = 0,
    CONTACT_LIST_FILTER_FAVORITES,
    CONTACT_LIST_FILTER_CHAT,
    CONTACT_LIST_FILTER_REPEATERS,
    CONTACT_LIST_FILTER_ROOMS,
    CONTACT_LIST_FILTER_SENSORS,
};

enum ContactListSortMode {
    CONTACT_LIST_SORT_RECENT = 0,
    CONTACT_LIST_SORT_NAME,
    CONTACT_LIST_SORT_TYPE,
};

/* Чистые функции фильтра/сортировки над значениями view (используются и модулем списка). */
bool mc_ui_contact_passes_filter(const mc_contact_view_t *c, int mode);
int mc_ui_compare_contact_views(const mc_contact_view_t *lhs, const mc_contact_view_t *rhs, int mode);

/* Источник только над собственным снимком-копиям (никаких указателей на массивы хранилища). */
class ContactSource : public IDataSource<ContactItem> {
public:
    ContactSource();
    ~ContactSource() override;

    void setClient(mc_client_t *client) { _client = client; }
    void refreshFromClient(mc_client_t *client);

    int getCount() const override { return _count; }
    ContactItem *getItem(int index) const override;

    void removeItem(int index) override;
    void removeItems(const int *indices, int count) override;

    void sort(int *indices, int count, int mode) override;
    bool filter(int index, int mode) const override;

    const mc_contact_view_t *viewPtr(int source_index) const;
    bool viewAt(int source_index, mc_contact_view_t *out) const;
    bool updateLocalFavorite(int source_index, bool favorite);

private:
    mc_client_t *_client;
    mc_contact_view_t *_items; /* PSRAM-буфер kUiMaxContacts записей, выделен один раз */
    int _count;
    mutable ContactItem _scratch_item;
};
