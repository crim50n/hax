/* SPDX-License-Identifier: MIT */
#include "harness.h"
#include "text/glob.h"

int main(void)
{
    EXPECT(glob_match("model-[12]*", "model-1-large"));
    EXPECT(!glob_match("model-[12]*", "model-3"));
    EXPECT(glob_match("*/[a-c][!0-9]?", "vendor/alias/bx中"));
    EXPECT(!glob_match("[!0-9]*", "2x"));
    EXPECT(glob_match("[[:digit:]a]x", "4x"));
    EXPECT(glob_match("a\\*\\?\\[", "a*?["));
    EXPECT(glob_match("[]-]", "]"));
    EXPECT(glob_match("[ab", "[ab"));
    EXPECT(glob_match("**a*b", "aaab"));
    EXPECT(!glob_match("**a*b", "aaabc"));
    EXPECT(glob_match("**", ""));
    EXPECT(!glob_match("?", ""));
    T_REPORT();
}
