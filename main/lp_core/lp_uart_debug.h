#pragma once

/*
 * Минимальный отладочный канал команд на LP-core через LP UART0 (115200 8N1):
 *   LP TX = GPIO11 (FTDI RX), LP RX = GPIO10 (FTDI TX).
 * ВНИМАНИЕ: GPIO10 общий с выводом GPS TX. Команды через FTDI допустимо подавать ТОЛЬКО пока GPS не распаян
 * (либо отключён/отсоединён с GPIO10). Чтение с GPIO11 не конфликтует с приёмником GPS.
 *
 * Протокол «один байт = одна команда» (MESHOK_LP_UART_DBG_CMD):
 *   0 / '0' : SLEEP — эмуляция нажатия кнопки сна (no-op, если HP уже спит). Ответ [0xAC, 0x00] до действия.
 *   1 / '1' : WAKE  — эмуляция нажатия кнопки для пробуждения (no-op, если HP уже бодрствует). Ответ [0xAC, 0x01].
 *   2 / '2' : STATUS — 16-байтный пакет состояния LP/HP с XOR (см. doc/AGENT_REFERENCE.md).
 *   3 / '3' : BFULL — сервисный BUFFER_FULL wake при спящем HP. Ответ [0xAC, 0x03].
 *   4 / '4' : DIAG  — 12 uint32 счётчиков s6_diag + XOR (51 байт). Методы Python: status()/diag_ext().
 *   6 / '6' : NCWAKE— сервисный NEW_CONTACT wake при спящем HP. Ответ [0xAC, 0x06].
 * Тестовые коды под дополнительным Kconfig MESHOK_LP_UART_DBG_TEST_INJ (default n):
 *   5 : кредитная инъекция пакета/flush RAM→FRAM при спящем HP; 7/8/9 : тестовый mailbox s6_diag[8].
 * Отладочное окно среднего тока разряда батареи AXP202 под Kconfig MESHOK_LP_UART_DBG_CURRENT (default y):
 *   10 (0x0A, только бинарный) : CURR_READ  — пакет [0xAC, 10, 32 байта полей, XOR] (35 байт всего);
 *   11 (0x0B, только бинарный) : CURR_RESET — сброс накопителей и старт окна сна (только hp_core_active==0), ответ [0xAC, 0x0B];
 *   13 (0x0D, только бинарный) : CURR_ALL   — сброс и старт окна ALL (сэмплы каждую секунду и в бодрствовании, и во сне),
 *                                  ответ [0xAC, 0x0D] (флаг режима бит2 в pl[30] flags).
 *   12 (0x0C, только бинарный) : CURR_STOP  — выключить набор выборок (окно остаётся для чтения), ответ [0xAC, 0x0C].
 * Набор выборок идёт на 1-Гц тике SQW только пока hp_core_active==0 (HP в deep sleep). Поля pl[32]:
 * u64 sum_raw (0), u32 count (8), u32 start_ts (12), u32 first_ts (16), u32 last_ts (20), u16 min_raw (24),
 * u16 max_raw (26), u16 ext_count (28), u8 flags (30), u8 last_psu (31). Сумма raw13 позволяет посчитать
 * точное среднее в Python без целочисленного усечения мА на каждом сэмпле.
 * Неизвестные байты игнорируются без ответа. Ответы формируются в основном потоке LP (не в ISR).
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_MESHOK_LP_UART_DBG_CMD) && CONFIG_MESHOK_LP_UART_DBG_CMD
void lp_uart_debug_init(void);
void lp_uart_debug_poll(void);
#if defined(CONFIG_MESHOK_LP_UART_DBG_CURRENT) && CONFIG_MESHOK_LP_UART_DBG_CURRENT
void lp_curr_acc_on_sqw_tick(void);
#else
static inline void lp_curr_acc_on_sqw_tick(void) {}
#endif
#else
static inline void lp_uart_debug_init(void) {}
static inline void lp_uart_debug_poll(void) {}
static inline void lp_curr_acc_on_sqw_tick(void) {}
#endif

/* Вызывается только из основного потока LP: штатная эмуляция кнопки сна/бодрствования. */
void lp_debug_button_press_mode(uint8_t mode);

#if defined(CONFIG_MESHOK_LP_UART_DBG_TEST_INJ) && CONFIG_MESHOK_LP_UART_DBG_TEST_INJ
/* Стендовые помощники (только в основном потоке LP; работают только когда hp_core_active==0). */
uint8_t lp_debug_ftdi_store_txpkt(uint8_t len);
uint8_t lp_debug_ftdi_flush_fram(void);
#endif

#ifdef __cplusplus
}
#endif
