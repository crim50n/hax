/* SPDX-License-Identifier: MIT */
#include "tools/subagent.h"

#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_core.h"
#include "config.h"
#include "session.h"
#include "tool.h"
#include "tool_schema.h"
#include "xalloc.h"
#include "system/fd.h"
#include "system/fs.h"
#include "system/tempfiles.h"
#include "tools/shell_env.h"
#include "tools/shell_process.h"
#include "tools/task_registry.h"

struct subagent {
    char *role;
    char *model;
    char *preset;
    char *resume;
    char *path;
    size_t written;
    size_t consumed;
};

/* A private request file avoids both shell quoting and blocking a tool call on a full pipe.
 * The worker has an independent read offset. A partial write is retried at the next seam. */
static size_t input_position;
static json_t *initial_request;

static int read_only_role(const char *role)
{
    return role && (strcmp(role, "explore") == 0 || strcmp(role, "review") == 0);
}

char *subagent_read_prompt(void *user)
{
    (void)user;
    char *line = NULL;
    size_t cap = 0;
    clearerr(stdin);
    long start = ftell(stdin);
    ssize_t n = getline(&line, &cap, stdin);
    if (n <= 0 || line[n - 1] != '\n') {
        if (n > 0)
            fseek(stdin, start, SEEK_SET);
        free(line);
        return NULL;
    }
    json_t *request = json_loadb(line, (size_t)n, 0, NULL);
    free(line);
    const char *text = json_string_value(json_object_get(request, "prompt"));
    char *prompt = text && *text ? xstrdup(text) : NULL;
    if (!input_position) {
        initial_request = json_incref(request);
        const char *role = json_string_value(json_object_get(request, "agent"));
        session_use_worker_storage(read_only_role(role));
    }
    input_position += (size_t)n;
    json_decref(request);
    return prompt;
}

size_t subagent_input_position(void)
{
    return input_position;
}

void subagent_startup_error(const char *message)
{
    json_decref(initial_request);
    initial_request = NULL;
    json_t *result = json_pack("{s:s,s:s,s:I}", "outcome", "error", "error", message, "consumed",
                               (json_int_t)input_position);
    json_dumpf(result, stdout, JSON_COMPACT);
    json_decref(result);
}

int subagent_configure_worker(void)
{
    const char *role = json_string_value(json_object_get(initial_request, "agent"));
    const char *model = json_string_value(json_object_get(initial_request, "model"));
    if (!role) {
        json_decref(initial_request);
        initial_request = NULL;
        return -1;
    }
    if (model && *model)
        config_set_override("model", model);
    config_set_override("no_subagents", "1");
    const char *script = config_str_nonempty("providers.mock.subagent_script");
    if (script)
        config_set_override("providers.mock.script", script);
    if (read_only_role(role)) {
        static const struct tool *const read_only[] = {&TOOL_READ};
        agent_set_tools(read_only, 1);
        config_set_override("no_tasks", "1");
        config_set_override(
            "system_prompt_append",
            !strcmp(role, "review")
                ? "Review the supplied changes. Report findings with file paths."
                : "Explore the project using read. Report evidence with file paths.");
    }
    json_decref(initial_request);
    initial_request = NULL;
    return 0;
}

static void discard_requests(struct subagent *child)
{
    if (child->path && (unlink(child->path) == 0 || errno == ENOENT))
        tempfile_untrack(child->path);
    free(child->path);
    child->path = NULL;
    child->written = child->consumed = 0;
}

void subagent_free(struct subagent *child)
{
    if (!child)
        return;
    discard_requests(child);
    free(child->resume);
    free(child->preset);
    free(child->model);
    free(child->role);
    free(child);
}

static int send_prompt(struct subagent *child, const char *prompt)
{
    int fd = child->path ? open(child->path, O_WRONLY | O_APPEND | O_CLOEXEC)
                         : tempfile_create("requests-", ".jsonl", &child->path);
    if (fd < 0)
        return -1;
    json_t *request =
        json_pack("{s:s,s:s,s:s}", "agent", child->role, "prompt", prompt, "model", child->model);
    char *line = json_dumps(request, JSON_COMPACT);
    json_decref(request);
    int result = -1;
    if (line) {
        size_t len = strlen(line);
        line[len++] = '\n';
        result = fd_write_all(fd, line, len);
        if (!result)
            child->written += len;
        else
            (void)ftruncate(fd, (off_t)child->written);
        free(line);
    }
    close(fd);
    return result;
}

char *subagent_launch(struct subagent *child, pid_t *pid, int *output_fd)
{
    int fd = fs_open_regular(child->path);
    if (fd < 0)
        return xstrdup("cannot open subagent input");
    char *error = lseek(fd, (off_t)child->consumed, SEEK_SET) < 0
                      ? xstrdup("cannot seek subagent input")
                      : subagent_start(fd, child->preset, child->resume, pid, output_fd);
    close(fd);
    return error;
}

/* A prompt may arrive after the child's last steering checkpoint. Only restart after a
 * successful exit, using the exact byte count acknowledged by the previous worker. */
char *subagent_finish(struct subagent *child, int fd, size_t bytes, int *restart)
{
    *restart = 0;
    if (!bytes || lseek(fd, 0, SEEK_SET) < 0)
        return xstrdup("subagent exited without a result");
    json_t *result = json_loadfd(fd, 0, NULL);
    const char *outcome = json_string_value(json_object_get(result, "outcome"));
    const char *text = json_string_value(json_object_get(result, "text"));
    const char *error = json_string_value(json_object_get(result, "error"));
    const char *id = json_string_value(json_object_get(result, "session_id"));
    json_int_t consumed = json_integer_value(json_object_get(result, "consumed"));
    if (id && strlen(id) == 36 && strspn(id, "0123456789abcdef-") == 36 && !child->resume)
        child->resume = xasprintf("--resume=%s", id);
    char *answer;
    if (!outcome || consumed <= 0 || (size_t)consumed > child->written - child->consumed) {
        answer = xstrdup("invalid subagent result");
    } else {
        child->consumed += (size_t)consumed;
        if (strcmp(outcome, "complete") != 0)
            answer = xasprintf("subagent %s: %s", outcome, error ? error : "no final answer");
        else if (child->consumed < child->written && child->resume) {
            *restart = 1;
            answer = NULL;
        } else if (child->consumed < child->written)
            answer =
                xasprintf("%s\n[follow-up not delivered: session unavailable]", text ? text : "");
        else
            answer = xstrdup(text ? text : "(no final text)");
    }
    json_decref(result);
    return answer;
}

static const struct tool_def *advertise(void)
{
    return config_bool("no_subagents") || config_bool("no_tasks") ? NULL : &TOOL_SUBAGENT.def;
}

static char *delegate(json_t *args)
{
    if (shell_child_depth() >= HAX_SUBAGENT_MAX_DEPTH)
        return xstrdup("subagent depth limit reached; run the task directly");
    const char *prompt = json_string_value(json_object_get(args, "prompt"));
    const char *role = json_string_value(json_object_get(args, "agent"));
    const char *title = json_string_value(json_object_get(args, "description"));
    const char *model = json_string_value(json_object_get(args, "model"));
    const char *id = json_string_value(json_object_get(args, "sessionID"));
    if (!prompt || !*prompt)
        return xstrdup("missing 'prompt'");
    if (json_object_get(args, "agent") && !role && !json_is_null(json_object_get(args, "agent")))
        return xstrdup("'agent' must be a string");
    if (json_object_get(args, "model") && !model && !json_is_null(json_object_get(args, "model")))
        return xstrdup("'model' must be a string");
    if (!model)
        model = "";
    if (json_object_get(args, "sessionID") && !id &&
        !json_is_null(json_object_get(args, "sessionID")))
        return xstrdup("'sessionID' must be a string");
    int running = 0;
    struct subagent *child = NULL;
    if (id && *id) {
        child = task_subagent(id, &running);
        if (!child)
            return xstrdup("unknown subagent sessionID in this conversation");
        if ((role && *role && strcmp(role, child->role) != 0) ||
            (*model && strcmp(model, child->model) != 0))
            return xstrdup("cannot change agent or model on a follow-up");
        if (!running && !child->resume)
            return xstrdup("subagent session was not recorded; start a new one");
        if (!running)
            discard_requests(child);
    } else {
        id = NULL;
        if (!role || !*role)
            role = "general";
        const char *preset = NULL;
        if (strncmp(role, "preset:", 7) == 0)
            preset = role + 7;
        else if (strcmp(role, "general") != 0 && !read_only_role(role))
            preset = role;
        if (preset && (!config_preset_name_valid(preset) || !config_preset_provider(preset)))
            return xstrdup("unknown subagent role or preset");
        child = xcalloc(1, sizeof(*child));
        child->role = xstrdup(role);
        child->model = xstrdup(model);
        if (preset)
            child->preset = xasprintf("--preset=%s", preset);
    }
    char *error = NULL;
    if (!running && task_running_count() >= (size_t)config_int("task.max_running"))
        error = xstrdup("too many running tasks");
    else if (send_prompt(child, prompt) < 0)
        error = xstrdup("cannot write subagent request");
    else if (!running) {
        char *label = xasprintf("subagent %s: %s", child->role, title && *title ? title : prompt);
        error = task_start_subagent(child, label, &id);
        free(label);
    }
    if (error) {
        if (!id)
            subagent_free(child);
        return error;
    }
    return xasprintf("{\"sessionID\":\"%s\",\"status\":\"running\"}", id);
}

static char *run_subagent(const char *args_json, struct tool_run_ctx *ctx)
{
    (void)ctx;
    if (!advertise())
        return xstrdup("subagents are disabled");
    json_t *args = json_loads(args_json ? args_json : "{}", 0, NULL);
    char *result = json_is_object(args) ? delegate(args) : xstrdup("invalid subagent arguments");
    json_decref(args);
    return result;
}

char *subagent_send(const char *id, const char *prompt)
{
    if (!advertise() || !id || !*id)
        return xstrdup("no subagent selected");
    json_t *args = json_pack("{s:s,s:s}", "sessionID", id, "prompt", prompt);
    char *result = delegate(args);
    json_decref(args);
    return result;
}

static const struct tool_param PARAMS[] = {
    {.name = "agent",
     .type = "string",
     .description = "general, explore, review or preset:<name>."},
    {.name = "description", .type = "string", .description = "Short label shown in /tasks."},
    {.name = "prompt",
     .type = "string",
     .required = 1,
     .description = "Task and relevant context."},
    {.name = "sessionID",
     .type = "string",
     .description = "Continue this child, even while running."},
    {.name = "model",
     .type = "string",
     .description = "Optional model ID on the selected provider."},
};

const struct tool TOOL_SUBAGENT = {
    .def = {.name = "subagent",
            .description = "Delegate only when requested. Starts a fresh background session and "
                           "returns its sessionID immediately. Results arrive automatically. "
                           "Use the same sessionID for follow-ups. Do not poll.",
            .params = PARAMS,
            .n_params = sizeof(PARAMS) / sizeof(PARAMS[0])},
    .run = run_subagent,
    .advertise = advertise,
    .display = {.arg_name = "description"},
};
