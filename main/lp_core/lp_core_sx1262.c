#include "lp_core_sx1262.h"
#include <string.h>
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_spi.h"
#include "ulp_lp_core_interrupts.h"
#include "sdkconfig.h"

/* Externs from main module */
extern meshcore_shared_t meshcore_shared;
extern volatile uint32_t s_flag_tx_active;

/* LP SPI timeout: 100 ms */
#define LP_SPI_TIMEOUT  500000

/* Wrapper: track every SPI error */
static esp_err_t spi_xfer(lp_spi_transaction_t *t)
{
    /* Use critical section to prevent ISRs from interfering with SPI bus state */
    ulp_lp_core_intr_disable();
    ulp_lp_core_gpio_set_level(PIN_LORA_CS, 0);
    esp_err_t err = lp_core_lp_spi_master_transfer(t, LP_SPI_TIMEOUT);
    ulp_lp_core_gpio_set_level(PIN_LORA_CS, 1);
    ulp_lp_core_intr_enable();

    return err;
}

void sx_wait_busy(void)
{
    /* Poll BUSY pin (active HIGH) with timeout ~200 ms */
    for (uint32_t i = 0; i < 200000; i++) {
        if (ulp_lp_core_gpio_get_level(SX_PIN_BUSY) == 0) {
            ulp_lp_core_delay_us(5); /* Small safety margin */
            return;
        }
        ulp_lp_core_delay_us(1);
    }
    meshcore_shared.sx1262_error = 0xBB; /* BUSY timeout */
}

/* Send opcode + params (write-only SPI command) */
static void sx_write_cmd(uint8_t opcode, const uint8_t *params, uint8_t len)
{
    sx_wait_busy();

    uint8_t tx[16];
    tx[0] = opcode;
    if (len > 0 && len <= 14)
        memcpy(&tx[1], params, len);

    lp_spi_transaction_t t = {
        .tx_length    = 1u + len,
        .rx_length    = 0,
        .tx_buffer    = tx,
        .rx_buffer    = NULL,
        .bus          = 0,
        .command      = 0,
        .address      = 0,
        .command_bits = 0,
        .address_bits = 0,
        .dummy_bits   = 0,
    };
    spi_xfer(&t);
}

/* Send opcode + NOP, then receive `len` bytes. */
static void sx_read_cmd(uint8_t opcode, uint8_t *out, uint8_t len)
{
    sx_wait_busy();

    uint8_t tx[16];
    uint8_t rx[16];
    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = opcode;
    tx[1] = 0x00;

    lp_spi_transaction_t t = {
        .tx_length    = 2u + len,
        .rx_length    = 2u + len,
        .tx_buffer    = tx,
        .rx_buffer    = rx,
        .bus          = 0,
        .command      = 0,
        .address      = 0,
        .command_bits = 0,
        .address_bits = 0,
        .dummy_bits   = 0,
    };
    spi_xfer(&t);

    if (len <= 14)
        memcpy(out, &rx[2], len);
}

void sx_write_reg(uint16_t addr, const uint8_t *data, uint8_t len)
{
    sx_wait_busy();

    uint8_t tx[4 + 16];
    tx[0] = SX_WRITE_REGISTER;
    tx[1] = (addr >> 8) & 0xFF;
    tx[2] = addr & 0xFF;
    memcpy(&tx[3], data, len);

    lp_spi_transaction_t t = {
        .tx_length    = 3u + len,
        .rx_length    = 0,
        .tx_buffer    = tx,
        .rx_buffer    = NULL,
        .bus          = 0,
        .command      = 0,
        .address      = 0,
        .command_bits = 0,
        .address_bits = 0,
        .dummy_bits   = 0,
    };
    spi_xfer(&t);
}

static void sx_read_buffer(uint8_t offset, uint8_t *data, uint8_t total)
{
    uint8_t done = 0;
    while (done < total) {
        uint8_t chunk = total - done;
        if (chunk > (LP_SPI_MAX_CHUNK - 3)) chunk = LP_SPI_MAX_CHUNK - 3;

        sx_wait_busy();

        uint8_t tx_buf[LP_SPI_MAX_CHUNK];
        uint8_t rx_buf[LP_SPI_MAX_CHUNK];
        memset(tx_buf, 0, sizeof(tx_buf));
        memset(rx_buf, 0, sizeof(rx_buf));
        tx_buf[0] = SX_READ_BUFFER;
        tx_buf[1] = offset + done;
        tx_buf[2] = 0x00;

        lp_spi_transaction_t t = {
            .tx_length    = 3u + chunk,
            .rx_length    = 3u + chunk,
            .tx_buffer    = tx_buf,
            .rx_buffer    = rx_buf,
            .bus          = 0,
            .command      = 0,
            .address      = 0,
            .command_bits = 0,
            .address_bits = 0,
            .dummy_bits   = 0,
        };
        spi_xfer(&t);

        memcpy(&data[done], &rx_buf[3], chunk);
        done += chunk;
    }
}

static void sx_write_buffer(uint8_t offset, const uint8_t *data, uint8_t total)
{
    uint8_t done = 0;
    while (done < total) {
        uint8_t chunk = total - done;
        if (chunk > (LP_SPI_MAX_CHUNK - 2)) chunk = LP_SPI_MAX_CHUNK - 2;

        sx_wait_busy();

        uint8_t tx_buf[LP_SPI_MAX_CHUNK];
        tx_buf[0] = SX_WRITE_BUFFER;
        tx_buf[1] = offset + done;
        memcpy(&tx_buf[2], &data[done], chunk);

        lp_spi_transaction_t t = {
            .tx_length    = 2u + chunk,
            .rx_length    = 0,
            .tx_buffer    = tx_buf,
            .rx_buffer    = NULL,
            .bus          = 0,
            .command      = 0,
            .address      = 0,
            .command_bits = 0,
            .address_bits = 0,
            .dummy_bits   = 0,
        };
        spi_xfer(&t);
        done += chunk;
    }
}

void sx_reset(void)
{
#if SX_PIN_RST >= 0
    ulp_lp_core_gpio_set_level(SX_PIN_RST, 0);
    ulp_lp_core_delay_us(500);
    ulp_lp_core_gpio_set_level(SX_PIN_RST, 1);
#endif
    ulp_lp_core_delay_us(10000);
}

void sx_set_standby(void)
{
    uint8_t p = SX_STDBY_RC;
    sx_write_cmd(SX_SET_STANDBY, &p, 1);
}

uint16_t sx_get_irq_status(void)
{
    uint8_t buf[2];
    sx_read_cmd(SX_GET_IRQ_STATUS, buf, 2);
    return ((uint16_t)buf[0] << 8) | buf[1];
}

void sx_clear_irq(uint16_t mask)
{
    uint8_t p[2] = { (uint8_t)(mask >> 8), (uint8_t)(mask & 0xFF) };
    sx_write_cmd(SX_CLEAR_IRQ_STATUS, p, 2);
}

uint16_t sx_get_device_errors(void)
{
    uint8_t buf[2];
    sx_read_cmd(SX_GET_DEVICE_ERRORS, buf, 2);
    return ((uint16_t)buf[0] << 8) | buf[1];
}

void sx_clear_device_errors(void)
{
    uint8_t p[2] = { 0, 0 };
    sx_write_cmd(SX_CLEAR_DEVICE_ERRORS, p, 2);
}

static void sx_set_lora_sync_word(uint8_t sw)
{
    uint8_t msb = (sw & 0xF0) | 0x04;
    uint8_t lsb = ((sw & 0x0F) << 4) | 0x04;
    sx_write_reg(SX_REG_LORA_SYNC_MSB, &msb, 1);
    sx_write_reg(SX_REG_LORA_SYNC_LSB, &lsb, 1);
}

static uint8_t bw_to_sx(uint8_t bw_idx)
{
    static const uint8_t map[10] = {
        SX_LORA_BW_7_8, SX_LORA_BW_10_4, SX_LORA_BW_15_6, SX_LORA_BW_20_8,
        SX_LORA_BW_31_25, SX_LORA_BW_41_7, SX_LORA_BW_62_5, SX_LORA_BW_125,
        SX_LORA_BW_250, SX_LORA_BW_500,
    };
    if (bw_idx < 10) return map[bw_idx];
    return SX_LORA_BW_250;
}

void sx_init(const mc_lora_config_t *cfg)
{
    sx_reset();
    sx_set_standby();

    { uint8_t p[4] = { 0x02, 0x00, 0x01, 0x40 }; sx_write_cmd(SX_SET_DIO3_AS_TCXO, p, 4); }
    { uint8_t p = 0x7F; sx_write_cmd(SX_CALIBRATE, &p, 1); sx_wait_busy(); }
    { uint8_t p = SX_REGULATOR_DC_DC; sx_write_cmd(SX_SET_REGULATOR_MODE, &p, 1); }
    { uint8_t p = SX_PACKET_TYPE_LORA; sx_write_cmd(SX_SET_PACKET_TYPE, &p, 1); }
    { uint8_t p = 0x01; sx_write_cmd(SX_SET_DIO2_AS_RF_SW, &p, 1); }

    {
        uint32_t f = (uint32_t)((uint64_t)cfg->frequency_hz * (1ULL << 25) / 32000000ULL);
        uint8_t p[4] = { (uint8_t)(f >> 24), (uint8_t)(f >> 16), (uint8_t)(f >> 8), (uint8_t)(f) };
        sx_write_cmd(SX_SET_RF_FREQUENCY, p, 4);
    }

    {
        uint8_t p[4] = { SX_PA_DUTY_CYCLE_22DBM, SX_PA_HP_MAX_22DBM, SX_PA_DEVICE_SEL_1262, SX_PA_LUT_DEFAULT };
        sx_write_cmd(SX_SET_PA_CONFIG, p, 4);
    }

    { uint8_t p[2] = { (uint8_t)cfg->tx_power, SX_RAMP_200_US }; sx_write_cmd(SX_SET_TX_PARAMS, p, 2); }

    {
        uint8_t ldro = 0;
        if (cfg->spreading_factor >= 11 && cfg->bandwidth <= 7) ldro = 1;
        if (cfg->spreading_factor == 12 && cfg->bandwidth <= 8) ldro = 1;
        uint8_t p[4] = { cfg->spreading_factor, bw_to_sx(cfg->bandwidth), cfg->coding_rate, ldro };
        sx_write_cmd(SX_SET_MODULATION_PARAMS, p, 4);
    }

    {
        uint8_t p[6] = { (uint8_t)(cfg->preamble_length >> 8), (uint8_t)(cfg->preamble_length), SX_LORA_HEADER_EXPLICIT, MC_MAX_TRANS_UNIT, SX_LORA_CRC_ON, SX_LORA_IQ_STANDARD };
        sx_write_cmd(SX_SET_PACKET_PARAMS, p, 6);
    }

    sx_set_lora_sync_word(cfg->sync_word);
    { uint8_t p[2] = { 0x00, 0x00 }; sx_write_cmd(SX_SET_BUFFER_BASE_ADDR, p, 2); }

    {
        uint16_t mask = SX_IRQ_RX_DONE | SX_IRQ_CRC_ERR | SX_IRQ_TIMEOUT | SX_IRQ_TX_DONE;
        uint8_t p[8] = { (uint8_t)(mask >> 8), (uint8_t)(mask), (uint8_t)(mask >> 8), (uint8_t)(mask), 0, 0, 0, 0 };
        sx_write_cmd(SX_SET_DIO_IRQ_PARAMS, p, 8);
    }

    {
        uint8_t p[2];
        if (cfg->frequency_hz >= 902000000 && cfg->frequency_hz <= 928000000) { p[0] = 0xE1; p[1] = 0xE9; }
        else if (cfg->frequency_hz >= 863000000 && cfg->frequency_hz <= 870000000) { p[0] = 0xD7; p[1] = 0xDB; }
        else { p[0] = 0xE1; p[1] = 0xE9; }
        sx_write_cmd(SX_CALIBRATE_IMAGE, p, 2);
    }

    {
        uint8_t iq_cfg = sx_read_reg_byte(SX_REG_IQ_POLARITY);
        iq_cfg |= 0x04;   /* Standard IQ polarity (bit 2 = 1) */
        sx_write_reg(SX_REG_IQ_POLARITY, &iq_cfg, 1);
    }

    sx_clear_irq(SX_IRQ_ALL);
}

uint8_t sx_read_reg_byte(uint16_t addr)
{
    sx_wait_busy();
    uint8_t tx[8];
    uint8_t rx[8];
    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = SX_READ_REGISTER;
    tx[1] = (addr >> 8) & 0xFF;
    tx[2] = addr & 0xFF;
    tx[3] = 0x00;
    lp_spi_transaction_t t = { .tx_length = 5, .rx_length = 5, .tx_buffer = tx, .rx_buffer = rx, .bus = 0 };
    spi_xfer(&t);
    return rx[4];
}

uint8_t sx_get_status(void)
{
    sx_wait_busy();
    uint8_t tx[2] = { 0xC0, 0x00 };
    uint8_t rx[2] = { 0, 0 };
    lp_spi_transaction_t t = { .tx_length = 2, .rx_length = 2, .tx_buffer = tx, .rx_buffer = rx, .bus = 0 };
    spi_xfer(&t);
    return rx[1];
}

uint8_t sx_get_chip_mode(void)
{
    uint8_t status = sx_get_status();
    return (status >> 4) & 0x07;
}

void sx_set_rx_continuous(void)
{
    uint8_t p[3] = { 0xFF, 0xFF, 0xFF };
    sx_write_cmd(SX_SET_RX, p, 3);
}

void sx_start_tx(const uint8_t *data, uint8_t len, uint32_t timeout_ms)
{
    mc_lora_config_t *cfg = (mc_lora_config_t *)&meshcore_shared.lora_config;

    uint32_t f_reg = (uint32_t)((uint64_t)cfg->frequency_hz * (1ULL << 25) / 32000000ULL);

    meshcore_shared.lp_tx_step = 1;
    sx_set_standby();

    meshcore_shared.lp_tx_step = 2;
    sx_write_buffer(0, data, len);

    meshcore_shared.lp_tx_step = 3;
    {
        uint8_t p[6] = { (uint8_t)(cfg->preamble_length >> 8), (uint8_t)(cfg->preamble_length), SX_LORA_HEADER_EXPLICIT, len, SX_LORA_CRC_ON, SX_LORA_IQ_STANDARD };
        sx_write_cmd(SX_SET_PACKET_PARAMS, p, 6);
    }

    meshcore_shared.lp_tx_step = 4;
    sx_clear_irq(SX_IRQ_ALL);

    meshcore_shared.lp_tx_step = 5;
    {
        uint32_t to_val = (timeout_ms > 0) ? (timeout_ms << 6) : 0;
        uint8_t p[3] = { (uint8_t)(to_val >> 16), (uint8_t)(to_val >> 8), (uint8_t)to_val };
        sx_write_cmd(SX_SET_TX, p, 3);
    }

    meshcore_shared.lp_tx_step = 6;
    s_flag_tx_active = 1;
    meshcore_shared.tx_result = TX_RESULT_PENDING;
}

uint8_t sx_read_packet(uint8_t *buf, uint8_t max_len, int8_t *snr_out)
{
    uint8_t rx_stat[2];
    sx_read_cmd(SX_GET_RX_BUFFER_STATUS, rx_stat, 2);
    uint8_t pkt_len = rx_stat[0];
    uint8_t buf_off = rx_stat[1];

    if (pkt_len == 0 || pkt_len > max_len)
        return 0;

    uint8_t pkt_stat[3];
    sx_read_cmd(SX_GET_PACKET_STATUS, pkt_stat, 3);
    if (snr_out)
        *snr_out = (int8_t)pkt_stat[1];

    sx_read_buffer(buf_off, buf, pkt_len);
    return pkt_len;
}
