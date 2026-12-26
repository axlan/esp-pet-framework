// Network recovery policy. Pure C with no ESP-IDF includes so it can be tested
// on the host. The caller polls net_policy_step() and carries out the actions.
//
// All times are unsigned milliseconds and are compared by subtraction, so the
// 49-day wraparound of a 32-bit millisecond clock is harmless.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NET_UNPROVISIONED,  // no saved network, setup open
    NET_CONNECTING,     // saved network, not connected yet, setup closed
    NET_RECOVERY,       // still not connected, setup open, still retrying
    NET_LAN_ONLY,       // has an IP, but the configured broker is unreachable
    NET_ONLINE,         // has an IP, and the broker (if any) is connected
} net_state_t;

enum {
    NET_ACT_CONNECT = 1 << 0,      // try all saved networks once
    NET_ACT_OPEN_SETUP = 1 << 1,   // open the setup AP and Improv serial
    NET_ACT_CLOSE_SETUP = 1 << 2,
    NET_ACT_REASSOCIATE = 1 << 3,  // drop the link and connect again
};

typedef struct {
    uint32_t setup_delay_ms;         // no connection for this long opens setup
    uint32_t retry_min_ms;           // backoff before setup opens
    uint32_t retry_max_ms;
    uint32_t recovery_retry_ms;      // retry period while setup is open
    uint32_t client_pause_max_ms;    // longest retry pause for a setup client
    uint32_t setup_close_delay_ms;   // keep setup open this long after connecting
    uint32_t setup_request_ms;       // lifetime of a user-requested setup window
    uint32_t dead_link_ms;           // gateway and broker both silent
    uint32_t dead_link_max_ms;       // cap for the dead-link backoff
} net_policy_cfg_t;

typedef struct {
    bool has_network;      // at least one saved network
    bool has_ip;
    bool connect_busy;     // a connection attempt is in progress
    uint8_t setup_clients; // stations on the setup AP
    bool mqtt_configured;
    bool mqtt_up;
    bool gateway_ok;       // gateway recently answered ARP
    bool setup_request;    // edge: button or command asked for setup
} net_inputs_t;

typedef struct {
    net_policy_cfg_t cfg;
    net_state_t state;
    bool started;
    bool had_ip;
    bool setup_open;
    bool setup_by_user;     // opened on request, not because of an outage
    bool client_present;
    bool dead;
    uint8_t attempts;
    uint32_t down_since;
    uint32_t up_since;
    uint32_t setup_since;
    uint32_t client_since;
    uint32_t retry_from;
    uint32_t retry_wait;
    uint32_t dead_since;
    uint32_t dead_wait;
} net_policy_t;

void net_policy_init(net_policy_t *p, const net_policy_cfg_t *cfg);

// Returns a mask of NET_ACT_*.
uint32_t net_policy_step(net_policy_t *p, const net_inputs_t *in, uint32_t now);

const char *net_state_name(net_state_t s);

// Exponential backoff with +/-25% jitter. `rnd` is any random value.
uint32_t net_backoff_ms(uint32_t attempt, uint32_t min_ms, uint32_t max_ms, uint32_t rnd);

#ifdef __cplusplus
}
#endif
