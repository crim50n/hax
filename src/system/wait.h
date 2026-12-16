/* SPDX-License-Identifier: MIT */
#ifndef HAX_SYSTEM_WAIT_H
#define HAX_SYSTEM_WAIT_H

#ifdef _WIN32
/* Windows reports a process exit code even for a terminated job. */
#define WIFEXITED(status)   1
#define WEXITSTATUS(status) (status)
#define WIFSIGNALED(status) 0
#define WTERMSIG(status)    0
#else
#include <sys/wait.h> // IWYU pragma: export
#endif

#endif /* HAX_SYSTEM_WAIT_H */
