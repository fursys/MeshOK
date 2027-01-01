#pragma once

#include <functional>

#include "IItemRenderer.hpp"
#include "ChannelSource.hpp"

class ChannelRenderer : public IItemRenderer<ChannelItem> {
public:
    using DeleteModeProvider = std::function<bool()>;
    using SelectedProvider = std::function<bool(int index)>;
    using ToggleSelectionCallback = std::function<void(int index)>;

    lv_obj_t *createWidget(lv_obj_t *parent) override;
    void updateWidget(lv_obj_t *widget, ChannelItem *item, int index) override;
    int getHeight(ChannelItem *item) const override;

    void setDeleteModeProvider(DeleteModeProvider cb) { _is_delete_mode = cb; }
    void setSelectedProvider(SelectedProvider cb) { _is_selected = cb; }
    void setToggleSelectionCallback(ToggleSelectionCallback cb) { _toggle_selection = cb; }

private:
    DeleteModeProvider _is_delete_mode = nullptr;
    SelectedProvider _is_selected = nullptr;
    ToggleSelectionCallback _toggle_selection = nullptr;

    static void onSelectionChanged(lv_event_t *e);
};
