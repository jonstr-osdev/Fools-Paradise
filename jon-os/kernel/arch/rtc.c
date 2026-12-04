/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - CMOS Real-Time Clock -- read wall clock from RTC registers
/  - BCD → binary conversion, 12h → 24h fixup
/
*//*************************************************************************************/

#include "arch/rtc.h"
#include "arch/io.h"
#include "arch/pit.h"

#define CMOS_ADDR  0x70
#define CMOS_DATA  0x71

/* CMOS register indices */
#define CMOS_REG_SECONDS    0x00
#define CMOS_REG_MINUTES    0x02
#define CMOS_REG_HOURS      0x04
#define CMOS_REG_DAY        0x07
#define CMOS_REG_MONTH      0x08
#define CMOS_REG_YEAR       0x09
#define CMOS_REG_STATUS_A   0x0A
#define CMOS_REG_STATUS_B   0x0B

/* status register bits */
#define RTC_UIP_BIT         0x80    /* update-in-progress (status A) */
#define RTC_24H_BIT         0x02    /* 24-hour mode (status B) */
#define RTC_BINARY_BIT      0x04    /* binary mode (status B) */
#define RTC_PM_BIT          0x80    /* PM flag in hour register */
#define RTC_HOUR_MASK       0x7F    /* mask off PM bit */

#define RTC_CENTURY_BASE    2000

static uint8_t cmos_read(uint8_t reg)
{
    outb(CMOS_ADDR, reg);
    return inb(CMOS_DATA);
}

static uint8_t bcd_to_bin(uint8_t bcd)
{
    return (bcd >> 4) * 10 + (bcd & 0x0F);
}

static int rtc_updating(void)
{
    outb(CMOS_ADDR, CMOS_REG_STATUS_A);
    return inb(CMOS_DATA) & RTC_UIP_BIT;
}

#define RTC_UIP_TIMEOUT_MS  5       /* max ms waiting for UIP clear */

void rtc_read(rtc_time_t *t)
{
    rtc_time_t last;
    uint8_t reg_b = 0;

    for (int attempt = 0; attempt < 8; attempt++)
    {
        /* wait for any in-progress update to finish (with timeout) */
        unsigned long start = pit_get_uptime_ms();
        while (rtc_updating() && !pit_deadline_reached(start, RTC_UIP_TIMEOUT_MS))
            ;

        t->second = cmos_read(CMOS_REG_SECONDS);
        t->minute = cmos_read(CMOS_REG_MINUTES);
        t->hour   = cmos_read(CMOS_REG_HOURS);
        t->day    = cmos_read(CMOS_REG_DAY);
        t->month  = cmos_read(CMOS_REG_MONTH);
        t->year   = cmos_read(CMOS_REG_YEAR);
        reg_b     = cmos_read(CMOS_REG_STATUS_B);

        if (attempt > 0
            && t->second == last.second && t->minute == last.minute
            && t->hour == last.hour && t->day == last.day
            && t->month == last.month && t->year == last.year)
        {
            break;
        }
        last = *t;
    }

    /* convert BCD → binary if needed */
    if (!(reg_b & RTC_BINARY_BIT))
    {
        t->second = bcd_to_bin(t->second);
        t->minute = bcd_to_bin(t->minute);
        t->hour   = bcd_to_bin(t->hour & RTC_HOUR_MASK) | (t->hour & RTC_PM_BIT);
        t->day    = bcd_to_bin(t->day);
        t->month  = bcd_to_bin(t->month);
        t->year   = bcd_to_bin(t->year);
    }

    /* convert 12-hour → 24-hour if needed */
    if (!(reg_b & RTC_24H_BIT))
    {
        uint8_t is_pm = t->hour & RTC_PM_BIT;
        uint8_t h12   = (t->hour & RTC_HOUR_MASK) % 12;
        t->hour = is_pm ? (h12 + 12) : h12;
    }

    t->year += RTC_CENTURY_BASE;
}
