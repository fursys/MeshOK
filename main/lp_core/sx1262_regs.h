/*
 * sx1262_regs.h
 *
 * SX1262 register definitions and pin mapping for LP-core SPI driver.
 * HT-RA62 module (SX1262-based).
 */
#pragma once

#include "../../pins_config.h"

/* ---- SPI Commands (opcodes) ---- */
#define SX_SET_SLEEP                0x84
#define SX_SET_STANDBY              0x80
#define SX_SET_TX                   0x83
#define SX_SET_RX                   0x82
#define SX_SET_CAD                  0xC5
#define SX_SET_REGULATOR_MODE       0x96
#define SX_CALIBRATE                0x89
#define SX_CALIBRATE_IMAGE          0x98
#define SX_SET_PA_CONFIG            0x95

#define SX_WRITE_REGISTER           0x0D
#define SX_READ_REGISTER            0x1D
#define SX_WRITE_BUFFER             0x0E
#define SX_READ_BUFFER              0x1E

#define SX_SET_DIO_IRQ_PARAMS       0x08
#define SX_GET_IRQ_STATUS           0x12
#define SX_CLEAR_IRQ_STATUS         0x02
#define SX_SET_DIO2_AS_RF_SW        0x9D
#define SX_SET_DIO3_AS_TCXO         0x97

#define SX_SET_RF_FREQUENCY         0x86
#define SX_SET_PACKET_TYPE          0x8A
#define SX_SET_TX_PARAMS            0x8E
#define SX_SET_MODULATION_PARAMS    0x8B
#define SX_SET_PACKET_PARAMS        0x8C
#define SX_SET_BUFFER_BASE_ADDR     0x8F

#define SX_GET_STATUS               0xC0
#define SX_GET_RX_BUFFER_STATUS     0x13
#define SX_GET_PACKET_STATUS        0x14
#define SX_GET_DEVICE_ERRORS        0x17
#define SX_CLEAR_DEVICE_ERRORS      0x07

/* ---- Standby modes ---- */
#define SX_STDBY_RC                 0x00
#define SX_STDBY_XOSC               0x01

/* ---- Packet types ---- */
#define SX_PACKET_TYPE_LORA         0x01

/* ---- IRQ flags (SX1262 datasheet Table 13-73) ---- */
#define SX_IRQ_TX_DONE              (1 << 0)
#define SX_IRQ_RX_DONE              (1 << 1)
#define SX_IRQ_PREAMBLE_DETECTED    (1 << 2)
#define SX_IRQ_HEADER_VALID         (1 << 3)  /* SyncWordValid(FSK) / HeaderValid(LoRa) */
#define SX_IRQ_HEADER_ERR           (1 << 4)
#define SX_IRQ_CRC_ERR              (1 << 5)
#define SX_IRQ_CAD_DONE             (1 << 6)
#define SX_IRQ_CAD_DETECTED         (1 << 7)
#define SX_IRQ_TIMEOUT              (1 << 8)
#define SX_IRQ_ALL                  0x03FF

/* ---- LoRa bandwidth SetModulationParams values ---- */
/* BW register values (SX1262 datasheet Table 13-49, SetModulationParams BW) */
#define SX_LORA_BW_7_8             0x00   /*   7.8 kHz */
#define SX_LORA_BW_15_6            0x01   /*  15.6 kHz */
#define SX_LORA_BW_31_25           0x02   /* 31.25 kHz */
#define SX_LORA_BW_62_5            0x03   /*  62.5 kHz */
#define SX_LORA_BW_125             0x04   /*   125 kHz */
#define SX_LORA_BW_250             0x05   /*   250 kHz */
#define SX_LORA_BW_500             0x06   /*   500 kHz */
#define SX_LORA_BW_10_4            0x08   /*  10.4 kHz */
#define SX_LORA_BW_20_8            0x09   /*  20.8 kHz */
#define SX_LORA_BW_41_7            0x0A   /*  41.7 kHz */

/* ---- LoRa coding rate ---- */
#define SX_LORA_CR_4_5              0x01
#define SX_LORA_CR_4_6              0x02
#define SX_LORA_CR_4_7              0x03
#define SX_LORA_CR_4_8              0x04

/* ---- Header / CRC / IQ ---- */
#define SX_LORA_HEADER_EXPLICIT     0x00
#define SX_LORA_CRC_ON              0x01
#define SX_LORA_IQ_STANDARD         0x00

/* ---- Regulator modes ---- */
#define SX_REGULATOR_DC_DC          0x01

/* ---- PA config for +22 dBm (SX1262) ---- */
#define SX_PA_DUTY_CYCLE_22DBM      0x04
#define SX_PA_HP_MAX_22DBM          0x07
#define SX_PA_DEVICE_SEL_1262       0x00
#define SX_PA_LUT_DEFAULT           0x01

/* ---- TX power ramp time ---- */
#define SX_RAMP_200_US              0x04

/* ---- RF Frequency register address (Freq = RF_FREQ * F_XTAL / 2^25) ---- */
#define SX_REG_RF_FREQ_0            0x0864

/* ---- LoRa sync word register addresses ---- */
#define SX_REG_LORA_SYNC_MSB        0x0740
#define SX_REG_LORA_SYNC_LSB        0x0741

/* ---- IQ polarity config register (errata 15.4 workaround) ---- */
#define SX_REG_IQ_POLARITY           0x0736

/* ---- LP-GPIO pin assignments for SX1262 ---- */
#define SX_PIN_RST       PIN_LORA_RST
#define SX_PIN_SCK       PIN_LP_SCK
#define SX_PIN_CS        PIN_LORA_CS
#define SX_PIN_MOSI      PIN_LP_MOSI
#define SX_PIN_MISO      PIN_LP_MISO
#define SX_PIN_BUSY      PIN_LORA_BUSY
#define SX_PIN_DIO1      PIN_LORA_DIO1


/* LP SPI max data per single transaction (HW FIFO limit) */
#define LP_SPI_MAX_CHUNK    60
