/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "config.h"
#include "xalloc.h"
#include "system/fs.h"
#include "system/spawn.h"
#include "tools/shell.h"
#include "tools/shell_env.h"
#include "tools/shell_process.h"

/* Exceeds task.max_running's ceiling (64) plus the one foreground shell, so a free slot always
 * exists and publish cannot silently drop a shell. */
#define SHELL_PGID_TABLE_SIZE 128

/* Single-writer (the tool-dispatch thread); a fatal-signal handler may read concurrently, so
 * slots hold either zero or an unreaped pid. Negative entries are workers: SIGHUP runs
 * their fatal cleanup hook, which also kills shell groups outside the worker's session. */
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
        if (shell_pgids[i] == pid || shell_pgids[i] == -pid) {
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
        else if (pid < 0) {
            kill(-pid, SIGHUP);
            kill(-pid, SIGCONT);
        }
    }
}

/* The child creates its process group after fork, hence the fallback. */
void shell_stop_tree(pid_t pid, enum shell_stop_mode mode)
{
    int signal_number = mode == SHELL_FORCE ? SIGKILL : SIGTERM;
    if (kill(-pid, signal_number) < 0 && errno == ESRCH)
        kill(pid, signal_number);
}

static char *start_capture(const char *exe, char *const argv[], int input_fd, pid_t *pid_out,
                           int *output_fd)
{
    /* Resolve everything before fork so the child can avoid allocator and environment locks. */
    char **envp = shell_build_child_env();

    int pipe_fds[2];
    if (pipe(pipe_fds) < 0) {
        char *error = xasprintf("pipe: %s", strerror(errno));
        free(envp);
        return error;
    }

    /* A successful exec closes the writer. Never acknowledge a worker that failed to exec. */
    int status_pipe[2] = {-1, -1};
    if (input_fd >= 0 &&
        (pipe(status_pipe) < 0 || fcntl(status_pipe[1], F_SETFD, FD_CLOEXEC) < 0)) {
        char *error = xasprintf("worker status pipe: %s", strerror(errno));
        if (status_pipe[0] >= 0) {
            close(status_pipe[0]);
            close(status_pipe[1]);
        }
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        free(envp);
        return error;
    }

    pid_t parent_pid = getpid();
    pid_t pid = spawn_fork();
    if (pid < 0) {
        char *error = xasprintf("fork: %s", strerror(errno));
        if (input_fd >= 0) {
            close(status_pipe[0]);
            close(status_pipe[1]);
        }
        close(pipe_fds[0]);
        close(pipe_fds[1]);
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
        spawn_child_die_with_parent(parent_pid, input_fd >= 0 ? SIGHUP : SIGKILL);
        if (dup2(pipe_fds[1], STDOUT_FILENO) < 0)
            goto child_error;
        if (input_fd >= 0) {
            close(status_pipe[0]);
            if (dup2(input_fd, STDIN_FILENO) < 0)
                goto child_error;
            close(STDERR_FILENO);
            (void)open("/dev/null", O_WRONLY);
        } else {
            dup2(pipe_fds[1], STDERR_FILENO);
            close(STDIN_FILENO);
            (void)open("/dev/null", O_RDONLY);
        }
        if (pipe_fds[1] > STDERR_FILENO)
            close(pipe_fds[1]);
        execve(exe, argv, envp);
    child_error:
        if (input_fd >= 0) {
            int error = errno;
            (void)!write(status_pipe[1], &error, sizeof(error));
        }
        _exit(127);
    }

    close(pipe_fds[1]);
    free(envp);
    shell_pgid_publish(input_fd >= 0 ? -pid : pid);
    if (input_fd >= 0) {
        close(status_pipe[1]);
        int error = 0;
        ssize_t n;
        do {
            n = read(status_pipe[0], &error, sizeof(error));
        } while (n < 0 && errno == EINTR);
        close(status_pipe[0]);
        if (n != 0) {
            close(pipe_fds[0]);
            shell_stop_tree(pid, SHELL_FORCE);
            shell_reap(pid);
            return xasprintf("cannot start subagent: %s", strerror(error ? error : EIO));
        }
    }
    *pid_out = pid;
    *output_fd = pipe_fds[0];
    return NULL;
}

char *shell_start(const char *command, pid_t *pid_out, int *output_fd)
{
    char *shell = shell_resolve();
    char *name = strrchr(shell, '/');
    char *const argv[] = {name ? name + 1 : shell, (char *)"-c", (char *)command, NULL};
    char *error = start_capture(shell, argv, -1, pid_out, output_fd);
    free(shell);
    return error;
}

static const char *program_name;

void subagent_set_program(const char *program)
{
    program_name = program;
}

char *subagent_start(int input_fd, const char *preset, const char *resume, pid_t *pid,
                     int *output_fd)
{
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    char *exe = xmalloc(size);
    if (_NSGetExecutablePath(exe, &size) != 0) {
        free(exe);
        return xstrdup("cannot resolve hax executable");
    }
#else
    char *exe = NULL;
#ifdef __linux__
    if (access("/proc/self/exe", X_OK) == 0)
        exe = xstrdup("/proc/self/exe");
#endif
    if (!exe)
        exe = fs_which(program_name);
    if (!exe)
        return xstrdup("cannot resolve hax executable");
#endif
    char *argv[] = {exe, (char *)"--subagent-worker", (char *)(preset ? preset : resume),
                    (char *)(preset ? resume : NULL), NULL};
    char *error = start_capture(exe, argv, input_fd, pid, output_fd);
    free(exe);
    return error;
}

void subagent_stop(pid_t pid)
{
    /* Even a suspended worker must get to run its nested process-group cleanup hook. */
    kill(pid, SIGHUP);
    kill(pid, SIGCONT);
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
