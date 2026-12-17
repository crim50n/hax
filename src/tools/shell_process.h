/* SPDX-License-Identifier: MIT */
#ifndef HAX_TOOLS_SHELL_PROCESS_H
#define HAX_TOOLS_SHELL_PROCESS_H

#include <sys/types.h>

#include "tool.h"

/* Run the command and return owned model-facing output, streaming display bytes through `ctx`
 * (NULL disables display). When background is set, the command detaches into a task after the
 * configured yield window instead of the timeout. `name` (pre-validated by task_name_error, or
 * NULL) becomes the task id if the command detaches. A model-only annotation ending the output
 * is reported via ctx->output_hidden_tail. */
char *shell_run_command(const char *command, long timeout_ms, int background, const char *name,
                        struct tool_run_ctx *ctx);

/* Delay before a forced stop, zero on platforms without a graceful shutdown signal. */
long shell_stop_grace_ms(void);

/* Start a managed shell with merged stdout/stderr. On success the caller owns the pipe
 * and must reap the process. On failure return an allocated error message. */
char *shell_start(const char *command, pid_t *pid, int *output_fd);

#ifndef _WIN32
/* Borrow argv[0] for systems without a kernel path to the running executable. */
void subagent_set_program(const char *program);
#endif

/* Run this same executable directly with the private request file as stdin. The optional
 * arguments are validated preset and resume switches, never shell text. */
char *subagent_start(int input_fd, const char *preset, const char *resume, pid_t *pid,
                     int *output_fd);
/* Ask the worker to kill its own process groups before escalating to a forced stop. */
void subagent_stop(pid_t pid);

/* Observe exit without releasing the process tree. Return -1 on error. */
int shell_process_exit_seen(pid_t pid, int *exit_seen);

/* A graceful stop requires escalation to a forced stop after the grace window. */
enum shell_stop_mode {
    SHELL_GRACEFUL,
    SHELL_FORCE,
};
void shell_stop_tree(pid_t pid, enum shell_stop_mode mode);

/* Wait for exit and release the process tree. Returns the platform wait status. */
int shell_reap(pid_t pid);

/* May run from a fatal-signal handler. */
void shell_kill_all(void);

#endif /* HAX_TOOLS_SHELL_PROCESS_H */
