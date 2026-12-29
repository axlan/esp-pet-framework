// Test-only stand-in for pet_net.c, using QEMU's emulated Ethernet. It lets
// everything above the WiFi layer run without hardware. See tests/qemu.
#include <string.h>

#include "esp_eth.h"
#include "esp_eth_netif_glue.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "pet_priv.h"

static volatile bool s_has_ip, s_setup;
static char s_ssid[33];

bool pet_is_online(void) { return s_has_ip; }
const char *pet_net_state(void)
{
    if (!s_has_ip) return "connecting";
    return pet_mqtt_configured() && !pet_mqtt_connected() ? "lan_only" : "online";
}
bool pet_net_setup_open(void) { return s_setup; }
int pet_net_setup_clients(void) { return 0; }
void pet_net_request_setup(void) { s_setup = true; }
int pet_net_rssi(void) { return -42; }
bool pet_net_setup_url(int socket, char *url, size_t len) { return false; }

esp_err_t pet_net_add(const char *ssid, const char *password, int priority)
{
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    return ESP_OK;
}
esp_err_t pet_net_forget(const char *ssid)
{
    if (ssid && strcmp(ssid, s_ssid)) return ESP_ERR_NOT_FOUND;
    s_ssid[0] = 0;
    return ESP_OK;
}
void pet_net_list(cJSON *array)
{
    if (!s_ssid[0]) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ssid", s_ssid);
    cJSON_AddNumberToObject(o, "priority", 10);
    cJSON_AddItemToArray(array, o);
}
esp_err_t pet_net_scan(cJSON *array)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ssid", "qemu");
    cJSON_AddNumberToObject(o, "rssi", -42);
    cJSON_AddBoolToObject(o, "open", true);
    cJSON_AddItemToArray(array, o);
    return ESP_OK;
}
void pet_net_info(cJSON *out)
{
    cJSON_AddBoolToObject(out, "connected", s_has_ip);
    cJSON_AddStringToObject(out, "ssid", "qemu");
    cJSON_AddStringToObject(out, "ip", "10.0.2.15");
    cJSON_AddNumberToObject(out, "rssi", -42);
}

static void on_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    s_has_ip = true;
    pet_wake();
}

esp_err_t pet_net_start(void)
{
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&cfg);
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
    esp_eth_config_t eth = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t h;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth, &h));
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(h)));
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip, NULL);
    return esp_eth_start(h);
}

const pet_feature_t pet_feature_net = {.commands = pet_net_commands, .command_count = PET_NET_COMMANDS};
