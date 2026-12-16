/* SPDX-License-Identifier: MIT */
#include "text/shell_quote.h"

#include "buf.h"

char *shell_single_quote(const char *str)
{
    struct buf quoted;
    buf_init(&quoted);
    buf_append(&quoted, "'", 1);
    for (; str && *str; str++) {
#ifdef _WIN32
        /* PowerShell also recognizes typographic single quotes as delimiters. */
        if (*str == '\'' || (*str == (char)0xe2 && str[1] == (char)0x80 &&
                             (unsigned char)str[2] >= 0x98 && (unsigned char)str[2] <= 0x9b))
            buf_append(&quoted, "'", 1);
        buf_append(&quoted, str, 1);
#else
        if (*str == '\'')
            buf_append_str(&quoted, "'\\''");
        else
            buf_append(&quoted, str, 1);
#endif
    }
    buf_append(&quoted, "'", 1);
    return buf_steal(&quoted);
}
