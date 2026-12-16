/* SPDX-License-Identifier: MIT */
#ifndef HAX_TOOLS_SHELL_OUTPUT_H
#define HAX_TOOLS_SHELL_OUTPUT_H

#include <stddef.h>
#include <sys/types.h>

struct buf;

#define SHELL_OUTPUT_DRAIN_LIMIT (16L * 1024 * 1024)

enum shell_stop_reason {
    SHELL_STOP_NONE,
    SHELL_STOP_TIMEOUT,
    SHELL_STOP_INTERRUPT,
    SHELL_STOP_ORPHANED, /* shell exited; orphans held the pipe past the deadline and were killed */
};

struct shell_output;

struct shell_output *shell_output_create(size_t memory_cap);
void shell_output_append(struct shell_output *output, const char *data, size_t len);
size_t shell_output_size(const struct shell_output *output);

/* Detach the accumulated bytes as an open tracked temp file positioned at EOF, forcing an early
 * spill when output still fits in memory. On success the caller owns the fd and *path_out and the
 * output must not be used except for shell_output_destroy. Returns -1 with *path_out NULL when the
 * spill file cannot be created or written. */
int shell_output_detach_file(struct shell_output *output, char **path_out);

/* Undo a successful detach, returning the fd and allocated path to the output so it can keep
 * accumulating and finish normally. */
void shell_output_reattach_file(struct shell_output *output, int fd, char *path);

/* Return an owned sanitized result, including truncation and status markers. */
char *shell_output_finish(struct shell_output *output, int binary, enum shell_stop_reason reason,
                          long timeout_ms, int wait_status);

/* Return an owned status suffix for output already sent to the live display. */
char *shell_output_format_suffix(size_t total_bytes, int binary, int body_present,
                                 enum shell_stop_reason reason, long timeout_ms, int wait_status);

/* Compact human size: "12B", "1.2K", "40K", "1.5M". */
void shell_format_byte_size(char *buf, size_t buf_size, size_t bytes);

/* Shared output-shaping policy and helpers, used for both synchronous results and background
 * task deliveries so every truncated body follows one dialect. */

/* Append data with per-line width caps and UTF-8 sanitization applied. */
void shell_output_append_sanitized(struct buf *out, const char *data, size_t len);

/* Read a line-aligned head of the byte range starting at range_start, never reaching
 * limit_off. A long first line yields no head. Reads with pread; the fd offset is untouched.
 * Returns -1 on read failure. */
int shell_read_head_slice(int fd, off_t range_start, size_t cap_bytes, size_t cap_lines,
                          off_t limit_off, struct buf *out, size_t *kept_bytes_out,
                          size_t *kept_lines_out);

/* Read a line-aligned tail of the byte range [range_start, range_start + range_bytes),
 * retaining raw bytes when alignment would empty a long line. Reads with pread; the fd offset
 * is untouched. Returns -1 on read failure. */
int shell_read_tail_slice(int fd, off_t range_start, size_t range_bytes, size_t cap_bytes,
                          size_t cap_lines, struct buf *out, size_t *kept_bytes_out,
                          size_t *kept_lines_out);

void shell_output_destroy(struct shell_output *output);

#endif /* HAX_TOOLS_SHELL_OUTPUT_H */
