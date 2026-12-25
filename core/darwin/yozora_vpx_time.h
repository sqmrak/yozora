#pragma once

#include <mach/mach_time.h>
#include <time.h>
#include <assert.h>

/* the ios 5 assert header predates the c11 spelling */
#ifndef static_assert
#define static_assert _Static_assert
#endif

/* libvpx times encoder passes with clock_gettime, absent before ios 10 */
static inline void yozora_vpx_time(struct timespec *value)
{
    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    uint64_t ticks = mach_absolute_time();
    uint64_t ns = ticks / scale.denom * scale.numer + ticks % scale.denom * scale.numer / scale.denom;
    value->tv_sec = (time_t)(ns / 1000000000);
    value->tv_nsec = (long)(ns % 1000000000);
}

#define clock_gettime(clock, value) yozora_vpx_time(value)
