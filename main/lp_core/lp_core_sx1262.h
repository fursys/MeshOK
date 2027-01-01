#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "../meshcore_shared.h"

/* LoRa chip commands and registers are defined here */
#include "sx1262_regs.h"

/* Exported LoRa functions for LP core */
void sx_reset(void);
void sx_init(const mc_lora_config_t *cfg);
void sx_set_standby(void);
void sx_set_sleep(bool warm_start);
void sx_set_rx_continuous(void);
void sx_start_tx(const uint8_t *data, uint8_t len, uint32_t timeout_ms);
uint8_t sx_read_packet(uint8_t *buf, uint8_t max_len, int8_t *snr_out);
uint16_t sx_get_irq_status(void);
void sx_clear_irq(uint16_t mask);
uint16_t sx_get_device_errors(void);
void sx_clear_device_errors(void);
uint8_t sx_get_status(void);
uint8_t sx_get_chip_mode(void);
uint8_t sx_read_reg_byte(uint16_t addr);
void sx_write_reg(uint16_t addr, const uint8_t *data, uint8_t len);
void sx_wait_busy(void);
