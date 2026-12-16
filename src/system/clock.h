/* SPDX-License-Identifier: MIT */
#ifndef HAX_SYSTEM_CLOCK_H
#define HAX_SYSTEM_CLOCK_H

#include <stdint.h>

/* Monotonic milliseconds since an unspecified epoch. */
int64_t monotonic_ms(void);
/* Saturates at INT64_MAX. Negative durations expire immediately. */
int64_t deadline_after(int64_t now_ms, int64_t duration_ms);
void sleep_ms(int ms);

#endif /* HAX_SYSTEM_CLOCK_H */
