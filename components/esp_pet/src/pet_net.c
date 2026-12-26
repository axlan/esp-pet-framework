// WiFi, setup mode and mDNS. The only file besides pet_http.c that knows about
// the esp_wifi_config library.
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_idf_version.h"
#include "esp_wifi.h"
#include "esp_wifi_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "mdns.h"
#include "pet_priv.h"
#include "policy/net_policy.h"

static const char *TAG = "pet_net";

// Longest a full pass over the saved networks can take. Beyond it the library
// is considered stuck and is told to start again.
#define BUSY_MAX_MS (3 * 60 * 1000)
#define ARP_PERIOD_MS (30 * 1000)
// The ARP cache still holds a silent gateway for up to 5 minutes, so most of
// the time to a dead link has passed before the policy hears of it.
#define ARP_LAG_S 240
#define MAX_SCAN_RESULTS 30
// Time for the library to start on a new network before judging the result.
#define UNPROVEN_GRACE_MS 3000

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
    volatile bool has_ip;
    volatile bool setup_request;
    int setup_clients;
    bool busy;
    uint32_t busy_since;
    bool gateway_ok;
    bool arp_sent;
    uint32_t arp_at;
    bool mdns;
    bool routes_added;
    portMUX_TYPE lock;       // guards the rest
    char own[33];            // network being added by pet_net_add()
    char unproven[33];       // network added over Improv that has not worked yet
    uint32_t unproven_at;
} s = {.gateway_ok = true, .lock = portMUX_INITIALIZER_UNLOCKED};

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
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) s.has_ip = true;
    else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) s.has_ip = false;
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) s.has_ip = false;
    else return;
    pet_wake();
}

// The library saves a network from Improv before trying it. Remember it, so that
// a mistyped one does not stay behind.
static void on_network_added(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const wifi_network_t *n = data;
    portENTER_CRITICAL(&s.lock);
    if (!strcmp(n->ssid, s.own)) {
        s.own[0] = 0;
    } else {
        strlcpy(s.unproven, n->ssid, sizeof(s.unproven));
        s.unproven_at = pet_now_ms();
    }
    portEXIT_CRITICAL(&s.lock);
}

static void check_unproven(void)
{
    char ssid[33];
    portENTER_CRITICAL(&s.lock);
    strlcpy(ssid, s.unproven, sizeof(ssid));
    uint32_t age = pet_now_ms() - s.unproven_at;
    portEXIT_CRITICAL(&s.lock);
    if (!ssid[0] || age < UNPROVEN_GRACE_MS) return;
    wifi_state_t state = wifi_cfg_get_state();
    if (state == WIFI_STATE_CONNECTING) return;

    wifi_ap_record_t ap;
    // Being associated is enough: it proves the password.
    bool works = state == WIFI_STATE_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
                 !strcmp((char *)ap.ssid, ssid);
    portENTER_CRITICAL(&s.lock);
    bool same = !strcmp(ssid, s.unproven);
    if (same) s.unproven[0] = 0;
    portEXIT_CRITICAL(&s.lock);
    if (same && !works) {
        ESP_LOGW(TAG, "could not join %s, forgetting it", ssid);
        wifi_cfg_remove_network(ssid);
    }
}

// The library's own API answers any web page that asks. Everything it offers is
// available under /api/pet, which does not.
static esp_err_t refuse(httpd_req_t *req, void *ctx) { return ESP_FAIL; }

static bool page_asset(const char *path, wifi_cfg_webui_asset_t *out, void *ctx)
{
    if (strcmp(path, "/index.html")) return false;
    out->data = (const uint8_t *)pet_page_start;
    out->len = pet_page_end - pet_page_start - 1;
    return true;
}

void pet_net_refresh_name(void)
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
    pet_net_refresh_name();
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

esp_err_t pet_net_start(httpd_handle_t server)
{
    net_policy_init(&s.policy, &CFG);

    // Created here so that the hostname is set before the first DHCP request.
    s.sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!s.sta) s.sta = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s.sta, ESP_FAIL, TAG, "no station interface");
    esp_netif_set_hostname(s.sta, pet_id());

    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_event, NULL);
    esp_event_handler_register(WIFI_CFG_EVENT, WIFI_CFG_EVENT_NETWORK_ADDED, on_network_added, NULL);

    wifi_cfg_webui_set_asset_provider(page_asset, NULL);
    wifi_cfg_config_t c = WIFI_CFG_DEFAULT_CONFIG();
    // net_policy decides when to retry and when to open setup, so everything
    // automatic in the library is off. It still connects once at start.
    c.provisioning_mode = WIFI_PROV_MANUAL;
    c.stop_provisioning_on_connect = false;
    c.auto_reconnect = false;
    c.max_retry_per_network = 2;
    c.retry_interval_ms = 1000;
    c.http_post_prov_mode = WIFI_HTTP_FULL;
    c.http.httpd = server;
    c.http.pre_request_hook = refuse;
    c.enable_ap = true;
    c.always_use_ap_defaults = true;
    strlcpy(c.default_ap.ssid, pet_id(), sizeof(c.default_ap.ssid));
    strlcpy(c.default_ap.password, CONFIG_PET_SETUP_AP_PASSWORD, sizeof(c.default_ap.password));
    c.improv.firmware_name = pet_cfg()->project;
    c.improv.firmware_version = pet_version();
    c.improv.device_name = pet_id();
    c.improv.redirect_url = "http://{ip}/pet";
    c.improv.on_identify = pet_cfg()->on_identify;
    esp_err_t err = wifi_cfg_init(&c);
    if (err != ESP_OK) return err;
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

static bool connect_busy(uint32_t now)
{
    bool busy = wifi_cfg_get_state() == WIFI_STATE_CONNECTING;
    if (busy && !s.busy) s.busy_since = now;
    s.busy = busy;
    return busy && now - s.busy_since < BUSY_MAX_MS;
}

void pet_net_tick(void)
{
    if (!s.started) return;
    uint32_t now = pet_now_ms();
    check_unproven();
    if (s.has_ip && !s.routes_added) {
        // The library adds its routes again on every connection and every time
        // setup opens, and calls each refused duplicate an error.
        s.routes_added = true;
        esp_log_level_set("wifi_cfg_http", ESP_LOG_NONE);
    }
    wifi_network_t net;
    size_t count = 0;
    wifi_cfg_list_networks(&net, 1, &count);
    memset(&net, 0, sizeof(net));  // held a password

    s.setup_clients = 0;
    if (s.policy.setup_open) {
        wifi_ap_status_t ap;
        if (wifi_cfg_get_ap_status(&ap) == ESP_OK) s.setup_clients = ap.sta_count;
    }
    check_gateway(now);

    net_inputs_t in = {
        .has_network = count > 0,
        .has_ip = s.has_ip,
        .connect_busy = connect_busy(now),
        .setup_clients = s.setup_clients,
        .mqtt_configured = pet_mqtt_configured(),
        .mqtt_up = pet_mqtt_connected(),
        .gateway_ok = s.gateway_ok,
        .setup_request = s.setup_request,
    };
    if (in.setup_request) s.setup_request = false;

    net_state_t before = s.policy.state;
    uint32_t act = net_policy_step(&s.policy, &in, now);

    if (act & NET_ACT_OPEN_SETUP) {
        ESP_LOGW(TAG, "opening setup access point %s", pet_id());
        wifi_cfg_start_provisioning();
        s.routes_added = true;
        esp_log_level_set("wifi_cfg_http", ESP_LOG_NONE);
    }
    if (act & NET_ACT_CLOSE_SETUP) {
        ESP_LOGI(TAG, "closing setup");
        wifi_cfg_stop_provisioning();
    }
    if (act & NET_ACT_REASSOCIATE) {
        ESP_LOGW(TAG, "gateway and broker are both silent, reconnecting to WiFi");
        esp_wifi_disconnect();
    }
    if (act & NET_ACT_CONNECT) {
        wifi_ap_record_t ap;
        // Associated without an address: start over, or the driver refuses.
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) esp_wifi_disconnect();
        ESP_LOGI(TAG, "trying saved networks");
        wifi_cfg_connect(NULL);
    }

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

esp_err_t pet_net_add(const char *ssid, const char *password, int priority)
{
    wifi_network_t n = {.priority = priority < 0 ? 0 : priority > 255 ? 255 : priority};
    strlcpy(n.ssid, ssid, sizeof(n.ssid));
    strlcpy(n.password, password, sizeof(n.password));
    portENTER_CRITICAL(&s.lock);
    strlcpy(s.own, n.ssid, sizeof(s.own));
    portEXIT_CRITICAL(&s.lock);
    esp_err_t err = wifi_cfg_add_network(&n);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s.lock);
        s.own[0] = 0;  // no event will come
        portEXIT_CRITICAL(&s.lock);
    }
    if (err == ESP_ERR_INVALID_STATE) err = wifi_cfg_update_network(&n);
    if (err == ESP_OK && !s.has_ip) err = wifi_cfg_connect(n.ssid);
    return err;
}

esp_err_t pet_net_forget(const char *ssid)
{
    if (ssid) return wifi_cfg_remove_network(ssid);
    wifi_network_t n[CONFIG_WIFI_CFG_MAX_NETWORKS];
    size_t count = 0;
    wifi_cfg_list_networks(n, CONFIG_WIFI_CFG_MAX_NETWORKS, &count);
    for (size_t i = 0; i < count; i++) wifi_cfg_remove_network(n[i].ssid);
    // The connection in use stays up until the restart, so the reply gets out.
    pet_restart(500);
    return ESP_OK;
}

void pet_net_list(cJSON *array)
{
    wifi_network_t n[CONFIG_WIFI_CFG_MAX_NETWORKS];
    size_t count = 0;
    wifi_cfg_list_networks(n, CONFIG_WIFI_CFG_MAX_NETWORKS, &count);
    for (size_t i = 0; i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", n[i].ssid);
        cJSON_AddNumberToObject(o, "priority", n[i].priority);
        cJSON_AddItemToArray(array, o);
    }
}

// Not the library's scan: that stays away from the setup network's channel for so
// long that phones on it give up. This one goes back there after every channel.
esp_err_t pet_net_scan(cJSON *array)
{
    if (wifi_cfg_get_state() == WIFI_STATE_CONNECTING) {
        wifi_cfg_disconnect();  // the driver refuses to do both. net_policy tries again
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
    if (err != ESP_OK) return err;
    uint16_t count = MAX_SCAN_RESULTS;
    wifi_ap_record_t *r = calloc(count, sizeof(*r));
    if (!r) {
        esp_wifi_clear_ap_list();
        return ESP_ERR_NO_MEM;
    }
    err = esp_wifi_scan_get_ap_records(&count, r);  // strongest first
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

int pet_net_rssi(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void pet_net_info(cJSON *out)
{
    wifi_status_t st = {0};
    wifi_cfg_get_status(&st);
    cJSON_AddBoolToObject(out, "connected", s.has_ip);
    cJSON_AddStringToObject(out, "ssid", s.has_ip ? st.ssid : "");
    cJSON_AddStringToObject(out, "ip", s.has_ip ? st.ip : "");
    cJSON_AddStringToObject(out, "mac", st.mac);
    cJSON_AddNumberToObject(out, "rssi", pet_net_rssi());
}

esp_err_t pet_net_factory_reset(void) { return s.started ? wifi_cfg_factory_reset() : ESP_OK; }
