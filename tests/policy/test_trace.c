#include "check.h"
#include "trace_ring.h"
#include <string.h>

#define N 512
static union { trace_ring_t r; char room[sizeof(trace_ring_t) + N]; } u;

// Reads everything from the tail, as the host does. Each record holds its own
// time and a pattern. Returns the number of records.
static int check_all(void)
{
    static uint8_t b[N];
    uint32_t len = u.r.head - u.r.tail;
    CHECK(len <= N);
    trace_ring_copy(&u.r, N, u.r.tail, b, len);
    uint64_t time = u.r.tail_time;
    int count = 0;
    for (uint32_t at = 0; at < len; count++) {
        uint32_t i = at + 2, shift = 0;
        do {
            time += (uint64_t)(b[i] & 0x7F) << shift;
            shift += 7;
        } while (b[i++] & 0x80);
        uint32_t n = at + b[at] - i;
        if (n >= 8) CHECK(!memcmp(b + i, &time, 8));
        for (uint32_t k = 8; k < n; k++) CHECK(b[i + k] == (uint8_t)(b[at + 1] + k));
        at += b[at];
        CHECK(at <= len);
    }
    CHECK(time == u.r.head_time || !count);
    return count;
}

static void put(uint8_t tag, uint64_t time, uint32_t len)
{
    uint8_t p[256];
    memcpy(p, &time, 8);
    for (uint32_t k = 8; k < sizeof(p); k++) p[k] = tag + k;
    trace_ring_put(&u.r, N, tag, time, p, len);
}

static void start(uint32_t at, uint64_t time)
{
    memset(&u, 0, sizeof(u));
    u.r.head = u.r.tail = at;
    u.r.tail_time = u.r.head_time = time;
}

static void records_survive_wrapping(void)
{
    srand(1);
    for (int round = 0; round < 40; round++) {
        uint64_t time = round % 2 ? 0 : 5000000000000ull;
        start(round % 4 < 2 ? 0 : 0xFFFFFE00u, time);
        for (int i = 0; i < 2000; i++) {
            static const uint32_t GAPS[] = {1, 100, 20000, 3000000, 0xFFFFFFFF};
            time += (uint32_t)rand() % GAPS[rand() % 5];
            put(rand(), time, rand() % 4 ? 8 + rand() % 8 : 8 + rand() % 240);
            CHECK(check_all() >= 1);
        }
    }
}

static void keeps_as_much_as_fits(void)
{
    start(0, 0);
    for (int i = 0; i < 1000; i++) trace_ring_put(&u.r, N, 1, i, NULL, 0);
    CHECK(check_all() == N / 3);
}

static void time_never_runs_backwards(void)
{
    start(0, 100);
    trace_ring_put(&u.r, N, 1, 90, NULL, 0);
    CHECK(u.r.head_time == 100 && check_all() == 1);
}

static void damage_does_not_hang(void)
{
    static const uint8_t BYTES[] = {0, 1, 0xFF};
    for (int k = 0; k < 3; k++) {
        start(0, 0);
        for (int i = 0; i < 1000; i++) trace_ring_put(&u.r, N, 1, i, NULL, 0);
        memset(u.r.data, BYTES[k], N);
        put(1, 2000, 8);
        CHECK(u.r.head - u.r.tail <= N);
        if (k == 2) continue;  // sizes that could be real. The times are wrong from here on
        CHECK(check_all() == 1);
        for (int i = 0; i < 1000; i++) put(1, 2000 + i, 8);
        CHECK(check_all() > 1);
    }
}

int main(void)
{
    RUN(records_survive_wrapping);
    RUN(keeps_as_much_as_fits);
    RUN(time_never_runs_backwards);
    RUN(damage_does_not_hang);
    return 0;
}
