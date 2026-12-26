// The setup access point, and a DNS server that makes phones open the setup page.
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "pet_priv.h"
#include "pet_setup.h"
#include "policy/dns_answer.h"

static const char *TAG = "pet_setup";

static esp_netif_t *s_ap;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_open, s_dns_task;  // guarded by s_lock

static uint32_t ap_address(void)
{
    esp_netif_ip_info_t ip = {0};
    if (s_ap) esp_netif_get_ip_info(s_ap, &ip);
    return ip.ip.addr;
}

static int dns_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    struct timeval wait = {.tv_sec = 1};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    // Not on the station side: this must not answer the home network.
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = ap_address()};
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0) return fd;
    close(fd);
    return -1;
}

static void dns_task(void *arg)
{
    uint8_t buf[DNS_BUF_SIZE];
    int fd = -1;
    for (;;) {
        portENTER_CRITICAL(&s_lock);
        bool open = s_open;
        portEXIT_CRITICAL(&s_lock);
        if (!open) {
            if (fd >= 0) close(fd);
            fd = -1;
            // Setup may have been opened again in the meantime.
            portENTER_CRITICAL(&s_lock);
            bool stop = !s_open;
            if (stop) s_dns_task = false;
            portEXIT_CRITICAL(&s_lock);
            if (stop) vTaskDelete(NULL);
        }
        if (fd < 0 && (fd = dns_socket()) < 0) {
            ESP_LOGW(TAG, "DNS: %s", strerror(errno));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) continue;
        size_t reply = dns_answer(buf, n, sizeof(buf), ap_address());
        if (reply) sendto(fd, buf, reply, 0, (struct sockaddr *)&from, from_len);
    }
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

    portENTER_CRITICAL(&s_lock);
    s_open = true;
    bool start = !s_dns_task;
    s_dns_task = true;
    portEXIT_CRITICAL(&s_lock);
    // Without DNS the page still works, but does not open by itself.
    if (start && xTaskCreate(dns_task, "pet_dns", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for DNS");
        portENTER_CRITICAL(&s_lock);
        s_dns_task = false;
        portEXIT_CRITICAL(&s_lock);
    }
    return ESP_OK;
}

void pet_setup_close(void)
{
    portENTER_CRITICAL(&s_lock);
    s_open = false;
    portEXIT_CRITICAL(&s_lock);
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
