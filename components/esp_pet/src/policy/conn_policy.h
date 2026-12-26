// One pass over the saved networks. Pure C, like net_policy, which decides when
// a pass starts. The caller polls conn_step() and carries out the action.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CONN_TRIES 2            // per network
#define CONN_TIMEOUT_MS 15000   // for one try, including the IP address
#define CONN_GAP_MS 1000        // between tries: lets events of the last one arrive

typedef enum { CONN_IDLE, CONN_GAP, CONN_TRYING } conn_state_t;
typedef enum {
    CONN_NONE,
    CONN_JOIN,   // join network number `net`
    CONN_LEAVE,  // give up on the current try
} conn_action_t;

typedef struct {
    conn_state_t state;
    uint8_t net, count, tries;
    uint32_t since;
} conn_t;

// `wait`: leave a gap first, because a link was just dropped.
void conn_start(conn_t *c, uint8_t count, bool wait, uint32_t now);
void conn_stop(conn_t *c);
static inline bool conn_busy(const conn_t *c) { return c->state != CONN_IDLE; }

// `failed`: the driver reported a disconnect since the last CONN_JOIN.
conn_action_t conn_step(conn_t *c, bool has_ip, bool failed, uint32_t now);
