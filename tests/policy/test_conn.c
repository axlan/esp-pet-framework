#include "check.h"
#include "conn_policy.h"

// Steps every 100 ms until something is to be done, or the pass ends.
static conn_action_t next(conn_t *c, uint32_t *now, bool failed)
{
    while (conn_busy(c)) {
        conn_action_t a = conn_step(c, false, failed, *now);
        *now += 100;
        if (a != CONN_NONE) return a;
    }
    return CONN_NONE;
}

static void tries_each_network_twice(void)
{
    conn_t c;
    uint32_t now = UINT32_MAX - 20000, start = now;  // wraps on the way
    conn_start(&c, 2, false, now);
    for (int i = 0; i < 4; i++) {
        CHECK(next(&c, &now, false) == CONN_JOIN && c.net == i / 2);
        if (i == 0) CHECK(now - start == 100);  // at once
        CHECK(next(&c, &now, false) == CONN_LEAVE);  // timed out
    }
    CHECK(next(&c, &now, false) == CONN_NONE && !conn_busy(&c));
    CHECK(now - start >= 4 * CONN_TIMEOUT_MS + 3 * CONN_GAP_MS);
}

static void a_refusal_moves_on_after_a_gap(void)
{
    conn_t c;
    conn_start(&c, 1, false, 0);
    CHECK(conn_step(&c, false, false, 0) == CONN_JOIN);
    CHECK(conn_step(&c, false, true, 500) == CONN_NONE);  // nothing left to leave
    // The flag stays set until the next join, and must not count twice.
    CHECK(conn_step(&c, false, true, 500 + CONN_GAP_MS - 1) == CONN_NONE);
    CHECK(conn_step(&c, false, true, 500 + CONN_GAP_MS) == CONN_JOIN);
    CHECK(conn_busy(&c));
    CHECK(conn_step(&c, false, true, 3000) == CONN_NONE && !conn_busy(&c));
}

static void waits_after_a_dropped_link(void)
{
    conn_t c;
    conn_start(&c, 1, true, 50);
    CHECK(conn_step(&c, false, true, 50) == CONN_NONE);
    CHECK(conn_step(&c, false, true, 50 + CONN_GAP_MS) == CONN_JOIN);
}

static void ends(void)
{
    conn_t c;
    conn_start(&c, 0, false, 0);
    CHECK(!conn_busy(&c));  // no networks
    conn_start(&c, 3, false, 0);
    CHECK(conn_step(&c, false, false, 0) == CONN_JOIN);
    CHECK(conn_step(&c, true, false, 100) == CONN_NONE && !conn_busy(&c));  // online
    conn_start(&c, 3, false, 0);
    conn_stop(&c);
    CHECK(conn_step(&c, false, false, 9999) == CONN_NONE);
}

int main(void)
{
    RUN(tries_each_network_twice);
    RUN(a_refusal_moves_on_after_a_gap);
    RUN(waits_after_a_dropped_link);
    RUN(ends);
    return 0;
}
