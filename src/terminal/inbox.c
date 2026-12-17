/* SPDX-License-Identifier: MIT */
#include "terminal/inbox.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "xalloc.h"
#include "system/clock.h"
#include "terminal/ansi.h"
#include "terminal/focus.h"
#include "terminal/input.h"
#include "terminal/input_core.h"
#include "terminal/raw.h"
#include "text/display_safe.h"
#include "text/utf8.h"
#include "text/utf8_sanitize.h"

struct inbox {
    pthread_mutex_t mutex;
    struct input *editor;
    int (*is_command)(const char *line);
    /* Two FIFO ranges: [0, steering) for this task, [steering, count) for later tasks. */
    char **messages;
    size_t count, capacity, steering;
    int64_t leader_until;
    int browsing;
    size_t selected; /* relative to the queued range */
    int slash_warning;
};

enum background_state {
    BACKGROUND_DISABLED,
    BACKGROUND_ALLOWED,
    BACKGROUND_REQUESTED,
};

static atomic_int background_state;

void inbox_allow_background(int enabled)
{
    atomic_store(&background_state, enabled ? BACKGROUND_ALLOWED : BACKGROUND_DISABLED);
}

int inbox_take_background(void)
{
    int expected = BACKGROUND_REQUESTED;
    return atomic_compare_exchange_strong(&background_state, &expected, BACKGROUND_ALLOWED);
}

void inbox_resume_draft(struct inbox *box, const struct input *input)
{
    input_core_set_buffer(box->editor, input->buf);
    box->editor->cursor = input->cursor;
}

struct inbox *inbox_new(int (*is_command)(const char *line))
{
    struct inbox *box = xcalloc(1, sizeof(*box));
    pthread_mutex_init(&box->mutex, NULL);
    box->editor = input_new();
    box->is_command = is_command;
    return box;
}

void inbox_free(struct inbox *box)
{
    for (size_t i = 0; i < box->count; i++)
        free(box->messages[i]);
    free(box->messages);
    input_free(box->editor);
    pthread_mutex_destroy(&box->mutex);
    free(box);
}

static char *remove_message(struct inbox *box, size_t index)
{
    char *text = box->messages[index];
    box->count--;
    memmove(box->messages + index, box->messages + index + 1,
            (box->count - index) * sizeof(*box->messages));
    if (index < box->steering)
        box->steering--;
    return text;
}

char *inbox_take(struct inbox *box, int allow_queued)
{
    pthread_mutex_lock(&box->mutex);
    char *text = NULL;
    if (box->steering || (allow_queued && box->count))
        text = remove_message(box, 0);
    if (allow_queued) {
        box->browsing = 0;
        box->leader_until = 0;
    }
    pthread_mutex_unlock(&box->mutex);
    return text;
}

size_t inbox_restore(struct inbox *box, struct input *input)
{
    size_t count = box->count;
    while (box->count) {
        char *text = remove_message(box, box->count - 1);
        input_history_add_session(input, text);
        free(text);
    }
    struct input *in = box->editor;
    if (in->len) {
        char *text = utf8_sanitize(in->buf, in->len);
        input_set_preseed(input, text);
        if (in->cursor <= strlen(text))
            input->preseed_cursor = in->cursor;
        free(text);
    }
    input_core_set_buffer(in, "");
    box->browsing = 0;
    box->leader_until = 0;
    box->slash_warning = 0;
    return count;
}

static void insert_message(struct inbox *box, char *text, int queue)
{
    if (box->count == box->capacity) {
        box->capacity = box->capacity ? box->capacity * 2 : 8;
        box->messages = xrealloc(box->messages, box->capacity * sizeof(*box->messages));
    }
    size_t index = queue ? box->count : box->steering++;
    memmove(box->messages + index + 1, box->messages + index,
            (box->count - index) * sizeof(*box->messages));
    box->messages[index] = text;
    box->count++;
}

static void promote(struct inbox *box, size_t index)
{
    char *text = remove_message(box, index);
    insert_message(box, text, 0);
    box->browsing = 0;
}

static void browse(struct inbox *box, unsigned char key, enum input_action action)
{
    size_t index = box->steering + box->selected;
    if (action == INPUT_ACTION_HISTORY_PREV && box->selected)
        box->selected--;
    else if (action == INPUT_ACTION_HISTORY_NEXT && index + 1 < box->count)
        box->selected++;
    else if (key == '\r')
        promote(box, index);
    else if (key == INPUT_KEY_CTRL('D')) {
        free(remove_message(box, index));
        if (box->count == box->steering)
            box->browsing = 0;
        else if (index == box->count)
            box->selected--;
    } else if (key == INPUT_KEY_CTRL('U')) {
        struct input *in = box->editor;
        char *text = remove_message(box, index);
        in->cursor = in->len;
        if (in->len)
            input_core_insert(in, "\n", 1);
        input_core_insert(in, text, strlen(text));
        free(text);
        box->browsing = 0;
    }
}

static void submit(struct inbox *box, int queue)
{
    struct input *in = box->editor;
    if (!input_core_submit_ready(in)) {
        if (!queue && box->count > box->steering)
            promote(box, box->steering);
        return;
    }
    /* Commands can change the session, provider or terminal owner. Never dispatch one
     * from the watcher or accidentally pass it to the model as a steering message. */
    if (box->is_command(in->buf)) {
        box->slash_warning = 1;
        return;
    }
    char *text = utf8_sanitize(in->buf, in->len);
    insert_message(box, text, queue);
    input_history_add_session(in, text);
    in->hist_pos = in->hist_n;
    input_core_set_buffer(in, "");
}

enum inbox_signal inbox_escape(struct inbox *box)
{
    pthread_mutex_lock(&box->mutex);
    int dismiss = box->browsing || box->leader_until > monotonic_ms();
    box->browsing = 0;
    box->leader_until = 0;
    pthread_mutex_unlock(&box->mutex);
    return dismiss ? INBOX_NONE : INBOX_PAUSE;
}

static enum inbox_signal edit(struct inbox *box, unsigned char key, enum input_action action,
                              const char *paste)
{
    struct input *in = box->editor;
    int leader = box->leader_until > monotonic_ms();
    box->leader_until = 0;
    box->slash_warning = 0;
    if (box->browsing) {
        browse(box, key, action);
    } else if (paste) {
        input_core_insert(in, paste, strlen(paste));
    } else if (key == INPUT_KEY_CTRL('X')) {
        box->leader_until = monotonic_ms() + 1500;
    } else if (leader && (key == 'q' || key == 'Q')) {
        box->browsing = box->count > box->steering;
        box->selected = 0;
    } else if ((leader && (key == 'b' || key == 'B')) || (key == INPUT_KEY_CTRL('B') && !in->len)) {
        int expected = BACKGROUND_ALLOWED;
        atomic_compare_exchange_strong(&background_state, &expected, BACKGROUND_REQUESTED);
    } else if (key == '\r') {
        submit(box, leader);
    } else if (key == INPUT_KEY_CTRL('C')) {
        if (!in->len)
            return INBOX_ABORT;
        input_core_set_buffer(in, "");
    } else if (key == INPUT_KEY_CTRL('D')) {
        input_core_delete_fwd(in);
    } else if (!input_edit_key(in, key, action) && key >= 0x20) {
        input_core_insert(in, (const char *)&key, 1);
    }
    return INBOX_NONE;
}

/* The idle editor treats a second Esc as a Meta prefix. During work it means abort. */
static int read_escape(void *user)
{
    int *escapes = user;
    unsigned char byte;
    if (raw_read(&byte, 50) <= 0)
        return -1;
    if (byte == 0x1b && *escapes) {
        *escapes = 2;
        return -1;
    }
    *escapes = 0;
    return byte;
}

enum inbox_signal inbox_read_key(struct inbox *box, unsigned char key)
{
    int escapes = key == 0x1b;
    enum input_action action =
        escapes ? input_core_decode_escape(read_escape, &escapes) : INPUT_ACTION_NONE;
    if (escapes) {
        enum inbox_signal first = inbox_escape(box);
        if (escapes == 1)
            return first;
        return first == INBOX_PAUSE ? INBOX_ABORT : INBOX_PAUSE;
    }
    if (action == INPUT_ACTION_FOCUS_IN || action == INPUT_ACTION_FOCUS_OUT) {
        focus_record(action == INPUT_ACTION_FOCUS_IN ? FOCUS_IN : FOCUS_OUT);
        return INBOX_NONE;
    }
    /* Never hold the display's lock while waiting for terminal input. */
    char *paste = action == INPUT_ACTION_PASTE_BEGIN ? input_read_paste() : NULL;
    pthread_mutex_lock(&box->mutex);
    enum inbox_signal signal = edit(box, key, action, paste);
    pthread_mutex_unlock(&box->mutex);
    free(paste);
    return signal;
}

static void preview_text(struct buf *out, const char *text, size_t len)
{
    while (len) {
        const char *newline = memchr(text, '\n', len);
        size_t n = newline ? (size_t)(newline - text) : len;
        char *safe = sanitize_for_display(text, n);
        buf_append_str(out, safe);
        free(safe);
        if (!newline)
            break;
        buf_append_str(out, "↵");
        text += n + 1;
        len -= n + 1;
    }
}

/* Keep the caret on screen even while editing the tail of a long paste. */
static void preview_editor(const struct input *in, int columns, struct buf *draft)
{
    size_t start = in->cursor;
    int room = columns - 5;
    while (start && room > 0) {
        size_t prev = utf8_prev(in->buf, start);
        size_t len;
        int width = utf8_codepoint_cells(in->buf, in->len, prev, &len);
        room -= width > 0 ? width : 1;
        start = prev;
    }
    buf_append_str(draft, start ? "… " : "❯ ");
    preview_text(draft, in->buf + start, in->cursor - start);
    buf_append_str(draft, ANSI_BOLD "▏" ANSI_RESET);
    size_t tail = in->len - in->cursor;
    size_t limit = (size_t)columns * 4;
    preview_text(draft, in->buf + in->cursor, tail < limit ? tail : limit);
    if (input_core_prompt_width(draft->data) + 35 < columns)
        buf_append_str(draft, ANSI_DIM "  enter steer · ctrl-x enter queue" ANSI_RESET);
}

void inbox_preview(struct inbox *box, int columns, struct buf *pending, struct buf *draft)
{
    pthread_mutex_lock(&box->mutex);
    size_t queued = box->count - box->steering;
    if (box->count) {
        char label[128];
        size_t index = box->browsing ? box->selected : 0;
        if (box->browsing)
            snprintf(label, sizeof(label), "%zu/%zu queued · ", index + 1, queued);
        else if (queued && box->steering)
            snprintf(label, sizeof(label), "%zu steering · %zu queued · ", box->steering, queued);
        else if (queued)
            snprintf(label, sizeof(label), "%zu queued · ", queued);
        else
            snprintf(label, sizeof(label), "%zu steering · ", box->steering);
        buf_append_str(pending, ANSI_DIM);
        buf_append_str(pending, label);
        const char *text = box->messages[queued ? box->steering + index : 0];
        preview_text(pending, text, strnlen(text, (size_t)columns * 4));
        buf_append_str(pending, ANSI_RESET);
    }
    if (box->browsing)
        buf_append_str(draft, "↑/↓ select · enter steer · ctrl-u edit · ctrl-d delete · esc close");
    else if (box->slash_warning)
        buf_append_str(draft, "Slash commands need an idle prompt · esc pause");
    else if (box->leader_until > monotonic_ms())
        buf_append_str(draft, "ctrl-x · enter queue · q manage · b background");
    else if (box->editor->len)
        preview_editor(box->editor, columns, draft);
    else if (queued)
        buf_append_str(draft, ANSI_DIM "enter steer first · ctrl-x q manage" ANSI_RESET);
    else if (atomic_load(&background_state) == BACKGROUND_ALLOWED)
        buf_append_str(draft, ANSI_DIM "ctrl-b background" ANSI_RESET);
    pthread_mutex_unlock(&box->mutex);
}
