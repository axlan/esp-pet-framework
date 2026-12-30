#include "check.h"
#include "log_tags.h"
#include <string.h>

static const char *at;
static char tag[LOG_TAG_ROOM];
static int next(void) { return log_tags_next(&at, tag); }
static int is(const char *want, int level) { return next() == level && !strcmp(tag, want); }

static void reads_entries(void)
{
    at = "*=info,wifi=debug, my app=verbose ,a=none,b=error,c=warn";
    CHECK(is("*", 3) && is("wifi", 4) && is("my app", 5) && is("a", 0) && is("b", 1) && is("c", 2));
    CHECK(next() == LOG_TAGS_END && next() == LOG_TAGS_END);
    at = "";
    CHECK(next() == LOG_TAGS_END);
    at = " , ,";
    CHECK(next() == LOG_TAGS_END);
}

static void goes_on_after_mistakes(void)
{
    at = "wifi,x=,=info,y=inf,z=infos,q=Info,a=b=info,0123456789012345678901234567890123=info,ok=info";
    for (int i = 0; i < 8; i++) CHECK(next() == LOG_TAGS_WRONG && strlen(tag) < LOG_TAG_ROOM);
    CHECK(is("ok", 3) && next() == LOG_TAGS_END);
    at = "0123456789012345678901234567890=info";  // the longest that fits
    CHECK(next() == 3 && strlen(tag) == LOG_TAG_ROOM - 1);
}

static void finds_a_tag(void)
{
    CHECK(log_tags_find("a=info,b=warn,a=debug,b=x", "a") == 4);
    CHECK(log_tags_find("a=info,b=warn,a=debug,b=x", "b") == 2);
    CHECK(log_tags_find("ab=info", "a") == LOG_TAGS_END && log_tags_find("", "*") == LOG_TAGS_END);
}

static void levels(void)
{
    CHECK(log_line_level("E (%lu) %s: x") == 1);
    CHECK(log_line_level("\033[0;33mW (12) wifi: x") == 2);
    CHECK(log_line_level("V (1) a: b") == 5);
    CHECK(!log_line_level("Error (1)") && !log_line_level("") && !log_line_level("\033[0") && !log_line_level("I "));
}

int main(void)
{
    RUN(reads_entries);
    RUN(goes_on_after_mistakes);
    RUN(finds_a_tag);
    RUN(levels);
    return 0;
}
