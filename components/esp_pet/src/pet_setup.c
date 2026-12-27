// The setup access point, and a DNS server that makes phones open the setup page.
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "lwip/udp.h"
#include "pet_priv.h"
#include "pet_setup.h"
#include "policy/dns_answer.h"

static const char *TAG = "pet_setup";

// With any other length the driver refuses to open the network.
_Static_assert(sizeof(CONFIG_PET_SETUP_AP_PASSWORD) == 1 ||
                   (sizeof(CONFIG_PET_SETUP_AP_PASSWORD) > 8 && sizeof(CONFIG_PET_SETUP_AP_PASSWORD) <= 64),
               "CONFIG_PET_SETUP_AP_PASSWORD must be empty or have 8 to 63 characters");

static esp_netif_t *s_ap;
static struct udp_pcb *s_dns;  // only for the TCP/IP task

static uint32_t ap_address(void)
{
    esp_netif_ip_info_t ip = {0};
    if (s_ap) esp_netif_get_ip_info(s_ap, &ip);
    return ip.ip.addr;
}

// Runs on the TCP/IP task, which has a small stack.
static void dns_query(void *arg, struct udp_pcb *pcb, struct pbuf *query, const ip_addr_t *from, u16_t port)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, DNS_BUF_SIZE, PBUF_RAM);  // in one piece
    if (p) {
        size_t len = pbuf_copy_partial(query, p->payload, DNS_BUF_SIZE, 0);
        len = dns_answer(p->payload, len, DNS_BUF_SIZE, ip_2_ip4(&pcb->local_ip)->addr);
        if (len) {
            pbuf_realloc(p, len);
            udp_sendto(pcb, p, from, port);
        }
        pbuf_free(p);
    }
    pbuf_free(query);
}

static esp_err_t dns_open(void *address)
{
    if (s_dns) return ESP_OK;
    struct udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) return ESP_ERR_NO_MEM;
    // Not on the station side: this must not answer the home network.
    ip_addr_t a;
    ip_addr_set_ip4_u32_val(a, *(uint32_t *)address);
    if (udp_bind(pcb, &a, 53) != ERR_OK) {
        udp_remove(pcb);
        return ESP_FAIL;
    }
    udp_recv(pcb, dns_query, NULL);
    s_dns = pcb;
    return ESP_OK;
}

static esp_err_t dns_close(void *arg)
{
    if (s_dns) udp_remove(s_dns);
    s_dns = NULL;
    return ESP_OK;
}

esp_err_t pet_setup_init(void)
{
    s_ap = esp_netif_create_default_wifi_ap();
    return s_ap ? ESP_OK : ESP_FAIL;
}

esp_err_t pet_setup_open(void)
{
    wifi_config_t c = {.ap = {.max_connection = 4, .authmode = WIFI_AUTH_OPEN}};
    strlcpy((char *)c.ap.ssid, pet_id(), sizeof(c.ap.ssid));
    c.ap.ssid_len = strlen((char *)c.ap.ssid);
    if (CONFIG_PET_SETUP_AP_PASSWORD[0]) {
        strlcpy((char *)c.ap.password, CONFIG_PET_SETUP_AP_PASSWORD, sizeof(c.ap.password));
        c.ap.authmode = WIFI_AUTH_WPA2_PSK;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &c), TAG, "access point");

    // Without DNS the page still works, but does not open by itself.
    uint32_t address = ap_address();
    esp_err_t err = address ? esp_netif_tcpip_exec(dns_open, &address) : ESP_ERR_INVALID_STATE;
    if (err != ESP_OK) ESP_LOGE(TAG, "DNS: %s", esp_err_to_name(err));
    return ESP_OK;
}

void pet_setup_close(void)
{
    esp_netif_tcpip_exec(dns_close, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
}

int pet_setup_clients(void)
{
    wifi_sta_list_t list;
    return esp_wifi_ap_get_sta_list(&list) == ESP_OK ? list.num : 0;
}

bool pet_net_setup_url(int socket, char *url, size_t len)
{
    struct sockaddr_storage a;
    socklen_t n = sizeof(a);
    uint32_t local = 0;
    if (getsockname(socket, (struct sockaddr *)&a, &n)) return false;
    if (a.ss_family == AF_INET) local = ((struct sockaddr_in *)&a)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    // The server listens on IPv6, where an IPv4 address is in the last 4 bytes.
    if (a.ss_family == AF_INET6) memcpy(&local, (uint8_t *)&((struct sockaddr_in6 *)&a)->sin6_addr + 12, 4);
#endif
    if (!local || local != ap_address()) return false;
    esp_ip4_addr_t ip = {.addr = local};
    snprintf(url, len, "http://" IPSTR "/pet", IP2STR(&ip));
    return true;
}
