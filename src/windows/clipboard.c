/* SPDX-License-Identifier: MIT */
#include "terminal/clipboard.h"

#include <io.h>
#include <limits.h>
#include <windows.h>

#include "xalloc.h"
#include "system/clock.h"
#include "system/fd.h"
#include "system/spawn.h"

int clipboard_copy(const char *text, size_t text_len, const char **error)
{
    int count = text_len > INT_MAX ? 0
                                   : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text,
                                                         (int)text_len, NULL, 0);
    if (!count && text_len)
        goto failed;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, ((size_t)count + 1) * sizeof(WCHAR));
    WCHAR *wide = data ? GlobalLock(data) : NULL;
    if (wide) {
        MultiByteToWideChar(CP_UTF8, 0, text, (int)text_len, wide, count);
        wide[count] = 0;
        GlobalUnlock(data);
        if (OpenClipboard(GetConsoleWindow())) {
            int ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
            CloseClipboard();
            if (ok)
                return 0;
        }
    }
    if (data)
        GlobalFree(data);
failed:
    if (error)
        *error = "could not set the Windows clipboard";
    return -1;
}

static char *paste(UINT format, size_t *len)
{
    *len = 0;
    if (!format || !OpenClipboard(NULL))
        return NULL;
    char *result = NULL;
    HANDLE data = GetClipboardData(format);
    const void *value = data ? GlobalLock(data) : NULL;
    if (value) {
        size_t size = GlobalSize(data);
        if (format == CF_UNICODETEXT) {
            size_t units = size / sizeof(WCHAR);
            size_t limit = CLIPBOARD_TEXT_MAX_BYTES + 1;
            size_t count = wcsnlen(value, units < limit ? units : limit);
            int n = count == units || count >= limit
                        ? 0
                        : WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, (int)count,
                                              NULL, 0, NULL, NULL);
            if (n > 0 && (size_t)n <= CLIPBOARD_TEXT_MAX_BYTES) {
                result = xmalloc(n + 1);
                WideCharToMultiByte(CP_UTF8, 0, value, (int)count, result, n, NULL, NULL);
                result[n] = '\0';
                *len = n;
            }
        } else if (size && size <= CLIPBOARD_IMAGE_MAX_BYTES) {
            result = xmalloc(size);
            memcpy(result, value, size);
            *len = size;
        }
        GlobalUnlock(data);
    }
    CloseClipboard();
    return result;
}

#define PASTE_IMAGE "--internal-clipboard-image"
#define PASTE_TEXT  "--internal-clipboard-text"

/* Delayed rendering lets the clipboard owner block GetClipboardData. Isolate that call
 * in a killable child so a stalled owner cannot hold the editor in raw mode. */
int win_clipboard_helper(const char *arg)
{
    UINT format;
    if (strcmp(arg, PASTE_IMAGE) == 0)
        format = RegisterClipboardFormatW(L"PNG");
    else if (strcmp(arg, PASTE_TEXT) == 0)
        format = CF_UNICODETEXT;
    else
        return -1;
    if (_setmode(STDOUT_FILENO, _O_BINARY) < 0)
        return 1;
    size_t len;
    char *data = paste(format, &len);
    int ok = data && fd_write_all(STDOUT_FILENO, data, len) == 0;
    free(data);
    return ok ? 0 : 1;
}

static char *capture(const char *arg, size_t cap, size_t *len, int64_t deadline_ms)
{
    *len = 0;
    char exe[32768];
    DWORD size = GetModuleFileNameA(NULL, exe, sizeof(exe));
    int64_t remaining = deadline_ms - monotonic_ms();
    if (!size || size >= sizeof(exe) || remaining <= 0)
        return NULL;
    const char *argv[] = {exe, arg, NULL};
    return spawn_capture_stdout(argv, cap, remaining > INT_MAX ? INT_MAX : (int)remaining, len);
}

char *clipboard_paste_image(size_t *len, int64_t deadline_ms)
{
    return capture(PASTE_IMAGE, CLIPBOARD_IMAGE_MAX_BYTES, len, deadline_ms);
}

char *clipboard_paste_text(size_t *len, int64_t deadline_ms)
{
    return capture(PASTE_TEXT, CLIPBOARD_TEXT_MAX_BYTES, len, deadline_ms);
}
