#include "lp_core_fram.h"
#include <string.h>
#include "ulp_lp_core_spi.h"
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_interrupts.h"
#include "ulp_lp_core_gpio.h"
#include "pins_config.h"
#include "../meshcore_shared.h"

/* Externs from main module */
extern meshcore_shared_t meshcore_shared;

/* LP SPI timeout (in LP-core cycles at 32 kHz)
 * 50,000 cycles ≈ 1.56 seconds (reasonable for 16-byte FRAM operations)
 * Original value of 500,000 was excessive (15.6 seconds) */
#define LP_SPI_TIMEOUT  50000

/* FRAM is Device 1 on the LP SPI bus */
#define FRAM_SPI_BUS_ID 1

extern volatile uint32_t s_lora_req;
#define ERR_LP_OK            0
#define ERR_LP_ABORTED      -2

static esp_err_t fram_spi_xfer(lp_spi_transaction_t *t)
{
    /* Do NOT disable interrupts here! 
     * We want LoRa ISR to run and set s_lora_req during the wait loop 
     * in the SPI driver. */
    ulp_lp_core_gpio_set_level(PIN_FRAM_CS, 0);
    esp_err_t err = lp_core_lp_spi_master_transfer(t, LP_SPI_TIMEOUT);
    ulp_lp_core_gpio_set_level(PIN_FRAM_CS, 1);

    return err;
}

int fram_init(void)
{
    /* Read Device ID (0x9F) */
    uint8_t tx[6] = {FRAM_OP_RDID, 0, 0, 0, 0, 0};
    uint8_t rx[6] = {0};
    
    lp_spi_transaction_t t = {
        .tx_buffer = tx, .tx_length = 6,
        .rx_buffer = rx, .rx_length = 6,
    };

    if (fram_spi_xfer(&t) != 0) return -1;

    /* Fujitsu ID starts with 0x04. Search for it in case of shifting. */
    int offset = -1;
    for (int i = 0; i < 3; i++) {
        if (rx[i] == 0x04) { offset = i; break; }
    }

    if (offset >= 0) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        for(int i=0; i<4; i++) meshcore_shared.lp_fram_id[i] = rx[offset+i];
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        
        /* MB85RS2MT Check: 04 7F 28 03 */
        if (rx[offset+2] == 0x28 && rx[offset+3] == 0x03) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
            meshcore_shared.lp_fram_ok = 1;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
            return 0;
        }
    }
    
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    meshcore_shared.lp_fram_ok = 0;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    return -1;
}

uint8_t fram_read_status(void)
{
    uint8_t tx[2] = {FRAM_OP_RDSR, 0};
    uint8_t rx[2] = {0};
    lp_spi_transaction_t t = {
        .tx_buffer = tx, .tx_length = 2,
        .rx_buffer = rx, .rx_length = 2,
    };
    fram_spi_xfer(&t);
    return rx[1];
}

void fram_write_enable(bool enable)
{
    uint8_t cmd = enable ? FRAM_OP_WREN : FRAM_OP_WRDI;
    lp_spi_transaction_t t = {
        .tx_buffer = &cmd, .tx_length = 1,
    };
    fram_spi_xfer(&t);
}

int fram_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (len == 0) return ERR_LP_OK;
    
    /* Smaller chunks (16 bytes) to allow LoRa to interrupt quickly */
    const uint8_t max_chunk = 16;
    uint32_t done = 0;
    
    while (done < len) {
        if (s_lora_req) return ERR_LP_ABORTED;

        uint8_t chunk = (len - done > max_chunk) ? max_chunk : (uint8_t)(len - done);
        uint32_t cur_addr = addr + done;
        
        uint8_t tx[32] = {0};
        uint8_t rx[32] = {0};
        
        tx[0] = FRAM_OP_READ;
        tx[1] = (cur_addr >> 16) & 0xFF;
        tx[2] = (cur_addr >> 8) & 0xFF;
        tx[3] = cur_addr & 0xFF;
        
        lp_spi_transaction_t t = {
            .tx_buffer = tx, .tx_length = 4u + chunk,
            .rx_buffer = rx, .rx_length = 4u + chunk,
        };
        
        if (fram_spi_xfer(&t) != 0) return -1;
        
        memcpy(&buf[done], &rx[4], chunk);
        done += chunk;
    }
    
    return ERR_LP_OK;
}

int fram_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (len == 0) return ERR_LP_OK;
    
    /* Smaller chunks (16 bytes) to allow LoRa to interrupt quickly */
    const uint8_t max_chunk = 16;
    uint32_t done = 0;
    
    while (done < len) {
        /* Check priority before each SPI atom */
        if (s_lora_req) return ERR_LP_ABORTED;

        uint8_t chunk = (len - done > max_chunk) ? max_chunk : (uint8_t)(len - done);
        uint32_t cur_addr = addr + done;
        
        fram_write_enable(true);
        
        uint8_t tx[32] = {0};
        tx[0] = FRAM_OP_WRITE;
        tx[1] = (cur_addr >> 16) & 0xFF;
        tx[2] = (cur_addr >> 8) & 0xFF;
        tx[3] = cur_addr & 0xFF;
        memcpy(&tx[4], &buf[done], chunk);
        
        lp_spi_transaction_t t = {
            .tx_buffer = tx, .tx_length = 4u + chunk,
        };
        
        if (fram_spi_xfer(&t) != 0) return -1;
        
        done += chunk;
    }
    
    return ERR_LP_OK;
}
