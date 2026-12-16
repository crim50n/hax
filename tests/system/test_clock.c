/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <time.h>

#include "harness.h"
#include "system/clock.h"

static void test_monotonic_ms_advances(void)
{
    int64_t first = monotonic_ms();
    EXPECT(first >= 0);

    /* nanosleep() waits at least the requested time, so two elapsed milliseconds floor to a
     * difference of one or more. */
    struct timespec delay = {.tv_nsec = 2 * 1000 * 1000};
    nanosleep(&delay, NULL);

    int64_t second = monotonic_ms();
    EXPECT(second - first >= 1);
}

int main(void)
{
    test_monotonic_ms_advances();
    EXPECT(deadline_after(INT32_MAX, 5000) == (int64_t)INT32_MAX + 5000);
    EXPECT(deadline_after(INT64_MAX - 10, 100) == INT64_MAX);
    EXPECT(deadline_after(100, -1) == 100);

    T_REPORT();
}
