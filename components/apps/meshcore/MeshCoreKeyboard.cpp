/*
 * MeshCoreKeyboard.cpp — Gboard-style EN/RU LVGL keyboard (LVGL 8.4).
 *
 * 4 USER modes:
 *   USER_1 — EN lower   (qwerty)
 *   USER_2 — EN upper   (QWERTY)
 *   USER_3 — RU lower   (йцукен)
 *   USER_4 — RU upper   (ЙЦУКЕН)
 *
 * The custom event handler intercepts:
 *   LV_SYMBOL_UP  — toggle case (lower ↔ upper) within EN or RU
 *   "RU"          — switch to RU lower
 *   "EN"          — switch to EN lower
 *   "?123"        — switch to SPECIAL mode (custom map with "abc" at bottom-left)
 *   "abc"         — return from SPECIAL back to the previously active USER layout
 * Everything else is delegated to lv_keyboard_def_event_cb().
 */

#include "MeshCoreKeyboard.h"
#include <string.h>

namespace {

static const char *KB_SYMBOL_BACKSPACE = LV_SYMBOL_BACKSPACE;
static const char *KB_SYMBOL_ENTER = LV_SYMBOL_NEW_LINE;

struct KbPrevMode {
    lv_obj_t *kb;
    lv_keyboard_mode_t mode;
};
static KbPrevMode s_prev_modes[8] = {};

static void kb_save_prev_mode(lv_obj_t *kb, lv_keyboard_mode_t mode)
{
    int free_slot = -1;
    for (int i = 0; i < 8; i++) {
        if (s_prev_modes[i].kb == kb) {
            s_prev_modes[i].mode = mode;
            return;
        }
        if (!s_prev_modes[i].kb && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) {
        s_prev_modes[free_slot].kb = kb;
        s_prev_modes[free_slot].mode = mode;
    }
}

static lv_keyboard_mode_t kb_get_prev_mode(lv_obj_t *kb)
{
    for (int i = 0; i < 8; i++) {
        if (s_prev_modes[i].kb == kb) return s_prev_modes[i].mode;
    }
    return LV_KEYBOARD_MODE_USER_1;
}

} // namespace

/* =========================================================
 * Helper macros  (mirror lv_keyboard.c internals)
 * ========================================================= */
#define LV_KB_BTN(w)      (LV_BTNMATRIX_CTRL_POPOVER | (w))
/* Function keys: darker background, no repeat, click-trig */
#define KB_FN(w)          (LV_KEYBOARD_CTRL_BTN_FLAGS | (w))
/* Shift in LOWER mode: same style as function keys but NOT checked (no highlight) */
#define KB_SHIFT_LC(w)    (LV_BTNMATRIX_CTRL_NO_REPEAT | LV_BTNMATRIX_CTRL_CLICK_TRIG | (w))
/* Shift in UPPER mode: highlighted (checked) */
#define KB_SHIFT_UC(w)    (LV_KEYBOARD_CTRL_BTN_FLAGS | (w))
/* Backspace: highlighted, but repeatable (no NO_REPEAT) */
#define KB_BSP(w)         (LV_BTNMATRIX_CTRL_CHECKED | (w))

/* =========================================================
 * EN lower  (USER_1)   — 10 + 9 + 9 + 5 = 33 buttons
 * ========================================================= */
static const char *kb_en_lower[] = {
    "q","w","e","r","t","y","u","i","o","p","\n",
    "a","s","d","f","g","h","j","k","l","\n",
    LV_SYMBOL_UP, "z","x","c","v","b","n","m", KB_SYMBOL_BACKSPACE,"\n",
    "?123","RU"," ",".",KB_SYMBOL_ENTER,""
};
static const lv_btnmatrix_ctrl_t kb_en_lower_ctrl[] = {
    /* row 1: q-p (10) */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 2: a-l (9) */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 3: Shift(not-hi) z-m Backspace  (9) */
    KB_SHIFT_LC(2),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    KB_BSP(2),
    /* row 4: ?123 RU space . Enter  (5) */
    KB_FN(2), KB_FN(2), KB_FN(5), LV_KB_BTN(1), KB_FN(3)
};

/* =========================================================
 * EN upper  (USER_2)   — 10 + 9 + 9 + 5 = 33 buttons
 * ========================================================= */
static const char *kb_en_upper[] = {
    "Q","W","E","R","T","Y","U","I","O","P","\n",
    "A","S","D","F","G","H","J","K","L","\n",
    LV_SYMBOL_UP, "Z","X","C","V","B","N","M", KB_SYMBOL_BACKSPACE,"\n",
    "?123","RU"," ",".",KB_SYMBOL_ENTER,""
};
static const lv_btnmatrix_ctrl_t kb_en_upper_ctrl[] = {
    /* row 1 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 2 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 3: Shift highlighted */
    KB_SHIFT_UC(2),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    KB_BSP(2),
    /* row 4 */
    KB_FN(2), KB_FN(2), KB_FN(5), LV_KB_BTN(1), KB_FN(3)
};

/* =========================================================
 * RU lower  (USER_3)   — 11 + 11 + 11 + 7 = 40 buttons
 * Row 1: й ц у к е н г ш щ з х
 * Row 2: ф ы в а п р о л д ж э
 * Row 3: ↑ я ч с м и т ь б ю ⌫
 * Row 4: ?123 EN ъ ё [space] . ↵
 * ========================================================= */
static const char *kb_ru_lower[] = {
    "й","ц","у","к","е","н","г","ш","щ","з","х","\n",
    "ф","ы","в","а","п","р","о","л","д","ж","э","\n",
    LV_SYMBOL_UP,"я","ч","с","м","и","т","ь","б","ю",KB_SYMBOL_BACKSPACE,"\n",
    "?123","EN","ъ","ё"," ",".",KB_SYMBOL_ENTER,""
};
static const lv_btnmatrix_ctrl_t kb_ru_lower_ctrl[] = {
    /* row 1: й-х (11) */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 2: ф-э (11) */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 3: Shift ya-yu Backspace (11) */
    KB_SHIFT_LC(2),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    KB_BSP(2),
    /* row 4: ?123 EN ъ ё space . ↵ (7) */
    KB_FN(2), KB_FN(2), LV_KB_BTN(1), LV_KB_BTN(1), KB_FN(4), LV_KB_BTN(1), KB_FN(3)
};

/* =========================================================
 * RU upper  (USER_4)   — 11 + 11 + 11 + 7 = 40 buttons
 * ========================================================= */
static const char *kb_ru_upper[] = {
    "Й","Ц","У","К","Е","Н","Г","Ш","Щ","З","Х","\n",
    "Ф","Ы","В","А","П","Р","О","Л","Д","Ж","Э","\n",
    LV_SYMBOL_UP,"Я","Ч","С","М","И","Т","Ь","Б","Ю",KB_SYMBOL_BACKSPACE,"\n",
    "?123","EN","Ъ","Ё"," ",".",KB_SYMBOL_ENTER,""
};
static const lv_btnmatrix_ctrl_t kb_ru_upper_ctrl[] = {
    /* row 1 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 2 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 3: Shift highlighted */
    KB_SHIFT_UC(2),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    KB_BSP(2),
    /* row 4 */
    KB_FN(2), KB_FN(2), LV_KB_BTN(1), LV_KB_BTN(1), KB_FN(4), LV_KB_BTN(1), KB_FN(3)
};

/* =========================================================
 * SPECIAL (?123)   — 11 + 13 + 12 + 5 buttons
 * Row 2 col 1 "-" replaces default "abc" (same width 2);
 * Row 4 col 1 "abc" replaces LV_SYMBOL_KEYBOARD (KB_FN(2), same as "?123").
 * ========================================================= */
static const char *kb_spec[] = {
    "1","2","3","4","5","6","7","8","9","0",KB_SYMBOL_BACKSPACE,"\n",
    "-","+","&","/","*","=","%","!","?","#","<",">","\n",
    "\\","@","$","(",")","{","}","[","]",";","\"","'","\n",
    "abc",LV_SYMBOL_LEFT," ",LV_SYMBOL_RIGHT,LV_SYMBOL_OK,""
};
static const lv_btnmatrix_ctrl_t kb_spec_ctrl[] = {
    /* row 1 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    KB_BSP(2),
    /* row 2: "-" (w=2) + 11 symbols (w=1) = 12 entries */
    LV_KB_BTN(2),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 3 */
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1), LV_KB_BTN(1),
    LV_KB_BTN(1), LV_KB_BTN(1),
    /* row 4: standard widths (abc, left, space, right, ok); KB_FN matches "?123" style */
    KB_FN(2), LV_BTNMATRIX_CTRL_CHECKED | 2, 6, LV_BTNMATRIX_CTRL_CHECKED | 2, KB_FN(2)
};

/* =========================================================
 * Custom event callback
 * ========================================================= */
static void gboard_kb_event_cb(lv_event_t *e)
{
    /* Only intercept button-press (VALUE_CHANGED) events.
     * Other events are handled by the base btnmatrix class automatically. */
    if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED)
        return;

    lv_obj_t *kb = lv_event_get_target(e);
    uint16_t btn_idx = lv_btnmatrix_get_selected_btn(kb);
    if (btn_idx == LV_BTNMATRIX_BTN_NONE) return;

    const char *txt = lv_btnmatrix_get_btn_text(kb, btn_idx);
    if (!txt) return;

    lv_keyboard_mode_t mode = lv_keyboard_get_mode(kb);

    /* ---- Language switch ---- */
    if (strcmp(txt, "RU") == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_3);
        return;
    }
    if (strcmp(txt, "EN") == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_1);
        return;
    }

    /* ---- Shift / case toggle ---- */
    if (strcmp(txt, LV_SYMBOL_UP) == 0) {
        switch (mode) {
            case LV_KEYBOARD_MODE_USER_1: lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_2); break;
            case LV_KEYBOARD_MODE_USER_2: lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_1); break;
            case LV_KEYBOARD_MODE_USER_3: lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_4); break;
            case LV_KEYBOARD_MODE_USER_4: lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_3); break;
            default: break;
        }
        return;
    }

    /* ---- Numbers / specials mode ---- */
    if (strcmp(txt, "?123") == 0) {
        if (mode >= LV_KEYBOARD_MODE_USER_1 && mode <= LV_KEYBOARD_MODE_USER_4) {
            kb_save_prev_mode(kb, mode);
        }
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_SPECIAL);
        return;
    }

    /* ---- Return from SPECIAL to the layout active before "?123" ---- */
    if (strcmp(txt, "abc") == 0) {
        lv_keyboard_set_mode(kb, kb_get_prev_mode(kb));
        return;
    }
    if (strcmp(txt, "ABC") == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_2);
        return;
    }

    /* ---- Enter key: manually apply newline/ready behavior. ---- */
    if (strcmp(txt, KB_SYMBOL_ENTER) == 0) {
        /* Get the attached textarea from the keyboard internals */
        lv_obj_t *ta = lv_keyboard_get_textarea(kb);
        if (ta) {
            lv_textarea_add_char(ta, '\n');
            if (lv_textarea_get_one_line(ta)) {
                /* For one-line textarea, fire READY on keyboard (triggers send) */
                lv_event_send(kb, LV_EVENT_READY, NULL);
            }
        }
        return;
    }

    /* ---- Backspace key: delete one character directly. ---- */
    if (strcmp(txt, KB_SYMBOL_BACKSPACE) == 0) {
        lv_obj_t *ta = lv_keyboard_get_textarea(kb);
        if (ta) {
            lv_textarea_del_char(ta);
        }
        return;
    }

    /* ---- Everything else: defer to the default handler ---- */
    lv_keyboard_def_event_cb(e);

    /* After typing a letter while in upper-case mode, auto-switch back
     * to lower-case (one-shot Shift behaviour, like Gboard).
     * We detect "a letter was typed" as: txt is a single printable character
     * (byte length > 0 but short) that isn't a control key.
     * Russian letters are 2 bytes in UTF-8; ASCII letters are 1 byte.
     * Skip backspace, space, symbols (handled above or by default). */
    if (mode == LV_KEYBOARD_MODE_USER_2 || mode == LV_KEYBOARD_MODE_USER_4) {
        size_t len = strlen(txt);
        /* ASCII letter (1 byte) or Cyrillic letter (2 bytes): switch back */
        if ((len == 1 && txt[0] >= 'A' && txt[0] <= 'Z') ||
            (len == 2 && (uint8_t)txt[0] >= 0xC0)) {
            lv_keyboard_mode_t lc = (mode == LV_KEYBOARD_MODE_USER_2)
                                    ? LV_KEYBOARD_MODE_USER_1
                                    : LV_KEYBOARD_MODE_USER_3;
            lv_keyboard_set_mode(kb, lc);
        }
    }
}

/* =========================================================
 * Public API
 * ========================================================= */
void gboard_kb_apply(lv_obj_t *kb, const lv_font_t *font)
{
    if (!kb) return;

    /* Set all four USER-mode maps (stored in a global table inside
     * lv_keyboard.c, so this affects all keyboard instances). */
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_USER_1,
                        (const char **)kb_en_lower, kb_en_lower_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_USER_2,
                        (const char **)kb_en_upper, kb_en_upper_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_USER_3,
                        (const char **)kb_ru_lower, kb_ru_lower_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_USER_4,
                        (const char **)kb_ru_upper, kb_ru_upper_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_SPECIAL,
                        (const char **)kb_spec, kb_spec_ctrl);

    /* Apply font to keyboard (required for symbol rendering) */
    if (font) {
        lv_obj_set_style_text_font(kb, font, 0);
        lv_obj_set_style_text_font(kb, font, LV_PART_ITEMS);
    }

    /* Replace the default VALUE_CHANGED handler with our custom one. */
    lv_obj_remove_event_cb(kb, lv_keyboard_def_event_cb);
    lv_obj_add_event_cb(kb, gboard_kb_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Start in EN lower mode. */
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_1);
}
