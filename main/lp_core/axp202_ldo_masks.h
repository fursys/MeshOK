#pragma once

/*
 * Чистые определения битовых масок регистра AXP202 0x12 (LDO/DC-DC output enable)
 * по даташиту AXP202 стр. 33. Не зависят от ESP-IDF / LP I2C и используются как
 * драйвером LP, так и host-тестами масок.
 *
 * Биты регистра 0x12 (REG 12H):
 *   bit 0 = EXTEN, bit 1 = DCDC3, bit 2 = LDO2, bit 3 = LDO4,
 *   bit 4 = DCDC2, bit 5 = DCDC1 (если присутствует), bit 6 = LDO3, bit 7 = reserved.
 */

#include <stdint.h>
#include <stdbool.h>

#define AXP202_LDO2_MASK      ((uint8_t)(1u << 2)) /* 0x04 */
#define AXP202_LDO3_MASK      ((uint8_t)(1u << 6)) /* 0x40 */
#define AXP202_LDO4_MASK      ((uint8_t)(1u << 3)) /* 0x08 */
#define DCDC3_MASK            ((uint8_t)(1u << 1)) /* 0x02 — питание ESP32-P4 */
#define DCDC2_MASK            ((uint8_t)(1u << 4)) /* 0x10 */
#define EXTEN_MASK            ((uint8_t)(1u << 0)) /* 0x01 */
#define RESERVED7_MASK        ((uint8_t)(1u << 7)) /* 0x80 */

#define AXP202_LDO12_PROTECTED_MASK \
    ((uint8_t)(DCDC3_MASK | DCDC2_MASK | EXTEN_MASK | RESERVED7_MASK))

/* Enum несёт номер LDO-канала внутри PMIC AXP202, а не номер бита и не имя периферии платы. */
typedef enum {
    AXP202_LDO2 = 2,
    AXP202_LDO3 = 3,
    AXP202_LDO4 = 4,
} axp202_ldo_t;

static inline uint8_t axp202_ldo_channel_mask(axp202_ldo_t ldo)
{
    switch ((int)ldo) {
    case AXP202_LDO2: return AXP202_LDO2_MASK;
    case AXP202_LDO3: return AXP202_LDO3_MASK;
    case AXP202_LDO4: return AXP202_LDO4_MASK;
    default:          return 0;
    }
}

/*
 * Чистый RMW-расчёт нового значения регистра 0x12 для включения/выключения одного
 * LDO-канала. Возвращает 0 при успехе (и пишет *out_reg), либо ненулевой код ошибки,
 * не меняя выход. Гарантии: меняется только целевой бит маски; DCDC3, DCDC2, EXTEN,
 * RESERVED7 и все нецелевые LDO-биты сохраняются строго как в old_reg.
 */
static inline int axp202_reg12_apply_ldo(uint8_t old_reg, axp202_ldo_t ldo,
                                        bool enable, uint8_t *out_reg)
{
    uint8_t mask = axp202_ldo_channel_mask(ldo);
    if (mask == 0 || out_reg == NULL) {
        return -2;
    }

    uint8_t next = enable ? (uint8_t)(old_reg | mask)
                          : (uint8_t)(old_reg & (uint8_t)~mask);

    if (((uint8_t)(old_reg ^ next) & (uint8_t)~mask) != 0) {
        return -3; /* изменился бит вне целевой LDO-маски */
    }
    if (((uint8_t)(old_reg ^ next) & AXP202_LDO12_PROTECTED_MASK) != 0) {
        return -4; /* задет защищённый системный бит */
    }

    *out_reg = next;
    return 0;
}
