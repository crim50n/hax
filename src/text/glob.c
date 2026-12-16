/* SPDX-License-Identifier: MIT */
#include "text/glob.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "text/utf8.h"

static uint32_t next_char(const char **cursor)
{
    const char *p = *cursor;
    size_t len = utf8_sequence_length((unsigned char)*p);
    uint32_t cp;
    if (!utf8_decode_codepoint(p, len, &cp)) {
        len = 1;
        cp = (unsigned char)*p;
    }
    *cursor += len;
    return cp;
}

static int named_class(const char **pattern, uint32_t cp)
{
    static const struct {
        const char *name;
        int (*test)(int);
    } classes[] = {
        {"alnum", isalnum}, {"alpha", isalpha}, {"blank", isblank}, {"cntrl", iscntrl},
        {"digit", isdigit}, {"graph", isgraph}, {"lower", islower}, {"print", isprint},
        {"punct", ispunct}, {"space", isspace}, {"upper", isupper}, {"xdigit", isxdigit},
    };
    const char *name = *pattern + 2;
    for (size_t i = 0; i < sizeof(classes) / sizeof(*classes); i++) {
        size_t n = strlen(classes[i].name);
        if (strncmp(name, classes[i].name, n) == 0 && strncmp(name + n, ":]", 2) == 0) {
            *pattern = name + n + 2;
            return cp < 128 && classes[i].test((int)cp);
        }
    }
    return -1;
}

static uint32_t set_char(const char **p)
{
    if (**p == '\\' && (*p)[1])
        (*p)++;
    return next_char(p);
}

static int match_set(const char **pattern, uint32_t cp)
{
    const char *p = *pattern + 1;
    int negate = *p == '!' || *p == '^';
    p += negate;
    const char *first = p;
    int hit = 0;
    while (*p) {
        if (*p == ']' && p != first) {
            *pattern = p + 1;
            return hit != negate;
        }
        if (p[0] == '[' && p[1] == ':') {
            int matched = named_class(&p, cp);
            if (matched < 0)
                return 0;
            hit |= matched;
            continue;
        }
        uint32_t lo = set_char(&p);
        uint32_t hi = lo;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            hi = set_char(&p);
        }
        if (lo <= cp && cp <= hi)
            hit = 1;
    }
    /* An unclosed bracket is a literal. */
    (*pattern)++;
    return cp == '[';
}

static int match_one(const char **pattern, uint32_t cp)
{
    if (!**pattern)
        return 0;
    if (**pattern == '[')
        return match_set(pattern, cp);
    if (**pattern == '?') {
        (*pattern)++;
        return 1;
    }
    if (**pattern == '\\' && !(*pattern)[1])
        return 0;
    return set_char(pattern) == cp;
}

int glob_match(const char *pattern, const char *text)
{
    /* Only the most recent star has to grow when a literal suffix fails to match. */
    const char *star = NULL, *retry = NULL;
    while (*text) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = text;
        } else if (!match_one(&pattern, next_char(&text))) {
            if (!star)
                return 0;
            pattern = star;
            next_char(&retry);
            text = retry;
        }
    }
    while (*pattern == '*')
        pattern++;
    return !*pattern;
}
