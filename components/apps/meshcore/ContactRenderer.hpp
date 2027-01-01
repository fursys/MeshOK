#pragma once

#include <functional>

#include "IItemRenderer.hpp"
#include "ContactSource.hpp"

class ContactRenderer : public IItemRenderer<ContactItem> {
public:
    using DeleteModeProvider = std::function<bool()>;
    using SelectedProvider = std::function<bool(int index)>;
    using ToggleSelectionCallback = std::function<void(int index)>;
    using ToggleFavoriteCallback = std::function<void(int index)>;
    using UnixTimeProvider = std::function<uint32_t()>;

    lv_obj_t *createWidget(lv_obj_t *parent) override;
    void updateWidget(lv_obj_t *widget, ContactItem *item, int index) override;
    int getHeight(ContactItem *item) const override;

    // Статический метод для расчёта высоты карточки (используется в ContactsListModule)
    static int calcHeight();

    void setDeleteModeProvider(DeleteModeProvider cb) { _is_delete_mode = cb; }
    void setSelectedProvider(SelectedProvider cb) { _is_selected = cb; }
    void setToggleSelectionCallback(ToggleSelectionCallback cb) { _toggle_selection = cb; }
    void setToggleFavoriteCallback(ToggleFavoriteCallback cb) { _toggle_favorite = cb; }
    void setUnixTimeProvider(UnixTimeProvider cb) { _unix_time_provider = cb; }

private:
    UnixTimeProvider _unix_time_provider = nullptr;
    DeleteModeProvider _is_delete_mode = nullptr;
    SelectedProvider _is_selected = nullptr;
    ToggleSelectionCallback _toggle_selection = nullptr;
    ToggleFavoriteCallback _toggle_favorite = nullptr;

    static void onFavoriteClicked(lv_event_t *e);
    static void onSelectionChanged(lv_event_t *e);
};
