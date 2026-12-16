/* SPDX-License-Identifier: MIT */
#ifndef HAX_TERMINAL_RAW_H
#define HAX_TERMINAL_RAW_H

#ifndef _WIN32
#include <termios.h>
#endif

struct raw_mode {
#ifdef _WIN32
    unsigned long mode;
#else
    struct termios mode;
#endif
};

int raw_enable(struct raw_mode *saved);
void raw_restore(const struct raw_mode *saved);
/* Read one UTF-8 byte; negative timeout waits indefinitely. 0 on EOF/timeout, -1 on error. */
int raw_read(unsigned char *out, int timeout_ms);

#endif /* HAX_TERMINAL_RAW_H */
