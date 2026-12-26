#include "check.h"
#include "net_policy.h"
#include <string.h>

#define SEC 1000u
#define MIN 60000u

static const net_policy_cfg_t CFG = {
    .setup_delay_ms = 3 * MIN, .retry_min_ms = 2 * SEC, .retry_max_ms = 60 * SEC,
    .recovery_retry_ms = 60 * SEC, .client_pause_max_ms = 10 * MIN,
    .setup_close_delay_ms = 10 * SEC, .setup_request_ms = 10 * MIN,
    .dead_link_ms = 5 * MIN, .dead_link_max_ms = 60 * MIN,
};

typedef struct {
    net_policy_t p;
    net_inputs_t in;
    uint32_t now;
    int connects, opens, closes, reassocs;
} sim_t;

static sim_t sim(uint32_t start)
{
    sim_t s;
    memset(&s, 0, sizeof(s));
    net_policy_init(&s.p, &CFG);
    s.now = start;
    s.in.has_network = true;
    s.in.gateway_ok = true;
    s.in.mqtt_configured = true;
    return s;
}

static void run(sim_t *s, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += SEC) {
        uint32_t a = net_policy_step(&s->p, &s->in, s->now);
        s->in.setup_request = false;
        s->connects += !!(a & NET_ACT_CONNECT);
        s->opens += !!(a & NET_ACT_OPEN_SETUP);
        s->closes += !!(a & NET_ACT_CLOSE_SETUP);
        s->reassocs += !!(a & NET_ACT_REASSOCIATE);
        s->now += SEC;
    }
}

static void clear(sim_t *s) { s->connects = s->opens = s->closes = s->reassocs = 0; }

static void unprovisioned_opens_setup_at_once(void)
{
    sim_t s = sim(0);
    s.in.has_network = false;
    run(&s, SEC);
    CHECK(s.opens == 1 && s.p.state == NET_UNPROVISIONED);
    run(&s, 60 * MIN);
    CHECK(s.opens == 1 && s.connects == 0 && s.closes == 0);
    // Setup supplies a network and it connects.
    s.in.has_network = true;
    run(&s, 5 * SEC);
    s.in.has_ip = s.in.mqtt_up = true;
    run(&s, 9 * SEC);
    CHECK(s.closes == 0);
    run(&s, 5 * SEC);
    CHECK(s.closes == 1 && s.p.state == NET_ONLINE);
}

// Power cut: the ESP boots long before the router does.
static void slow_router_after_power_cut(void)
{
    sim_t s = sim(0);
    run(&s, 2 * MIN);
    CHECK(s.opens == 0 && s.connects >= 5);
    s.in.has_ip = s.in.mqtt_up = true;
    run(&s, MIN);
    CHECK(s.opens == 0 && s.closes == 0 && s.p.state == NET_ONLINE);
}

static void lost_ap_opens_setup_and_keeps_retrying(void)
{
    sim_t s = sim(0);
    s.in.has_ip = s.in.mqtt_up = true;
    run(&s, 60 * MIN);
    s.in.has_ip = s.in.mqtt_up = false;
    run(&s, 3 * MIN - SEC);
    CHECK(s.opens == 0 && s.p.state == NET_CONNECTING);
    run(&s, 3 * SEC);
    CHECK(s.opens == 1 && s.p.state == NET_RECOVERY);
    clear(&s);
    run(&s, 60 * MIN);
    CHECK(s.connects >= 55 && s.connects <= 61 && s.opens == 0 && s.closes == 0);
    s.in.has_ip = true;
    run(&s, 12 * SEC);
    CHECK(s.closes == 1 && !s.p.setup_open);
}

static void setup_client_pauses_retries_but_not_forever(void)
{
    sim_t s = sim(0);
    run(&s, 4 * MIN);
    CHECK(s.p.setup_open);
    s.in.setup_clients = 1;
    clear(&s);
    run(&s, 10 * MIN);
    CHECK(s.connects == 0);
    run(&s, 5 * MIN);
    CHECK(s.connects >= 4);
    // Leaving and coming back earns a new pause.
    s.in.setup_clients = 0;
    run(&s, 2 * SEC);
    s.in.setup_clients = 1;
    clear(&s);
    run(&s, 9 * MIN);
    CHECK(s.connects == 0);
}

static void busy_attempt_is_not_interrupted(void)
{
    sim_t s = sim(0);
    s.in.connect_busy = true;
    run(&s, 5 * MIN);
    CHECK(s.connects == 0);
    CHECK(s.opens == 1);  // the outage clock still runs
}

static void broker_outage_leaves_wifi_alone(void)
{
    sim_t s = sim(0);
    s.in.has_ip = s.in.mqtt_up = true;
    run(&s, MIN);
    s.in.mqtt_up = false;
    clear(&s);
    run(&s, 24 * 60 * MIN);
    CHECK(s.p.state == NET_LAN_ONLY);
    CHECK(!s.connects && !s.opens && !s.closes && !s.reassocs);
}

static void no_broker_configured_is_online(void)
{
    sim_t s = sim(0);
    s.in.mqtt_configured = false;
    s.in.has_ip = true;
    run(&s, MIN);
    CHECK(s.p.state == NET_ONLINE);
}

static void dead_link_reassociates_with_backoff(void)
{
    sim_t s = sim(0);
    s.in.has_ip = true;
    s.in.gateway_ok = false;
    run(&s, 5 * MIN - SEC);
    CHECK(s.reassocs == 0);
    run(&s, 5 * SEC);
    CHECK(s.reassocs == 1);
    run(&s, 9 * MIN);
    CHECK(s.reassocs == 1);
    run(&s, 2 * MIN);
    CHECK(s.reassocs == 2);
    // A reassociation that changes nothing must not reset the backoff.
    s.in.has_ip = false;
    run(&s, 5 * SEC);
    s.in.has_ip = true;
    clear(&s);
    run(&s, 19 * MIN);
    CHECK(s.reassocs == 0);
    run(&s, 2 * MIN);
    CHECK(s.reassocs == 1);
}

static void requested_setup_window(void)
{
    sim_t s = sim(0);
    s.in.has_ip = s.in.mqtt_up = true;
    run(&s, MIN);
    s.in.setup_request = true;
    run(&s, 9 * MIN);
    CHECK(s.opens == 1 && s.closes == 0 && s.p.state == NET_ONLINE);
    s.in.setup_clients = 1;
    run(&s, 10 * MIN);
    CHECK(s.closes == 0);
    s.in.setup_clients = 0;
    run(&s, 2 * SEC);
    CHECK(s.closes == 1);
}

static void flapping_ap_does_not_open_setup(void)
{
    sim_t s = sim(0);
    for (int i = 0; i < 100; i++) {
        s.in.has_ip = s.in.mqtt_up = true;
        run(&s, 20 * SEC);
        s.in.has_ip = s.in.mqtt_up = false;
        run(&s, 100 * SEC);
    }
    CHECK(s.opens == 0);
    CHECK(s.connects >= 100);
}

static void clock_wraparound(void)
{
    sim_t s = sim(UINT32_MAX - 2 * MIN);
    run(&s, 3 * MIN - SEC);
    CHECK(s.opens == 0);
    run(&s, 3 * SEC);
    CHECK(s.opens == 1);
    clear(&s);
    run(&s, 10 * MIN);
    CHECK(s.connects >= 9 && s.connects <= 11);
}

static void backoff_bounds(void)
{
    for (uint32_t a = 0; a < 40; a++) {
        for (uint32_t r = 0; r < 5000; r += 7) {
            uint32_t v = net_backoff_ms(a, 2000, 120000, r * 2654435761u);
            CHECK(v >= 1500 && v <= 150000);
            if (a > 10) CHECK(v >= 90000);
        }
    }
}

int main(void)
{
    RUN(unprovisioned_opens_setup_at_once);
    RUN(slow_router_after_power_cut);
    RUN(lost_ap_opens_setup_and_keeps_retrying);
    RUN(setup_client_pauses_retries_but_not_forever);
    RUN(busy_attempt_is_not_interrupted);
    RUN(broker_outage_leaves_wifi_alone);
    RUN(no_broker_configured_is_online);
    RUN(dead_link_reassociates_with_backoff);
    RUN(requested_setup_window);
    RUN(flapping_ap_does_not_open_setup);
    RUN(clock_wraparound);
    RUN(backoff_bounds);
    return 0;
}
