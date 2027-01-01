#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

#include "axp202_ldo_masks.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

int main(void)
{
    /* Даташитные значения масок (REG 0x12 стр. 33) */
    CHECK(AXP202_LDO2_MASK == 0x04);
    CHECK(AXP202_LDO3_MASK == 0x40);
    CHECK(AXP202_LDO4_MASK == 0x08);
    CHECK(DCDC3_MASK == 0x02);
    CHECK(DCDC2_MASK == 0x10);
    CHECK(EXTEN_MASK == 0x01);
    CHECK(RESERVED7_MASK == 0x80);

    /* Значения enum = номера каналов PMIC, не номера бит и не маски */
    CHECK((int)AXP202_LDO2 == 2);
    CHECK((int)AXP202_LDO3 == 3);
    CHECK((int)AXP202_LDO4 == 4);

    const axp202_ldo_t channels[3] = { AXP202_LDO2, AXP202_LDO3, AXP202_LDO4 };
    const uint8_t masks[3] = { AXP202_LDO2_MASK, AXP202_LDO3_MASK, AXP202_LDO4_MASK };

    /* Ни одна LDO-маска не пересекается с защищёнными битами или чужими LDO */
    for (int i = 0; i < 3; i++) {
        CHECK((masks[i] & AXP202_LDO12_PROTECTED_MASK) == 0);
        for (int j = 0; j < 3; j++) {
            if (i != j) CHECK((masks[i] & masks[j]) == 0);
        }
        CHECK(axp202_ldo_channel_mask(channels[i]) == masks[i]);
    }
    CHECK(axp202_ldo_channel_mask((axp202_ldo_t)0) == 0);
    CHECK(axp202_ldo_channel_mask((axp202_ldo_t)1) == 0);
    CHECK(axp202_ldo_channel_mask((axp202_ldo_t)5) == 0);
    CHECK(axp202_ldo_channel_mask((axp202_ldo_t)99) == 0);

    /* Полный перебор всех 256 исходных значений регистра 0x12 × 3 канала × 2 операции */
    unsigned ops_checked = 0;
    for (unsigned old = 0; old < 256; old++) {
        for (int c = 0; c < 3; c++) {
            for (int en = 0; en < 2; en++) {
                uint8_t out = 0xAA;
                int rc = axp202_reg12_apply_ldo((uint8_t)old, channels[c], en != 0, &out);
                CHECK(rc == 0);
                uint8_t mask = masks[c];
                uint8_t expected = en ? ((uint8_t)old | mask) : ((uint8_t)old & (uint8_t)~mask);
                CHECK(out == expected);
                /* Ни один бит кроме целевой LDO не изменился */
                CHECK(((uint8_t)(out ^ old) & (uint8_t)~mask) == 0);
                /* Защищённые системные биты строго сохранены */
                CHECK(((out ^ old) & AXP202_LDO12_PROTECTED_MASK) == 0);
                ops_checked++;
            }
        }
    }

    /* Невалидные параметры отвергаются без записи выхода */
    uint8_t out = 0x55;
    CHECK(axp202_reg12_apply_ldo(0x12, (axp202_ldo_t)0, true, &out) == -2);
    CHECK(out == 0x55);
    CHECK(axp202_reg12_apply_ldo(0x12, (axp202_ldo_t)1, false, &out) == -2);
    CHECK(out == 0x55);
    CHECK(axp202_reg12_apply_ldo(0x12, AXP202_LDO2, true, NULL) == -2);

    printf("PASS axp202_ldo_masks: %u ops verified over all 256 reg states\n", ops_checked);
    return 0;
}
