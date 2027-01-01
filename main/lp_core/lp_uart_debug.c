#include "lp_uart_debug.h"

#if defined(CONFIG_MESHOK_LP_UART_DBG_CMD) && CONFIG_MESHOK_LP_UART_DBG_CMD

#include <stdbool.h>
#include "soc/soc.h"
#include "soc/lp_uart_reg.h"
#include "soc/lp_uart_struct.h"
#include "ulp_lp_core_interrupts.h"
#include "../meshcore_shared.h"

#define LP_UART_REG             (*((lp_uart_dev_t *)(uintptr_t)DR_REG_LP_UART_BASE))

extern meshcore_shared_t meshcore_shared;

#define DBG_UART_ACK_MAGIC      0xACu
#define DBG_CREDIT_BYTE         0x52u

#define DBG_INTR_RXFIFO_FULL    (1u << 0)
#define DBG_INTR_RXFIFO_OVF     (1u << 4)
#define DBG_INTR_RXFIFO_TOUT    (1u << 8)
#define DBG_INTR_MASK           (DBG_INTR_RXFIFO_FULL | DBG_INTR_RXFIFO_OVF | DBG_INTR_RXFIFO_TOUT)

#define DBG_RXQ_SIZE            32u
#define DBG_UART_TX_FIFO_CAP    32u

#if defined(CONFIG_MESHOK_LP_UART_DBG_TEST_INJ) && CONFIG_MESHOK_LP_UART_DBG_TEST_INJ
#define DBG_TEST_INJ_ENABLED 1
#else
#define DBG_TEST_INJ_ENABLED 0
#endif

#define INJ_ST_IDLE       0u
#define INJ_ST_WAIT_LEN   1u
#define INJ_ST_WAIT_DATA  2u

/* Максимальная давность кадра инъекции (секунды по lp_timestamp, который тикает от 1Hz SQW даже в WFI).
 * При потере связи с хостом парсер сам возвращается в IDLE и не блокирует команды status. */
#define INJ_FRAME_TIMEOUT_S     4u

static volatile uint8_t s_rxq[DBG_RXQ_SIZE];
static volatile uint8_t s_rx_r = 0;
static volatile uint8_t s_rx_w = 0;
#if DBG_TEST_INJ_ENABLED
static uint8_t s_inj_state = INJ_ST_IDLE;
static uint8_t s_inj_len = 0;
static uint8_t s_inj_pos = 0;
static uint8_t s_inj_chunk = 0;
static uint32_t s_inj_ts = 0;
#endif

static uint32_t lp_rx_fifo_count(void)
{
    return (uint32_t)LP_UART_REG.status.rxfifo_cnt;
}

static __attribute__((noinline)) void lp_uart_tx_bytes(const uint8_t *buf, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t guard = 50000u;
        while ((uint32_t)LP_UART_REG.status.txfifo_cnt >= DBG_UART_TX_FIFO_CAP) {
            if (--guard == 0u) return;
        }
        LP_UART_REG.fifo.val = (uint32_t)buf[i];
    }
}

#if DBG_TEST_INJ_ENABLED
static __attribute__((noinline)) void send_reply3(uint8_t code, uint8_t st)
{
    uint8_t rep[3] = { DBG_UART_ACK_MAGIC, code, st };
    lp_uart_tx_bytes(rep, 3);
}

static __attribute__((noinline)) void send_credit(void)
{
    uint8_t cr = DBG_CREDIT_BYTE;
    lp_uart_tx_bytes(&cr, 1);
}

#endif /* DBG_TEST_INJ_ENABLED */

static void send_xor_frame(uint8_t code, const uint8_t *payload, uint8_t plen)
{
    uint8_t hdr[2] = { DBG_UART_ACK_MAGIC, code };
    uint8_t x = (uint8_t)(hdr[0] ^ hdr[1]);
    for (uint8_t i = 0; i < plen; i++) x ^= payload[i];
    lp_uart_tx_bytes(hdr, 2u);
    lp_uart_tx_bytes(payload, (uint32_t)plen);
    lp_uart_tx_bytes(&x, 1u);
}

static __attribute__((noinline)) void send_ack2(uint8_t code)
{
    uint8_t ack[2] = { DBG_UART_ACK_MAGIC, code };
    lp_uart_tx_bytes(ack, 2);
}

#if defined(CONFIG_MESHOK_LP_UART_DBG_CURRENT) && CONFIG_MESHOK_LP_UART_DBG_CURRENT
#include "axp202_driver.h"

typedef struct {
    uint64_t sum_raw;    /* смещ. 0 */
    uint32_t count;      /* 8 */
    uint32_t start_ts;   /* 12 */
    uint32_t first_ts;   /* 16 */
    uint32_t last_ts;    /* 20 */
    uint16_t min_raw;    /* 24 */
    uint16_t max_raw;    /* 26 */
    uint16_t ext_count;  /* 28 */
    uint8_t  flags;      /* 30: бит0 = окно активно, бит1 = были сэмплы на внешнем питании */
    uint8_t  last_psu;   /* 31 */
} curr_stats_pl_t;

_Static_assert(sizeof(curr_stats_pl_t) == 32, "curr_stats_pl_t size");

static curr_stats_pl_t s_curr;

static __attribute__((noinline)) void curr_acc_reset(void)
{
    s_curr.sum_raw = 0;
    s_curr.count = 0;
    s_curr.start_ts = (uint32_t)meshcore_shared.lp_timestamp;
    s_curr.first_ts = 0;
    s_curr.last_ts = 0;
    s_curr.min_raw = 0;
    s_curr.max_raw = 0;
    s_curr.ext_count = 0;
    s_curr.last_psu = (uint8_t)meshcore_shared.axp202_power_source;
    s_curr.flags = 0x01u;
}

static __attribute__((noinline)) void send_curr_stats(void)
{
    send_xor_frame(10u, (const uint8_t *)&s_curr, (uint8_t)sizeof(s_curr));
}

void lp_curr_acc_on_sqw_tick(void)
{
    /* Вызывается из основного цикла LP на 1-Гц тике SQW. Считываем АЦП только когда окно включено
     * и HP в deep sleep — лишних I2C-чтений вне окна измерения не выполняется. */
    if (!(s_curr.flags & 0x01u) || (!(s_curr.flags & 0x04u) && meshcore_shared.hp_core_active) || !meshcore_shared.axp202_ready) return;

    uint8_t msb = 0, lsb = 0;
    if (axp202_read_register(AXP202_REG_DISCHARGE_CURR_H, &msb) != AXP202_OK) return;
    if (axp202_read_register(AXP202_REG_DISCHARGE_CURR_L, &lsb) != AXP202_OK) return;

    axp202_psu_t psu = AXP202_PSU_BAT;
    if (axp202_get_power_source(&psu) != AXP202_OK) psu = AXP202_PSU_BAT;

    uint16_t raw = (uint16_t)(((uint16_t)msb << 5) | ((uint16_t)lsb & 0x1Fu));
    uint32_t now_ts = (uint32_t)meshcore_shared.lp_timestamp;

    if (s_curr.count == 0u) {
        s_curr.min_raw = raw;
        s_curr.max_raw = raw;
        s_curr.first_ts = now_ts;
    } else {
        if (raw < s_curr.min_raw) s_curr.min_raw = raw;
        if (raw > s_curr.max_raw) s_curr.max_raw = raw;
    }
    s_curr.sum_raw += (uint64_t)raw;
    s_curr.count++;
    s_curr.last_ts = now_ts;
    s_curr.last_psu = (uint8_t)psu;
    meshcore_shared.axp202_power_source = (uint8_t)psu;
    if (psu != AXP202_PSU_BAT) {
        s_curr.flags |= 0x02u;
        if (s_curr.ext_count < 0xFFFFu) s_curr.ext_count++;
    }
}
#endif

void LP_CORE_ISR_ATTR ulp_lp_core_lp_uart_intr_handler(void)
{
    uint32_t guard = 64u;
    for (;;) {
        while (lp_rx_fifo_count() > 0u && guard-- > 0u) {
            uint8_t b = (uint8_t)(LP_UART_REG.fifo.val & 0xFFu);
            uint8_t next = (uint8_t)((s_rx_w + 1u) % DBG_RXQ_SIZE);
            if (next != s_rx_r) {
                s_rxq[s_rx_w] = b;
                s_rx_w = next;
            }
        }
        LP_UART_REG.int_clr.val = 0xFFFFFFFFu;
        if (lp_rx_fifo_count() == 0u || guard == 0u) break;
    }
}

void lp_uart_debug_init(void)
{
    s_rx_r = 0;
    s_rx_w = 0;
#if DBG_TEST_INJ_ENABLED
    s_inj_state = INJ_ST_IDLE;
#endif

    uint32_t guard = 64u;
    while (lp_rx_fifo_count() > 0u && guard-- > 0u) {
        (void)LP_UART_REG.fifo.val;
    }
    LP_UART_REG.int_clr.val = 0xFFFFFFFFu;

    LP_UART_REG.conf1.rxfifo_full_thrhd = 1;
    LP_UART_REG.tout_conf_sync.rx_tout_thrhd = 8;
    LP_UART_REG.tout_conf_sync.rx_tout_en = 1;
    LP_UART_REG.int_ena.val = (LP_UART_REG.int_ena.val & ~DBG_INTR_MASK) | DBG_INTR_MASK;
}

#if DBG_TEST_INJ_ENABLED
static __attribute__((noinline)) void inj_frame_byte(uint8_t b)
{
    if (s_inj_state == INJ_ST_WAIT_LEN) {
        if (b == 0u) {
            uint8_t st = lp_debug_ftdi_flush_fram();
            s_inj_state = INJ_ST_IDLE;
            send_reply3(0x05u, st);
            return;
        }
        if (b <= 200u) {
            s_inj_len = b;
            s_inj_pos = 0;
            s_inj_chunk = 0;
            s_inj_ts = (uint32_t)meshcore_shared.lp_timestamp;
            s_inj_state = INJ_ST_WAIT_DATA;
            send_credit(); /* хост шлёт первые <=16 байт только после этого кредита */
            return;
        }
        s_inj_state = INJ_ST_IDLE;
        send_reply3(0x05u, 0xEEu);
        return;
    }

    /* INJ_ST_WAIT_DATA: принимаем не более 16 байт до следующего кредита хосту. */
    if (!meshcore_shared.hp_core_active) {
        meshcore_shared.tx_packet[8u + s_inj_pos] = b;
    }
    s_inj_pos++;
    s_inj_chunk++;
    s_inj_ts = (uint32_t)meshcore_shared.lp_timestamp;
    if (s_inj_pos >= s_inj_len) {
        uint8_t st = lp_debug_ftdi_store_txpkt(s_inj_len);
        s_inj_state = INJ_ST_IDLE;
        send_reply3(0x05u, st); /* финальный ответ вместо кредита после последнего байта */
    } else if (s_inj_chunk >= 12u) {
        s_inj_chunk = 0;
        send_credit();
    }
}

#endif /* DBG_TEST_INJ_ENABLED */

static __attribute__((noinline)) void handle_cmd_byte(uint8_t b)
{
#if defined(CONFIG_MESHOK_LP_UART_DBG_CURRENT) && CONFIG_MESHOK_LP_UART_DBG_CURRENT
    if (b == 10u || b == 11u || b == 12u || b == 13u) {
        if (b == 11u || b == 13u) {
            curr_acc_reset();
            if (b == 13u) s_curr.flags |= 0x04u; /* бит2 = режим ALL: сэмплы и бодрствования, и сна */
            send_ack2(b);
        } else if (b == 12u) {
            s_curr.flags &= (uint8_t)~0x01u;
            send_ack2(12u);
        } else {
            send_curr_stats();
        }
        return;
    }
#endif
#if DBG_TEST_INJ_ENABLED
    if (s_inj_state != INJ_ST_IDLE) {
        inj_frame_byte(b);
        return;
    }
#endif

    if (b >= (uint8_t)'0' && b <= (uint8_t)'9') b = (uint8_t)(b - (uint8_t)'0');
#if DBG_TEST_INJ_ENABLED
    if (b > 9u) return;
#else
    if (b > 6u || b == 5u) return;
#endif
    uint8_t cmd = b;

#if DBG_TEST_INJ_ENABLED
    if (cmd == 5u) {
        if (!meshcore_shared.hp_core_active) {
            s_inj_state = INJ_ST_WAIT_LEN;
            s_inj_ts = (uint32_t)meshcore_shared.lp_timestamp;
            send_reply3(0x05u, DBG_CREDIT_BYTE);
        } else {
            send_reply3(0x05u, 0xEEu);
        }
        return;
    }
    if (cmd == 7u || cmd == 8u || cmd == 9u) {
        meshcore_shared.s6_diag[8] = (cmd == 7u) ? 1u : ((cmd == 8u) ? 2u : 3u);
        send_ack2(cmd);
        return;
    }
#endif
    if (cmd == 2u) {
        uint8_t pl[13];
        uint16_t vals[4];
        pl[0] = meshcore_shared.hp_core_active;
        pl[1] = meshcore_shared.wakeup_reason;
        pl[2] = meshcore_shared.sleep_button_pending;
        pl[3] = meshcore_shared.command;
        pl[4] = meshcore_shared.fram_pending_drain;
        vals[0] = meshcore_shared.fram_msg_count;
        vals[1] = meshcore_shared.buf_head;
        vals[2] = meshcore_shared.buf_tail;
        vals[3] = meshcore_shared.rx_packet_count;
        for (uint8_t k = 0; k < 4u; k++) {
            uint16_t v = vals[k];
            pl[5u + k * 2u] = (uint8_t)(v & 0xFFu);
            pl[6u + k * 2u] = (uint8_t)(v >> 8);
        }
        send_xor_frame(2u, pl, 13u);
        return;
    }
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    if (cmd == 4u) {
        uint8_t pl[48];
        for (uint8_t i = 0; i < 12u; i++) {
            uint32_t v = meshcore_shared.s6_diag[i];
            for (uint8_t j = 0; j < 4u; j++) {
                pl[i * 4u + j] = (uint8_t)(v >> (j * 8u));
            }
        }
        send_xor_frame(4u, pl, 48u);
        return;
    }
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

    send_ack2(cmd);
    lp_debug_button_press_mode(cmd); /* 0 сон, 1 wake, 3 BUFFER_FULL wake, 6 NEW_CONTACT wake */
}

void lp_uart_debug_poll(void)
{
#if DBG_TEST_INJ_ENABLED
    /* Страховочный таймаут незавершённого кадра по 1-секундному счётчику LP. */
    if (s_inj_state != INJ_ST_IDLE &&
        (uint32_t)((uint32_t)meshcore_shared.lp_timestamp - s_inj_ts) >= INJ_FRAME_TIMEOUT_S) {
        s_inj_state = INJ_ST_IDLE;
    }
#endif

    uint32_t count = 0;
    while (s_rx_r != s_rx_w && count < DBG_RXQ_SIZE) {
        uint8_t b = s_rxq[s_rx_r];
        s_rx_r = (uint8_t)((s_rx_r + 1u) % DBG_RXQ_SIZE);
        handle_cmd_byte(b);
        count++;
    }
}

#endif /* CONFIG_MESHOK_LP_UART_DBG_CMD */
