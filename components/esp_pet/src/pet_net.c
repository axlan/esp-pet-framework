// WiFi, setup mode and mDNS. net_policy decides when to connect and when to open
// setup, conn_policy walks through the saved networks, and this file carries it
// out. Only the supervisor task starts a connection, so nothing races with it.
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "mdns.h"
#include "nvs.h"
#include "pet_priv.h"
#include "pet_setup.h"
#include "policy/conn_policy.h"
#include "policy/net_policy.h"

static const char *TAG = "pet_net";

#define ARP_PERIOD_MS (30 * 1000)
// The ARP cache still holds a silent gateway for up to 5 minutes, so most of
// the time to a dead link has passed before the policy hears of it.
#define ARP_LAG_S 240
#define MAX_SCAN_RESULTS 30
#define MAX_NETWORKS 5

typedef struct {
    char ssid[33];
    char password[64];
    uint8_t priority;  // higher is tried first
} network_t;

typedef struct {
    network_t net[MAX_NETWORKS];
    uint8_t count;
} networks_t;

static const net_policy_cfg_t CFG = {
    .setup_delay_ms = CONFIG_PET_SETUP_DELAY_S * 1000,
    .retry_min_ms = 2000,
    .retry_max_ms = 60000,
    .recovery_retry_ms = CONFIG_PET_RECOVERY_RETRY_S * 1000,
    .client_pause_max_ms = CONFIG_PET_CLIENT_PAUSE_S * 1000,
    .setup_close_delay_ms = 10000,
    .setup_request_ms = 10 * 60 * 1000,
    .dead_link_ms = (CONFIG_PET_DEAD_LINK_S - ARP_LAG_S) * 1000,
    .dead_link_max_ms = 60 * 60 * 1000,
};

static struct {
    bool started;
    esp_netif_t *sta;
    net_policy_t policy;
    volatile bool sta_up, has_ip, failed;
    volatile bool setup_request;
    int setup_clients;
    bool gateway_ok;
    bool arp_sent;
    uint32_t arp_at;
    bool mdns;

    SemaphoreHandle_t lock;  // guards the rest
    networks_t saved;
    networks_t pass;         // the networks being tried, in that order
    conn_t conn;
    bool scanning;
    bool want;               // start a pass as soon as possible
    char first[33];          // just added by the user: try it first
} s = {.gateway_ok = true};

static void lock(void) { xSemaphoreTake(s.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.lock); }

bool pet_is_online(void) { return s.has_ip; }
const char *pet_net_state(void) { return net_state_name(s.policy.state); }
bool pet_net_setup_open(void) { return s.policy.setup_open; }
int pet_net_setup_clients(void) { return s.setup_clients; }

void pet_net_request_setup(void)
{
    s.setup_request = true;
    pet_wake();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s.has_ip = true;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        s.has_ip = false;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        s.sta_up = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        ESP_LOGW(TAG, "disconnected from %.*s, reason %d", e->ssid_len, (const char *)e->ssid, e->reason);
        s.has_ip = false;
        s.failed = true;
    } else {
        return;
    }
    pet_wake();
}

// ------------------------------------------------------------- saved networks

// Saved as one blob, an array of network_t, which NVS replaces as a whole: a
// power cut leaves either the old list or the new one.
#define NVS_NAMESPACE "pet_wifi"
#define NVS_KEY "networks"

static void load_networks(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;  // none yet
    size_t len = sizeof(s.saved.net);
    esp_err_t err = nvs_get_blob(h, NVS_KEY, s.saved.net, &len);
    nvs_close(h);
    if (err == ESP_OK && len % sizeof(network_t) == 0) {
        s.saved.count = len / sizeof(network_t);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "cannot read the saved networks: %s, %u bytes", esp_err_to_name(err), (unsigned)len);
    }
}

// Takes effect only once it is on flash.
static esp_err_t save_networks(const networks_t *next)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "open");
    esp_err_t err = nvs_set_blob(h, NVS_KEY, next->net, next->count * sizeof(next->net[0]));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) s.saved = *next;
    else ESP_LOGE(TAG, "cannot save networks: %s", esp_err_to_name(err));
    return err;
}

static int find_network(const networks_t *n, const char *ssid)
{
    for (int i = 0; i < n->count; i++) {
        if (!strcmp(n->net[i].ssid, ssid)) return i;
    }
    return -1;
}

esp_err_t pet_net_add(const char *ssid, const char *password, int priority)
{
    if (!s.started) return ESP_ERR_INVALID_STATE;
    network_t n = {.priority = priority < 0 ? 0 : priority > 255 ? 255 : priority};
    strlcpy(n.ssid, ssid, sizeof(n.ssid));
    strlcpy(n.password, password, sizeof(n.password));
    lock();
    networks_t next = s.saved;
    int i = find_network(&next, ssid);
    esp_err_t err = ESP_OK;
    if (i < 0 && next.count == MAX_NETWORKS) {
        err = ESP_ERR_NO_MEM;
    } else {
        next.net[i < 0 ? next.count++ : i] = n;
        err = save_networks(&next);
    }
    if (err == ESP_OK && !s.has_ip) {
        strlcpy(s.first, n.ssid, sizeof(s.first));
        s.want = true;
    }
    unlock();
    pet_wake();
    return err;
}

esp_err_t pet_net_forget(const char *ssid)
{
    if (!s.started) return ESP_ERR_INVALID_STATE;
    lock();
    networks_t next = s.saved;
    int i = ssid ? find_network(&next, ssid) : 0;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (!ssid) {
        next.count = 0;
    } else if (i >= 0) {
        next.count--;
        memmove(&next.net[i], &next.net[i + 1], (next.count - i) * sizeof(next.net[0]));
    }
    if (i >= 0) err = save_networks(&next);
    unlock();
    // The connection in use stays up until the restart, so the reply gets out.
    if (!ssid && err == ESP_OK) pet_restart(500);
    return err;
}

void pet_net_list(cJSON *array)
{
    if (!s.started) return;
    lock();
    for (int i = 0; i < s.saved.count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", s.saved.net[i].ssid);
        cJSON_AddNumberToObject(o, "priority", s.saved.net[i].priority);
        cJSON_AddItemToArray(array, o);
    }
    unlock();
}

// ----------------------------------------------------------------- connecting

// Highest priority first, but a network the user just added before all others.
static void sort_pass(void)
{
    s.pass = s.saved;
    for (int i = 1; i < s.pass.count; i++) {
        network_t n = s.pass.net[i];
        int j = i;
        for (; j > 0 && s.pass.net[j - 1].priority < n.priority; j--) s.pass.net[j] = s.pass.net[j - 1];
        s.pass.net[j] = n;
    }
    int first = find_network(&s.pass, s.first);
    if (first > 0) {
        network_t n = s.pass.net[first];
        memmove(&s.pass.net[1], &s.pass.net[0], first * sizeof(n));
        s.pass.net[0] = n;
    }
}

static void join(const network_t *n)
{
    wifi_config_t c = {.sta = {.sae_pwe_h2e = WPA3_SAE_PWE_BOTH}};
    memcpy(c.sta.ssid, n->ssid, strnlen(n->ssid, sizeof(c.sta.ssid)));  // 32 bytes need no end
    strlcpy((char *)c.sta.password, n->password, sizeof(c.sta.password));
    // The strongest access point rather than the first one found. That takes a
    // look at every channel, so not while a phone is on the setup network.
    c.sta.scan_method = s.setup_clients ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN;
    c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_LOGI(TAG, "joining %s", n->ssid);
    s.failed = false;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &c);
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cannot join: %s", esp_err_to_name(err));
        s.failed = true;
    }
}

static void connect_tick(uint32_t now)
{
    lock();
    if (s.has_ip) s.want = false;  // came up in the meantime
    if (s.want && s.sta_up && !s.scanning) {
        s.want = false;
        // Associated without an address, or busy with another pass: start over,
        // or the driver refuses.
        wifi_ap_record_t ap;
        bool drop = conn_busy(&s.conn) || esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        if (drop) esp_wifi_disconnect();
        sort_pass();
        conn_start(&s.conn, s.pass.count, drop, now);
    }
    conn_action_t act = conn_step(&s.conn, s.has_ip, s.failed, now);
    if (act == CONN_JOIN) join(&s.pass.net[s.conn.net]);
    if (act == CONN_LEAVE) esp_wifi_disconnect();
    if (!s.want && !conn_busy(&s.conn)) s.first[0] = 0;
    unlock();
}

// Returns to the setup network's channel after every other one. A normal scan
// stays away for so long that phones on it give up.
esp_err_t pet_net_scan(cJSON *array)
{
    if (!s.started) return ESP_ERR_INVALID_STATE;
    lock();
    if (s.scanning) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s.scanning = true;  // holds back connect_tick()
    // The driver cannot connect and scan at once. net_policy tries again later,
    // but not while a phone is on the setup network, so do not leave a network
    // to it that the user has just added.
    bool stop = conn_busy(&s.conn);
    if (stop && s.first[0]) s.want = true;
    conn_stop(&s.conn);
    unlock();
    if (stop) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    wifi_scan_config_t c = {
        .scan_time = {.active = {.min = 120, .max = 150}, .passive = 150},
        .home_chan_dwell_time = 150,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 7)
        .max_scan_ap_num = MAX_SCAN_RESULTS,  // saves heap
#endif
    };
    esp_err_t err = esp_wifi_scan_start(&c, true);
    uint16_t count = MAX_SCAN_RESULTS;
    wifi_ap_record_t *r = err == ESP_OK ? calloc(count, sizeof(*r)) : NULL;
    if (r) {
        err = esp_wifi_scan_get_ap_records(&count, r);  // strongest first
    } else if (err == ESP_OK) {
        esp_wifi_clear_ap_list();
        err = ESP_ERR_NO_MEM;
    }
    lock();
    s.scanning = false;
    unlock();
    pet_wake();

    for (int i = 0; err == ESP_OK && i < count; i++) {
        const char *ssid = (const char *)r[i].ssid;
        bool skip = !ssid[0];
        for (int j = 0; j < i && !skip; j++) skip = !strcmp(ssid, (const char *)r[j].ssid);
        if (skip) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", ssid);
        cJSON_AddNumberToObject(o, "rssi", r[i].rssi);
        cJSON_AddBoolToObject(o, "open", r[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(array, o);
    }
    free(r);
    return err;
}

// ----------------------------------------------------------------------- mDNS

static void refresh_name(void)
{
    if (!s.mdns) return;
    char name[64];
    pet_get_string("name", name, sizeof(name));
    mdns_instance_name_set(name[0] ? name : pet_id());
}

static void start_mdns(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS: %s", esp_err_to_name(err));
        return;
    }
    s.mdns = true;
    mdns_hostname_set(pet_id());
    refresh_name();
    mdns_txt_item_t txt[] = {
        {"id", pet_id()},
        {"project", pet_cfg()->project},
        {"version", pet_version()},
        {"state", pet_in_safe_mode() ? "safe_mode" : pet_net_state()},
        {"api", "1"},
    };
    // The instance name is the ID: it is unique, and a friendly name may not be.
    err = mdns_service_add(pet_id(), "_esp-pet", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
    if (err != ESP_OK) ESP_LOGE(TAG, "mDNS service: %s", esp_err_to_name(err));
}

// ------------------------------------------------------------------ lifecycle

esp_err_t pet_net_start(void)
{
    net_policy_init(&s.policy, &CFG);
    s.lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s.lock, ESP_ERR_NO_MEM, TAG, "no memory");
    load_networks();

    s.sta = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s.sta, ESP_FAIL, TAG, "no station interface");
    esp_netif_set_hostname(s.sta, pet_id());  // before the first DHCP request
    ESP_RETURN_ON_ERROR(pet_setup_init(), TAG, "no access point interface");

    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, on_event, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_event, NULL);

    wifi_init_config_t c = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&c), TAG, "init");
    esp_wifi_set_storage(WIFI_STORAGE_RAM);  // networks are saved here instead
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    s.want = s.saved.count > 0;
    start_mdns();
    s.started = true;
    return ESP_OK;
}

// Looks the gateway up in the ARP cache, then asks for it again so that the
// next look has something fresh to find. Unlike ping, no gateway ignores ARP.
static esp_err_t arp_check(void *arg)
{
    struct netif *n = esp_netif_get_netif_impl(s.sta);
    if (!n || ip4_addr_isany(netif_ip4_gw(n))) return ESP_OK;  // no gateway to judge by
    struct eth_addr *eth;
    const ip4_addr_t *ip;
    bool found = etharp_find_addr(n, netif_ip4_gw(n), &eth, &ip) >= 0;
    etharp_request(n, netif_ip4_gw(n));
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static void check_gateway(uint32_t now)
{
    if (!s.has_ip || pet_mqtt_connected()) {
        s.gateway_ok = true;
        s.arp_sent = false;
        return;
    }
    if (s.arp_sent && now - s.arp_at < ARP_PERIOD_MS) return;
    bool found = esp_netif_tcpip_exec(arp_check, NULL) == ESP_OK;
    if (s.arp_sent) s.gateway_ok = found;  // the first look only sends the request
    s.arp_sent = true;
    s.arp_at = now;
}

static void tick(void)
{
    if (!s.started) return;
    uint32_t now = pet_now_ms();
    s.setup_clients = s.policy.setup_open ? pet_setup_clients() : 0;
    check_gateway(now);

    lock();
    net_inputs_t in = {
        .has_network = s.saved.count > 0,
        .has_ip = s.has_ip,
        .connect_busy = s.want || s.scanning || conn_busy(&s.conn),
        .setup_clients = s.setup_clients,
        .mqtt_configured = pet_mqtt_configured(),
        .mqtt_up = pet_mqtt_connected(),
        .gateway_ok = s.gateway_ok,
        .setup_request = s.setup_request,
    };
    unlock();
    if (in.setup_request) s.setup_request = false;

    net_state_t before = s.policy.state;
    uint32_t act = net_policy_step(&s.policy, &in, now);

    if (act & NET_ACT_OPEN_SETUP) {
        ESP_LOGW(TAG, "opening setup access point %s", pet_id());
        ESP_ERROR_CHECK_WITHOUT_ABORT(pet_setup_open());
    }
    if (act & NET_ACT_CLOSE_SETUP) {
        ESP_LOGI(TAG, "closing setup");
        pet_setup_close();
    }
    if (act & NET_ACT_REASSOCIATE) {
        ESP_LOGW(TAG, "gateway and broker are both silent, reconnecting to WiFi");
        esp_wifi_disconnect();
    }
    if (act & NET_ACT_CONNECT) {
        lock();
        s.want = true;
        unlock();
    }
    connect_tick(now);

    if (s.policy.state != before) {
        const char *name = pet_net_state();
        ESP_LOGI(TAG, "%s -> %s", net_state_name(before), name);
        if (s.mdns) {
            mdns_service_txt_item_set("_esp-pet", "_tcp", "state",
                                      pet_in_safe_mode() ? "safe_mode" : name);
        }
        pet_post(PET_EVENT_NET_STATE, name, strlen(name) + 1);
    }
}

int pet_net_rssi(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void pet_net_info(cJSON *out)
{
    wifi_ap_record_t ap = {0};
    esp_netif_ip_info_t ip = {0};
    uint8_t mac[6] = {0};
    char ip_text[16] = "", mac_text[18];
    bool online = s.has_ip && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (online && esp_netif_get_ip_info(s.sta, &ip) == ESP_OK) esp_ip4addr_ntoa(&ip.ip, ip_text, sizeof(ip_text));
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(mac_text, sizeof(mac_text), MACSTR, MAC2STR(mac));
    cJSON_AddBoolToObject(out, "connected", online);
    cJSON_AddStringToObject(out, "ssid", (char *)ap.ssid);
    cJSON_AddStringToObject(out, "ip", ip_text);
    cJSON_AddStringToObject(out, "mac", mac_text);
    cJSON_AddNumberToObject(out, "rssi", ap.rssi);
}

static void on_signal(pet_signal_t signal, const void *data)
{
    if (signal == PET_SIGNAL_NAME) refresh_name();
}

const pet_feature_t pet_feature_net = {
    .commands = pet_net_commands, .command_count = PET_NET_COMMANDS, .tick = tick, .on_signal = on_signal,
};
