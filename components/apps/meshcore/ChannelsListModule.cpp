#include "ChannelsListModule.hpp"

#include <cstdint>
#include <cstring>

#include "FontManager.h"
#include "esp_log.h"

static const char *TAG = "ChannelsModule";

static const lv_color_t COLOR_TEXT = lv_color_hex(0xE0E0E0);
static const lv_color_t COLOR_PRIMARY = lv_color_hex(0x0F3460);
static const lv_color_t COLOR_ACCENT = lv_color_hex(0x4CAF50);

ChannelsListModule::ChannelsListModule()
    : _width(0),
      _height(0),
      _channels_list(nullptr),
      _channels_add_btn(nullptr),
      _channels_delete_btn(nullptr),
      _channels_delete_mode(false),
      _list_core(nullptr),
      _source(nullptr),
      _renderer(nullptr),
      _open_chat_cb(nullptr),
      _add_channel_cb(nullptr)
{
    std::memset(_channels_delete_selected, 0, sizeof(_channels_delete_selected));
}

ChannelsListModule::~ChannelsListModule()
{
    destroy();
}

void ChannelsListModule::init(uint16_t width, uint16_t height)
{
    _width = width;
    _height = height;
    ESP_LOGI(TAG, "ChannelsListModule initialized: %dx%d", _width, _height);
}

void ChannelsListModule::destroy()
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

    _channels_list = nullptr;
    _channels_add_btn = nullptr;
    _channels_delete_btn = nullptr;
    _channels_delete_mode = false;
    clearDeleteSelection();
}

void ChannelsListModule::buildChannelsTab(lv_obj_t *parent)
{
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLL_CHAIN_VER);

    lv_obj_t *header = lv_obj_create(parent);
    lv_obj_set_size(header, lv_pct(100), 40);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_left(header, 8, 0);
    lv_obj_set_style_pad_right(header, 8, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "Channels");
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, FontManager::instance().getTitleFont(), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

    _channels_delete_btn = lv_btn_create(header);
    lv_obj_set_size(_channels_delete_btn, 40, 30);
    lv_obj_align(_channels_delete_btn, LV_ALIGN_RIGHT_MID, -56, 0);
    lv_obj_set_style_bg_color(_channels_delete_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_bg_opa(_channels_delete_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_channels_delete_btn, 8, 0);
    lv_obj_set_style_pad_all(_channels_delete_btn, 0, 0);
    lv_obj_add_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *delete_lbl = lv_label_create(_channels_delete_btn);
    lv_label_set_text(delete_lbl, LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(delete_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(delete_lbl, FontManager::instance().getTitleFont(), 0);
    lv_obj_center(delete_lbl);
    lv_obj_add_event_cb(_channels_delete_btn, onChannelsDeleteClicked, LV_EVENT_CLICKED, this);

    _channels_add_btn = lv_btn_create(header);
    lv_obj_set_size(_channels_add_btn, 40, 30);
    lv_obj_align(_channels_add_btn, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_bg_color(_channels_add_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(_channels_add_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_channels_add_btn, 8, 0);
    lv_obj_set_style_pad_all(_channels_add_btn, 0, 0);
    lv_obj_t *add_lbl = lv_label_create(_channels_add_btn);
    lv_label_set_text(add_lbl, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_color(add_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(add_lbl, FontManager::instance().getTitleFont(), 0);
    lv_obj_center(add_lbl);
    lv_obj_add_event_cb(_channels_add_btn, onAddChannelClicked, LV_EVENT_CLICKED, this);

    _channels_list = lv_obj_create(parent);
    lv_obj_set_size(_channels_list, lv_pct(100), _height - 100);
    lv_obj_set_pos(_channels_list, 0, 44);
    lv_obj_set_style_bg_opa(_channels_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_channels_list, 0, 0);
    lv_obj_set_style_pad_all(_channels_list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_left(_channels_list, 0, 0);
    lv_obj_set_style_pad_right(_channels_list, 0, 0);
    lv_obj_set_style_pad_top(_channels_list, 0, 0);
    lv_obj_set_style_pad_bottom(_channels_list, 0, 0);
    lv_obj_set_style_pad_row(_channels_list, 0, 0);
    lv_obj_set_flex_flow(_channels_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(_channels_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(_channels_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_channels_list, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_clear_flag(_channels_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER);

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

    ListCore<ChannelItem>::Config cfg;
    cfg.visible_items = 8;
    cfg.preload_items = 6;
    cfg.item_height = 74;
    cfg.enable_sort = true;
    cfg.enable_filter = true;
    cfg.enable_pagination = false;

    _list_core = new ListCore<ChannelItem>(_channels_list, cfg);
    _source = new ChannelSource();
    _renderer = new ChannelRenderer();

    _renderer->setDeleteModeProvider([this]() { return _channels_delete_mode; });
    _renderer->setSelectedProvider([this](int index) {
        return (index >= 0 && index < MC_CLIENT_MAX_CHANNELS) ? _channels_delete_selected[index] : false;
    });
    _renderer->setToggleSelectionCallback([this](int index) { toggleDeleteSelection(index); });

    _list_core->setDataSource(_source);
    _list_core->setRenderer(_renderer);
    _list_core->setClickedCallback([this](int index) {
        if (_channels_delete_mode) {
            toggleDeleteSelection(index);
            return;
        }
        if (_open_chat_cb) {
            _open_chat_cb(index);
        }
    });
    _list_core->setLongPressedCallback([this](int index) {
        selectSingleForDelete(index);
    });

    refreshChannelsList();
}

void ChannelsListModule::refreshChannelsList()
{
    updateDeleteHeaderButtons();
    if (_list_core && _source) {
        _source->refreshFromClient(_client);
        _list_core->setFilterMode(0);
        _list_core->setSortMode(0);
        _list_core->refresh(true);
    }
}

void ChannelsListModule::updateDeleteHeaderButtons()
{
    if (!_channels_delete_btn || !_channels_add_btn) {
        return;
    }

    const int selected = getDeleteSelectedCount();
    const bool show_delete = _channels_delete_mode && selected > 0;
    if (show_delete) {
        lv_obj_clear_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_channels_delete_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

void ChannelsListModule::clearDeleteSelection()
{
    std::memset(_channels_delete_selected, 0, sizeof(_channels_delete_selected));
}

int ChannelsListModule::getDeleteSelectedCount() const
{
    int count = MC_CLIENT_MAX_CHANNELS;
    int selected = 0;
    for (int i = 0; i < count; i++) {
        if (_channels_delete_selected[i]) {
            selected++;
        }
    }
    return selected;
}

void ChannelsListModule::selectSingleForDelete(int index)
{
    if (index < 0 || index >= MC_CLIENT_MAX_CHANNELS) {
        return;
    }

    _channels_delete_mode = true;
    clearDeleteSelection();
    _channels_delete_selected[index] = true;
    refreshChannelsList();
}

void ChannelsListModule::toggleDeleteSelection(int index)
{
    if (!_channels_delete_mode || index < 0 || index >= MC_CLIENT_MAX_CHANNELS) {
        return;
    }

    _channels_delete_selected[index] = !_channels_delete_selected[index];
    if (getDeleteSelectedCount() == 0) {
        _channels_delete_mode = false;
        clearDeleteSelection();
    }
    refreshChannelsList();
}

void ChannelsListModule::applySelectedDeletion()
{
    if (!_channels_delete_mode) {
        return;
    }

    const int selected = getDeleteSelectedCount();
    if (selected <= 0) {
        _channels_delete_mode = false;
        clearDeleteSelection();
        refreshChannelsList();
        return;
    }

    uint8_t slots[MC_CLIENT_MAX_CHANNELS];
    int nslots = 0;
    for (int i = 0; i < MC_CLIENT_MAX_CHANNELS; i++) {
        if (_channels_delete_selected[i] && _source) {
            const mc_channel_view_t *v = _source->viewPtr(i);
            if (v) slots[nslots++] = v->slot;
        }
    }
    for (int i = 0; i < nslots; i++) {
        uint32_t req_id = 0;
        if (_client) mc_client_remove_channel(_client, slots[i], &req_id);
    }

    _channels_delete_mode = false;
    clearDeleteSelection();
    refreshChannelsList();
    ESP_LOGI(TAG, "Deleted %d channels by multi-select", selected);
}

void ChannelsListModule::onChannelClicked(lv_event_t *e)
{
    ChannelsListModule *self = static_cast<ChannelsListModule *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }

    lv_obj_t *obj = lv_event_get_target(e);
    int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    if (self->_channels_delete_mode) {
        self->toggleDeleteSelection(index);
        return;
    }
    if (self->_open_chat_cb) {
        self->_open_chat_cb(index);
    }
}

void ChannelsListModule::onChannelLongPressed(lv_event_t *e)
{
    ChannelsListModule *self = static_cast<ChannelsListModule *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }

    lv_obj_t *obj = lv_event_get_target(e);
    int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    self->selectSingleForDelete(index);
}

void ChannelsListModule::onChannelsDeleteClicked(lv_event_t *e)
{
    ChannelsListModule *self = static_cast<ChannelsListModule *>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    self->applySelectedDeletion();
}

void ChannelsListModule::onAddChannelClicked(lv_event_t *e)
{
    ChannelsListModule *self = static_cast<ChannelsListModule *>(lv_event_get_user_data(e));
    if (!self || !self->_add_channel_cb) {
        return;
    }
    self->_add_channel_cb();
}
