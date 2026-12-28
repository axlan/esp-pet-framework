#include "check.h"
#include "text_ring.h"
#include <pthread.h>
#include <string.h>

#define N 64
static union { text_ring_t r; char room[sizeof(text_ring_t) + N]; } u;
static char out[N];
static uint32_t pos, lost;

static void start(uint32_t at)
{
    memset(&u, 0, sizeof(u));
    u.r.begun = u.r.done = pos = at;
}
static void put(const char *s) { text_ring_put(&u.r, N, s, strlen(s)); }
static bool reads(const char *want)
{
    size_t n = text_ring_read(&u.r, N, &pos, out, &lost);
    return n == strlen(want) && !memcmp(out, want, n);
}

static void reads_what_is_new(void)
{
    start(0);
    CHECK(reads("") && !lost);
    put("one\n");
    CHECK(reads("one\n") && !lost);
    CHECK(reads(""));
    put("two\n");
    put("three\n");
    CHECK(reads("two\nthree\n") && !lost);
}

static void skips_to_a_whole_line_when_text_is_gone(void)
{
    for (uint32_t base = 0; base < 2; base++) {
        start(base ? 0xFFFFFFF0u : 0);  // the counter wraps in the middle
        for (int i = 0; i < 8; i++) put("0123456789\n");  // 88 bytes; the last 64 hold 5 lines and a part
        CHECK(reads("0123456789\n0123456789\n0123456789\n0123456789\n0123456789\n"));
        CHECK(lost == 33 && pos == u.r.done);
    }
    start(0);  // exactly full loses nothing
    for (int i = 0; i < 8; i++) put("1234567\n");
    text_ring_read(&u.r, N, &pos, out, &lost);
    CHECK(!lost);
}

static void a_write_under_way_is_not_read(void)
{
    start(0);
    for (int i = 0; i < 8; i++) put("1234567\n");
    memcpy(u.r.text, "XXXXXXXXXX", 10);  // the next line is being copied over the first two
    u.r.begun += 10;
    CHECK(reads("1234567\n1234567\n1234567\n1234567\n1234567\n1234567\n"));
    CHECK(lost == 16);
}

static volatile bool stop;
static void *writer(void *arg)
{
    char line[24];
    for (unsigned i = 0; !stop; i++) {
        int n = snprintf(line, sizeof(line), "%u:%u\n", i, i * 7);
        text_ring_put(&u.r, N, line, n);
        for (volatile int k = 0; k < 40; k++) {}
    }
    return arg;
}
static __attribute__((no_sanitize("thread"))) void lines_are_whole_while_writing(void)
{
    start(0);
    pthread_t t;
    pthread_create(&t, NULL, writer, NULL);
    unsigned last = 0, seen = 0;
    while (seen < 200000) {
        size_t n = text_ring_read(&u.r, N, &pos, out, &lost);
        for (size_t i = 0; i < n;) {
            unsigned a, b;
            char *nl = memchr(out + i, '\n', n - i);
            CHECK(nl);
            *nl = 0;
            CHECK(sscanf(out + i, "%u:%u", &a, &b) == 2 && b == a * 7);
            CHECK(!seen || a > last);
            last = a;
            seen++;
            i = nl + 1 - out;
        }
    }
    stop = true;
    pthread_join(t, NULL);
}

static void levels_and_colors(void)
{
    CHECK(log_line_level("E (%lu) %s: x") == 1);
    CHECK(log_line_level("\033[0;33mW (12) wifi: x") == 2);
    CHECK(log_line_level("V (1) a: b") == 5);
    CHECK(!log_line_level("Error (1)") && !log_line_level("") && !log_line_level("\033[0") && !log_line_level("I "));
    char s[] = "\033[0;32mI (1) a: b\033[0m\n", cut[] = "abc\033[0;3", plain[] = "a\033b";
    CHECK(log_strip_color(s) == 11 && !strcmp(s, "I (1) a: b\n"));
    CHECK(log_strip_color(cut) == 3 && log_strip_color(plain) == 3);
}

int main(void)
{
    RUN(reads_what_is_new);
    RUN(skips_to_a_whole_line_when_text_is_gone);
    RUN(a_write_under_way_is_not_read);
    RUN(lines_are_whole_while_writing);
    RUN(levels_and_colors);
    return 0;
}
