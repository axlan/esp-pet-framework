#include "check.h"
#include "log_args.h"
#include <stdbool.h>
#include <string.h>

// Stands for the constants in flash. Every format string is copied here first.
static char flash[256];
static uint8_t out[300];
static size_t room = sizeof(out), len;
static uint8_t want[300];
static size_t want_len;

static void pack(const char *format, ...)
{
    strcpy(flash, format);
    memset(out, 0xEE, sizeof(out));
    va_list args;
    va_start(args, format);
    len = log_args_pack(out, room, flash, flash + sizeof(flash), flash, args);
    va_end(args);
    for (size_t i = len; i < sizeof(out); i++) {
        if (i >= room) CHECK(out[i] == 0xEE);
    }
}

static void begin(void)
{
    uint32_t a = (uintptr_t)flash;
    memcpy(want, &a, want_len = 4);
}
static void raw(const void *p, size_t n) { memcpy(want + want_len, p, n); want_len += n; }
static void i32(uint32_t v) { raw(&v, 4); }
static void i64(uint64_t v) { raw(&v, 8); }
static void f64(double v) { raw(&v, 8); }
static void text(const char *s) { uint8_t n = strlen(s); raw(&n, 1); raw(s, n); }
static bool same(void) { return len == want_len && !memcmp(out, want, len); }

static void numbers(void)
{
    pack("nothing 100%%\n");
    begin();
    CHECK(same());
    pack("%d %5u|%-08x %X %o %i%%%c", -1, 2u, 3, 4, 5, 6, 'c');
    begin();
    i32(-1), i32(2), i32(3), i32(4), i32(5), i32(6), i32('c');
    CHECK(same());
    pack("%hhd %hu %ld %lu %zu %td %lld %llx %jd", 1, 2, 3l, 4ul, (size_t)5, (ptrdiff_t)6, -7ll, 1ull << 40, (intmax_t)9);
    begin();
    i32(1), i32(2), i32(3), i32(4), i32(5), i32(6), i64(-7), i64(1ull << 40), i64(9);
    CHECK(same());
    pack("%f %.2f %+e %G %lf %d", 1.5, 2.5, -3e10, 4.0, 5.0, 6);
    begin();
    f64(1.5), f64(2.5), f64(-3e10), f64(4), f64(5), i32(6);
    CHECK(same());
    pack("%*d %-*.*f %p", 8, 1, 9, 2, 3.5, (void *)0x1234);
    begin();
    i32(8), i32(1), i32(9), i32(2), f64(3.5), i32(0x1234);
    CHECK(same());
}

static void strings(void)
{
    char ram[] = "in RAM";
    pack("I (%lu) %s: %s", 12ul, ram, "");
    begin();
    i32(12), text("in RAM"), text("");
    CHECK(same());
    pack("%s %d", NULL, 1);
    begin();
    text("(null)"), i32(1);
    CHECK(same());
    pack("%s %d", flash + 3, 1);
    begin();
    uint8_t mark = LOG_FLASH;
    raw(&mark, 1), i32((uintptr_t)(flash + 3)), i32(1);
    CHECK(same());
}

static void strings_without_an_end(void)
{
    char *s = malloc(4);  // the sanitizer notices reads behind it
    memcpy(s, "abcd", 4);
    pack("%.*s|%.3s|%.s|%d", 4, s, s, s, 7);
    begin();
    i32(4), text("abcd"), text("abc"), text(""), i32(7);
    CHECK(same());
    free(s);
    pack("%.*s", -1, "all of it");  // a negative precision is none
    begin();
    i32(-1), text("all of it");
    CHECK(same());
}

static void what_does_not_fit_is_missing_at_the_end(void)
{
    uint8_t cut = LOG_CUT;
    room = 14;
    pack("%d %s %d", 1, "0123456789", 2);
    begin();
    i32(1), raw(&cut, 1), raw("01234", 5);
    CHECK(same() && len == room);
    pack("%d %s %d", 1, "01234", 2);  // fits exactly
    begin();
    i32(1), text("01234");
    CHECK(same() && len == room);
    pack("%d %f %d", 1, 2.0, 3);  // 3 would fit, but must not be taken for the 2.0
    begin();
    i32(1);
    CHECK(same());
    pack("%d %d %s %s", 1, 2, flash, "x");  // nor may a string follow a missing one
    begin();
    i32(1), i32(2);
    CHECK(same());
    for (room = 4; room < 60; room++) {
        pack("%d %s %f %s %lld %.3s", 1, "some text", 2.0, flash, 3ll, "more");
        CHECK(len >= 4 && len <= room);
    }
    for (room = 0; room < 4; room++) {
        pack("%d", 1);
        CHECK(len == 0);
    }
    room = sizeof(out);
    char longest[400];
    memset(longest, 'x', sizeof(longest));
    longest[399] = 0;
    pack("%s", longest);
    CHECK(out[4] == LOG_CUT && len == 5 + LOG_CUT - 1);
    longest[LOG_CUT - 1] = 0;
    pack("%s", longest);
    CHECK(out[4] == LOG_CUT - 1 && len == 5 + LOG_CUT - 1);
}

static void rare_formats_are_refused(void)
{
    static const char *const FORMATS[] = {"%", "%5", "%.", "%l", "%n", "%Lf", "%ls", "%lc", "%1$d", "%a", "%'d", "%hf", "%m", "ok %d %y"};
    for (size_t i = 0; i < sizeof(FORMATS) / sizeof(FORMATS[0]); i++) {
        pack(FORMATS[i], 1, 2, 3);
        CHECK(len == 0);
    }
}

static size_t elsewhere(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t n = log_args_pack(out, room, flash, flash + sizeof(flash), format, args);
    va_end(args);
    return n;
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
    RUN(numbers);
    RUN(strings);
    RUN(strings_without_an_end);
    RUN(what_does_not_fit_is_missing_at_the_end);
    RUN(rare_formats_are_refused);
    RUN(levels);
    CHECK(elsewhere("%d", 1) == 0);  // a format string that the ELF file may not have
    return 0;
}
