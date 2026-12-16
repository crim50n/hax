/* SPDX-License-Identifier: MIT */
#include <io.h>
#include <locale.h>
#include <windows.h>
/* shellapi.h depends on the Win32 types above. */
#include <shellapi.h>

#include "config.h"
#include "xalloc.h"
#include "system/browser.h"
#include "system/fs.h"
#include "system/keepawake.h"
#include "system/locale.h"
#include "system/os.h"
#include "system/path.h"
#include "text/shell_quote.h"

static char *portable_dir;
static char *portable_command;

static void portable_free(void)
{
    free(portable_command);
    free(portable_dir);
}

/* Resolve from the loaded image, never argv[0] or the project directory. Keep HOME and XDG
 * intact for tools such as Git, and use this exact executable for portable subagents. */
int win_portable_init(void)
{
    char exe[32768];
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (!len || len >= sizeof(exe))
        return -1;
    for (char *p = exe; *p; p++)
        if (*p == '\\')
            *p = '/';

    char *quoted = shell_single_quote(exe);
    portable_command = xasprintf("& %s", quoted);
    free(quoted);
    atexit(portable_free);
    if (!path_climb_to_parent(exe))
        return -1;
    portable_dir = path_join(exe, "Data");
    char *settings = path_join(portable_dir, "settings");
    int result = fs_mkdir_p(settings);
    free(settings);
    return result;
}

const char *win_portable_dir(void)
{
    return portable_dir;
}

const char *os_hax_command(void)
{
    return portable_command ? portable_command : "hax";
}

static void default_path(const char *name, const char *fallback)
{
    const char *value = getenv(name);
    if (!value || !*value)
        value = getenv(fallback);
    if (!value || !*value)
        return;
    char *path = xstrdup(value);
    for (char *p = path; *p; p++)
        if (*p == '\\')
            *p = '/';
    _putenv_s(name, path);
    free(path);
}

void locale_init_utf8(void)
{
    setlocale(LC_CTYPE, ".UTF8");
    /* CRT text mode rewrites newlines, treats Ctrl-Z as EOF and corrupts binary files. */
    _set_fmode(_O_BINARY);
    _setmode(STDIN_FILENO, _O_BINARY);
    _setmode(STDOUT_FILENO, _O_BINARY);
    _setmode(STDERR_FILENO, _O_BINARY);
    default_path("HOME", "USERPROFILE");
    default_path("TMPDIR", "TEMP");
    win_console_init();
}

int locale_have_utf8(void)
{
    return 1;
}

char *os_description(void)
{
    return xstrdup("Windows (x64)");
}

void browser_open_url(const char *url)
{
    ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
}

void keepawake_acquire(void)
{
    if (config_bool("keep_awake"))
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
}

void keepawake_release(void)
{
    SetThreadExecutionState(ES_CONTINUOUS);
}
