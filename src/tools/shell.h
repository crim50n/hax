/* SPDX-License-Identifier: MIT */
#ifndef HAX_TOOLS_SHELL_H
#define HAX_TOOLS_SHELL_H

/* Tool calls, prompt examples and settings share the same platform-specific name. */
#ifdef _WIN32
#define SHELL_TOOL_NAME  "powershell"
#define SHELL_ENV_PREFIX "HAX_POWERSHELL_"
#define SHELL_PATH_KEY   "powershell.path"
#else
#define SHELL_TOOL_NAME  "bash"
#define SHELL_ENV_PREFIX "HAX_BASH_"
#define SHELL_PATH_KEY   "bash.shell"
#endif

/* Return the configured executable or the platform default as an allocated path. */
char *shell_resolve(void);

#endif /* HAX_TOOLS_SHELL_H */
