/* SPDX-License-Identifier: MIT */
#include "tools/shell_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "xalloc.h"
#include "text/fmt.h"

static char *selection_env[4];
static size_t selection_count;

struct env_override {
    const char *name;
    const char *assignment;
};

static const struct env_override FIXED_OVERRIDES[] = {
#ifdef _WIN32
    /* No Unix pager or editor helpers are required on the child's PATH. */
    {"PAGER", "PAGER="},
    {"GIT_PAGER", "GIT_PAGER="},
    {"GH_PAGER", "GH_PAGER="},
    {"GIT_EDITOR", "GIT_EDITOR=cmd.exe /d /c exit 1"},
    {"GIT_SEQUENCE_EDITOR", "GIT_SEQUENCE_EDITOR=cmd.exe /d /c exit 1"},
    {"VISUAL", "VISUAL=cmd.exe /d /c exit 1"},
    {"EDITOR", "EDITOR=cmd.exe /d /c exit 1"},
#else
    /* Prevent interactive pagers from opening the controlling terminal. */
    {"PAGER", "PAGER=cat"},
    {"GIT_PAGER", "GIT_PAGER=cat"},
    {"MANPAGER", "MANPAGER=cat"},
    {"SYSTEMD_PAGER", "SYSTEMD_PAGER=cat"},
    {"GH_PAGER", "GH_PAGER=cat"},

    /* Fail closed when a command tries to launch an editor. */
    {"GIT_EDITOR", "GIT_EDITOR=false"},
    {"GIT_SEQUENCE_EDITOR", "GIT_SEQUENCE_EDITOR=false"},
    {"VISUAL", "VISUAL=false"},
    {"EDITOR", "EDITOR=false"},
#endif

    /* Suppress terminal formatting without NO_COLOR/FORCE_COLOR conflicts. */
    {"TERM", "TERM=dumb"},
    {"COLORTERM", "COLORTERM="},

    /* Prompts cannot be answered; agent-aware tools can select unattended behavior. */
    {"GIT_TERMINAL_PROMPT", "GIT_TERMINAL_PROMPT=0"},
    {"AI_AGENT", "AI_AGENT=hax"},

    /* Keep piped output timely and stable instead of buffered or carriage-return redrawn. */
    {"PYTHONUNBUFFERED", "PYTHONUNBUFFERED=1"},
    {"TQDM_DISABLE", "TQDM_DISABLE=1"},

    /* A nested hax would truncate and then share the parent's live logs. */
    {"HAX_TRACE", "HAX_TRACE="},
    {"HAX_TRANSCRIPT", "HAX_TRANSCRIPT="},
};

void shell_env_set_selection(const char *provider, const char *model, const char *effort)
{
    for (size_t i = 0; i < selection_count; i++)
        free(selection_env[i]);
    selection_count = 0;
    if (!provider || !*provider)
        return;
    selection_env[selection_count++] = xasprintf("HAX_PROVIDER=%s", provider);
    selection_env[selection_count++] = xasprintf("HAX_MODEL=%s", model ? model : "");
    selection_env[selection_count++] = xasprintf("HAX_EFFORT=%s", effort ? effort : "");
    selection_env[selection_count++] = xstrdup("HAX_PRESET=");
}

static int entry_has_name(const char *entry, const char *name, size_t name_len)
{
#ifdef _WIN32
    return _strnicmp(entry, name, name_len) == 0 && entry[name_len] == '=';
#else
    return strncmp(entry, name, name_len) == 0 && entry[name_len] == '=';
#endif
}

static int entry_is_overridden(const char *entry, const char *const *dynamic, size_t dynamic_count)
{
    for (size_t i = 0; i < sizeof(FIXED_OVERRIDES) / sizeof(FIXED_OVERRIDES[0]); i++) {
        const char *name = FIXED_OVERRIDES[i].name;
        if (entry_has_name(entry, name, strlen(name)))
            return 1;
    }
    for (size_t i = 0; i < dynamic_count; i++) {
        const char *separator = strchr(dynamic[i], '=');
        size_t name_len = (size_t)(separator - dynamic[i]);
        if (entry_has_name(entry, dynamic[i], name_len))
            return 1;
    }
    return 0;
}

int shell_child_depth(void)
{
    const char *value = getenv("HAX_SUBAGENT_DEPTH");
    int depth = 0;
    if (value && *value && (!parse_int(value, &depth) || depth < 0))
        return HAX_SUBAGENT_MAX_DEPTH;
    return depth >= HAX_SUBAGENT_MAX_DEPTH ? depth : depth + 1;
}

static const char *subagent_depth_assignment(void)
{
    static char assignment[64];

    if (!assignment[0])
        snprintf(assignment, sizeof(assignment), "HAX_SUBAGENT_DEPTH=%d", shell_child_depth());
    return assignment;
}

char **shell_build_child_env(void)
{
#ifndef _WIN32
    extern char **environ;
#endif

    size_t inherited_count = 0;
    while (environ[inherited_count])
        inherited_count++;

    size_t dynamic_count = selection_count;
    const char **dynamic = xmalloc((dynamic_count + 2) * sizeof(*dynamic));
    for (size_t i = 0; i < selection_count; i++)
        dynamic[i] = selection_env[i];
    dynamic[dynamic_count++] = subagent_depth_assignment();
    if (config_bool("no_session"))
        dynamic[dynamic_count++] = "HAX_NO_SESSION=1";

    size_t fixed_count = sizeof(FIXED_OVERRIDES) / sizeof(FIXED_OVERRIDES[0]);
    char **child_env =
        xmalloc((inherited_count + fixed_count + dynamic_count + 1) * sizeof(*child_env));
    size_t child_count = 0;
    for (size_t i = 0; environ[i]; i++) {
        if (!entry_is_overridden(environ[i], dynamic, dynamic_count))
            child_env[child_count++] = environ[i];
    }
    for (size_t i = 0; i < fixed_count; i++)
        child_env[child_count++] = (char *)FIXED_OVERRIDES[i].assignment;
    for (size_t i = 0; i < dynamic_count; i++)
        child_env[child_count++] = (char *)dynamic[i];
    child_env[child_count] = NULL;

    free(dynamic);
    return child_env;
}
