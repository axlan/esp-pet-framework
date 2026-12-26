#include "check.h"
#include "json_depth.h"
#include <string.h>

static bool ok(const char *s, int max) { return json_depth_ok(s, strlen(s), max); }

static void counts_nesting(void)
{
    CHECK(ok("", 0));
    CHECK(ok("5", 0));
    CHECK(ok("{\"a\":[1,{}]}", 3));
    CHECK(!ok("{\"a\":[1,{}]}", 2));
    CHECK(ok("[[],[],[],[]]", 2));  // width is not depth
    CHECK(!ok("[[[[", 3));          // unfinished input still recurses
}

static void ignores_brackets_in_strings(void)
{
    CHECK(ok("{\"a\":\"[[[[{{{{\"}", 1));
    CHECK(ok("{\"a\":\"\\\"[[[[\"}", 1));    // escaped quote
    CHECK(!ok("{\"a\":\"\\\\\",\"b\":[]}", 1));  // escaped backslash, then a real end
    CHECK(ok("\"\\", 0));                    // cut inside an escape
}

int main(void)
{
    RUN(counts_nesting);
    RUN(ignores_brackets_in_strings);
    return 0;
}
