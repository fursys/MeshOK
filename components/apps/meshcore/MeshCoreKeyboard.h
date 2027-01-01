/*
 * MeshCoreKeyboard.h — Gboard-style EN/RU on-screen keyboard for LVGL 8.4.
 *
 * Provides 4 USER keyboard modes:
 *   LV_KEYBOARD_MODE_USER_1 — EN lower  (qwerty)
 *   LV_KEYBOARD_MODE_USER_2 — EN upper  (QWERTY)
 *   LV_KEYBOARD_MODE_USER_3 — RU lower  (йцукен)
 *   LV_KEYBOARD_MODE_USER_4 — RU upper  (ЙЦУКЕН)
 *
 * Usage:
 *   lv_obj_t *kb = lv_keyboard_create(parent);
 *   gboard_kb_apply(kb);     // replaces default event handler, sets maps
 *   lv_keyboard_set_textarea(kb, ta);
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

/**
 * Apply Gboard-style EN/RU layout to an existing lv_keyboard widget.
 * - Sets USER_1..USER_4 maps (global, affects all keyboards).
 * - Removes the default event handler and installs the custom one.
 * - Switches the keyboard to USER_1 (EN lower) mode.
 * - Applies the specified font to all keyboard buttons.
 *
 * Call once per keyboard instance after lv_keyboard_create().
 * 
 * @param kb     Pointer to lv_keyboard object
 * @param font   Font to use for keyboard buttons (use 24px font for symbols)
 */
void gboard_kb_apply(lv_obj_t *kb, const lv_font_t *font);

#ifdef __cplusplus
}
#endif
