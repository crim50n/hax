/* SPDX-License-Identifier: MIT */
#include "tools/shell_process.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>

#include "buf.h"
#include "config.h"
#include "tool.h"
#include "xalloc.h"
#include "system/clock.h"
#include "system/fd.h"
#include "terminal/inbox.h"
#include "terminal/interrupt.h"
#include "text/fmt.h"
#include "tools/output_cap.h"
#include "tools/shell.h"
#include "tools/shell_output.h"
#include "tools/task_registry.h"

struct shell_process {
    pid_t pid;
    int output_fd;
};

/* Return the grace deadline, or 0 when the process tree was killed immediately. */
static int64_t start_shutdown(pid_t pid, int64_t now_ms, long grace_ms)
{
    if (grace_ms <= 0) {
        shell_stop_tree(pid, SHELL_FORCE);
        return 0;
    }
    shell_stop_tree(pid, SHELL_GRACEFUL);
    return deadline_after(now_ms, grace_ms);
}

/* Generous: a loaded machine may schedule the exiting shell late, and the stall lands only on
 * the rare command that closes its output and keeps running. */
#define EOF_EXIT_OBSERVE_MS 1000
/* Short: a background yield's fast-exit check delays the launch report. */
#define YIELD_EXIT_OBSERVE_MS 200

/* Test seam: suites shrink the yield/timeout below process-spawn latency, which turns
 * "initial output was captured before the transition" into a race. Holding the transition
 * until the expected bytes arrive keeps such tests event-driven; the cap bounds a command
 * that never produces them. Env-only on purpose — not a user tunable. */
#define TRANSITION_HOLD_CAP_MS 10000

static size_t transition_min_bytes(void)
{
    const char *value = getenv(SHELL_ENV_PREFIX "TRANSITION_MIN_BYTES");
    return value ? (size_t)strtoul(value, NULL, 10) : 0;
}

/* Observe exit without releasing the process tree. Returns -1 when the wait itself fails. */
static int observe_shell_exit(pid_t pid, int *exit_seen, long timeout_ms)
{
    int64_t deadline = deadline_after(monotonic_ms(), timeout_ms);
    while (!*exit_seen) {
        if (shell_process_exit_seen(pid, exit_seen) < 0 && errno != EINTR)
            return -1;
        if (*exit_seen || monotonic_ms() >= deadline)
            break;
        sleep_ms(10);
    }
    return 0;
}

/* An exiting shell closes its pipe end before its exit becomes waitable, so once the exit is
 * observed a readable pipe carries the shell's final output or EOF, not orphan chatter; it must
 * be read before survivors can be ruled orphans. Bounded so an orphan streaming into the
 * inherited pipe cannot stall the transition indefinitely. */
static int exited_pipe_flush_pending(int output_fd, int64_t *flush_deadline)
{
    int64_t now_ms = monotonic_ms();
    if (!*flush_deadline)
        *flush_deadline = deadline_after(now_ms, YIELD_EXIT_OBSERVE_MS);
    if (now_ms >= *flush_deadline)
        return 0;
    return fd_wait_readable(output_fd, 0) > 0;
}

static int poll_timeout_ms(int64_t deadline)
{
    const int default_poll_ms = 10;
    if (deadline <= 0)
        return default_poll_ms;

    int64_t remaining_ms = deadline - monotonic_ms();
    if (remaining_ms <= 0)
        return 0;
    return remaining_ms < default_poll_ms ? (int)remaining_ms : default_poll_ms;
}

static void display_suffix(tool_display_fn display, void *display_data, size_t total_bytes,
                           int binary, int displayed_body, enum shell_stop_reason reason,
                           long timeout_ms, int wait_status)
{
    char *suffix = shell_output_format_suffix(total_bytes, binary, displayed_body, reason,
                                              timeout_ms, wait_status);

    /* A newline aborts any unterminated escape sequence before the binary marker's '['. */
    if (binary && displayed_body)
        display("\n", 1, display_data);
    if (*suffix)
        display(suffix, strlen(suffix), display_data);
    free(suffix);
}

/* Hand the still-running command over to the task registry and build the model-facing launch
 * report. Returns NULL when the handoff is impossible (no spool, no drainer thread); the caller
 * then still owns the process and `output` remains usable, so the kill fallback reports the
 * captured output normally. On success the registry owns the process and the pipe, and `output`
 * may only be destroyed. */
static char *adopt_running_command(const struct shell_process *process, const char *command,
                                   const char *name, struct shell_output *output, int binary,
                                   int background, int64_t started_ms, int pipe_eof,
                                   tool_display_fn display, void *display_data, int displayed_body)
{
    char *spool_path = NULL;
    int spool_fd = shell_output_detach_file(output, &spool_path);
    if (spool_fd < 0)
        return NULL;
    const char *id = task_adopt(process->pid, process->output_fd, command, name, started_ms,
                                spool_fd, spool_path, shell_output_size(output), binary, pipe_eof);
    if (!id) {
        shell_output_reattach_file(output, spool_fd, spool_path);
        return NULL;
    }

    struct buf out;
    buf_init(&out);
    char *marker = NULL;
    char *body = task_report_output(id, &marker);
    if (body && *body) {
        buf_append_str(&out, body);
        if (display && !displayed_body) {
            display(body, strlen(body), display_data);
            displayed_body = 1;
        }
    }
    if (marker && *marker) {
        buf_append_str(&out, marker);
        /* The stream never carries the marker, so it is shown even after streamed output. */
        if (display) {
            if (displayed_body && *marker != '\n')
                display("\n", 1, display_data);
            display(marker, strlen(marker), display_data);
            displayed_body = 1;
        }
    }
    if (out.len > 0 && out.data[out.len - 1] != '\n')
        buf_append_str(&out, "\n");
    free(marker);
    free(body);
    /* One compact line, displayed verbatim and stored verbatim, so the live view and the
     * history replay of this result cannot diverge. The notification contract lives in the
     * prompts; the log path is delivered by the truncation markers when content is withheld. */
    char footer[96];
    if (background) {
        snprintf(footer, sizeof(footer), "[detached as task %s]", id);
    } else {
        char elapsed[32];
        format_duration(elapsed, sizeof(elapsed), monotonic_ms() - started_ms);
        snprintf(footer, sizeof(footer), "[detached as task %s after %s timeout]", id, elapsed);
    }
    buf_append_str(&out, footer);

    if (display) {
        if (displayed_body)
            display("\n", 1, display_data);
        display(footer, strlen(footer), display_data);
    }
    return buf_steal(&out);
}

char *shell_run_command(const char *command, long timeout_ms, int background, const char *name,
                        struct tool_run_ctx *ctx)
{
    tool_display_fn display = ctx ? ctx->display : NULL;
    void *display_data = ctx ? ctx->display_data : NULL;
    int tasks_enabled = !config_bool("no_tasks");
    if (!tasks_enabled)
        background = 0;

    struct shell_process process = {0};
    char *error = shell_start(command, &process.pid, &process.output_fd);
    if (error)
        return error;

    int64_t started_ms = monotonic_ms();
    long transition_ms =
        background ? config_duration_ms(SHELL_TOOL_NAME ".background_yield") : timeout_ms;
    int64_t deadline = background
                           ? deadline_after(started_ms, transition_ms > 0 ? transition_ms : 0)
                       : timeout_ms > 0 ? deadline_after(started_ms, timeout_ms)
                                        : 0;
    long grace_ms = shell_stop_grace_ms();
    size_t hold_min_bytes = transition_min_bytes();
    int64_t hold_cap = hold_min_bytes ? deadline_after(started_ms, TRANSITION_HOLD_CAP_MS) : 0;
    int64_t grace_deadline = 0;
    int64_t exit_flush_deadline = 0;
    enum shell_stop_reason stop_reason = SHELL_STOP_NONE;
    int shell_exited = 0;
    int binary = 0;
    int displayed_body = 0;
    struct shell_output *output = shell_output_create(output_cap_bytes());
    char chunk[4096];

    inbox_allow_background(tasks_enabled);
    for (;;) {
        int64_t now_ms = monotonic_ms();

        /* A held transition stretches toward the cap until the expected bytes arrive. */
        int64_t transition_deadline = deadline;
        if (deadline > 0 && shell_output_size(output) < hold_min_bytes && hold_cap > deadline)
            transition_deadline = hold_cap;

        /* Probe before the deadline check so adoption never takes an exited shell. */
        if (!shell_exited) {
            int status_result = shell_process_exit_seen(process.pid, &shell_exited);
            /* Reaping stragglers on shell exit would defeat an explicit background request,
             * where lingering children are the point. */
            if (shell_exited && stop_reason == SHELL_STOP_NONE && !background)
                shell_stop_tree(process.pid, SHELL_FORCE);
            else if (status_result < 0 && errno != EINTR)
                break;
        }

        /* User interruption wins if it coincides with the timeout. */
        if (stop_reason == SHELL_STOP_NONE && interrupt_abort_requested()) {
            stop_reason = SHELL_STOP_INTERRUPT;
            if (shell_exited) {
                /* Background suppressed the shell-exit kill; orphans die on the way out. */
                if (background)
                    shell_stop_tree(process.pid, SHELL_FORCE);
                break;
            }
            grace_deadline = start_shutdown(process.pid, now_ms, grace_ms);
            if (grace_deadline == 0)
                break;
        }
        int manual = stop_reason == SHELL_STOP_NONE && !shell_exited && inbox_take_background();
        if (stop_reason == SHELL_STOP_NONE &&
            (manual || (transition_deadline > 0 && now_ms >= transition_deadline))) {
            /* A held transition releases on the arrival of bytes an exiting shell wrote
             * moments before its exit becomes waitable; let the exit land so the
             * adopt-vs-orphan choice below reflects the shell's state, not that race. */
            if (background && hold_min_bytes && !shell_exited)
                observe_shell_exit(process.pid, &shell_exited, YIELD_EXIT_OBSERVE_MS);
            int flush_pending = background && shell_exited &&
                                exited_pipe_flush_pending(process.output_fd, &exit_flush_deadline);
            if (!flush_pending) {
                /* Adoption needs a live shell: the registry watches and kills the task
                 * through it. Once it has exited, only orphans hold the pipe, and they must
                 * not outlive the call untracked. */
                if (tasks_enabled && !shell_exited) {
                    char *adopted = adopt_running_command(&process, command, name, output, binary,
                                                          background || manual, started_ms, 0,
                                                          display, display_data, displayed_body);
                    if (adopted) {
                        inbox_allow_background(0);
                        shell_output_destroy(output);
                        return adopted;
                    }
                    /* A failed shortcut must not turn a live command into a timeout. */
                    if (manual) {
                        static const char failed[] = "\n[unable to detach; still running]\n";
                        if (display)
                            display(failed, sizeof(failed) - 1, display_data);
                        continue;
                    }
                }
                stop_reason = SHELL_STOP_TIMEOUT;
                if (shell_exited) {
                    if (background) {
                        stop_reason = SHELL_STOP_ORPHANED;
                        shell_stop_tree(process.pid, SHELL_FORCE);
                    }
                    break;
                }
                grace_deadline = start_shutdown(process.pid, now_ms, grace_ms);
                if (grace_deadline == 0)
                    break;
            }
        }
        if (stop_reason != SHELL_STOP_NONE && grace_deadline > 0 && now_ms >= grace_deadline) {
            shell_stop_tree(process.pid, SHELL_FORCE);
            break;
        }

        int64_t active_deadline =
            stop_reason == SHELL_STOP_NONE ? transition_deadline : grace_deadline;
        int poll_result = fd_wait_readable(process.output_fd, poll_timeout_ms(active_deadline));
        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (poll_result == 0)
            continue;

        ssize_t bytes_read = read(process.output_fd, chunk, sizeof(chunk));
        if (bytes_read < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (bytes_read == 0) {
            /* A backgrounded command's descendants may outlive the pipe on purpose. */
            if (background && stop_reason == SHELL_STOP_NONE)
                break;
            /* EOF cannot yield more cleanup output, so no grace period remains useful. But a
             * clean exit closes the pipe before it is waitable (coreutils fcloses stdout in an
             * atexit handler); a kill in that window would rewrite the exit status to SIGKILL,
             * so let a finishing shell's exit land first. */
            if (stop_reason == SHELL_STOP_NONE)
                observe_shell_exit(process.pid, &shell_exited, EOF_EXIT_OBSERVE_MS);
            shell_stop_tree(process.pid, SHELL_FORCE);
            break;
        }

        if (!binary && memchr(chunk, '\0', (size_t)bytes_read))
            binary = 1;
        if (display && !binary) {
            display(chunk, (size_t)bytes_read, display_data);
            displayed_body = 1;
        }
        shell_output_append(output, chunk, (size_t)bytes_read);
        if (shell_output_size(output) >= (size_t)SHELL_OUTPUT_DRAIN_LIMIT) {
            shell_stop_tree(process.pid, SHELL_FORCE);
            break;
        }
    }
    inbox_allow_background(0);
    /* Background EOF leaves the tree unsignalled: give a fast exit a moment to be observed
     * and return a plain synchronous result; a survivor (a daemon that closed its output)
     * detaches as a task instead. */
    if (background && stop_reason == SHELL_STOP_NONE) {
        int observe_failed =
            observe_shell_exit(process.pid, &shell_exited, YIELD_EXIT_OBSERVE_MS) < 0;
        if (!shell_exited && !observe_failed) {
            char *adopted =
                adopt_running_command(&process, command, name, output, binary, background,
                                      started_ms, 1, display, display_data, displayed_body);
            if (adopted) {
                shell_output_destroy(output);
                return adopted;
            }
        }
        /* Descendants that redirected their output elsewhere could outlive the shell. */
        shell_stop_tree(process.pid, SHELL_FORCE);
    }

    close(process.output_fd);

    int wait_status = shell_reap(process.pid);

    /* A background request that completed inside the yield window never created a task; name
     * the handle the model might otherwise wait on. The note is model-only: the user never saw
     * the background request, so their view reads as an ordinary synchronous call. */
    char task_footer[96] = "";
    if (background && stop_reason == SHELL_STOP_NONE) {
        if (name)
            snprintf(task_footer, sizeof(task_footer),
                     "\n[finished during launch; task %s not created]", name);
        else
            snprintf(task_footer, sizeof(task_footer),
                     "\n[finished during launch; no task created]");
    }

    /* Status suffixes report the deadline that was actually armed: the background yield for
     * background runs, the timeout otherwise (transition_ms covers both). */
    if (display)
        display_suffix(display, display_data, shell_output_size(output), binary, displayed_body,
                       stop_reason, transition_ms, wait_status);
    if (ctx && stop_reason == SHELL_STOP_INTERRUPT)
        ctx->interrupted = 1;
    char *result = shell_output_finish(output, binary, stop_reason, transition_ms, wait_status);
    if (*task_footer) {
        char *with_footer = xasprintf("%s%s", result, task_footer);
        free(result);
        result = with_footer;
        if (ctx)
            ctx->output_hidden_tail = strlen(task_footer);
    }
    shell_output_destroy(output);
    return result;
}
