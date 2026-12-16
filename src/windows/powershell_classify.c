/* SPDX-License-Identifier: MIT */
#include <string.h>

#include "tools/shell_classify.h"

int shell_command_is_exploration(const char *command)
{
    static const char *const readers[] = {
        "Get-ChildItem", "Get-Content",  "Get-Item",  "Get-ItemProperty", "Get-Location",
        "Select-String", "Resolve-Path", "Test-Path", "Get-Command",      "Get-Help",
    };

    /* Only collapse a single, simple read. Expressions, redirections and pipelines
     * can launch other commands or write files, so leave their output visible. */
    command += strspn(command, " \t");
    if (strpbrk(command, "\r\n;|&<>`$(){}"))
        return 0;
    size_t len = strcspn(command, " \t");
    for (size_t i = 0; i < sizeof(readers) / sizeof(*readers); i++)
        if (strlen(readers[i]) == len && _strnicmp(command, readers[i], len) == 0)
            return 1;
    return 0;
}
