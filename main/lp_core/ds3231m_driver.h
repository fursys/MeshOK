/*
 * @file ds3231m_driver.h
 * @brief DS3231M RTC driver for LP-core.
 */
#pragma once

#include <time.h>

int ds3231m_init(void);
int ds3231m_enable_1hz(void);
int ds3231m_read_time(struct tm *timeinfo);
int ds3231m_write_time(const struct tm *timeinfo);

uint64_t tm_to_epoch(const struct tm *tm);