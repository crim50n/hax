/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "config.h"
#include "xalloc.h"
#include "system/spawn.h"
#include "tools/shell.h"
#include "tools/shell_env.h"
#include "tools/shell_process.h"

/* Exceeds task.max_running's ceiling (64) plus the one foreground shell, so a free slot always
 * exists and publish cannot silently drop a shell. */
#define SHELL_PGID_TABLE_SIZE 128

/* Single-writer (the tool-dispatch thread); a fatal-signal handler may read concurrently, so
 * slots hold either zero or a pid whose process is still unreaped. */
static volatile pid_t shell_pgids[SHELL_PGID_TABLE_SIZE];

static void shell_pgid_publish(pid_t pid)
{
    for (size_t i = 0; i < SHELL_PGID_TABLE_SIZE; i++) {
        if (shell_pgids[i] == 0) {
            shell_pgids[i] = pid;
            return;
        }
    }
}

static void shell_pgid_retract(pid_t pid)
{
    for (size_t i = 0; i < SHELL_PGID_TABLE_SIZE; i++) {
        if (shell_pgids[i] == pid) {
            shell_pgids[i] = 0;
            return;
        }
    }
}

void shell_kill_all(void)
{
    for (size_t i = 0; i < SHELL_PGID_TABLE_SIZE; i++) {
        pid_t pid = shell_pgids[i];
        if (pid > 0)
            kill(-pid, SIGKILL);
    }
}

/* The child creates its process group after fork, hence the fallback. */
void shell_stop_tree(pid_t pid, enum shell_stop_mode mode)
{
    int signal_number = mode == SHELL_FORCE ? SIGKILL : SIGTERM;
    if (kill(-pid, signal_number) < 0 && errno == ESRCH)
        kill(pid, signal_number);
}

/* This runs after fork in a multithreaded process; use only async-signal-safe calls. */
static void exec_shell_child(const char *shell, const char *argv0, const char *command,
                             char *const envp[])
{
    close(STDIN_FILENO);
    (void)open("/dev/null", O_RDONLY);
    char *const argv[] = {(char *)argv0, (char *)"-c", (char *)command, NULL};
    execve(shell, argv, envp);
    _exit(127);
}

char *shell_start(const char *command, pid_t *pid_out, int *output_fd)
{
    /* Resolve everything before fork so the child can avoid allocator and environment locks. */
    char **envp = shell_build_child_env();
    char *shell = shell_resolve();
    const char *argv0 = strrchr(shell, '/');
    argv0 = argv0 ? argv0 + 1 : shell;

    int pipe_fds[2];
    if (pipe(pipe_fds) < 0) {
        char *error = xasprintf("pipe: %s", strerror(errno));
        free(shell);
        free(envp);
        return error;
    }

    pid_t parent_pid = getpid();
    pid_t pid = spawn_fork();
    if (pid < 0) {
        char *error = xasprintf("fork: %s", strerror(errno));
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        free(shell);
        free(envp);
        return error;
    }
    if (pid == 0) {
        close(pipe_fds[0]);
        /* A separate session isolates descendants and removes access to the agent's terminal. */
        setsid();
        /* Backstop for a hax death no handler can see (SIGKILL, OOM): pdeathsig survives the
         * execve, so an exec-optimized `bash -c` leader dies with hax even then. SIGKILL,
         * not SIGTERM — a command that traps TERM must not outlive a dead hax either. */
        spawn_child_die_with_parent(parent_pid, SIGKILL);
        dup2(pipe_fds[1], STDOUT_FILENO);
        dup2(pipe_fds[1], STDERR_FILENO);
        if (pipe_fds[1] > STDERR_FILENO)
            close(pipe_fds[1]);
        exec_shell_child(shell, argv0, command, envp);
    }

    close(pipe_fds[1]);
    free(shell);
    free(envp);
    shell_pgid_publish(pid);
    *pid_out = pid;
    *output_fd = pipe_fds[0];
    return NULL;
}

long shell_stop_grace_ms(void)
{
    return config_duration_ms("bash.timeout_grace");
}

int shell_process_exit_seen(pid_t pid, int *exit_seen)
{
    siginfo_t info = {0};
    int result = waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG | WNOWAIT);
    if (result == 0 && info.si_pid == pid)
        *exit_seen = 1;
    return result;
}

int shell_reap(pid_t pid)
{
    /* Stop publishing before waitpid makes the process group id available for reuse. */
    shell_pgid_retract(pid);
    int status;
    pid_t reaped;
    do {
        reaped = waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    return reaped == pid ? status : 0;
}
