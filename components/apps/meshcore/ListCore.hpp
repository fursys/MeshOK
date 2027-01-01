#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "esp_heap_caps.h"
#include "lvgl.h"
#include "IDataSource.hpp"
#include "IItemRenderer.hpp"
#include "IListPolicy.hpp"

template<typename T>
class ListCore {
public:
    struct Config {
        int visible_items = 12;
        int preload_items = 6;
        bool enable_sort = true;
        bool enable_filter = true;
        bool enable_pagination = true;
        int item_height = 90;
        int debounce_save_ms = 300000;
    };

    using ItemClickedCallback = std::function<void(int index)>;
    using ItemLongPressedCallback = std::function<void(int index)>;
    using LoadMoreCallback = std::function<void(bool is_older)>;
    using SelectionChangedCallback = std::function<void(int count)>;

    ListCore(lv_obj_t *parent, const Config &config = Config())
        : _parent(parent), _config(config)
    {
        if (_parent) {
            _list = lv_obj_create(_parent);
            lv_obj_set_size(_list, lv_pct(100), lv_pct(100));
            lv_obj_set_flex_grow(_list, 1);
            lv_obj_set_style_bg_opa(_list, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(_list, 0, 0);
            lv_obj_set_style_pad_all(_list, 0, LV_PART_MAIN);
            lv_obj_set_style_pad_row(_list, 0, LV_PART_MAIN);
            lv_obj_set_style_pad_column(_list, 0, LV_PART_MAIN);
            lv_obj_set_flex_flow(_list, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_set_scroll_dir(_list, LV_DIR_VER);
            lv_obj_clear_flag(_list, LV_OBJ_FLAG_SCROLL_ELASTIC);
            lv_obj_clear_flag(_list, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
            lv_obj_add_event_cb(_list, onScroll, LV_EVENT_SCROLL, this);
        }
    }

    ~ListCore()
    {
        clearWindowWidgets();

        if (_sorted_indices_psram) {
            heap_caps_free(_sorted_indices_psram);
            _sorted_indices_psram = nullptr;
            _sorted_capacity = 0;
            _sorted_count = 0;
        }

        if (_list) {
            lv_obj_del(_list);
            _list = nullptr;
        }
    }

    void setDataSource(IDataSource<T> *source)
    {
        _source = source;
        if (_source) {
            _source->setDataChangedCallback([this]() {
                _sort_dirty = true;
                refresh(false);
            });
        }
        _sort_dirty = true;
    }

    void setRenderer(IItemRenderer<T> *renderer) { _renderer = renderer; }
    void setPolicy(IListPolicy *policy) { _policy = policy; }

    void refresh(bool force = false)
    {
        if (!_list || !_source || !_renderer) {
            return;
        }

        if (!force && isScrolling()) {
            _deferred_refresh = true;
            return;
        }

        uint32_t start = lv_tick_get();
        lv_obj_update_layout(_parent);
        if (force || _sort_dirty) {
            applySortInternal();
        }

        _force_rebind = true;
        updateVisibleItems();

        if (_deferred_refresh) {
            _deferred_refresh = false;
        }
        _last_refresh_ms = lv_tick_elaps(start);
    }

    void refreshVisible()
    {
        if (!_list || !_source || !_renderer) {
            return;
        }
        _force_rebind = true;
        updateVisibleItems();
        _force_rebind = false;
    }

    void setItemHeight(int h)
    {
        if (h <= 0 || h == _config.item_height) {
            return;
        }
        int old_h = (_config.item_height > 0) ? _config.item_height : h;
        lv_coord_t old_scroll = getScrollY();
        _config.item_height = h;

        if (_list) {
            _window_rebuild_in_progress = true;
            for (size_t i = 0; i < _item_widgets.size(); i++) {
                if (_item_widgets[i]) {
                    lv_obj_set_height(_item_widgets[i], h);
                }
            }
            _window_rebuild_in_progress = false;
        }

        refresh(true);
        int new_y = static_cast<int>((static_cast<int64_t>(old_scroll) * h) / old_h);
        restoreScrollY(static_cast<lv_coord_t>(new_y));
    }

    bool isScrolling() const
    {
        if (!_list) return false;
        return lv_obj_is_scrolling(_list) || lv_obj_has_state(_list, LV_STATE_SCROLLED);
    }

    void reloadData()
    {
        _sort_dirty = true;
        _first_visible = 0;
        refresh(true);
    }

    void scrollTo(int index)
    {
        if (!_list || _sorted_count <= 0 || !_sorted_indices_psram) {
            return;
        }

        int pos = -1;
        for (int i = 0; i < _sorted_count; i++) {
            if (_sorted_indices_psram[i] == index) {
                pos = i;
                break;
            }
        }
        if (pos < 0) {
            return;
        }

        int item_h = (_config.item_height > 0) ? _config.item_height : 90;
        int y = pos * item_h;
        lv_obj_update_layout(_list);
        lv_obj_scroll_to_y(_list, y, LV_ANIM_OFF);
        updateVisibleItems();
        lv_obj_scroll_to_y(_list, y, LV_ANIM_OFF);
    }

    void setSortMode(int mode)
    {
        if (_sort_mode != mode) {
            _sort_mode = mode;
            _sort_dirty = true;
        }
    }

    void setFilterMode(int mode)
    {
        if (_filter_mode != mode) {
            _filter_mode = mode;
            _sort_dirty = true;
        }
    }

    void applySort() { applySortInternal(); }

    void enableDeleteMode() { _delete_mode = true; }

    void disableDeleteMode()
    {
        _delete_mode = false;
        _selected_indices.clear();
        _selected_count = 0;
        if (_selection_changed_cb) {
            _selection_changed_cb(_selected_count);
        }
    }

    void forceRedraw()
    {
        refresh(false);
    }

    bool isDeleteMode() const { return _delete_mode; }

    void toggleItemSelected(int index)
    {
        if (!_delete_mode) {
            return;
        }

        for (size_t i = 0; i < _selected_indices.size(); i++) {
            if (_selected_indices[i] == index) {
                _selected_indices.erase(_selected_indices.begin() + static_cast<long>(i));
                _selected_count = static_cast<int>(_selected_indices.size());
                if (_selection_changed_cb) {
                    _selection_changed_cb(_selected_count);
                }
                return;
            }
        }

        _selected_indices.push_back(index);
        _selected_count = static_cast<int>(_selected_indices.size());
        if (_selection_changed_cb) {
            _selection_changed_cb(_selected_count);
        }
    }

    int getSelectedCount() const { return _selected_count; }
    const std::vector<int> &getSelectedIndices() const { return _selected_indices; }

    void setClickedCallback(ItemClickedCallback cb) { _clicked_cb = cb; }
    void setLongPressedCallback(ItemLongPressedCallback cb) { _long_pressed_cb = cb; }
    void setLoadMoreCallback(LoadMoreCallback cb) { _load_more_cb = cb; }
    void setSelectionChangedCallback(SelectionChangedCallback cb) { _selection_changed_cb = cb; }

    int getFirstVisibleIndex() const { return _first_visible; }
    int getLastVisibleIndex() const { return (_visible_count > 0) ? (_first_visible + _visible_count - 1) : -1; }
    int getVisibleCount() const { return _visible_count; }
    int getTotalCount() const { return _source ? _source->getCount() : 0; }
    int getFilteredCount() const { return _sorted_count; }

    lv_coord_t getScrollY() const
    {
        return _list ? lv_obj_get_scroll_y(_list) : 0;
    }

    void restoreScrollY(lv_coord_t scroll_y)
    {
        if (_list) {
            lv_obj_scroll_to_y(_list, scroll_y, LV_ANIM_OFF);
        }
    }

    uint32_t getLastRefreshTimeMs() const { return _last_refresh_ms; }
    uint32_t getLastSortTimeMs() const { return _last_sort_ms; }

protected:
    void computeWindowParams()
    {
        int item_h = (_config.item_height > 0) ? _config.item_height : 90;
        int list_h = lv_obj_get_height(_list);
        int real_vis = (list_h >= item_h) ? ((list_h + item_h - 1) / item_h) : 1;
        _vis_rows = real_vis + 1;
        int vis = _vis_rows;
        if (vis < _config.visible_items) vis = _config.visible_items;
        if (vis < 1) vis = 1;
        int preload = _config.preload_items > 0 ? _config.preload_items : 1;
        _preload = preload;
        _window_size = vis + (2 * preload);
        if (_window_size < 1) _window_size = 1;
    }

    int computeTargetFirst(int scroll_y, int pool_size) const
    {
        int item_height = (_config.item_height > 0) ? _config.item_height : 90;
        int total = _sorted_count;
        int y = scroll_y < 0 ? 0 : scroll_y;
        int current_idx = y / item_height;
        int first = current_idx - _preload;
        if (first < 0) first = 0;
        int max_first = std::max(0, total - pool_size);
        if (first > max_first) first = max_first;
        return first;
    }

    void updateVisibleItems()
    {
        if (!_list || !_renderer || !_source) {
            return;
        }

        if (_window_rebuild_in_progress) {
            return;
        }
        _window_rebuild_in_progress = true;

        ensureSpacerWidgets();

        int total = _sorted_count;
        if (total <= 0 || !_sorted_indices_psram) {
            clearWindowWidgets();
            setSpacerHeights(0, 0);
            _visible_count = 0;
            _first_visible = 0;
            _force_rebind = false;
            _window_rebuild_in_progress = false;
            return;
        }

        int item_height = (_config.item_height > 0) ? _config.item_height : 90;
        computeWindowParams();
        int target_pool = std::min(_window_size, total);
        ensurePoolSize(target_pool);

        int pool_size = static_cast<int>(_item_widgets.size());
        if (pool_size <= 0) {
            _visible_count = 0;
            _first_visible = 0;
            _force_rebind = false;
            _window_rebuild_in_progress = false;
            return;
        }

        lv_coord_t saved_scroll_y = lv_obj_get_scroll_y(_list);
        int first = computeTargetFirst(saved_scroll_y, pool_size);
        int end = first + pool_size;

        lv_coord_t top_h = static_cast<lv_coord_t>(first) * item_height;
        lv_coord_t bottom_h = static_cast<lv_coord_t>(total - end) * item_height;
        setSpacerHeights(top_h, bottom_h);

        _first_visible = first;
        _visible_count = pool_size;

        if (static_cast<int>(_item_indices.size()) != pool_size) {
            _item_indices.resize(static_cast<size_t>(pool_size), -1);
        }

        for (int local = 0; local < pool_size; local++) {
            int pos = first + local;
            lv_obj_t *widget = _item_widgets[static_cast<size_t>(local)];
            if (!widget) continue;

            if (lv_obj_get_height(widget) != item_height) {
                lv_obj_set_height(widget, item_height);
            }

            int source_index = _sorted_indices_psram[pos];
            bool need_bind = _force_rebind || (_item_indices[static_cast<size_t>(local)] != source_index);
            if (!need_bind) {
                continue;
            }

            _item_indices[static_cast<size_t>(local)] = source_index;
            lv_obj_set_user_data(widget, reinterpret_cast<void *>(static_cast<intptr_t>(source_index)));

            T *item = _source->getItem(source_index);
            if (item) {
                _renderer->updateWidget(widget, item, source_index);
            }
        }

        _force_rebind = false;

        lv_obj_update_layout(_list);
        if (lv_obj_get_scroll_y(_list) != saved_scroll_y) {
            lv_obj_scroll_to_y(_list, saved_scroll_y, LV_ANIM_OFF);
        }

        _window_rebuild_in_progress = false;
    }

    void ensurePoolSize(int target)
    {
        if (target < 0) target = 0;

        while (static_cast<int>(_item_widgets.size()) > target) {
            lv_obj_t *widget = _item_widgets.back();
            _item_widgets.pop_back();
            if (!widget) continue;
            if (_renderer) {
                _renderer->destroyWidget(widget);
            }
            lv_obj_del(widget);
        }
        if (static_cast<int>(_item_indices.size()) > target) {
            _item_indices.resize(static_cast<size_t>(target));
        }

        int item_height = (_config.item_height > 0) ? _config.item_height : 90;
        while (static_cast<int>(_item_widgets.size()) < target) {
            lv_obj_t *widget = _renderer->createWidget(_list);
            if (!widget) {
                break;
            }
            lv_obj_set_height(widget, item_height);
            lv_obj_set_user_data(widget, nullptr);
            lv_obj_add_event_cb(widget, onItemClicked, LV_EVENT_SHORT_CLICKED, this);
            lv_obj_add_event_cb(widget, onItemLongPressed, LV_EVENT_LONG_PRESSED, this);

            if (_bottom_spacer) {
                int child_count = static_cast<int>(lv_obj_get_child_cnt(_list));
                int target_idx = std::max(0, child_count - 2);
                lv_obj_move_to_index(widget, target_idx);
            }

            _item_widgets.push_back(widget);
            _item_indices.push_back(-1);
        }
    }

    void setSpacerHeights(lv_coord_t top_h, lv_coord_t bottom_h)
    {
        if (_top_spacer && lv_obj_get_height(_top_spacer) != top_h) {
            lv_obj_set_height(_top_spacer, top_h);
        }
        if (_bottom_spacer && lv_obj_get_height(_bottom_spacer) != bottom_h) {
            lv_obj_set_height(_bottom_spacer, bottom_h);
        }
    }

    static void onScroll(lv_event_t *e)
    {
        ListCore<T> *self = static_cast<ListCore<T> *>(lv_event_get_user_data(e));
        if (!self || !self->_list) {
            return;
        }

        if (self->_window_rebuild_in_progress) {
            return;
        }

        int total = self->_sorted_count;
        int pool_size = static_cast<int>(self->_item_widgets.size());
        if (total > 0 && pool_size > 0) {
            int item_height = (self->_config.item_height > 0) ? self->_config.item_height : 90;
            int y = lv_obj_get_scroll_y(self->_list);
            if (y < 0) {
                y = 0;
            }

            int current_idx = y / item_height;
            int vis_rows = (self->_vis_rows > 0) ? self->_vis_rows : (self->_config.visible_items + 2);
            int min_offset = 2;
            int max_offset = pool_size - vis_rows - 1;
            if (max_offset < min_offset + 2) {
                max_offset = min_offset + 2;
            }
            int offset = current_idx - self->_first_visible;
            bool need_rebuild = (self->_visible_count != pool_size)
                                || (offset < min_offset)
                                || (offset > max_offset);

            if (need_rebuild) {
                int next_first = current_idx - self->_preload;
                if (next_first < 0) next_first = 0;
                int max_first = std::max(0, total - pool_size);
                if (next_first > max_first) next_first = max_first;

                if (next_first != self->_first_visible) {
                    self->updateVisibleItems();
                }
            }
        }

        self->checkLoadMore();
    }

    void checkLoadMore()
    {
        if (!_config.enable_pagination || !_load_more_cb || !_list) {
            return;
        }

        lv_coord_t top_gap = lv_obj_get_scroll_top(_list);
        lv_coord_t bottom_gap = lv_obj_get_scroll_bottom(_list);
        bool top_edge = top_gap <= _config.item_height;
        bool bottom_edge = bottom_gap <= _config.item_height;

        if (top_edge && !_load_more_top_armed) {
            _load_more_top_armed = true;
            _load_more_cb(false);
        } else if (!top_edge) {
            _load_more_top_armed = false;
        }

        if (bottom_edge && !_load_more_bottom_armed) {
            _load_more_bottom_armed = true;
            _load_more_cb(true);
        } else if (!bottom_edge) {
            _load_more_bottom_armed = false;
        }
    }

    static void onItemClicked(lv_event_t *e)
    {
        ListCore<T> *self = static_cast<ListCore<T> *>(lv_event_get_user_data(e));
        if (!self || !self->_clicked_cb) {
            return;
        }

        lv_obj_t *obj = lv_event_get_target(e);
        int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
        self->_clicked_cb(index);
    }

    static void onItemLongPressed(lv_event_t *e)
    {
        ListCore<T> *self = static_cast<ListCore<T> *>(lv_event_get_user_data(e));
        if (!self || !self->_long_pressed_cb) {
            return;
        }

        lv_obj_t *obj = lv_event_get_target(e);
        int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
        self->_long_pressed_cb(index);
    }

    lv_obj_t *_parent = nullptr;
    lv_obj_t *_list = nullptr;
    Config _config;

    IDataSource<T> *_source = nullptr;
    IItemRenderer<T> *_renderer = nullptr;
    IListPolicy *_policy = nullptr;

    std::vector<lv_obj_t *> _item_widgets;
    std::vector<int> _item_indices;
    int _visible_count = 0;
    int _first_visible = 0;

    int *_sorted_indices_psram = nullptr;
    int _sorted_capacity = 0;
    int _sorted_count = 0;
    bool _sort_dirty = true;
    int _sort_mode = 0;
    int _filter_mode = 0;

    bool _delete_mode = false;
    std::vector<int> _selected_indices;
    int _selected_count = 0;

    ItemClickedCallback _clicked_cb = nullptr;
    ItemLongPressedCallback _long_pressed_cb = nullptr;
    LoadMoreCallback _load_more_cb = nullptr;
    SelectionChangedCallback _selection_changed_cb = nullptr;

    uint32_t _last_refresh_ms = 0;
    uint32_t _last_sort_ms = 0;

    bool _load_more_top_armed = false;
    bool _load_more_bottom_armed = false;
    bool _window_rebuild_in_progress = false;
    bool _force_rebind = true;
    bool _deferred_refresh = false;
    lv_obj_t *_top_spacer = nullptr;
    lv_obj_t *_bottom_spacer = nullptr;
    int _window_size = 0;
    int _preload = 6;
    int _vis_rows = 0;

    void ensureSpacerWidgets()
    {
        if (!_list) {
            return;
        }

        if (!_top_spacer) {
            _top_spacer = lv_obj_create(_list);
            lv_obj_set_width(_top_spacer, lv_pct(100));
            lv_obj_set_height(_top_spacer, 0);
            lv_obj_set_style_bg_opa(_top_spacer, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(_top_spacer, 0, 0);
            lv_obj_set_style_pad_all(_top_spacer, 0, 0);
            lv_obj_clear_flag(_top_spacer, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(_top_spacer, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_move_to_index(_top_spacer, 0);
        }

        if (!_bottom_spacer) {
            _bottom_spacer = lv_obj_create(_list);
            lv_obj_set_width(_bottom_spacer, lv_pct(100));
            lv_obj_set_height(_bottom_spacer, 0);
            lv_obj_set_style_bg_opa(_bottom_spacer, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(_bottom_spacer, 0, 0);
            lv_obj_set_style_pad_all(_bottom_spacer, 0, 0);
            lv_obj_clear_flag(_bottom_spacer, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(_bottom_spacer, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_move_to_index(_bottom_spacer, static_cast<int32_t>(lv_obj_get_child_cnt(_list) - 1));
        }
    }

    void clearWindowWidgets()
    {
        for (size_t i = 0; i < _item_widgets.size(); i++) {
            lv_obj_t *widget = _item_widgets[i];
            if (!widget) continue;
            if (_renderer) {
                _renderer->destroyWidget(widget);
            }
            lv_obj_del(widget);
        }
        _item_widgets.clear();
        _item_indices.clear();
    }

    void applySortInternal()
    {
        if (!_source) {
            _sorted_count = 0;
            _sort_dirty = false;
            _visible_count = 0;
            _first_visible = 0;
            return;
        }

        uint32_t start = lv_tick_get();
        int count = _source->getCount();

        if (!ensureSortedCapacity(count)) {
            _sorted_count = 0;
            _sort_dirty = false;
            _visible_count = 0;
            _first_visible = 0;
            return;
        }

        _sorted_count = 0;
        if (count > 0) {
            for (int i = 0; i < count; i++) {
                if (!_config.enable_filter || _source->filter(i, _filter_mode)) {
                    _sorted_indices_psram[_sorted_count++] = i;
                }
            }

            if (_config.enable_sort && _sorted_count > 0) {
                _source->sort(_sorted_indices_psram, _sorted_count, _sort_mode);
            }
        }

        _last_sort_ms = lv_tick_elaps(start);
        _sort_dirty = false;
    }

    bool ensureSortedCapacity(int required)
    {
        if (required <= _sorted_capacity) {
            return true;
        }

        int new_capacity = std::max(required, _sorted_capacity + 64);
        int *new_buf = static_cast<int *>(heap_caps_malloc(
            sizeof(int) * static_cast<size_t>(new_capacity),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!new_buf) {
            return false;
        }

        if (_sorted_indices_psram) {
            heap_caps_free(_sorted_indices_psram);
        }
        _sorted_indices_psram = new_buf;
        _sorted_capacity = new_capacity;
        return true;
    }
};
