/* SPDX-License-Identifier: MIT */
#ifndef HAX_PRINTF_FORMAT_H
#define HAX_PRINTF_FORMAT_H

/* The MinGW ANSI stdio wrappers accept C99 formats (%zu in particular), while
 * GCC's default Windows printf checker targets the older Microsoft CRT. */
#ifdef __MINGW32__
#include <stdio.h>
#define HAX_PRINTF __MINGW_PRINTF_FORMAT
#else
#define HAX_PRINTF printf
#endif

#endif /* HAX_PRINTF_FORMAT_H */
