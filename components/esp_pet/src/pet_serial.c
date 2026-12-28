// Commands over the console's serial port. A request is a line with the name of
// a command and, if it takes arguments, a JSON object:
//   wifi-add {"ssid": "home", "password": "secret", "_id": 1}
// The reply is a line that starts with "@pet ", to tell it from the log.
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pet_priv.h"
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif

static const char *TAG = "pet_serial";

#define MAX_LINE 1024
#define POLL_MS 50  // the drivers buffer a whole line meanwhile
#define REST_MS 20  // after each line: two ticks, so at least one whole one

typedef struct {
    int (*read)(void *buf, size_t len);  // does not wait
    size_t len;
    bool too_long;
    char line[MAX_LINE];
} port_t;

// One call, so that log lines of other tasks cannot end up inside a reply. The
// console copies it to every port it writes to.
static void send_reply(const cJSON *reply)
{
    char *text = cJSON_PrintUnformatted(reply);
    printf("@pet %s\n", text ? text : "{\"ok\":false,\"error\":\"out of memory\"}");
    fflush(stdout);
    cJSON_free(text);
}

static void run_line(char *line)
{
    line += strspn(line, " \t");
    size_t n = strcspn(line, " \t{");
    if (!n) return;
    // Leaves it to the sender to try again after the restart. A cable, unlike a
    // network connection, does not show that one is coming.
    if (pet_erased()) return;
    char name[33];
    snprintf(name, sizeof(name), "%.*s", (int)n, line);
    const char *args = line + n + strspn(line + n, " \t");
    cJSON *reply = pet_cmd_reply(name, args, strlen(args));
    send_reply(reply);
    cJSON_Delete(reply);
}

static void take(port_t *p, char c)
{
    if (c == '\r' || c == '\n') {
        p->line[p->len] = 0;
        bool empty = !p->len && !p->too_long;
        if (p->too_long) printf("@pet {\"ok\":false,\"error\":\"line too long\"}\n");
        else run_line(p->line);
        p->len = 0;
        p->too_long = false;
        // Sending a reply keeps the CPU until the console UART has taken it. A sender
        // that asks again at once would leave no time for lower priorities, such as
        // app_main() during startup and the idle task that feeds the watchdog.
        if (!empty) vTaskDelay(pdMS_TO_TICKS(REST_MS));
    } else if (c == '\b' || c == 0x7F) {  // typed by hand
        if (p->len) p->len--;
    } else if (p->len < MAX_LINE - 1) {
        p->line[p->len++] = c;
    } else {
        p->too_long = true;
    }
}

#if CONFIG_ESP_CONSOLE_UART
static int read_uart(void *buf, size_t len) { return uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, buf, len, 0); }
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
static int read_usb(void *buf, size_t len) { return usb_serial_jtag_read_bytes(buf, len, 0); }
#endif

static port_t s_ports[] = {
#if CONFIG_ESP_CONSOLE_UART
    {.read = read_uart},
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    {.read = read_usb},
#endif
};

static void serial_task(void *arg)
{
    for (;;) {
        bool idle = true;
        for (size_t i = 0; i < sizeof(s_ports) / sizeof(s_ports[0]); i++) {
            char buf[64];
            int n = s_ports[i].read(buf, sizeof(buf));
            for (int j = 0; j < n; j++) take(&s_ports[i], buf[j]);
            if (n > 0) idle = false;
        }
        if (idle) vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t pet_serial_start(void)
{
    esp_err_t err = ESP_OK;
#if CONFIG_ESP_CONSOLE_UART
    // The console keeps writing without the driver, so that logs do not depend on it.
    err = uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, MAX_LINE, 0, 0, NULL, 0);
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    usb_serial_jtag_driver_config_t usb = {.tx_buffer_size = 1024, .rx_buffer_size = MAX_LINE};
    if (err == ESP_OK) err = usb_serial_jtag_driver_install(&usb);
    if (err == ESP_OK) usb_serial_jtag_vfs_use_driver();
#endif
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the app uses the console port itself: %s", esp_err_to_name(err));
        return err;
    }
    return xTaskCreate(serial_task, "pet_serial", CONFIG_PET_SERIAL_STACK, NULL, 4, NULL) == pdPASS ? ESP_OK
                                                                                               : ESP_ERR_NO_MEM;
}
