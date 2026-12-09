#ifndef EAGLEOS_RTC_H
#define EAGLEOS_RTC_H

#include <stdbool.h>
#include <stdint.h>

struct rtc_datetime {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
};

bool rtc_init(void);
void rtc_get_realtime(int64_t *sec_out, int64_t *nsec_out);
bool rtc_set_realtime(int64_t sec, int64_t nsec);
void rtc_get_monotonic(int64_t *sec_out, int64_t *nsec_out);
int64_t rtc_boot_epoch(void);

#endif
