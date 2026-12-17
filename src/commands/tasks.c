/* SPDX-License-Identifier: MIT */
#include "commands/tasks.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "xalloc.h"
#include "render/spinner.h"
#include "terminal/ansi.h"
#include "terminal/picker.h"
#include "terminal/ui.h"
#include "terminal/width.h"
#include "text/completion.h"
#include "text/display_safe.h"
#include "text/fmt.h"
#include "text/width.h"
#include "tools/subagent.h"
#include "tools/task_registry.h"

static void kill_tasks(const char *arguments)
{
    const char **ids = NULL;
    size_t id_count = 0;
    size_t id_capacity = 0;
    char *words = xstrdup(arguments);
    int all = 0;
    for (char *word = strtok(words, " \t"); word; word = strtok(NULL, " \t")) {
        if (strcmp(word, "all") == 0) {
            all = 1;
            continue;
        }
        if (id_count == id_capacity) {
            id_capacity = id_capacity ? id_capacity * 2 : 4;
            ids = xrealloc(ids, id_capacity * sizeof(*ids));
        }
        ids[id_count++] = word;
    }
    if (!all && id_count == 0) {
        ui_error("usage: /tasks kill <id>... | kill all");
    } else {
        size_t stopped = task_stop(all ? NULL : ids, all ? 0 : id_count);
        printf("  stopped %zu task%s\n", stopped, stopped == 1 ? "" : "s");
    }
    free(ids);
    free(words);
}

/* Return the arguments after a leading "kill" word, or NULL when `arguments` start otherwise. */
static const char *kill_arguments(const char *arguments)
{
    if (strncmp(arguments, "kill", 4) != 0 ||
        (arguments[4] != '\0' && arguments[4] != ' ' && arguments[4] != '\t'))
        return NULL;
    return arguments + 4;
}

static int names_word(const char *words, const char *word)
{
    size_t word_len = strlen(word);
    for (const char *cursor = words; *cursor;) {
        while (isspace((unsigned char)*cursor))
            cursor++;
        const char *end = cursor;
        while (*end && !isspace((unsigned char)*end))
            end++;
        if ((size_t)(end - cursor) == word_len && strncmp(cursor, word, word_len) == 0)
            return 1;
        cursor = end;
    }
    return 0;
}

void tasks_choices(const char *preceding, struct completion *choices)
{
    if (config_bool("no_tasks"))
        return;
    if (!*preceding) {
        completion_add(choices, "kill");
        completion_add(choices, "open");
        if (!config_bool("no_subagents"))
            completion_add(choices, "send");
        return;
    }
    if (!strcmp(preceding, "send")) {
        struct task_info *tasks = NULL;
        size_t count = task_list(&tasks);
        for (size_t i = 0; i < count; i++)
            if (tasks[i].subagent && tasks[i].running)
                completion_add(choices, tasks[i].id);
        free(tasks);
        return;
    }
    const char *named = kill_arguments(preceding);
    if (!named || names_word(named, "all"))
        return;
    if (!*named)
        completion_add(choices, "all");

    struct task_info *tasks = NULL;
    size_t task_count = task_list(&tasks);
    for (size_t i = 0; i < task_count; i++) {
        if (tasks[i].running && !names_word(named, tasks[i].id))
            completion_add(choices, tasks[i].id);
    }
    free(tasks);
}

struct task_picker {
    struct task_info *tasks;
    size_t count;
    char (*details)[64];
};

static int refresh_tasks(void *user)
{
    struct task_picker *picker = user;
    /* The picker owns input: no tasks can be added or collected while it is open. */
    struct task_info *tasks = NULL;
    if (task_list(&tasks) != picker->count) {
        free(tasks);
        picker->count = 0;
        return -1;
    }
    free(picker->tasks);
    picker->tasks = tasks;
    int interval = -1;
    const char *glyph = spinner_glyph_now();
    for (size_t i = 0; i < picker->count; i++) {
        const struct task_info *task = &picker->tasks[i];
        char elapsed[16];
        format_duration(elapsed, sizeof(elapsed), task->elapsed_ms);
        if (task->running)
            interval = SPINNER_FRAME_INTERVAL_MS;
        snprintf(picker->details[i], sizeof(picker->details[i]), "%s %s · %s",
                 task->running ? glyph : "done", task->subagent ? "agent" : "shell", elapsed);
    }
    return interval;
}

char *tasks_open(void)
{
    struct task_picker picker = {0};
    size_t count = task_list(&picker.tasks);
    picker.count = count;
    picker.details = xcalloc(count ? count : 1, sizeof(*picker.details));
    struct picker_item *items = xcalloc(count ? count : 1, sizeof(*items));
    for (size_t i = 0; i < count; i++) {
        char *label = flatten_for_display(picker.tasks[i].command);
        items[i].label = xasprintf("%s  %s", picker.tasks[i].id, label);
        free(label);
        items[i].detail = picker.details[i];
        items[i].description = picker.tasks[i].subagent ? "Enter send follow-up · Ctrl-D stop"
                                                        : "Enter show output · Ctrl-D stop";
    }
    int stop = 0;
    long choice = picker_run(&(struct picker_opts){.title = "Background tasks",
                                                   .items = items,
                                                   .item_count = count,
                                                   .empty_message = "no background tasks",
                                                   .refresh = refresh_tasks,
                                                   .refresh_user = &picker,
                                                   .alternate = &stop});
    char *seed = NULL;
    if (choice >= 0 && (size_t)choice < picker.count) {
        const char *id = picker.tasks[choice].id;
        if (stop) {
            size_t stopped = task_stop(&id, 1);
            printf("  stopped %zu task%s\n", stopped, stopped == 1 ? "" : "s");
        } else if (picker.tasks[choice].subagent)
            seed = xasprintf("/tasks send %s ", id);
        else {
            char *text = task_preview(id);
            if (text)
                puts(text);
            free(text);
        }
    }
    for (size_t i = 0; i < count; i++)
        free((char *)items[i].label);
    free(items);
    free(picker.details);
    free(picker.tasks);
    return seed;
}

static void send_follow_up(const char *argument)
{
    const char *id = argument + strspn(argument, " \t");
    size_t len = strcspn(id, " \t");
    const char *text = id + len;
    text += strspn(text, " \t");
    if (!len || !*text) {
        ui_error("usage: /tasks send <id> <message>");
        return;
    }
    char *name = xstrdup(id);
    name[len] = '\0';
    char *result = subagent_send(name, text);
    if (result[0] == '{')
        ui_note("sent to %s", name);
    else
        ui_error("%s", result);
    free(result);
    free(name);
}

void tasks_command(const char *argument)
{
    if (config_bool("no_tasks")) {
        ui_note("background tasks are disabled (no_tasks)");
        return;
    }
    if (argument && *argument) {
        const char *named = kill_arguments(argument);
        if (named)
            kill_tasks(named);
        else if (!strncmp(argument, "send", 4) &&
                 (!argument[4] || isspace((unsigned char)argument[4])))
            send_follow_up(argument + 4);
        else
            ui_error("usage: /tasks [kill <id>... | kill all | open | send <id> <message>]");
        return;
    }

    struct task_info *tasks = NULL;
    size_t task_count = task_list(&tasks);
    if (task_count == 0) {
        printf("  " ANSI_DIM "no background tasks" ANSI_RESET "\n");
        free(tasks);
        return;
    }

    struct task_status {
        char text[40];
    } *statuses = xmalloc(task_count * sizeof(*statuses));
    int terminal_width = display_width();
    int id_width = 4;
    int status_width = 0;
    for (size_t i = 0; i < task_count; i++) {
        int id_cells = (int)strlen(tasks[i].id);
        if (id_cells > id_width)
            id_width = id_cells;
        char state_label[16];
        char elapsed_label[16];
        if (tasks[i].running)
            snprintf(state_label, sizeof(state_label), "running");
        else if (tasks[i].term_signal)
            snprintf(state_label, sizeof(state_label), "signal %d", tasks[i].term_signal);
        else
            snprintf(state_label, sizeof(state_label), "exit %d", tasks[i].exit_code);
        format_duration(elapsed_label, sizeof(elapsed_label), tasks[i].elapsed_ms);
        snprintf(statuses[i].text, sizeof(statuses[i].text), "%s · %s", state_label, elapsed_label);
        int status_cells = (int)display_cells(statuses[i].text);
        if (status_cells > status_width)
            status_width = status_cells;
    }
    for (size_t i = 0; i < task_count; i++) {
        int status_padding = status_width - (int)display_cells(statuses[i].text);
        int fixed_width = 2 + id_width + 2 + status_width + 2;
        int command_width = terminal_width - fixed_width - 1;
        if (command_width < 8)
            command_width = 8;
        char *flattened = flatten_for_display(tasks[i].command);
        char *command = truncate_for_display(flattened, (size_t)command_width);
        free(flattened);
        printf("  " ANSI_BOLD "%-*s" ANSI_BOLD_OFF "  %s%*s  " ANSI_DIM "%s" ANSI_RESET "\n",
               id_width, tasks[i].id, statuses[i].text, status_padding, "", command);
        free(command);
    }
    free(statuses);
    free(tasks);
}
