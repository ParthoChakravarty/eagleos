#include <eagleos/rtc.h>
#include <eagleos/spinlock.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define CMOS_ADDR_PORT 0x70U
#define CMOS_DATA_PORT 0x71U

static spinlock_t rtc_lock = SPINLOCK_INIT;
static int64_t boot_epoch_sec = 0;
static int64_t boot_epoch_nsec = 0;
static uint64_t boot_ticks = 0;
static bool rtc_ready = false;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t val;
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"(port) : "memory");
    return val;
}

static uint8_t cmos_read(uint8_t reg)
{
    outb((uint16_t)CMOS_ADDR_PORT, (uint8_t)(reg & 0x7FU));
    return inb((uint16_t)CMOS_DATA_PORT);
}

static bool cmos_update_in_progress(void)
{
    return (cmos_read(0x0AU) & 0x80U) != 0U;
}

static uint8_t bcd_to_bin(uint8_t val)
{
    return (uint8_t)((val & 0x0FU) + ((val >> 4) * 10U));
}

static void read_raw_rtc(struct rtc_datetime *out, uint8_t *century_out, uint8_t *reg_b_out)
{
    for (uint32_t tries = 0; tries < 100000U && cmos_update_in_progress(); tries++) {
        __asm__ volatile ("pause");
    }

    out->second = cmos_read(0x00U);
    out->minute = cmos_read(0x02U);
    out->hour   = cmos_read(0x04U);
    out->day    = cmos_read(0x07U);
    out->month  = cmos_read(0x08U);
    out->year   = cmos_read(0x09U);
    *century_out = cmos_read(0x32U);
    *reg_b_out   = cmos_read(0x0BU);
}

/* Howard Hinnant's civil-to-days algorithm (exact Gregorian calendar, 1970-01-01 = 0). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= (m <= 2U) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153U * (m + (m > 2U ? (unsigned)-3 : 9U)) + 2U) / 5U + d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

bool rtc_init(void)
{
    struct rtc_datetime a, b;
    uint8_t cent_a = 0, cent_b = 0;
    uint8_t reg_b_a = 0, reg_b_b = 0;

    read_raw_rtc(&a, &cent_a, &reg_b_a);
    for (int attempt = 0; attempt < 8; attempt++) {
        read_raw_rtc(&b, &cent_b, &reg_b_b);
        if (a.second == b.second && a.minute == b.minute && a.hour == b.hour &&
            a.day == b.day && a.month == b.month && a.year == b.year && cent_a == cent_b) {
            break;
        }
        a = b;
        cent_a = cent_b;
        reg_b_a = reg_b_b;
    }

    bool binary_mode = (reg_b_a & 0x04U) != 0U;
    bool mode_24h    = (reg_b_a & 0x02U) != 0U;
    bool pm          = (!mode_24h) && ((a.hour & 0x80U) != 0U);
    uint8_t raw_hour = (uint8_t)(a.hour & 0x7FU);

    if (!binary_mode) {
        a.second = bcd_to_bin(a.second);
        a.minute = bcd_to_bin(a.minute);
        raw_hour = bcd_to_bin(raw_hour);
        a.day    = bcd_to_bin(a.day);
        a.month  = bcd_to_bin(a.month);
        a.year   = bcd_to_bin((uint8_t)a.year);
        cent_a   = bcd_to_bin(cent_a);
    }

    if (!mode_24h) {
        raw_hour = (uint8_t)((raw_hour % 12U) + (pm ? 12U : 0U));
    }
    a.hour = raw_hour;

    uint16_t century = (cent_a >= 19U && cent_a <= 21U) ? cent_a : 20U;
    a.year = (uint16_t)(century * 100U + a.year);

    if (a.month < 1U || a.month > 12U || a.day < 1U || a.day > 31U ||
        a.hour > 23U || a.minute > 59U || a.second > 59U || a.year < 2000U) {
        boot_epoch_sec = 1767225600LL;
    } else {
        int64_t days = days_from_civil((int64_t)a.year, a.month, a.day);
        boot_epoch_sec = days * 86400LL +
                         (int64_t)a.hour * 3600LL +
                         (int64_t)a.minute * 60LL +
                         (int64_t)a.second;
    }

    boot_ticks = timer_get_ticks();
    rtc_ready = true;
    return true;
}

int64_t rtc_boot_epoch(void)
{
    return boot_epoch_sec;
}

void rtc_get_monotonic(int64_t *sec_out, int64_t *nsec_out)
{
    uint64_t ticks = timer_get_ticks();
    uint64_t total_ms = ticks * (1000ULL / TIMER_HZ);
    if (sec_out != NULL)  { *sec_out  = (int64_t)(total_ms / 1000ULL); }
    if (nsec_out != NULL) { *nsec_out = (int64_t)((total_ms % 1000ULL) * 1000000ULL); }
}

void rtc_get_realtime(int64_t *sec_out, int64_t *nsec_out)
{
    uint64_t irq = spinlock_irq_save(&rtc_lock);
    uint64_t now_ticks = timer_get_ticks();
    uint64_t delta_ticks = (now_ticks >= boot_ticks) ? (now_ticks - boot_ticks) : 0ULL;
    uint64_t delta_ms = delta_ticks * (1000ULL / TIMER_HZ);

    int64_t base_s  = rtc_ready ? boot_epoch_sec  : 1767225600LL;
    int64_t base_ns = rtc_ready ? boot_epoch_nsec : 0LL;
    spinlock_irq_restore(&rtc_lock, irq);

    int64_t sec  = base_s + (int64_t)(delta_ms / 1000ULL);
    int64_t nsec = base_ns + (int64_t)((delta_ms % 1000ULL) * 1000000ULL);
    if (nsec >= 1000000000LL) {
        sec  += nsec / 1000000000LL;
        nsec %= 1000000000LL;
    }
    if (sec_out != NULL)  { *sec_out  = sec; }
    if (nsec_out != NULL) { *nsec_out = nsec; }
}

bool rtc_set_realtime(int64_t sec, int64_t nsec)
{
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) {
        return false;
    }
    uint64_t irq = spinlock_irq_save(&rtc_lock);
    boot_epoch_sec  = sec;
    boot_epoch_nsec = nsec;
    boot_ticks      = timer_get_ticks();
    rtc_ready       = true;
    spinlock_irq_restore(&rtc_lock, irq);
    return true;
}
