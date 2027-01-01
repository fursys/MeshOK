/*
 * ContactsListModule.hpp — Extracted contacts management module.
 *
 * Encapsulates:
 *  - Contact list UI building and rendering
 *  - Filter/sort/delete operations
 *  - Contact state management
 *
 * Callbacks/API back to MeshCoreApp provided via function pointers.
 */
#pragma once

#include "lvgl.h"
#include "meshcore_client.h"
#include "ListCore.hpp"
#include "ContactSource.hpp"
#include "ContactRenderer.hpp"

/* Filter modes for contacts list */
enum {
    CONTACT_FILTER_ALL = 0,
    CONTACT_FILTER_FAVORITES,
    CONTACT_FILTER_CHAT,
    CONTACT_FILTER_REPEATERS,
    CONTACT_FILTER_ROOMS,
    CONTACT_FILTER_SENSORS,
};

/* Sort modes for contacts list */
enum {
    CONTACT_SORT_RECENT = 0,
    CONTACT_SORT_NAME,
    CONTACT_SORT_TYPE,
};

/* Forward declaration */
class MeshCoreApp;

class ContactsListModule {
public:
    /* Constructor / Destructor */
    ContactsListModule();
    ~ContactsListModule();

    /* Initialization and lifecycle */
    void init(MeshCoreApp *app, uint16_t width, uint16_t height);
    void destroy(void);

    /* Main API */
    void buildContactsTab(lv_obj_t *parent);
    void refreshContactsList(void);
    void updateFontSize(void);
    bool isScrolling(void) const;
    void onAppClose(void);

    /* Delete mode operations */
    void updateContactsDeleteHeaderButtons(void);
    void clearContactsDeleteSelection(void);
    int  getContactsDeleteSelectedCount(void) const;
    void selectSingleContactForDelete(int index);
    void toggleContactDeleteSelection(int index);
    void applySelectedContactsDeletion(void);

    /* Filter/sort operations */
    bool contactPassesFilter(const mc_contact_view_t *contact) const;
    bool getContactView(int source_index, mc_contact_view_t *out) const;
    int  compareContacts(int lhs_index, int rhs_index) const;

    /* Getters for state */
    uint8_t getFilterMode(void) const { return _contact_filter_mode; }
    uint8_t getSortMode(void) const { return _contact_sort_mode; }
    bool isDeleteMode(void) const { return _contacts_delete_mode; }

    /* Setters for state */
    void setFilterMode(uint8_t mode) { _contact_filter_mode = mode; m_contacts_sort_dirty = true; }
    void setSortMode(uint8_t mode) { _contact_sort_mode = mode; m_contacts_sort_dirty = true; }

    /* Static callbacks (called from LVGL events) */
    static void onContactClicked(lv_event_t *e);
    static void onContactLongPressed(lv_event_t *e);
    static void onContactDeleteCheckboxChanged(lv_event_t *e);
    static void onContactsDeleteClicked(lv_event_t *e);
    static void onContactsMenuClicked(lv_event_t *e);
    static void onContactsMenuClose(lv_event_t *e);
    static void onContactsFilterChanged(lv_event_t *e);
    static void onContactsSortChanged(lv_event_t *e);
    static void onFavoriteClicked(lv_event_t *e);

private:
    /* Back-reference to MeshCoreApp for callbacks */
    MeshCoreApp *_app;

    /* Screen dimensions */
    uint16_t _width;
    uint16_t _height;

    /* UI widgets for contacts tab */
    lv_obj_t *_contacts_list;
    lv_obj_t *_contacts_menu_overlay;
    lv_obj_t *_contacts_filter_dropdown;
    lv_obj_t *_contacts_sort_dropdown;
    lv_obj_t *_contacts_menu_btn;
    lv_obj_t *_contacts_delete_btn;
    lv_obj_t *_contacts_count_lbl;

    /* Filter/sort state */
    uint8_t _contact_filter_mode;
    uint8_t _contact_sort_mode;

    /* Delete mode state — выбранные ключи хранятся по pub_key, независимо от сортировки/ADVERT */
    bool _contacts_delete_mode;
    mc_contact_id_t *_selected_keys; /* PSRAM массив kUiMaxContacts ключей */
    int _selected_count;
    int findSelectedKeyIndex(const uint8_t pub_key[MC_CLIENT_PUB_KEY_SIZE]) const;

    /* Stage B: generic list core integration */
    ListCore<ContactItem> *_list_core;
    ContactSource *_source;
    ContactRenderer *_renderer;

    /* Sort dirty flag — only sort when needed */
    bool m_contacts_sort_dirty;

    /* Helper methods */
    void buildContactsMenuDialog(void);
    void updateContactsCountLabel(void);
};
