/* SPDX-License-Identifier: MIT */
#include "system/clock.h"

#include <stdint.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

void sleep_ms(int ms)
{
    struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&delay, NULL);
}

int64_t monotonic_ms(void)
{
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

int64_t deadline_after(int64_t now_ms, int64_t duration_ms)
{
    if (duration_ms <= 0)
        return now_ms;
    return now_ms > INT64_MAX - duration_ms ? INT64_MAX : now_ms + duration_ms;
}
