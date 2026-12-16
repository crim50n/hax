/* SPDX-License-Identifier: MIT */
#include "tools/shell.h"

#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "config.h"
#include "diag.h"
#include "xalloc.h"
#include "system/fs.h"

char *shell_resolve(void)
{
    const char *configured_shell = config_str(SHELL_PATH_KEY);
    if (configured_shell && *configured_shell) {
        char *shell_path = fs_which(configured_shell);
        if (shell_path)
            return shell_path;
        static int warned;
        if (!warned) {
            warned = 1;
            hax_warn(SHELL_PATH_KEY ": '%s' not found or not executable; using default",
                     configured_shell);
        }
    }

#ifdef _WIN32
    char system_dir[MAX_PATH];
    UINT len = GetSystemDirectoryA(system_dir, sizeof(system_dir));
    if (!len || len >= sizeof(system_dir))
        return xstrdup("powershell.exe");
    return xasprintf("%s\\WindowsPowerShell\\v1.0\\powershell.exe", system_dir);
#else
    char *shell_path = fs_which("bash");
    if (shell_path)
        return shell_path;
    if (access("/bin/bash", X_OK) == 0)
        return xstrdup("/bin/bash");
    return xstrdup("/bin/sh");
#endif
}
