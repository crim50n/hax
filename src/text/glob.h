/* SPDX-License-Identifier: MIT */
#ifndef HAX_TEXT_GLOB_H
#define HAX_TEXT_GLOB_H

/* Match a complete UTF-8 identifier, including slashes. Supports *, ?, backslash quoting,
 * bracket sets, codepoint ranges and ASCII character classes. */
int glob_match(const char *pattern, const char *text);

#endif /* HAX_TEXT_GLOB_H */
