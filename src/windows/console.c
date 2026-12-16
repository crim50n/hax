/* SPDX-License-Identifier: MIT */
#include <stdatomic.h>
#include <windows.h>

#include "system/bg_job.h"
#include "terminal/focus.h"
#include "terminal/inbox.h"
#include "terminal/interrupt.h"
#include "terminal/raw.h"
#include "terminal/width.h"
#include "text/utf8.h"

static DWORD original_input;
static DWORD original_output;
static DWORD original_error;
static UINT original_cp;
static int interactive;
static atomic_int requests;
static void (*fatal_hook)(void);
static struct bg_job *watcher;
static struct inbox *active_inbox;
static struct {
    char bytes[16];
    size_t pos, len;
    WORD repeats;
    WCHAR high;
} pending;

static void restore_console(void)
{
    if (interactive)
        SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), original_input);
    if (original_output)
        SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), original_output);
    if (original_error)
        SetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), original_error);
    if (original_cp)
        SetConsoleOutputCP(original_cp);
}

void win_console_init(void)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    interactive = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &original_input) &&
                  GetConsoleMode(out, &original_output);
    if (GetConsoleMode(out, &original_output))
        SetConsoleMode(out, original_output | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    if (GetConsoleMode(err, &original_error))
        SetConsoleMode(err, original_error | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    if (original_output || original_error) {
        original_cp = GetConsoleOutputCP();
        SetConsoleOutputCP(CP_UTF8);
    }
    atexit(restore_console);
}

void terminal_size(int *columns, int *rows)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    *columns = *rows = 0;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
        *columns = info.srWindow.Right - info.srWindow.Left + 1;
        *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
}

int win_cell_width(unsigned int cp)
{
    if (cp < 32 || (cp >= 0x7f && cp < 0xa0))
        return -1;
    if (cp < 0x300)
        return 1;
    if (cp > 0xffff)
        return (cp >= 0x1f300 && cp <= 0x1faff) || (cp >= 0x20000 && cp < 0x40000) ? 2 : 1;
    WCHAR ch = (WCHAR)cp;
    WORD type = 0;
    GetStringTypeW(CT_CTYPE3, &ch, 1, &type);
    if ((type & C3_NONSPACING) || (cp >= 0xfe00 && cp <= 0xfe0f))
        return 0;
    return type & (C3_FULLWIDTH | C3_IDEOGRAPH) ? 2 : 1;
}

int raw_enable(struct raw_mode *saved)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(in, &saved->mode))
        return -1;
    DWORD mode = saved->mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT |
                                 ENABLE_VIRTUAL_TERMINAL_INPUT);
    return SetConsoleMode(in, mode) ? 0 : -1;
}

void raw_restore(const struct raw_mode *saved)
{
    SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), saved->mode);
}

static const char *key_sequence(const KEY_EVENT_RECORD *key)
{
    int ctrl = key->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
    switch (key->wVirtualKeyCode) {
    case VK_UP:
        return "\033[A";
    case VK_DOWN:
        return "\033[B";
    case VK_RIGHT:
        return ctrl ? "\033[1;5C" : "\033[C";
    case VK_LEFT:
        return ctrl ? "\033[1;5D" : "\033[D";
    case VK_HOME:
        return "\033[H";
    case VK_END:
        return "\033[F";
    case VK_DELETE:
        return "\033[3~";
    case VK_PRIOR:
        return "\033[5~";
    case VK_NEXT:
        return "\033[6~";
    case VK_RETURN:
        return key->dwControlKeyState & SHIFT_PRESSED ? "\n" : "\r";
    default:
        return NULL;
    }
}

int raw_read(unsigned char *out, int timeout_ms)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    ULONGLONG start = GetTickCount64();
    while (pending.pos == pending.len) {
        if (pending.len && pending.repeats) {
            pending.repeats--;
            pending.pos = 0;
            break;
        }
        DWORD wait = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
        if (wait != INFINITE) {
            ULONGLONG elapsed = GetTickCount64() - start;
            wait = elapsed >= wait ? 0 : wait - (DWORD)elapsed;
        }
        DWORD ready = WaitForSingleObject(in, wait);
        if (ready != WAIT_OBJECT_0)
            return ready == WAIT_TIMEOUT ? 0 : -1;
        INPUT_RECORD event;
        DWORD count;
        if (!ReadConsoleInputW(in, &event, 1, &count))
            return -1;
        if (event.EventType == FOCUS_EVENT)
            focus_record(event.Event.FocusEvent.bSetFocus ? FOCUS_IN : FOCUS_OUT);
        const KEY_EVENT_RECORD *key = &event.Event.KeyEvent;
        if (event.EventType != KEY_EVENT || !key->bKeyDown)
            continue;
        pending.pos = pending.len = 0;
        pending.repeats = key->wRepeatCount ? key->wRepeatCount - 1 : 0;
        const char *sequence = key_sequence(key);
        if (sequence) {
            pending.high = 0;
            pending.len = strlen(sequence);
            memcpy(pending.bytes, sequence, pending.len);
            continue;
        }
        uint32_t cp = key->uChar.UnicodeChar;
        if (!cp)
            continue;
        if (IS_HIGH_SURROGATE(cp)) {
            pending.high = (WCHAR)cp;
            continue;
        }
        if (pending.high && IS_LOW_SURROGATE(cp))
            cp = 0x10000 + ((pending.high - 0xd800) << 10) + cp - 0xdc00;
        pending.high = 0;
        if (key->dwControlKeyState & LEFT_ALT_PRESSED)
            pending.bytes[pending.len++] = '\033';
        pending.len += utf8_encode_codepoint(cp, pending.bytes + pending.len);
    }
    *out = (unsigned char)pending.bytes[pending.pos++];
    return 1;
}

static BOOL WINAPI control_event(DWORD event)
{
    if ((event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) && atomic_exchange(&requests, 2) < 2)
        return TRUE;
    if (fatal_hook)
        fatal_hook();
    restore_console();
    return FALSE;
}

void interrupt_install_fatal_signal_handlers(void)
{
    static int installed;
    if (!installed)
        installed = SetConsoleCtrlHandler(control_event, TRUE);
}

void interrupt_init(void)
{
    interrupt_install_fatal_signal_handlers();
}

void interrupt_install_request_signal_handlers(void)
{
    interrupt_install_fatal_signal_handlers();
}

void interrupt_set_fatal_signal_hook(void (*hook)(void))
{
    fatal_hook = hook;
}

void interrupt_set_stop_hooks(void (*stopping)(void), void (*resumed)(void))
{
    (void)stopping;
    (void)resumed;
}

/* Console input events already distinguish Esc from arrow keys, so there is no
 * ambiguity window or timeout classifier while a provider is streaming. */
static void watch_escape(struct bg_job *job, void *arg)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (!bg_job_cancel_requested(job)) {
        if (arg) {
            unsigned char key;
            int ready = raw_read(&key, 15);
            if (ready < 0)
                return;
            if (ready) {
                enum inbox_signal signal =
                    key == 0x1b && pending.len == 1 ? inbox_escape(arg) : inbox_read_key(arg, key);
                if (signal == INBOX_PAUSE)
                    atomic_fetch_add(&requests, 1);
                if (signal == INBOX_ABORT)
                    atomic_store(&requests, 2);
            }
            continue;
        }
        if (WaitForSingleObject(in, 15) != WAIT_OBJECT_0)
            continue;
        INPUT_RECORD event;
        DWORD count;
        if (!ReadConsoleInputW(in, &event, 1, &count))
            break;
        if (event.EventType == FOCUS_EVENT)
            focus_record(event.Event.FocusEvent.bSetFocus ? FOCUS_IN : FOCUS_OUT);
        if (event.EventType != KEY_EVENT || !event.Event.KeyEvent.bKeyDown)
            continue;
        if (event.Event.KeyEvent.wVirtualKeyCode == VK_ESCAPE)
            atomic_fetch_add(&requests, 1);
        if (event.Event.KeyEvent.uChar.UnicodeChar == 3)
            atomic_store(&requests, 2);
    }
}

static struct raw_mode saved_mode;

void interrupt_arm(void)
{
    interrupt_arm_prompt(NULL);
}

void interrupt_arm_prompt(struct inbox *box)
{
    if (!interactive || watcher || raw_enable(&saved_mode) < 0)
        return;
    watcher = bg_job_spawn(watch_escape, box);
    if (!watcher)
        raw_restore(&saved_mode);
    else
        active_inbox = box;
}

void interrupt_disarm(void)
{
    if (!watcher)
        return;
    bg_job_cancel(watcher);
    bg_job_join(watcher);
    watcher = NULL;
    if (!active_inbox) {
        memset(&pending, 0, sizeof(pending));
        FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));
    }
    active_inbox = NULL;
    raw_restore(&saved_mode);
}

int interrupt_pause_requested(void)
{
    return atomic_load(&requests) > 0;
}

int interrupt_abort_requested(void)
{
    return atomic_load(&requests) >= 2;
}

void interrupt_clear_requests(void)
{
    atomic_store(&requests, 0);
}

void interrupt_resolve_pending_escape(void)
{
    /* No pending byte sequences for KEY_EVENT input. */
}
