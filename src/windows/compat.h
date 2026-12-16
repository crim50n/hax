/* SPDX-License-Identifier: MIT */
#ifndef HAX_WINDOWS_COMPAT_H
#define HAX_WINDOWS_COMPAT_H

/* MinGW-w64 CRT extensions used by the shared sources. Keep windows.h and its macros
 * out of translation units that don't call Win32. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define O_CLOEXEC  _O_NOINHERIT
#define O_NONBLOCK 0
#define fsync      _commit
#define lstat      stat
#define strtok_r   strtok_s
#define getcwd     win_getcwd
#define rename     win_replace

char *win_getcwd(char *buf, int size);
int win_portable_init(void);
/* Absolute Data directory, or NULL for a normal installation. Fixed before config loads. */
const char *win_portable_dir(void);
int win_replace(const char *source, const char *destination);
int win_replace_project(const char *source, const char *destination, int existed);
int win_same_file(int left_fd, int right_fd);
int win_mkstemp(char *path, int private_file);
int win_lock(int fd);
int win_touch(const char *path);
long win_mtime_nsec(const char *path);
int win_prepare_session_parent(const char *path);
void win_console_init(void);
int win_clipboard_helper(const char *arg);
int win_cell_width(unsigned int codepoint);
char *mkdtemp(char *path);
ssize_t getline(char **line, size_t *capacity, FILE *file);
ssize_t pread(int fd, void *data, size_t len, off_t offset);

#endif /* HAX_WINDOWS_COMPAT_H */
