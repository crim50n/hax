/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <windows.h>

#include "buf.h"
#include "xalloc.h"
#include "system/clock.h"
#include "system/fd.h"
#include "system/fs.h"
#include "system/spawn.h"
#include "system/tempfiles.h"
#include "system/wait.h"
#include "text/base64.h"
#include "tools/shell.h"
#include "tools/shell_env.h"
#include "tools/shell_process.h"

struct child {
    HANDLE process;
    HANDLE job;
};

/* The shared registry uses a pid as an opaque token until reap. The dispatch thread
 * owns the slots, and joins a task's drainer before releasing its slot. */
static struct child children[66]; /* zero reserved, 64 background tasks + foreground */

/* Feed oversized scripts through a private, delete-on-close standard input. A pipe
 * would require a concurrent writer to avoid deadlock before the shell starts. */
static HANDLE script_input(const char *script)
{
    char *path = NULL;
    int fd = tempfile_create("powershell-", ".tmp", &path);
    if (fd < 0)
        return NULL;
    HANDLE input = NULL;
    if (fd_write_all(fd, script, strlen(script)) == 0) {
        HANDLE file = ReOpenFile((HANDLE)_get_osfhandle(fd), GENERIC_READ | DELETE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 FILE_FLAG_DELETE_ON_CLOSE);
        if (file != INVALID_HANDLE_VALUE) {
            if (SetHandleInformation(file, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
                input = file;
            else
                CloseHandle(file);
        }
    }
    close(fd);
    if (input || unlink(path) == 0 || errno == ENOENT)
        tempfile_untrack(path);
    free(path);
    return input;
}

/* -EncodedCommand takes UTF-16LE. No cmd.exe parsing, quoting or percent expansion. */
static char *encoded_line(const char *shell, const char *script)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, script, -1, NULL, 0);
    if (!count)
        return NULL;
    static const char options[] =
        " -NoLogo -NoProfile -NonInteractive -OutputFormat Text -EncodedCommand ";
    size_t encoded_len = 4 * ((((size_t)count - 1) * sizeof(WCHAR) + 2) / 3);
    if (strlen(shell) + 2 + sizeof(options) + encoded_len > 32767) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return NULL;
    }
    WCHAR *wide = xmalloc(count * sizeof(*wide));
    MultiByteToWideChar(CP_UTF8, 0, script, -1, wide, count);
    char *encoded = base64_encode(wide, (count - 1) * sizeof(*wide), NULL);
    free(wide);
    char *line = xasprintf("\"%s\"%s%s", shell, options, encoded);
    free(encoded);
    return line;
}

static char *powershell_line(const char *shell, const char *command, HANDLE *input)
{
    /* A failed cmdlet leaves LASTEXITCODE intact, even with -ErrorAction Ignore. Inspect
     * the last pipeline before this epilogue, not the session-wide error history. */
    char *script =
        xasprintf("& { $ProgressPreference='SilentlyContinue'; "
                  "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
                  "$OutputEncoding=[Console]::OutputEncoding;\n%s\n"
                  "if (!$?) { if ($LASTEXITCODE) { "
                  "$haxLast=$MyInvocation.MyCommand.ScriptBlock.Ast.EndBlock.Statements[-2]; "
                  "if ($haxLast -is [Management.Automation.Language.PipelineAst]) { "
                  "$haxCmd=$haxLast.PipelineElements[-1]; "
                  "if ($haxCmd -is [Management.Automation.Language.CommandAst]) { "
                  "$haxName=$haxCmd.GetCommandName(); "
                  "$haxHead=$haxCmd.CommandElements[0]; "
                  "if ($haxHead -is [Management.Automation.Language.VariableExpressionAst]) { "
                  "$haxName=$ExecutionContext.SessionState.PSVariable.GetValue("
                  "$haxHead.VariablePath.UserPath) }; "
                  "if ($haxName -is [string] -and $haxName -and "
                  "$ExecutionContext.InvokeCommand.GetCommand($haxName,'All').CommandType "
                  "-eq 'Application') { exit $LASTEXITCODE } "
                  "} } }; exit 1 } }",
                  command);
    char *line = encoded_line(shell, script);
    if (!line && input && GetLastError() == ERROR_FILENAME_EXCED_RANGE) {
        *input = script_input(script);
        if (*input)
            line = encoded_line(shell, "$reader=[IO.StreamReader]::new([Console]::"
                                       "OpenStandardInput(),[Text.Encoding]::UTF8); "
                                       "& ([ScriptBlock]::Create($reader.ReadToEnd()))");
        else
            SetLastError(ERROR_WRITE_FAULT);
    }
    free(script);
    return line;
}

static int env_compare(const void *left, const void *right)
{
    return _stricmp(*(const char *const *)left, *(const char *const *)right);
}

static char *environment_block(void)
{
    char **env = shell_build_child_env();
    size_t count = string_array_count((const char *const *)env);
    qsort(env, count, sizeof(*env), env_compare);
    struct buf block;
    buf_init(&block);
    for (size_t i = 0; i < count; i++)
        buf_append(&block, env[i], strlen(env[i]) + 1);
    free(env);
    buf_append(&block, "", 1);
    return buf_steal(&block);
}

static void release_child(struct child *child)
{
    if (child->job)
        CloseHandle(child->job);
    if (child->process)
        CloseHandle(child->process);
    *child = (struct child){0};
}

/* Start suspended: a command must not be able to launch a descendant before the
 * kill-on-close job owns it. Only standard handles reach the child. */
static int start_capture(struct child *child, const char *exe, char *line, char *env, HANDLE input,
                         int merge_stderr)
{
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    HANDLE reader = NULL, writer = NULL;
    HANDLE null_file =
        CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &security, OPEN_EXISTING, 0, NULL);
    int fd = -1;
    DWORD error;
    if (null_file == INVALID_HANDLE_VALUE)
        return -1;
    if (!CreatePipe(&reader, &writer, &security, 0) ||
        !SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0))
        goto out;
    child->job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!child->job || !SetInformationJobObject(child->job, JobObjectExtendedLimitInformation,
                                                &limits, sizeof(limits)))
        goto out;
    STARTUPINFOEXA start = {0};
    start.StartupInfo.cb = sizeof(start);
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdInput = input ? input : null_file;
    start.StartupInfo.hStdOutput = writer;
    start.StartupInfo.hStdError = merge_stderr ? writer : null_file;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    start.lpAttributeList = xmalloc(size);
    if (!InitializeProcThreadAttributeList(start.lpAttributeList, 1, 0, &size)) {
        free(start.lpAttributeList);
        goto out;
    }
    HANDLE handles[] = {writer, null_file, input};
    size_t handle_bytes = input ? sizeof(handles) : 2 * sizeof(HANDLE);
    PROCESS_INFORMATION info;
    int started =
        UpdateProcThreadAttribute(start.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  handles, handle_bytes, NULL, NULL) &&
        CreateProcessA(exe, line, NULL, NULL, TRUE,
                       CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, env,
                       NULL, &start.StartupInfo, &info);
    DeleteProcThreadAttributeList(start.lpAttributeList);
    free(start.lpAttributeList);
    if (!started)
        goto out;
    child->process = info.hProcess;
    if (!AssignProcessToJobObject(child->job, info.hProcess) ||
        ResumeThread(info.hThread) == (DWORD)-1) {
        TerminateProcess(info.hProcess, 1);
        CloseHandle(info.hThread);
        goto out;
    }
    CloseHandle(info.hThread);
    fd = _open_osfhandle((intptr_t)reader, _O_BINARY | _O_RDONLY | _O_NOINHERIT);
out:
    error = GetLastError();
    if (fd < 0) {
        release_child(child);
        if (reader)
            CloseHandle(reader);
    }
    if (writer)
        CloseHandle(writer);
    CloseHandle(null_file);
    if (fd < 0)
        SetLastError(error);
    return fd;
}

static char *start_managed(const char *exe, char *line, HANDLE input, int merge_stderr, pid_t *pid,
                           int *output_fd)
{
    size_t slot = 1;
    while (slot < sizeof(children) / sizeof(*children) && children[slot].process)
        slot++;
    if (slot == sizeof(children) / sizeof(*children))
        return xstrdup("Too many running commands");
    char *env = environment_block();
    int fd = start_capture(&children[slot], exe, line, env, input, merge_stderr);
    DWORD code = GetLastError();
    free(env);
    if (fd < 0)
        return xasprintf("Cannot start %s (Windows error %lu)", exe, code);
    *pid = (pid_t)slot;
    *output_fd = fd;
    return NULL;
}

char *shell_start(const char *command, pid_t *pid, int *output_fd)
{
    char *shell = shell_resolve();
    HANDLE input = NULL;
    char *line = powershell_line(shell, command, &input);
    char *error = line ? start_managed(shell, line, input, 1, pid, output_fd)
                       : xasprintf("Cannot start %s (Windows error %lu)", shell, GetLastError());
    if (input)
        CloseHandle(input);
    free(line);
    free(shell);
    return error;
}

char *subagent_start(int input_fd, const char *preset, const char *resume, pid_t *pid,
                     int *output_fd)
{
    char exe[32768];
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (!len || len >= sizeof(exe))
        return xstrdup("cannot resolve hax executable");
    HANDLE input;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)_get_osfhandle(input_fd), GetCurrentProcess(),
                         &input, GENERIC_READ, TRUE, 0))
        return xstrdup("cannot prepare subagent input");
    char *line = xasprintf("\"%s\" --subagent-worker %s %s", exe, preset ? preset : "",
                           resume ? resume : "");
    char *error = start_managed(exe, line, input, 0, pid, output_fd);
    free(line);
    CloseHandle(input);
    return error;
}

void subagent_stop(pid_t pid)
{
    shell_stop_tree(pid, SHELL_FORCE);
}

long shell_stop_grace_ms(void)
{
    return 0;
}

void shell_stop_tree(pid_t pid, enum shell_stop_mode mode)
{
    (void)mode;
    TerminateJobObject(children[pid].job, ERROR_PROCESS_ABORTED);
}

int shell_process_exit_seen(pid_t pid, int *exit_seen)
{
    DWORD state = WaitForSingleObject(children[pid].process, 0);
    if (state == WAIT_FAILED) {
        errno = ECHILD;
        return -1;
    }
    *exit_seen = state == WAIT_OBJECT_0;
    return 0;
}

int shell_reap(pid_t pid)
{
    struct child *child = &children[pid];
    DWORD code = 1;
    WaitForSingleObject(child->process, INFINITE);
    GetExitCodeProcess(child->process, &code);
    release_child(child);
    return (int)code;
}

void shell_kill_all(void)
{
    /* Windows closes the non-inheritable job handles even on abnormal termination. */
}

char *spawn_capture_stdout(const char *const *argv, size_t max_bytes, int timeout_ms,
                           size_t *out_len)
{
    int64_t end = monotonic_ms() + timeout_ms;
    /* Git probes and the clipboard helper pass fixed arguments without embedded quotes. */
    char *exe = fs_which(argv[0]);
    if (!exe)
        return NULL;
    struct buf line;
    buf_init(&line);
    for (size_t i = 0; argv[i]; i++) {
        buf_append_str(&line, i ? " \"" : "\"");
        buf_append_str(&line, argv[i]);
        buf_append_str(&line, "\"");
    }
    struct child child = {0};
    int fd = start_capture(&child, exe, line.data, NULL, NULL, 0);
    free(exe);
    buf_free(&line);
    if (fd < 0)
        return NULL;
    struct buf output;
    buf_init(&output);
    char *result = NULL;
    for (;;) {
        int64_t remaining = end - monotonic_ms();
        if (remaining <= 0)
            break;
        int ready = fd_wait_readable(fd, remaining < 10 ? (int)remaining : 10);
        if (ready < 0)
            break;
        if (!ready)
            continue;
        char chunk[4096];
        int n = read(fd, chunk, sizeof(chunk));
        if (n < 0 || (size_t)n > max_bytes - output.len)
            break;
        if (!n) {
            remaining = end - monotonic_ms();
            DWORD code;
            if (output.len && remaining > 0 &&
                WaitForSingleObject(child.process, remaining) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(child.process, &code) && !code) {
                *out_len = output.len;
                result = buf_steal(&output);
            }
            break;
        }
        buf_append(&output, chunk, n);
    }
    close(fd);
    release_child(&child);
    buf_free(&output);
    return result;
}

char *spawn_shell_cmd_force_utf8(char *command)
{
    return command;
}

/* Interactive helpers need the current console, unlike the agent's tool processes. */
static int helper(struct spawn_pipe *pipe, const char *command, const char *mode)
{
    char *shell = shell_resolve();
    char *line = powershell_line(shell, command, NULL);
    free(shell);
    if (!line)
        return -1;
    if (pipe) {
        pipe->stream = _popen(line, mode);
        free(line);
        return pipe->stream ? 0 : -1;
    }
    int status = system(line);
    free(line);
    return status;
}

int spawn_shell_wait(const char *command)
{
    return helper(NULL, command, NULL);
}

int spawn_pipe_open_write(struct spawn_pipe *pipe, const char *command)
{
    return helper(pipe, command, "wb");
}

int spawn_pipe_open_read(struct spawn_pipe *pipe, const char *command)
{
    return helper(pipe, command, "rb");
}

int spawn_pipe_close(struct spawn_pipe *pipe)
{
    return _pclose(pipe->stream);
}
