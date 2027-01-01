/*
 * ContactsListModule.cpp — список контактов на виртуализированном ListCore.
 *
 * Источник данных — только owned-снимок ContactSource (значения mc_contact_view_t).
 * Все мутации идут через публичный mc_client API и адресуются полным pub_key[32].
 */
#include "ContactsListModule.hpp"

#include <stdio.h>
#include <string.h>
#include <cstdint>

#include "MeshCoreApp.hpp"
#include "ContactRenderer.hpp"
#include "FontManager.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#define LV_SYMBOL_STAR_BASE "\xEF\x80\x85"

static const char *TAG = "ContactsModule";

#define COLOR_BG         lv_color_hex(0x1A1A2E)
#define COLOR_SURFACE    lv_color_hex(0x16213E)
#define COLOR_PRIMARY    lv_color_hex(0x0F3460)
#define COLOR_ACCENT     lv_color_hex(0x4CAF50)
#define COLOR_TEXT       lv_color_hex(0xE0E0E0)
#define COLOR_TEXT_DIM   lv_color_hex(0x9E9E9E)
#define COLOR_DIVIDER    lv_color_hex(0x2A2A3E)

#define FONT_TITLE              (FontManager::instance().getTitleFont())
#define FONT_SMALL_UI           (FontManager::instance().getUiSmallFont())
#define FONT_TINY_UI            (FontManager::instance().getUiTinyFont())

ContactsListModule::ContactsListModule()
    : _app(nullptr),
      _width(0),
      _height(0),
      _contacts_list(nullptr),
      _contacts_menu_overlay(nullptr),
      _contacts_filter_dropdown(nullptr),
      _contacts_sort_dropdown(nullptr),
      _contacts_menu_btn(nullptr),
      _contacts_delete_btn(nullptr),
      _contacts_count_lbl(nullptr),
      _contact_filter_mode(CONTACT_FILTER_ALL),
      _contact_sort_mode(CONTACT_SORT_RECENT),
      _contacts_delete_mode(false),
      _selected_keys(nullptr),
      _selected_count(0),
      _list_core(nullptr),
      _source(nullptr),
      _renderer(nullptr),
      m_contacts_sort_dirty(false)
{
    _selected_keys = (mc_contact_id_t *)heap_caps_calloc(kUiMaxContacts, sizeof(mc_contact_id_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

ContactsListModule::~ContactsListModule()
{
    destroy();
    if (_selected_keys) {
        heap_caps_free(_selected_keys);
        _selected_keys = nullptr;
    }
}

void ContactsListModule::init(MeshCoreApp *app, uint16_t width, uint16_t height)
{
    _app = app;
    _width = width;
    _height = height;
    ESP_LOGI(TAG, "ContactsListModule initialized: %dx%d", _width, _height);
}

void ContactsListModule::destroy(void)
{
    if (_list_core) {
        delete _list_core;
        _list_core = nullptr;
    }
    if (_source) {
        delete _source;
        _source = nullptr;
    }
    if (_renderer) {
        delete _renderer;
        _renderer = nullptr;
    }

    _contacts_list = nullptr;
    _contacts_delete_mode = false;
    _selected_count = 0;
    _app = nullptr;
}

void ContactsListModule::onAppClose(void)
{
    destroy();

    if (_contacts_menu_overlay) {
        lv_obj_del(_contacts_menu_overlay);
        _contacts_menu_overlay = nullptr;
    }
    _contacts_filter_dropdown = nullptr;
    _contacts_sort_dropdown = nullptr;
    _contacts_menu_btn = nullptr;
    _contacts_delete_btn = nullptr;
    _contacts_count_lbl = nullptr;
    _contacts_delete_mode = false;
    _selected_count = 0;
}

/* ================= Main API ================= */

void ContactsListModule::buildContactsTab(lv_obj_t *parent)
{
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_VER);

    lv_obj_set_style_pad_left(parent, 0, 0);
    lv_obj_set_style_pad_right(parent, 0, 0);
    lv_obj_set_style_pad_top(parent, 0, 0);
    lv_obj_set_style_pad_bottom(parent, 0, 0);
    lv_obj_set_style_pad_row(parent, 0, 0);
    lv_obj_set_style_pad_column(parent, 0, 0);
    lv_obj_set_style_pad_all(parent, 0, LV_PART_ITEMS);

    lv_obj_t *header = lv_obj_create(parent);
    lv_obj_set_size(header, lv_pct(100), 40);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_left(header, 8, 0);
    lv_obj_set_style_pad_right(header, 8, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "Contacts");
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, FONT_TITLE, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

    _contacts_count_lbl = lv_label_create(header);
    lv_label_set_text(_contacts_count_lbl, "");
    lv_obj_set_style_text_color(_contacts_count_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(_contacts_count_lbl, FontManager::instance().getContactListSmallFont(), 0);
    lv_obj_align_to(_contacts_count_lbl, title, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    _contacts_delete_btn = lv_btn_create(header);
    lv_obj_set_size(_contacts_delete_btn, 40, 32);
    lv_obj_align(_contacts_delete_btn, LV_ALIGN_RIGHT_MID, -44, 0);
    lv_obj_set_style_bg_color(_contacts_delete_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_radius(_contacts_delete_btn, 8, 0);
    lv_obj_set_style_shadow_width(_contacts_delete_btn, 0, 0);
    lv_obj_add_flag(_contacts_delete_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *delete_lbl = lv_label_create(_contacts_delete_btn);
    lv_label_set_text(delete_lbl, LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(delete_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(delete_lbl, FONT_SMALL_UI, 0);
    lv_obj_center(delete_lbl);
    lv_obj_add_event_cb(_contacts_delete_btn, onContactsDeleteClicked, LV_EVENT_CLICKED, this);

    _contacts_menu_btn = lv_btn_create(header);
    lv_obj_set_size(_contacts_menu_btn, 40, 32);
    lv_obj_align(_contacts_menu_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(_contacts_menu_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(_contacts_menu_btn, 8, 0);
    lv_obj_set_style_shadow_width(_contacts_menu_btn, 0, 0);
    lv_obj_t *menu_lbl = lv_label_create(_contacts_menu_btn);
    lv_label_set_text(menu_lbl, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_color(menu_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(menu_lbl, FONT_SMALL_UI, 0);
    lv_obj_center(menu_lbl);
    lv_obj_add_event_cb(_contacts_menu_btn, onContactsMenuClicked, LV_EVENT_CLICKED, this);

    _contacts_list = lv_obj_create(parent);
    lv_obj_set_size(_contacts_list, lv_pct(100), _height - 100);
    lv_obj_set_pos(_contacts_list, 0, 44);
    lv_obj_set_style_bg_opa(_contacts_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_contacts_list, 0, 0);
    lv_obj_set_style_pad_all(_contacts_list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_left(_contacts_list, 0, 0);
    lv_obj_set_style_pad_right(_contacts_list, 0, 0);
    lv_obj_set_style_pad_top(_contacts_list, 0, 0);
    lv_obj_set_style_pad_bottom(_contacts_list, 0, 0);
    lv_obj_set_style_pad_row(_contacts_list, 0, 0);
    lv_obj_set_style_pad_column(_contacts_list, 0, 0);
    lv_obj_set_style_pad_all(_contacts_list, 0, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_all(_contacts_list, 0, LV_PART_ITEMS);
    lv_obj_set_flex_flow(_contacts_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(_contacts_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(_contacts_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_contacts_list, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_clear_flag(_contacts_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER);

    if (_list_core) { delete _list_core; _list_core = nullptr; }
    if (_source) { delete _source; _source = nullptr; }
    if (_renderer) { delete _renderer; _renderer = nullptr; }

    int card_h = ContactRenderer::calcHeight();

    ListCore<ContactItem>::Config cfg;
    cfg.visible_items = 10;
    cfg.preload_items = 8;
    cfg.item_height = card_h;
    cfg.enable_sort = true;
    cfg.enable_filter = true;

    _source = new ContactSource();
    if (_app) _source->setClient(_app->client());
    _renderer = new ContactRenderer();
    _renderer->setUnixTimeProvider([this]() {
        return _app ? _app->uiUnixTime() : (uint32_t)0;
    });
    _renderer->setDeleteModeProvider([this]() {
        return _contacts_delete_mode;
    });
    _renderer->setSelectedProvider([this](int index) {
        if (!_source) return false;
        const mc_contact_view_t *v = _source->viewPtr(index);
        return (v && findSelectedKeyIndex(v->id.pub_key) >= 0);
    });
    _renderer->setToggleSelectionCallback([this](int index) {
        this->toggleContactDeleteSelection(index);
    });
    _renderer->setToggleFavoriteCallback([this](int index) {
        if (!_source || !_app) return;
        const mc_contact_view_t *v = _source->viewPtr(index);
        if (!v) return;
        mc_contact_id_t id = v->id;
        bool nf = !v->favorite;
        uint32_t req_id = 0;
        if (mc_client_set_contact_favorite(_app->client(), id, nf, &req_id) == ESP_OK) {
            _source->updateLocalFavorite(index, nf);
            if (_list_core) _list_core->refreshVisible();
            m_contacts_sort_dirty = true;
        }
    });

    _list_core = new ListCore<ContactItem>(_contacts_list, cfg);

    _list_core->setDataSource(_source);
    _list_core->setRenderer(_renderer);
    _list_core->setClickedCallback([this](int index) {
        if (_contacts_delete_mode) {
            this->toggleContactDeleteSelection(index);
            return;
        }
        if (_app) {
            _app->onContactClickedFromModule(index);
        }
    });
    _list_core->setLongPressedCallback([this](int index) {
        this->selectSingleContactForDelete(index);
    });

    m_contacts_sort_dirty = true;
    refreshContactsList();
}

void ContactsListModule::refreshContactsList(void)
{
    if (!_contacts_list || !_list_core || !_source) return;

    _source->refreshFromClient(_app ? _app->client() : nullptr);
    updateContactsDeleteHeaderButtons();
    _list_core->setFilterMode((int)_contact_filter_mode);
    _list_core->setSortMode((int)_contact_sort_mode);
    _list_core->refresh(true);
    updateContactsCountLabel();
    m_contacts_sort_dirty = false;
}

void ContactsListModule::updateFontSize(void)
{
    if (!_list_core) return;
    _list_core->setItemHeight(ContactRenderer::calcHeight());
    refreshContactsList();
}

bool ContactsListModule::isScrolling(void) const
{
    return _list_core && _list_core->isScrolling();
}

/* ================= Filter/Sort/Delete operations ================= */

bool ContactsListModule::contactPassesFilter(const mc_contact_view_t *contact) const
{
    return mc_ui_contact_passes_filter(contact, (int)_contact_filter_mode);
}

int ContactsListModule::compareContacts(int lhs_index, int rhs_index) const
{
    if (!_source) return 0;
    return mc_ui_compare_contact_views(_source->viewPtr(lhs_index), _source->viewPtr(rhs_index),
                                       (int)_contact_sort_mode);
}

bool ContactsListModule::getContactView(int source_index, mc_contact_view_t *out) const
{
    return _source ? _source->viewAt(source_index, out) : false;
}

void ContactsListModule::updateContactsCountLabel(void)
{
    if (!_contacts_count_lbl || !_list_core) {
        return;
    }
    int filtered = _list_core->getFilteredCount();
    int total = _list_core->getTotalCount();
    char buf[32];
    if (filtered != total) {
        std::snprintf(buf, sizeof(buf), "(%d/%d)", filtered, total);
    } else {
        std::snprintf(buf, sizeof(buf), "(%d)", filtered);
    }
    lv_label_set_text(_contacts_count_lbl, buf);
}

int ContactsListModule::findSelectedKeyIndex(const uint8_t pub_key[MC_CLIENT_PUB_KEY_SIZE]) const
{
    for (int i = 0; i < _selected_count; i++) {
        if (memcmp(_selected_keys[i].pub_key, pub_key, MC_CLIENT_PUB_KEY_SIZE) == 0) return i;
    }
    return -1;
}

void ContactsListModule::updateContactsDeleteHeaderButtons(void)
{
    if (!_contacts_delete_btn) {
        return;
    }

    int selected = getContactsDeleteSelectedCount();
    bool show_delete = _contacts_delete_mode && selected > 0;
    if (show_delete) {
        lv_obj_clear_flag(_contacts_delete_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_contacts_delete_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

void ContactsListModule::clearContactsDeleteSelection(void)
{
    _selected_count = 0;
    if (_list_core) {
        _list_core->disableDeleteMode();
    }
}

int ContactsListModule::getContactsDeleteSelectedCount(void) const
{
    return _selected_count;
}

void ContactsListModule::selectSingleContactForDelete(int index)
{
    if (!_source || !_selected_keys || index < 0) {
        return;
    }
    const mc_contact_view_t *v = _source->viewPtr(index);
    if (!v || !_selected_keys) return;

    clearContactsDeleteSelection();
    _contacts_delete_mode = true;
    _selected_keys[_selected_count++] = v->id;
    if (_list_core) {
        _list_core->enableDeleteMode();
        _list_core->forceRedraw();
    }
    updateContactsDeleteHeaderButtons();
}

void ContactsListModule::toggleContactDeleteSelection(int index)
{
    if (!_contacts_delete_mode || !_source || !_selected_keys) {
        return;
    }
    const mc_contact_view_t *v = _source->viewPtr(index);
    if (!v) return;

    int si = findSelectedKeyIndex(v->id.pub_key);
    if (si >= 0) {
        if (si < _selected_count - 1) {
            memmove(&_selected_keys[si], &_selected_keys[si + 1],
                    (size_t)(_selected_count - si - 1) * sizeof(mc_contact_id_t));
        }
        _selected_count--;
    } else if (_selected_count < kUiMaxContacts) {
        _selected_keys[_selected_count++] = v->id;
    }

    if (_selected_count == 0) {
        _contacts_delete_mode = false;
        clearContactsDeleteSelection();
        if (_list_core) {
            _list_core->forceRedraw();
        }
        m_contacts_sort_dirty = false;
    } else if (_list_core) {
        _list_core->refreshVisible();
    }
    updateContactsDeleteHeaderButtons();
}

void ContactsListModule::applySelectedContactsDeletion(void)
{
    if (!_contacts_delete_mode || !_app) {
        return;
    }

    int selected = getContactsDeleteSelectedCount();
    if (selected <= 0 || !_selected_keys) {
        _contacts_delete_mode = false;
        if (_list_core) _list_core->disableDeleteMode();
        clearContactsDeleteSelection();
        refreshContactsList();
        return;
    }

    /* Собираем массив pub_key всех выбранных ДО мутации и шлём ОДИН пакетный вызов клиента. */
    uint32_t req_id = 0;
    esp_err_t err = mc_client_remove_contacts(_app->client(), _selected_keys, (uint16_t)selected, &req_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Batch remove contacts rejected: err=0x%x", (unsigned)err);
        return; /* выбор сохраняем, чтобы пользователь не потерял отметки */
    }

    _contacts_delete_mode = false;
    if (_list_core) {
        _list_core->disableDeleteMode();
    }
    clearContactsDeleteSelection();
    m_contacts_sort_dirty = true;
    updateContactsDeleteHeaderButtons();
    ESP_LOGI(TAG, "Requested batch deletion of %d contacts by pub_key (req=%lu)", selected, (unsigned long)req_id);
    /* Обновление списка придёт по событию ContactsChanged/RequestCompleted через event pump приложения. */
}

/* ================= LVGL Callbacks ================= */

void ContactsListModule::onContactClicked(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self || !self->_app) return;

    int idx = (int)(intptr_t)lv_obj_get_user_data(obj);
    self->_app->onContactClickedFromModule(idx);
}

void ContactsListModule::onContactLongPressed(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    int idx = (int)(intptr_t)lv_obj_get_user_data(obj);
    self->selectSingleContactForDelete(idx);
}

void ContactsListModule::onContactDeleteCheckboxChanged(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    int idx = (int)(intptr_t)lv_obj_get_user_data(obj);
    self->toggleContactDeleteSelection(idx);
}

void ContactsListModule::onContactsDeleteClicked(lv_event_t *e)
{
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    self->applySelectedContactsDeletion();
}

void ContactsListModule::onContactsMenuClicked(lv_event_t *e)
{
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    self->buildContactsMenuDialog();
}

void ContactsListModule::onContactsMenuClose(lv_event_t *e)
{
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self || !self->_contacts_menu_overlay) return;

    lv_obj_del(self->_contacts_menu_overlay);
    self->_contacts_menu_overlay = nullptr;
    self->_contacts_filter_dropdown = nullptr;
    self->_contacts_sort_dropdown = nullptr;
}

void ContactsListModule::onContactsFilterChanged(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    uint32_t selected = lv_dropdown_get_selected(obj);
    self->setFilterMode((uint8_t)selected);
    self->refreshContactsList();
}

void ContactsListModule::onContactsSortChanged(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self) return;

    uint32_t selected = lv_dropdown_get_selected(obj);
    self->setSortMode((uint8_t)selected);
    self->refreshContactsList();
}

void ContactsListModule::onFavoriteClicked(lv_event_t *e)
{
    ContactsListModule *self = (ContactsListModule *)lv_event_get_user_data(e);
    if (!self || !self->_app || !self->_source) return;
    lv_obj_t *obj = lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(obj);
    const mc_contact_view_t *v = self->_source->viewPtr(idx);
    if (!v) return;
    uint32_t req_id = 0;
    bool nf = !v->favorite;
    if (mc_client_set_contact_favorite(self->_app->client(), v->id, nf, &req_id) == ESP_OK) {
        self->_source->updateLocalFavorite(idx, nf);
        self->refreshContactsList();
    }
}

/* ================= Menu Dialog ================= */

void ContactsListModule::buildContactsMenuDialog(void)
{
    if (_contacts_menu_overlay) {
        return;
    }

    lv_obj_t *scr = lv_scr_act();

    _contacts_menu_overlay = lv_obj_create(scr);
    lv_obj_set_size(_contacts_menu_overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(_contacts_menu_overlay, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(_contacts_menu_overlay, lv_color_black(), 0);
    lv_obj_set_style_border_width(_contacts_menu_overlay, 0, 0);
    lv_obj_clear_flag(_contacts_menu_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *panel = lv_obj_create(_contacts_menu_overlay);
    lv_obj_set_size(panel, lv_pct(80), lv_pct(60));
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(panel, 12, 0);
    lv_obj_set_style_pad_all(panel, 12, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Filter & Sort");
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, FONT_SMALL_UI, 0);
    lv_obj_set_width(title, lv_pct(100));

    lv_obj_t *filter_lbl = lv_label_create(panel);
    lv_label_set_text(filter_lbl, "Filter:");
    lv_obj_set_style_text_color(filter_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(filter_lbl, FONT_TINY_UI, 0);

    _contacts_filter_dropdown = lv_dropdown_create(panel);
    lv_dropdown_set_options(_contacts_filter_dropdown,
                             "All\n"
                             "Favorites\n"
                             "Chat\n"
                             "Repeaters\n"
                             "Rooms\n"
                             "Sensors");
    lv_dropdown_set_selected(_contacts_filter_dropdown, _contact_filter_mode);
    lv_obj_set_width(_contacts_filter_dropdown, lv_pct(100));
    lv_obj_set_style_text_font(_contacts_filter_dropdown, FONT_SMALL_UI, 0);
    lv_obj_add_event_cb(_contacts_filter_dropdown, onContactsFilterChanged, LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t *sort_lbl = lv_label_create(panel);
    lv_label_set_text(sort_lbl, "Sort by:");
    lv_obj_set_style_text_color(sort_lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(sort_lbl, FONT_TINY_UI, 0);

    _contacts_sort_dropdown = lv_dropdown_create(panel);
    lv_dropdown_set_options(_contacts_sort_dropdown,
                            "Recent\n"
                            "Name\n"
                            "Type");
    lv_dropdown_set_selected(_contacts_sort_dropdown, _contact_sort_mode);
    lv_obj_set_width(_contacts_sort_dropdown, lv_pct(100));
    lv_obj_set_style_text_font(_contacts_sort_dropdown, FONT_SMALL_UI, 0);
    lv_obj_add_event_cb(_contacts_sort_dropdown, onContactsSortChanged, LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t *close_btn = lv_btn_create(panel);
    lv_obj_set_size(close_btn, lv_pct(100), 32);
    lv_obj_set_style_bg_color(close_btn, COLOR_PRIMARY, 0);
    lv_obj_set_style_radius(close_btn, 6, 0);
    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_set_style_text_color(close_lbl, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(close_lbl, FONT_SMALL_UI, 0);
    lv_obj_center(close_lbl);
    lv_obj_add_event_cb(close_btn, onContactsMenuClose, LV_EVENT_CLICKED, this);
}
