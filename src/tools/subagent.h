/* SPDX-License-Identifier: MIT */
#ifndef HAX_TOOLS_SUBAGENT_H
#define HAX_TOOLS_SUBAGENT_H

#include <stddef.h>
#include <sys/types.h>

struct subagent;

/* A worker reads only complete requests from its private, append-only stdin file. */
char *subagent_read_prompt(void *user);
size_t subagent_input_position(void);
int subagent_configure_worker(void);
void subagent_startup_error(const char *message);

/* The registry owns the child after adoption and keeps its resume handle after collection. */
void subagent_free(struct subagent *child);
/* Return a tool-style acknowledgement or recoverable error for an existing child. */
char *subagent_send(const char *id, const char *prompt);
char *subagent_launch(struct subagent *child, pid_t *pid, int *output_fd);
char *subagent_finish(struct subagent *child, int fd, size_t bytes, int *restart);

#endif /* HAX_TOOLS_SUBAGENT_H */
