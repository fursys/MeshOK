/*
 * LP-core firmware: ожидает нажатия кнопки SLEEP (GPIO13) и будит HP-ядро.
 * Запускается только в период deep sleep основного ядра.
 * Wakeup source: ULP_LP_CORE_WAKEUP_SOURCE_LP_IO (настраивается с HP-стороны).
 */
#include "ulp_lp_core.h"
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_print.h"
#include "../meshcore_shared.h"

int main(void)
{
    /* Пробуждаем основное (HP) ядро */
    lp_core_printf("LP: Waking HP core (reason: SLEEP_BUTTON, 0x%02X)\n", (int)WAKEUP_REASON_SLEEP_BUTTON);
    ulp_lp_core_wakeup_main_processor();

    /* Сбрасываем флаг прерывания GPIO */
    ulp_lp_core_gpio_clear_intr_status();

    return 0;
}
