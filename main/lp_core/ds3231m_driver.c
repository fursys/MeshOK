/*
 * @file ds3231m_driver.c
 * @brief DS3231M RTC driver for LP-core I2C bus.
 */

#include "ds3231m_driver.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ulp_lp_core_i2c.h"

#define DS3231M_I2C_ADDR      0x68

#define DS3231M_REG_SECONDS   0x00
#define DS3231M_REG_CONTROL   0x0E
#define DS3231M_REG_STATUS    0x0F

static uint8_t bin_to_bcd(int value)
{
    return (uint8_t)(((value / 10) << 4) | (value % 10));
}

static int bcd_to_bin(uint8_t value)
{
    return ((value >> 4) * 10) + (value & 0x0F);
}

/* Very simple Unix time converter (works for 2000-2099) */
uint64_t tm_to_epoch(const struct tm *tm)
{
    int y = tm->tm_year + 1900;
    int m = tm->tm_mon + 1;
    int d = tm->tm_mday;
    
    if (m <= 2) {
        m += 12;
        y -= 1;
    }
    
    /* Days since 1970-01-01 */
    uint64_t days = (uint64_t)(365 * y + y / 4 - y / 100 + y / 400 + (153 * m + 8) / 5 + d - 719562);
    return days * 86400ULL + tm->tm_hour * 3600ULL + tm->tm_min * 60ULL + tm->tm_sec;
}

static int read_registers(uint8_t reg, uint8_t *data, size_t len)
{
    esp_err_t ret = lp_core_i2c_master_write_read_device(LP_I2C_NUM_0, DS3231M_I2C_ADDR, &reg, 1, data, len, -1);
    return (ret == ESP_OK) ? 0 : -1;
}

static int write_registers(uint8_t reg, const uint8_t *data, size_t len)
{
    uint8_t buffer[1 + 8];

    if (len > 8) {
        return -1;
    }

    buffer[0] = reg;
    memcpy(&buffer[1], data, len);
    esp_err_t ret = lp_core_i2c_master_write_to_device(LP_I2C_NUM_0, DS3231M_I2C_ADDR, buffer, 1 + len, -1);
    return (ret == ESP_OK) ? 0 : -1;
}

int ds3231m_init(void)
{
    uint8_t seconds = 0;

    if (read_registers(DS3231M_REG_SECONDS, &seconds, 1) != 0) {
        return -1;
    }
    return 0;
}

int ds3231m_enable_1hz(void)
{
    /*
     * Register 0x0E (Control): write 0x00
     *   Bit 7 EOSC  = 0 — oscillator enabled
     *   Bit 6 BBSQW = 0 — SQW from VCC only
     *   Bit 5 CONV  = 0 — no forced temperature conversion
     *   Bit 4 RS2   = 0 — SQW rate select bit 2
     *   Bit 3 RS1   = 0 — SQW rate select bit 1 → 00 = 1 Hz
     *   Bit 2 INTCN = 0 — SQW output (not interrupt)
     *   Bit 1 A1IE  = 0 — Alarm 1 disabled
     *   Bit 0 A2IE  = 0 — Alarm 2 disabled
     */
    uint8_t ctrl = 0x00;
    if (write_registers(DS3231M_REG_CONTROL, &ctrl, 1) != 0) {
        return -2;
    }

    /*
     * Register 0x0F (Control/Status): write 0x00
     *   Bit 7 OSF   = 0 — clear oscillator stop flag
     *   Bit 3 EN32kHz = 0 — disable 32kHz output
     *   Bits 2:0   = 0 — clear alarm flags
     */
    uint8_t status = 0x00;
    if (write_registers(DS3231M_REG_STATUS, &status, 1) != 0) {
        return -3;
    }

    return 0;
}

int ds3231m_read_time(struct tm *timeinfo)
{
    if (!timeinfo) {
        return -1;
    }

    uint8_t regs[7] = {0};
    if (read_registers(DS3231M_REG_SECONDS, regs, sizeof(regs)) != 0) {
        return -1;
    }

    memset(timeinfo, 0, sizeof(*timeinfo));
    timeinfo->tm_sec = bcd_to_bin(regs[0] & 0x7F);
    timeinfo->tm_min = bcd_to_bin(regs[1] & 0x7F);
    if ((regs[2] & 0x40) != 0) {
        int hour = bcd_to_bin(regs[2] & 0x1F);
        bool pm = (regs[2] & 0x20) != 0;
        timeinfo->tm_hour = hour % 12;
        if (pm) {
            timeinfo->tm_hour += 12;
        }
        if (timeinfo->tm_hour == 24) {
            timeinfo->tm_hour = 12;
        }
    } else {
        timeinfo->tm_hour = bcd_to_bin(regs[2] & 0x3F);
    }
    timeinfo->tm_wday = (int)(regs[3] & 0x07) - 1;
    timeinfo->tm_mday = bcd_to_bin(regs[4] & 0x3F);
    timeinfo->tm_mon = bcd_to_bin(regs[5] & 0x1F) - 1;
    timeinfo->tm_year = 100 + bcd_to_bin(regs[6]);
    timeinfo->tm_isdst = -1;

    return 0;
}

int ds3231m_write_time(const struct tm *timeinfo)
{
    if (!timeinfo) {
        return -3; /* Invalid param */
    }

    uint8_t regs[7];
    regs[0] = bin_to_bcd(timeinfo->tm_sec % 60);
    regs[1] = bin_to_bcd(timeinfo->tm_min % 60);
    regs[2] = bin_to_bcd(timeinfo->tm_hour % 24); /* 24h mode */
    regs[3] = (timeinfo->tm_wday >= 0) ? (uint8_t)((timeinfo->tm_wday + 1) & 0x07) : 1;
    regs[4] = bin_to_bcd(timeinfo->tm_mday);
    regs[5] = (uint8_t)(bin_to_bcd(timeinfo->tm_mon + 1) & 0x1F);
    regs[6] = bin_to_bcd((timeinfo->tm_year + 1900) % 100);

    int ret = write_registers(DS3231M_REG_SECONDS, regs, sizeof(regs));
    if (ret != 0) {
        return -4; /* I2C Write fail */
    }
    return 0;
}