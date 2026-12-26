#include "net_policy.h"

#include <string.h>

static uint32_t expo(uint32_t attempt, uint32_t min_ms, uint32_t max_ms)
{
    uint32_t v = min_ms;
    while (attempt-- && v < max_ms) {
        v = v > max_ms / 2 ? max_ms : v * 2;
    }
    return v < max_ms ? v : max_ms;
}

uint32_t net_backoff_ms(uint32_t attempt, uint32_t min_ms, uint32_t max_ms, uint32_t rnd)
{
    uint32_t v = expo(attempt, min_ms, max_ms);
    uint32_t span = v / 2;
    return v - v / 4 + (span ? rnd % (span + 1) : 0);
}

void net_policy_init(net_policy_t *p, const net_policy_cfg_t *cfg)
{
    memset(p, 0, sizeof(*p));
    p->cfg = *cfg;
    p->state = NET_CONNECTING;
}

const char *net_state_name(net_state_t s)
{
    switch (s) {
        case NET_UNPROVISIONED: return "unprovisioned";
        case NET_CONNECTING: return "connecting";
        case NET_RECOVERY: return "recovery";
        case NET_LAN_ONLY: return "lan_only";
        case NET_ONLINE: return "online";
    }
    return "unknown";
}

static uint32_t open_setup(net_policy_t *p, uint32_t now, bool by_user)
{
    p->setup_since = now;
    p->setup_by_user = by_user;
    if (p->setup_open) return 0;
    p->setup_open = true;
    return NET_ACT_OPEN_SETUP;
}

static uint32_t close_setup(net_policy_t *p)
{
    p->setup_open = false;
    p->setup_by_user = false;
    return NET_ACT_CLOSE_SETUP;
}

static void schedule_retry(net_policy_t *p, uint32_t now)
{
    p->retry_from = now;
    p->retry_wait = p->setup_open
                        ? p->cfg.recovery_retry_ms
                        : expo(p->attempts, p->cfg.retry_min_ms, p->cfg.retry_max_ms);
}

static uint32_t step_up(net_policy_t *p, const net_inputs_t *in, uint32_t now)
{
    uint32_t act = 0;
    if (!p->had_ip) {
        p->had_ip = true;
        p->up_since = now;
        p->attempts = 0;
        p->dead = false;
        // Whoever opened setup, a new connection means it has done its job.
        p->setup_by_user = false;
    }

    if (p->setup_open) {
        bool done = p->setup_by_user
                        ? now - p->setup_since >= p->cfg.setup_request_ms && !in->setup_clients
                        : now - p->up_since >= p->cfg.setup_close_delay_ms;
        if (done) act |= close_setup(p);
    }

    // A broker outage alone is never a reason to touch WiFi. Only when the
    // gateway is silent too is the link itself suspect.
    if (in->mqtt_up || in->gateway_ok) {
        p->dead = false;
        p->dead_wait = p->cfg.dead_link_ms;
    } else if (!p->dead) {
        p->dead = true;
        p->dead_since = now;
        if (p->dead_wait < p->cfg.dead_link_ms) p->dead_wait = p->cfg.dead_link_ms;
    } else if (now - p->dead_since >= p->dead_wait && !(p->setup_open && in->setup_clients)) {
        p->dead_since = now;
        p->dead_wait = expo(1, p->dead_wait, p->cfg.dead_link_max_ms);
        act |= NET_ACT_REASSOCIATE;
    }

    p->state = in->mqtt_configured && !in->mqtt_up ? NET_LAN_ONLY : NET_ONLINE;
    return act;
}

static uint32_t step_down(net_policy_t *p, const net_inputs_t *in, uint32_t now)
{
    uint32_t act = 0;
    if (p->had_ip) {
        p->had_ip = false;
        p->down_since = now;
        p->attempts = 0;
        schedule_retry(p, now);
    }

    if (!p->setup_open && now - p->down_since >= p->cfg.setup_delay_ms) {
        act |= open_setup(p, now, false);
    }
    p->state = p->setup_open ? NET_RECOVERY : NET_CONNECTING;

    // Connecting scans other channels, which disturbs anyone using the setup
    // AP, so hold off. Limited, because a phone may rejoin the AP by itself
    // and must not keep the device offline.
    bool client = p->setup_open && in->setup_clients;
    if (client && !p->client_present) p->client_since = now;
    p->client_present = client;
    bool paused = client && now - p->client_since < p->cfg.client_pause_max_ms;

    if (in->connect_busy) {
        schedule_retry(p, now);
    } else if (!paused && now - p->retry_from >= p->retry_wait) {
        act |= NET_ACT_CONNECT;
        if (p->attempts < 31) p->attempts++;
        schedule_retry(p, now);
    }
    return act;
}

uint32_t net_policy_step(net_policy_t *p, const net_inputs_t *in, uint32_t now)
{
    uint32_t act = 0;
    if (!p->started) {
        p->started = true;
        p->down_since = now;
        p->dead_wait = p->cfg.dead_link_ms;
        schedule_retry(p, now);
    }

    if (in->setup_request) act |= open_setup(p, now, true);

    if (in->has_ip) return act | step_up(p, in, now);

    if (!in->has_network) {
        // Nothing to retry. Restart the outage clock so that a network added
        // now gets a full chance before anything else happens.
        p->had_ip = false;
        p->down_since = now;
        p->attempts = 0;
        if (!p->setup_open) act |= open_setup(p, now, false);
        schedule_retry(p, now);
        p->state = NET_UNPROVISIONED;
        return act;
    }
    return act | step_down(p, in, now);
}
