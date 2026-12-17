/* SPDX-License-Identifier: MIT */
#ifndef HAX_COMMANDS_TASKS_H
#define HAX_COMMANDS_TASKS_H

struct completion;

/* /tasks: list, stop or steer background work. */
void tasks_command(const char *argument);

/* Pick a task to inspect, stop or steer. Returns an owned editor seed for steering. */
char *tasks_open(void);

/* Complete the next argument after the trimmed earlier words. */
void tasks_choices(const char *preceding, struct completion *choices);

#endif /* HAX_COMMANDS_TASKS_H */
