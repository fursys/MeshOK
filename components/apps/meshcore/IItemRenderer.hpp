#pragma once

#include "lvgl.h"

template<typename T>
class IItemRenderer {
public:
    virtual ~IItemRenderer() = default;

    virtual lv_obj_t *createWidget(lv_obj_t *parent) = 0;
    virtual void updateWidget(lv_obj_t *widget, T *item, int index) = 0;

    virtual int getHeight(T *item) const
    {
        (void)item;
        return 90;
    }

    virtual void destroyWidget(lv_obj_t *widget)
    {
        (void)widget;
    }
};
