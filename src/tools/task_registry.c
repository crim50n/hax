/* SPDX-License-Identifier: MIT */
#include "tools/task_registry.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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
#include "render/ctrl_strip.h"
#include "system/bg_job.h"
#include "system/clock.h"
#include "system/fd.h"
#include "system/tempfiles.h"
#include "system/wait.h" // IWYU pragma: keep
#include "terminal/inbox.h"
#include "terminal/interrupt.h"
#include "text/display_safe.h"
#include "text/fmt.h"
#include "text/utf8_sanitize.h"
#include "text/width.h"
#include "tools/output_cap.h"
#include "tools/shell_output.h"
#include "tools/shell_process.h"
#include "tools/subagent.h"

#define TASK_POLL_INTERVAL_MS   20
#define TASK_COMMAND_HEAD_CELLS 60
/* Margin past the SIGTERM grace for SIGKILL delivery and the exit to be observed. */
#define TASK_KILL_MARGIN_MS 3000
/* A worker normally exits immediately after signalling its nested shell groups. */
#define WORKER_STOP_MS 200

#define TASK_NAME_MAX 32

struct task {
    struct task *next;
    char id[TASK_NAME_MAX + 1];
    char *command;
    struct subagent *child;
    char *answer;
    int stopped;
    pid_t pid;
    int pipe_fd;  /* -1 once the drainer is joined */
    int spool_fd; /* -1 when the spool could not be created */
    char *spool_path;
    int64_t started_ms;
    int64_t finished_ms;
    struct bg_job *drainer; /* NULL when the pipe was already drained at adopt */

    pthread_mutex_t lock; /* guards the drainer-shared block below */
    size_t total_bytes;   /* bytes the command produced */
    size_t spooled_bytes; /* prefix of total_bytes actually written to the spool */
    int binary;
    int eof;
    int64_t eof_ms; /* when the drainer saw EOF — the closest stamp to the real finish */
    int spool_write_failed;
    int overflow; /* produced past SHELL_OUTPUT_DRAIN_LIMIT; excess discarded */

    /* Main thread only. */
    int exit_seen;      /* shell exit observed unreaped; the zombie keeps the group signalable */
    int done;           /* shell reaped after pipe EOF; wait_status valid; no further signaling */
    int orphans_killed; /* descendants outlived the shell holding the pipe and were killed */
    int wait_status;
    int64_t kill_deadline_ms; /* nonzero after SIGTERM until escalation */
    /* Completion is announced once (notified). Collection (collected) delivers the last of the
     * output, releases the name and the spool, and drops the task from listings, but the
     * record stays so a later wait on the id still gets the final status. */
    int notified;
    int collected;
    size_t delivered_bytes;
};

static struct task *tasks;
static int next_task_number = 1;
/* A follow-up can reclaim a completed id before the next request delivers its answer. */
static struct buf deferred_notes;

struct task_shared_snapshot {
    size_t total_bytes;
    size_t spooled_bytes;
    int binary;
    int eof;
    int64_t eof_ms;
    int spool_write_failed;
    int overflow;
};

static void task_snapshot(struct task *t, struct task_shared_snapshot *snap)
{
    pthread_mutex_lock(&t->lock);
    snap->total_bytes = t->total_bytes;
    snap->spooled_bytes = t->spooled_bytes;
    snap->binary = t->binary;
    snap->eof = t->eof;
    snap->eof_ms = t->eof_ms;
    snap->spool_write_failed = t->spool_write_failed;
    snap->overflow = t->overflow;
    pthread_mutex_unlock(&t->lock);
}

/* The worker owns and frees only the boxed pointer; the task itself outlives the join. */
static void task_drain(struct bg_job *job, void *arg)
{
    struct task *t = *(struct task **)arg;
    free(arg);
    char chunk[4096];
    for (;;) {
        if (bg_job_cancel_requested(job))
            break;
        int poll_result = fd_wait_readable(t->pipe_fd, 100);
        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (poll_result == 0)
            continue;
        ssize_t bytes_read = read(t->pipe_fd, chunk, sizeof(chunk));
        if (bytes_read < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (bytes_read == 0)
            break;

        pthread_mutex_lock(&t->lock);
        if (!t->binary && memchr(chunk, '\0', (size_t)bytes_read))
            t->binary = 1;
        t->total_bytes += (size_t)bytes_read;
        int just_overflowed = 0;
        if (!t->overflow && t->total_bytes >= (size_t)SHELL_OUTPUT_DRAIN_LIMIT) {
            t->overflow = 1;
            just_overflowed = 1;
        }
        int write_spool = t->spool_fd >= 0 && !t->spool_write_failed && !t->overflow;
        pthread_mutex_unlock(&t->lock);

        /* Stop a runaway producer here rather than on the main thread's next poll, which may
         * be minutes away. Safe: the reap is gated on the EOF this thread has not set yet. */
        if (just_overflowed)
            shell_stop_tree(t->pid, SHELL_FORCE);

        /* write(2) outside the lock: the fd is drainer-owned for writing, and readers use
         * pread. Failure and progress land back under the lock. */
        int write_failed = 0;
        if (write_spool && fd_write_all(t->spool_fd, chunk, (size_t)bytes_read) < 0)
            write_failed = 1;
        pthread_mutex_lock(&t->lock);
        if (write_spool && !write_failed)
            t->spooled_bytes += (size_t)bytes_read;
        if (write_failed)
            t->spool_write_failed = 1;
        pthread_mutex_unlock(&t->lock);
    }
    pthread_mutex_lock(&t->lock);
    t->eof = 1;
    t->eof_ms = monotonic_ms();
    pthread_mutex_unlock(&t->lock);
}

static int start_drainer(struct task *t)
{
#ifndef _WIN32
    fcntl(t->pipe_fd, F_SETFD, FD_CLOEXEC);
#endif
    struct task **boxed = xmalloc(sizeof(*boxed));
    *boxed = t;
    t->drainer = bg_job_spawn(task_drain, boxed);
    if (t->drainer)
        return 0;
    free(boxed);
    return -1;
}

/* The old process has been reaped and the drainer joined. Reuse its slot for a follow-up
 * that missed the last steering checkpoint, without exposing an intermediate idle state. */
static int restart_worker(struct task *t)
{
    if (ftruncate(t->spool_fd, 0) < 0 || lseek(t->spool_fd, 0, SEEK_SET) < 0) {
        t->answer = xstrdup("cannot reset subagent output");
        return -1;
    }
    t->answer = subagent_launch(t->child, &t->pid, &t->pipe_fd);
    if (t->answer)
        return -1;
    t->eof = t->exit_seen = 0;
    t->total_bytes = t->spooled_bytes = 0;
    t->eof_ms = 0;
    if (start_drainer(t) == 0)
        return 0;
    shell_stop_tree(t->pid, SHELL_FORCE);
    t->wait_status = shell_reap(t->pid);
    close(t->pipe_fd);
    t->pipe_fd = -1;
    t->exit_seen = t->eof = 1;
    t->answer = xstrdup("cannot capture subagent output");
    return -1;
}

/* Advance main-thread state: observe a shell exit, escalate an expired SIGTERM, and finish the
 * task. The task is done only when the exited shell's pipe also hit EOF, so group members that
 * outlive the shell (a slow TERM handler's children, orphans of a raced adoption) stay watched
 * and killable. Never signals after the reap — the pid may be recycled; deferring the reap
 * until EOF is what keeps the group signalable that long. */
static void task_poll(struct task *t, int allow_restart)
{
    if (t->done)
        return;
    int64_t now = monotonic_ms();
    struct task_shared_snapshot snap;
    task_snapshot(t, &snap);

    if (!t->exit_seen) {
        if (shell_process_exit_seen(t->pid, &t->exit_seen) < 0 && errno == ECHILD)
            t->exit_seen = 1;
        if (t->child && t->exit_seen)
            t->kill_deadline_ms = 0;
        /* Orphans holding the pipe past the shell's exit are killed, matching the launch
         * path's policy; an armed TERM grace defers to the escalation instead. */
        if (t->exit_seen && !snap.eof && !t->kill_deadline_ms && !t->child) {
            shell_stop_tree(t->pid, SHELL_FORCE);
            t->orphans_killed = 1;
        }
    }
    if (!t->done && t->kill_deadline_ms && now >= t->kill_deadline_ms) {
        shell_stop_tree(t->pid, SHELL_FORCE);
        t->kill_deadline_ms = 0;
    }
    if (t->drainer && snap.eof) {
        bg_job_join(t->drainer);
        t->drainer = NULL;
        close(t->pipe_fd);
        t->pipe_fd = -1;
    }
    if (!t->done && t->exit_seen && snap.eof) {
        /* An armed TERM grace outranks the completion kill: unobservable children may be
         * mid-cleanup, so completion waits for the escalation at the deadline. */
        if (t->kill_deadline_ms)
            return;
        /* Stop any descendants that closed their output before releasing the process tree. */
        shell_stop_tree(t->pid, SHELL_FORCE);
        t->wait_status = shell_reap(t->pid);
        if (t->child) {
            int restart;
            t->answer = subagent_finish(t->child, t->spool_fd, snap.spooled_bytes, &restart);
            if (restart && allow_restart && !t->stopped && WIFEXITED(t->wait_status) &&
                WEXITSTATUS(t->wait_status) == 0 && restart_worker(t) == 0)
                return;
        }
        t->done = 1;
        /* The reap may run long after the exit (the next prompt, minutes later); the
         * drainer's EOF stamp is the closest observation of the real finish. */
        t->finished_ms = snap.eof_ms ? snap.eof_ms : now;
        t->kill_deadline_ms = 0;
    }
}

static void task_poll_all(void)
{
    for (struct task *t = tasks; t; t = t->next)
        if (!t->collected)
            task_poll(t, 1);
}

static void task_free(struct task *t)
{
    if (t->drainer) {
        bg_job_cancel(t->drainer);
        bg_job_join(t->drainer);
    }
    if (t->pipe_fd >= 0)
        close(t->pipe_fd);
    if (t->spool_fd >= 0)
        close(t->spool_fd);
    pthread_mutex_destroy(&t->lock);
    subagent_free(t->child);
    free(t->answer);
    free(t->command);
    free(t->spool_path);
    free(t);
}

/* Collect a finished task: keep only what a status footer needs. The spool file stays on
 * disk: its path is in the conversation and tempfiles cleanup owns it. Idempotent, so a
 * repeated wait on a remembered task is harmless. */
static void task_release(struct task *t)
{
    t->collected = 1;
    if (t->spool_fd >= 0)
        close(t->spool_fd);
    t->spool_fd = -1;
    free(t->command);
    t->command = NULL;
    free(t->spool_path);
    t->spool_path = NULL;
}

/* A live task outranks a remembered one of the same name, since collection releases names for
 * reuse; among remembered ones the newest wins. */
static struct task *task_find(const char *id)
{
    struct task *remembered = NULL;
    for (struct task *t = tasks; t; t = t->next) {
        if (strcmp(t->id, id) != 0)
            continue;
        if (!t->collected)
            return t;
        remembered = t;
    }
    return remembered;
}

static int task_id_in_use(const char *id)
{
    for (struct task *t = tasks; t; t = t->next)
        if (!t->collected && strcmp(t->id, id) == 0)
            return 1;
    return 0;
}

static int name_is_reserved_shape(const char *name)
{
    if (name[0] != 't' || name[1] == '\0')
        return 0;
    for (size_t i = 1; name[i]; i++)
        if (name[i] < '0' || name[i] > '9')
            return 0;
    return 1;
}

char *task_name_error(const char *name)
{
    if (!name || !*name)
        return xstrdup("'name' must not be empty");
    if (strlen(name) > TASK_NAME_MAX)
        return xasprintf("'name' too long (max %d characters)", TASK_NAME_MAX);
    for (size_t i = 0; name[i]; i++) {
        char c = name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '-' || c == '_';
        if (!ok)
            return xstrdup("'name' may contain only letters, digits, '-' and '_'");
    }
    if (name_is_reserved_shape(name))
        return xstrdup("'name' must not look like an automatic task id (t<number>)");
    if (task_id_in_use(name))
        return xasprintf("task name '%s' is already in use", name);
    return NULL;
}

const char *task_adopt(pid_t pid, int pipe_fd, const char *command, const char *name,
                       int64_t started_ms, int spool_fd, char *spool_path, size_t spooled_bytes,
                       int binary, int pipe_eof)
{
    /* The cap also keeps the fatal-cleanup pgid table from ever filling. */
    if (task_running_count() >= (size_t)config_int("task.max_running"))
        return NULL;
    struct task *t = xcalloc(1, sizeof(*t));
    /* The counter advances for named tasks too, so unnamed ids stay positional. */
    if (name && *name && !task_id_in_use(name))
        snprintf(t->id, sizeof(t->id), "%s", name);
    else
        snprintf(t->id, sizeof(t->id), "t%d", next_task_number);
    next_task_number++;
    t->command = xstrdup(command ? command : "");
    t->pid = pid;
    t->pipe_fd = pipe_fd;
    t->spool_fd = spool_fd;
    t->spool_path = spool_path;
    t->started_ms = started_ms;
    t->total_bytes = spooled_bytes;
    t->spooled_bytes = spooled_bytes;
    t->binary = binary;
    t->eof = pipe_eof;
    pthread_mutex_init(&t->lock, NULL);

    /* Task descriptors outlive this tool call, so later commands must not inherit them. */
#ifndef _WIN32
    if (spool_fd >= 0)
        fcntl(spool_fd, F_SETFD, FD_CLOEXEC);
#endif

    if (pipe_eof) {
        close(pipe_fd);
        t->pipe_fd = -1;
    } else {
        if (start_drainer(t) < 0) {
            /* The spool fd and path stay with the caller, which reattaches them so the
             * captured output survives the fallback to the kill path. */
            pthread_mutex_destroy(&t->lock);
            free(t->command);
            free(t);
            return NULL;
        }
    }

    /* Append in id order: reports and /tasks read oldest-first. */
    struct task **link = &tasks;
    while (*link)
        link = &(*link)->next;
    *link = t;
    return t->id;
}

struct subagent *task_subagent(const char *id, int *running)
{
    struct task *t = task_find(id);
    if (!t || !t->child || t->stopped)
        return NULL;
    *running = !t->done;
    return t->child;
}

int task_subagents_pending(void)
{
    for (struct task *t = tasks; t; t = t->next)
        if (t->child && !t->notified)
            return 1;
    return 0;
}

static void append_status_note(struct buf *out, struct task *t);

char *task_start_subagent(struct subagent *child, const char *label, const char **id)
{
    struct task *previous = *id ? task_find(*id) : NULL;
    char *path = NULL;
    int spool = tempfile_create("subagent-", ".json", &path);
    if (spool < 0)
        return xstrdup("cannot create subagent output file");
#ifndef _WIN32
    fcntl(spool, F_SETFD, FD_CLOEXEC);
#endif
    pid_t pid;
    int fd;
    char *error = subagent_launch(child, &pid, &fd);
    if (error)
        goto out;
    if (previous && !previous->notified) {
        if (deferred_notes.len)
            buf_append_str(&deferred_notes, "\n");
        append_status_note(&deferred_notes, previous);
    }
    const char *name = task_adopt(pid, fd, label, *id, monotonic_ms(), spool, path, 0, 0, 0);
    if (!name) {
        shell_stop_tree(pid, SHELL_FORCE);
        shell_reap(pid);
        close(fd);
        error = xstrdup("cannot track subagent");
        goto out;
    }
    if (previous)
        previous->child = NULL;
    task_find(name)->child = child;
    *id = name;
    return NULL;
out:
    close(spool);
    free(path);
    return error;
}

static void append_status_phrase(struct buf *out, struct task *t)
{
    int64_t end_ms = t->done ? t->finished_ms : monotonic_ms();
    char elapsed[32];
    format_duration(elapsed, sizeof(elapsed), end_ms - t->started_ms);

    char phrase[64];
    if (!t->done)
        snprintf(phrase, sizeof(phrase), "still running (%s)", elapsed);
    else if (WIFSIGNALED(t->wait_status))
        snprintf(phrase, sizeof(phrase), "killed (signal %d) after %s", WTERMSIG(t->wait_status),
                 elapsed);
    else
        snprintf(phrase, sizeof(phrase), "finished (exit %d) after %s",
                 WIFEXITED(t->wait_status) ? WEXITSTATUS(t->wait_status) : -1, elapsed);
    buf_append_str(out, phrase);
    if (t->orphans_killed)
        buf_append_str(out, "; orphaned processes killed");
}

static void append_sanitized_path(struct buf *out, const char *path)
{
    char *clean = utf8_sanitize(path ? path : "?", strlen(path ? path : "?"));
    buf_append_str(out, clean);
    free(clean);
}

static void append_gap_marker(struct buf *body, size_t omitted_bytes, const char *spool_path)
{
    char size[16];
    shell_format_byte_size(size, sizeof(size), omitted_bytes);
    char marker[64];
    snprintf(marker, sizeof(marker), "... [output truncated: omitted %s; full output: ", size);
    buf_append_str(body, marker);
    append_sanitized_path(body, spool_path);
    buf_append_str(body, "] ...\n");
}

/* Head/tail cap over the undelivered range [from, to), reusing the sync shell slicers: keep a
 * small leading slice (the continuation point, often the first error) and spend most of the
 * budget on the trailing results, with the gap marker naming the log. */
static void append_capped_range(struct task *t, size_t from, size_t to, struct buf *body)
{
    size_t range = to - from;
    size_t cap = output_cap_bytes();
    size_t head_cap = cap / OUTPUT_CAP_HEAD_DIVISOR;
    size_t head_lines_cap = OUTPUT_CAP_LINES / OUTPUT_CAP_HEAD_DIVISOR;

    struct buf tail;
    buf_init(&tail);
    size_t tail_bytes = 0, tail_lines = 0;
    if (shell_read_tail_slice(t->spool_fd, (off_t)from, range, cap - head_cap,
                              OUTPUT_CAP_LINES - head_lines_cap, &tail, &tail_bytes,
                              &tail_lines) != 0) {
        buf_free(&tail);
        buf_append_str(body, "[output unavailable: log read failed]");
        return;
    }
    off_t tail_offset = (off_t)(to - tail_bytes);

    struct buf head;
    buf_init(&head);
    size_t head_bytes = 0, head_lines = 0;
    shell_read_head_slice(t->spool_fd, (off_t)from, head_cap, head_lines_cap, tail_offset, &head,
                          &head_bytes, &head_lines);

    size_t gap_bytes = (size_t)(tail_offset - (off_t)from) - head_bytes;
    if (head_lines > 0 && gap_bytes > 0) {
        shell_output_append_sanitized(body, head.data, head.len);
        append_gap_marker(body, gap_bytes, t->spool_path);
        shell_output_append_sanitized(body, tail.data ? tail.data : "", tail.len);
    } else {
        /* No usable head: the tail reclaims the full budget. A short range comes back whole
         * here and earns no marker. */
        if (tail_bytes < range) {
            buf_reset(&tail);
            tail_bytes = 0;
            tail_lines = 0;
            shell_read_tail_slice(t->spool_fd, (off_t)from, range, cap, OUTPUT_CAP_LINES, &tail,
                                  &tail_bytes, &tail_lines);
        }
        if (tail_bytes < range)
            append_gap_marker(body, range - tail_bytes, t->spool_path);
        shell_output_append_sanitized(body, tail.data ? tail.data : "", tail.len);
    }
    buf_free(&head);
    buf_free(&tail);
}

/* Collect the output produced since the last delivery and advance the cursor. `body` receives
 * spooled bytes a live display already streamed; `marker` receives the note for withheld
 * content (binary, spool failure, overflow), which the stream never carries and must reach the
 * display even after streamed output. The log path is advertised only in the markers, matching
 * the sync shell convention. Returns nonzero when either buffer was filled. */
static int collect_new_output(struct task *t, struct buf *body, struct buf *marker)
{
    if (t->child) {
        if (!t->answer)
            return 0;
        size_t len = strlen(t->answer);
        size_t cap = output_cap_bytes();
        shell_output_append_sanitized(body, t->answer, len < cap ? len : cap);
        if (len > cap)
            buf_append_str(marker, "\n[subagent answer truncated]");
        free(t->answer);
        t->answer = NULL;
        t->delivered_bytes = t->total_bytes;
        return 1;
    }
    struct task_shared_snapshot snap;
    task_snapshot(t, &snap);
    size_t from = t->delivered_bytes;

    /* The suppression markers repeat only when bytes actually arrived since the last delivery;
     * a wait that saw nothing new must say so, not re-report the same marker. */
    if (snap.binary) {
        if (snap.total_bytes <= from)
            return 0;
        t->delivered_bytes = snap.total_bytes;
        char head[96];
        snprintf(head, sizeof(head),
                 "[binary output suppressed: %zu bytes total; log: ", snap.total_bytes);
        buf_append_str(marker, head);
        append_sanitized_path(marker, t->spool_path);
        buf_append_str(marker, "]");
        return 1;
    }
    if (t->spool_fd < 0 || snap.spool_write_failed) {
        if (snap.total_bytes <= from)
            return 0;
        t->delivered_bytes = snap.total_bytes;
        buf_append_str(marker, "[output unavailable: spool write failed]");
        return 1;
    }
    /* Bytes past spooled_bytes are discarded only once overflow is set; otherwise they are
     * still in flight to the spool and must stay undelivered for the next collection. */
    size_t settled = snap.overflow ? snap.total_bytes : snap.spooled_bytes;
    if (settled <= from)
        return 0;
    t->delivered_bytes = settled;

    if (from < snap.spooled_bytes)
        append_capped_range(t, from, snap.spooled_bytes, body);
    if (snap.overflow && snap.total_bytes > snap.spooled_bytes) {
        char head[96];
        snprintf(head, sizeof(head),
                 "\n[output limit reached: %zu further bytes discarded, task stopped; log: ",
                 snap.total_bytes - snap.spooled_bytes);
        buf_append_str(marker, head);
        append_sanitized_path(marker, t->spool_path);
        buf_append_str(marker, "]");
    }
    return 1;
}

static void append_status_note(struct buf *out, struct task *t)
{
    buf_append_str(out, t->child ? "[subagent sessionID=" : "[task ");
    buf_append_str(out, t->id);
    buf_append_str(out, " ");
    append_status_phrase(out, t);
    struct buf body, marker;
    buf_init(&body);
    buf_init(&marker);
    if (collect_new_output(t, &body, &marker)) {
        buf_append_str(out, "]\n");
        if (body.len)
            buf_append(out, body.data, body.len);
        if (marker.len)
            buf_append(out, marker.data, marker.len);
    } else {
        buf_append_str(out, t->total_bytes ? "; no new output]" : "; no output]");
    }
    buf_free(&marker);
    buf_free(&body);
    t->notified = 1;
    task_release(t);
}

char *task_preview(const char *id)
{
    struct task *t = task_find(id);
    if (!t || t->child || t->collected)
        return NULL;
    struct task_shared_snapshot snap;
    task_snapshot(t, &snap);
    if (snap.binary)
        return xstrdup("[binary output suppressed]");
    if (!snap.spooled_bytes)
        return xstrdup("[no output yet]");
    struct buf body;
    buf_init(&body);
    append_capped_range(t, 0, snap.spooled_bytes, &body);
    char *text = ctrl_strip_dup(body.data ? body.data : "");
    buf_free(&body);
    return text;
}

char *task_report_output(const char *id, char **marker_out)
{
    *marker_out = NULL;
    struct task *t = task_find(id);
    if (!t)
        return NULL;
    task_poll(t, 1);
    struct buf body;
    buf_init(&body);
    struct buf marker;
    buf_init(&marker);
    collect_new_output(t, &body, &marker);
    if (marker.len > 0)
        *marker_out = buf_steal(&marker);
    else
        buf_free(&marker);
    return buf_steal(&body);
}

/* Resolve requested ids into `targets`, skipping unknown ids and duplicates. With no ids,
 * every live task is a target. Returns the target count. */
static size_t resolve_targets(const char *const *ids, size_t n_ids, struct task ***targets_out)
{
    size_t count = 0;
    struct task **targets;
    if (n_ids == 0) {
        for (struct task *t = tasks; t; t = t->next)
            if (!t->collected)
                count++;
        targets = xmalloc(count * sizeof(*targets));
        count = 0;
        for (struct task *t = tasks; t; t = t->next)
            if (!t->collected)
                targets[count++] = t;
    } else {
        targets = xmalloc(n_ids * sizeof(*targets));
        for (size_t i = 0; i < n_ids; i++) {
            struct task *t = ids[i] ? task_find(ids[i]) : NULL;
            if (!t)
                continue;
            int duplicate = 0;
            for (size_t j = 0; j < count; j++)
                if (targets[j] == t)
                    duplicate = 1;
            if (!duplicate)
                targets[count++] = t;
        }
    }
    *targets_out = targets;
    return count;
}

static void sleep_poll_interval(void)
{
    sleep_ms(TASK_POLL_INTERVAL_MS);
}

/* SIGTERM with the shell grace window armed (task_poll escalates to SIGKILL at the deadline),
 * or SIGKILL outright when the grace is zero. */
static void signal_task_stop(struct task *t, int64_t now)
{
    t->stopped = 1;
    if (t->child) {
        subagent_stop(t->pid);
        t->kill_deadline_ms = deadline_after(now, WORKER_STOP_MS);
        return;
    }
    long grace_ms = shell_stop_grace_ms();
    if (grace_ms > 0) {
        shell_stop_tree(t->pid, SHELL_GRACEFUL);
        t->kill_deadline_ms = deadline_after(now, grace_ms);
    } else {
        shell_stop_tree(t->pid, SHELL_FORCE);
    }
}

/* Forward the not-yet-displayed spooled bytes to the live display, exactly like a foreground
 * shell stream; the renderer applies its own elision. */
static void stream_new_spool(struct task *t, const struct task_shared_snapshot *snap,
                             tool_display_fn display, void *display_data, size_t *cursor,
                             int *displayed_body)
{
    if (!display || t->child || snap->binary || t->spool_fd < 0)
        return;
    char chunk[8192];
    while (*cursor < snap->spooled_bytes) {
        size_t want = snap->spooled_bytes - *cursor;
        ssize_t bytes_read =
            pread(t->spool_fd, chunk, want < sizeof(chunk) ? want : sizeof(chunk), (off_t)*cursor);
        if (bytes_read < 0 && errno == EINTR)
            continue;
        if (bytes_read <= 0)
            break;
        display(chunk, (size_t)bytes_read, display_data);
        *displayed_body = 1;
        *cursor += (size_t)bytes_read;
    }
}

enum wait_stop {
    WAIT_TARGET_DONE,
    WAIT_OTHER_DONE,
    WAIT_TIMED_OUT,
    WAIT_INTERRUPTED,
    WAIT_BACKGROUNDED,
};

char *task_wait_stream(const char *id, long timeout_ms, int kill_on_timeout,
                       tool_display_fn display, void *display_data)
{
    task_poll_all();
    struct task *t = id && *id ? task_find(id) : NULL;
    if (!t) {
        char *clean = utf8_sanitize(id ? id : "(none)", strlen(id ? id : "(none)"));
        char *flat = flatten_for_display(clean);
        free(clean);
        char *head = truncate_for_display(flat, TASK_COMMAND_HEAD_CELLS);
        free(flat);
        char *error = xasprintf("no such task: %s", head);
        free(head);
        return error;
    }

    int64_t deadline = deadline_after(monotonic_ms(), timeout_ms);
    int kill_sent = 0;
    size_t display_cursor = t->delivered_bytes;
    int displayed_body = 0;
    enum wait_stop stop = WAIT_TARGET_DONE;
    inbox_allow_background(1);
    for (;;) {
        /* Poll everything: foreign completions end the wait so their notes ride this same
         * round trip instead of aging until the timeout. */
        task_poll_all();
        struct task_shared_snapshot snap;
        task_snapshot(t, &snap);
        stream_new_spool(t, &snap, display, display_data, &display_cursor, &displayed_body);
        if (t->done)
            break;
        /* The deadline outranks foreign completions: a kill request must fire even when a
         * pending completion could otherwise end the wait first. */
        int64_t now = monotonic_ms();
        if (now >= deadline) {
            if (kill_on_timeout && !kill_sent) {
                signal_task_stop(t, now);
                kill_sent = 1;
                /* Extend the wait so the escalation and exit are observed here, not by a
                 * registry call minutes later. */
                deadline = deadline_after(t->kill_deadline_ms ? t->kill_deadline_ms : now,
                                          TASK_KILL_MARGIN_MS);
                continue;
            }
            stop = WAIT_TIMED_OUT;
            break;
        }
        int other_finished = 0;
        for (struct task *other = tasks; other; other = other->next)
            if (other != t && other->done && !other->notified)
                other_finished = 1;
        /* A signalled kill commits this wait to observing the exit. */
        if (other_finished && !kill_sent) {
            stop = WAIT_OTHER_DONE;
            break;
        }
        if (interrupt_abort_requested()) {
            stop = WAIT_INTERRUPTED;
            break;
        }
        if (!kill_sent && inbox_take_background()) {
            stop = WAIT_BACKGROUNDED;
            break;
        }
        sleep_poll_interval();
    }
    inbox_allow_background(0);

    /* Bytes spooled between the loop's last snapshot and the stop still belong on screen. */
    struct task_shared_snapshot final_snap;
    task_snapshot(t, &final_snap);
    stream_new_spool(t, &final_snap, display, display_data, &display_cursor, &displayed_body);

    struct buf out;
    buf_init(&out);
    struct buf body;
    buf_init(&body);
    struct buf marker;
    buf_init(&marker);
    int has_body = collect_new_output(t, &body, &marker);
    if (has_body) {
        if (body.len > 0)
            buf_append(&out, body.data, body.len);
        if (marker.len > 0)
            buf_append(&out, marker.data, marker.len);
        if (out.len == 0 || out.data[out.len - 1] != '\n')
            buf_append_str(&out, "\n");
        /* The body was already shown if anything streamed live; the marker never streams, so
         * it must reach the display either way. */
        if (display && !displayed_body && body.len > 0) {
            display(body.data, body.len, display_data);
            displayed_body = 1;
        }
        if (display && marker.len > 0) {
            if (displayed_body && marker.data[0] != '\n')
                display("\n", 1, display_data);
            display(marker.data, marker.len, display_data);
            displayed_body = 1;
        }
    }
    buf_free(&marker);
    buf_free(&body);

    struct buf footer;
    buf_init(&footer);
    buf_append_str(&footer, "[");
    buf_append_str(&footer, t->id);
    buf_append_str(&footer, " ");
    append_status_phrase(&footer, t);
    if (kill_on_timeout && stop == WAIT_OTHER_DONE)
        buf_append_str(&footer, "; not killed");
    if (!has_body)
        buf_append_str(&footer,
                       t->done && final_snap.total_bytes == 0 ? "; no output" : "; no new output");
    if (stop == WAIT_TIMED_OUT)
        buf_append_str(&footer,
                       kill_sent ? " — did not exit after forced stop" : " — wait timed out");
    else if (stop == WAIT_INTERRUPTED)
        buf_append_str(&footer, " — wait interrupted");
    else if (stop == WAIT_BACKGROUNDED)
        buf_append_str(&footer, " — user moved wait to background");
    else if (stop == WAIT_OTHER_DONE)
        buf_append_str(&footer, " — another task finished");
    buf_append_str(&footer, "]");

    /* The renderer shows only displayed bytes once a stream begins, so the footer must reach
     * the display too (mirrors the sync shell suffix). */
    if (display) {
        if (displayed_body)
            display("\n", 1, display_data);
        display(footer.data, footer.len, display_data);
    }
    buf_append(&out, footer.data, footer.len);
    buf_free(&footer);

    if (t->done) {
        t->notified = 1;
        task_release(t);
    }
    return buf_steal(&out);
}

/* SIGTERM (grace permitting), then wait for the batch to exit, escalating to SIGKILL through
 * task_poll when the grace deadline lapses. Returns the number of tasks signalled. */
static size_t stop_targets(struct task **targets, size_t n_targets)
{
    int64_t now = monotonic_ms();
    size_t signalled = 0;
    for (size_t i = 0; i < n_targets; i++) {
        struct task *t = targets[i];
        if (t->done)
            continue;
        signal_task_stop(t, now);
        signalled++;
    }

    long grace_ms = shell_stop_grace_ms();
    int64_t deadline = deadline_after(deadline_after(now, grace_ms), TASK_KILL_MARGIN_MS);
    while (signalled > 0 && monotonic_ms() < deadline) {
        size_t still_running = 0;
        for (size_t i = 0; i < n_targets; i++) {
            task_poll(targets[i], 0);
            if (!targets[i]->done)
                still_running++;
        }
        if (still_running == 0)
            break;
        sleep_poll_interval();
    }
    return signalled;
}

size_t task_stop(const char *const *ids, size_t n_ids)
{
    task_poll_all();
    struct task **targets = NULL;
    size_t n_targets = resolve_targets(ids, n_ids, &targets);
    size_t stopped = stop_targets(targets, n_targets);
    free(targets);
    return stopped;
}

int task_has_pending(void)
{
    if (deferred_notes.len)
        return 1;
    for (struct task *t = tasks; t; t = t->next)
        if (!t->notified)
            return 1;
    return 0;
}

int task_notes_ready(void)
{
    if (deferred_notes.len)
        return 1;
    task_poll_all();
    for (struct task *t = tasks; t; t = t->next)
        if (t->done && !t->notified)
            return 1;
    return 0;
}

char *task_collect_notes(void)
{
    task_poll_all();
    struct buf out = deferred_notes;
    buf_init(&deferred_notes);
    for (struct task *t = tasks; t; t = t->next) {
        if (t->notified || !t->done)
            continue;
        if (out.len > 0)
            buf_append_str(&out, "\n");
        append_status_note(&out, t);
    }
    if (out.len == 0)
        return NULL;
    char *clean = ctrl_strip_dup(out.data);
    buf_free(&out);
    return clean;
}

size_t task_list(struct task_info **rows_out)
{
    task_poll_all();
    size_t count = 0;
    for (struct task *t = tasks; t; t = t->next)
        if (!t->collected)
            count++;
    struct task_info *rows = xcalloc(count ? count : 1, sizeof(*rows));
    size_t i = 0;
    for (struct task *t = tasks; t; t = t->next) {
        if (t->collected)
            continue;
        struct task_shared_snapshot snap;
        task_snapshot(t, &snap);
        rows[i].id = t->id;
        rows[i].command = t->command;
        rows[i].spool_path = snap.spool_write_failed ? NULL : t->spool_path;
        rows[i].running = !t->done;
        rows[i].subagent = t->child != NULL;
        rows[i].exit_code = t->done && WIFEXITED(t->wait_status) ? WEXITSTATUS(t->wait_status) : 0;
        rows[i].term_signal = t->done && WIFSIGNALED(t->wait_status) ? WTERMSIG(t->wait_status) : 0;
        rows[i].elapsed_ms = (t->done ? t->finished_ms : monotonic_ms()) - t->started_ms;
        rows[i].total_bytes = snap.total_bytes;
        i++;
    }
    *rows_out = rows;
    return count;
}

char *task_exit_note(void)
{
    struct buf out;
    buf_init(&out);
    for (struct task *t = tasks; t; t = t->next) {
        if (t->collected)
            continue;
        task_poll(t, 0);
        if (out.len > 0)
            buf_append_str(&out, "\n");
        buf_append_str(&out, "[task ");
        buf_append_str(&out, t->id);
        buf_append_str(&out, " ");
        if (!t->done) {
            buf_append_str(&out, "killed at exit]");
            continue;
        }
        append_status_phrase(&out, t);
        struct task_shared_snapshot snap;
        task_snapshot(t, &snap);
        size_t pending = snap.total_bytes - t->delivered_bytes;
        if (pending > 0) {
            char size[16];
            shell_format_byte_size(size, sizeof(size), pending);
            char clause[48];
            snprintf(clause, sizeof(clause), "; %s output discarded", size);
            buf_append_str(&out, clause);
        }
        buf_append_str(&out, "]");
    }
    if (out.len == 0) {
        buf_free(&out);
        return NULL;
    }
    return buf_steal(&out);
}

size_t task_running_count(void)
{
    task_poll_all();
    return task_outstanding_count();
}

size_t task_outstanding_count(void)
{
    size_t count = 0;
    for (struct task *t = tasks; t; t = t->next)
        if (!t->done)
            count++;
    return count;
}

void task_registry_shutdown(void)
{
    buf_free(&deferred_notes);
    /* Kill every tree before stopping any drainer, so each pipe closes and its drainer ends at EOF
     * rather than at its next poll timeout. Nothing is reaped yet, so signaling stays safe. */
    int64_t deadline = deadline_after(monotonic_ms(), WORKER_STOP_MS);
    for (struct task *t = tasks; t; t = t->next) {
        if (t->done)
            continue;
        if (t->child)
            subagent_stop(t->pid);
        else
            shell_stop_tree(t->pid, SHELL_FORCE);
    }
    while (tasks) {
        struct task *t = tasks;
        tasks = t->next;
        /* Stop the drainer — the only other thread that may signal — before the reap makes
         * signaling this pid unsafe. */
        if (t->drainer) {
            bg_job_cancel(t->drainer);
            bg_job_join(t->drainer);
            t->drainer = NULL;
        }
        if (!t->done) {
            while (t->child && !t->exit_seen && monotonic_ms() < deadline) {
                if (shell_process_exit_seen(t->pid, &t->exit_seen) < 0 || t->exit_seen)
                    break;
                sleep_poll_interval();
            }
            shell_stop_tree(t->pid, SHELL_FORCE);
            t->wait_status = shell_reap(t->pid);
            t->done = 1;
        }
        task_free(t);
    }
    /* Ids read as conversation-scoped, so a conversation started after a shutdown counts from
     * t1 again. */
    next_task_number = 1;
}
