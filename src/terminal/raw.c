/* SPDX-License-Identifier: MIT */
#include "terminal/raw.h"

#include <errno.h>
#include <termios.h>
#include <unistd.h>

#include "system/fd.h"

int raw_enable(struct raw_mode *saved)
{
    if (tcgetattr(STDIN_FILENO, &saved->mode) < 0)
        return -1;
    struct termios raw = saved->mode;
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_iflag &= ~(IXON | ICRNL | INPCK | ISTRIP | BRKINT);
    raw.c_oflag &= ~OPOST;
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    return tcsetattr(STDIN_FILENO, TCSADRAIN, &raw);
}

void raw_restore(const struct raw_mode *saved)
{
    tcsetattr(STDIN_FILENO, TCSADRAIN, &saved->mode);
}

int raw_read(unsigned char *out, int timeout_ms)
{
    if (timeout_ms >= 0) {
        int ready = fd_wait_readable(STDIN_FILENO, timeout_ms);
        if (ready <= 0)
            return ready;
    }
    ssize_t n;
    do {
        n = read(STDIN_FILENO, out, 1);
    } while (n < 0 && errno == EINTR);
    return n == 0 ? -1 : (int)n;
}
