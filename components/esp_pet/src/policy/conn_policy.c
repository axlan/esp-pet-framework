#include "conn_policy.h"

void conn_start(conn_t *c, uint8_t count, bool wait, uint32_t now)
{
    *c = (conn_t){.state = count ? CONN_GAP : CONN_IDLE, .count = count,
                  .since = wait ? now : now - CONN_GAP_MS};
}

void conn_stop(conn_t *c) { c->state = CONN_IDLE; }

conn_action_t conn_step(conn_t *c, bool has_ip, bool failed, uint32_t now)
{
    if (c->state == CONN_IDLE) return CONN_NONE;
    if (has_ip) {
        c->state = CONN_IDLE;
        return CONN_NONE;
    }
    if (c->state == CONN_GAP) {
        if (now - c->since < CONN_GAP_MS) return CONN_NONE;
        c->state = CONN_TRYING;
        c->since = now;
        return CONN_JOIN;
    }
    if (!failed && now - c->since < CONN_TIMEOUT_MS) return CONN_NONE;
    c->state = CONN_GAP;
    c->since = now;
    if (++c->tries == CONN_TRIES) {
        c->tries = 0;
        if (++c->net == c->count) c->state = CONN_IDLE;
    }
    return failed ? CONN_NONE : CONN_LEAVE;
}
