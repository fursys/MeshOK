#pragma once

#include <stdint.h>
#include <stdbool.h>

/* MB85RS2MT Op-codes */
#define FRAM_OP_WREN    0x06    /* Write Enable */
#define FRAM_OP_WRDI    0x04    /* Write Disable */
#define FRAM_OP_RDSR    0x05    /* Read Status Register */
#define FRAM_OP_WRSR    0x01    /* Write Status Register */
#define FRAM_OP_READ    0x03    /* Read Memory Data */
#define FRAM_OP_WRITE   0x02    /* Write Memory Data */
#define FRAM_OP_RDID    0x9F    /* Read Device ID */

/**
 * @brief Initialize FRAM chip and verify communication
 * 
 * @return 0 on success, -1 on failure
 */
int fram_init(void);

/**
 * @brief Read data from FRAM
 * 
 * @param addr Start address (0..262143)
 * @param buf  Output buffer
 * @param len  Number of bytes to read
 * @return 0 on success, -1 on failure
 */
int fram_read(uint32_t addr, uint8_t *buf, uint32_t len);

/**
 * @brief Write data to FRAM
 * 
 * @param addr Start address (0..262143)
 * @param buf  Data buffer
 * @param len  Number of bytes to write
 * @return 0 on success, -1 on failure
 */
int fram_write(uint32_t addr, const uint8_t *buf, uint32_t len);

/**
 * @brief Read FRAM status register
 * 
 * @return Status register value
 */
uint8_t fram_read_status(void);

/**
 * @brief Enable or disable write protection
 * 
 * @param enable true to enable writing
 */
void fram_write_enable(bool enable);
