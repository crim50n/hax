/* SPDX-License-Identifier: MIT */
#ifndef HAX_TERMINAL_INBOX_H
#define HAX_TERMINAL_INBOX_H

#include <stddef.h>

struct buf;
struct inbox;
struct input;

/* The interrupt watcher edits the draft, the footer previews it and only the foreground
 * takes messages. Stop both readers before freeing the inbox. */
struct inbox *inbox_new(int (*is_command)(const char *line));
void inbox_free(struct inbox *box);

/* A request belongs only to the currently blocking tool. */
void inbox_allow_background(int enabled);
int inbox_take_background(void);

/* Move an unfinished idle prompt into the live editor before arming the watcher. */
void inbox_resume_draft(struct inbox *box, const struct input *input);

enum inbox_signal {
    INBOX_NONE,
    INBOX_PAUSE,
    INBOX_ABORT,
};

/* Called by the owner of stdin. Reads the rest of an escape sequence or paste, if any. */
enum inbox_signal inbox_read_key(struct inbox *box, unsigned char key);
/* Native key events can identify a bare Escape without looking ahead. */
enum inbox_signal inbox_escape(struct inbox *box);

/* Append single-line, terminal-safe previews. Empty buffers need no footer row. */
void inbox_preview(struct inbox *box, int columns, struct buf *pending, struct buf *draft);

/* Return an owned message or NULL. Steering takes priority; allow queued prompts only
 * after a completed user turn. */
char *inbox_take(struct inbox *box, int allow_queued);

/* After disarming, hand unfinished text back to the editor. On an interrupted run pending
 * messages go to in-memory recall instead of executing. Returns their count. */
size_t inbox_restore(struct inbox *box, struct input *input);

#endif /* HAX_TERMINAL_INBOX_H */
