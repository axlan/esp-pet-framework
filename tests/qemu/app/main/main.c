// App for tests/qemu. The harness patches the version in the image, and the
// version selects how the app misbehaves, so one build covers every case.
#define LOG_LOCAL_LEVEL ESP_LOG_DEBUG  // compiled in, but not logged by default
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_pet.h"
#include "esp_pet_trace.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/timer_group_reg.h"

// QEMU keeps an interrupt that is active during a restart active for ever, and
// the next run then never gets past it. Real chips reset their peripherals. So
// silence the two that are in use, just before every restart and panic.
void __real_esp_restart_noos(void) __attribute__((noreturn));
void IRAM_ATTR __attribute__((noreturn)) __wrap_esp_restart_noos(void)
{
    REG_WRITE(DR_REG_EMAC_BASE + 0, 0xa000);  // Ethernet: stop receiving,
    REG_WRITE(DR_REG_EMAC_BASE + 4, 0x7f);    // acknowledge,
    REG_WRITE(DR_REG_EMAC_BASE + 8, 0);       // mask
    REG_CLR_BIT(TIMG_LACTCONFIG_REG(0), TIMG_LACT_ALARM_EN);
    REG_WRITE(TIMG_INT_CLR_TIMERS_REG(0), TIMG_LACT_INT_CLR);
    REG_CLR_BIT(TIMG_INT_ENA_TIMERS_REG(0), TIMG_LACT_INT_ENA);
    __real_esp_restart_noos();
}

static atomic_bool s_stop;

static const pet_setting_t LEVEL = {
    .key = "level", .type = PET_INT, .help = "A number", .def = "7", .min = 0, .max = 100,
};
static const pet_setting_t BIG = {.key = "big", .type = PET_INT, .help = "A large number", .def = "0"};
// The label "restart" acts like a setting that needs a restart, in an app that saves something before it.
static bool restart_wanted(void)
{
    char label[16];
    pet_get_string("label", label, sizeof(label));
    return !strcmp(label, "restart");
}
static void label_changed(const char *key)
{
    if (restart_wanted()) pet_restart(3000);
}
static void on_restarting(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (restart_wanted()) pet_set("big", "77");
}
static const pet_setting_t LABEL = {
    .key = "label", .type = PET_STRING, .help = "Text", .def = "none", .on_change = label_changed,
};
static const pet_setting_t CRASH_AT_START = {
    .key = "crash_at_start", .type = PET_BOOL, .help = "Crash when the app starts", .def = "false",
};

static esp_err_t echo(const cJSON *args, cJSON *result, void *ctx)
{
    cJSON_AddNumberToObject(result, "value", cJSON_GetObjectItem(args, "value")->valueint);
    return ESP_OK;
}
static const pet_arg_t ECHO_ARGS[] = {{"value", PET_INT, "Any number", true}};
static const pet_command_t ECHO = {
    .name = "echo", .help = "Return the value", .args = ECHO_ARGS, .arg_count = 1, .handler = echo,
};

static void crash_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(200));  // lets the reply out
    abort();
}
static esp_err_t crash(const cJSON *args, cJSON *result, void *ctx)
{
    return xTaskCreate(crash_task, "crash", 2048, NULL, 5, NULL) == pdPASS ? ESP_OK : ESP_FAIL;
}
static const pet_command_t CRASH = {.name = "crash", .help = "Crash now", .handler = crash, .in_safe_mode = true};

void trace_from_cpp(void);
static esp_err_t trace(const cJSON *args, cJSON *result, void *ctx)
{
    PET_TRACE_SCOPE("trace command");
    const volatile uint8_t small = 200;
    PET_TRACE_VALUE("small", small);
    PET_TRACE_VALUE("sum", 1.25 + small);
    PET_TRACE_EVENT("nothing special");
    ESP_LOGW("test", "a warning, %d", 7);
    trace_from_cpp();
    return ESP_OK;
}
static const pet_command_t TRACE = {.name = "trace", .help = "Record one of everything", .handler = trace};

static esp_err_t log_all(const cJSON *args, cJSON *result, void *ctx)
{
    static char tag[] = "ram tag";  // not a constant
    char text[] = {'n', 'o', ' ', 'e', 'n', 'd'};
    static char longest[300];
    memset(longest, 'x', sizeof(longest) - 1);
    ESP_LOGE("test", "%d %u %5d|%-5d|%05d %x %#X %o %c %%", -1, 4000000000u, 42, 42, 42, 255, 255, 8, 'c');
    ESP_LOGW("test", "%hhd %hu %ld %lld %llx %zu %p", 300, 70000, -5L, -(1LL << 40), 1ULL << 63, sizeof(text), text);
    ESP_LOGI("test", "%f %.2f %8.3f|%e %g %+.1f", 1.5, 2.005, -3.14159, 12345.678, 0.0001, 7.25);
    ESP_LOGI(tag, "%s|%10s|%-10s|%.3s|%.*s|%*d", "constant", tag, "left", "cut off", 6, text, 6, 1);
    ESP_LOGD("test", "for debugging");
    ESP_LOGI("test", "%a is rare", 1.0);
    ESP_LOGI("test", "%s", longest);
    esp_log_write(ESP_LOG_INFO, "test", "no prefix %d\n", 5);
    return ESP_OK;
}
static const pet_command_t LOG_ALL = {.name = "log-all", .help = "Log one of everything", .handler = log_all};

static esp_err_t hang(const cJSON *args, cJSON *result, void *ctx)
{
    s_stop = true;
    return ESP_OK;
}
static const pet_command_t HANG = {.name = "hang", .help = "Stop feeding", .handler = hang};

static esp_err_t block(const cJSON *args, cJSON *result, void *ctx)
{
    vTaskDelay(portMAX_DELAY);  // the watchdog sees nothing wrong with this
    return ESP_OK;
}
static const pet_command_t BLOCK = {.name = "block", .help = "Never return", .handler = block};

// Uses up the app's NVS partition, except for gaps that fit a number but not a
// long text.
static atomic_bool s_full;
static void fill_task(void *arg)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open_from_partition("app_nvs", "ballast", NVS_READWRITE, &h));
    char key[16];
    int n = 0;
    static char text[3500];
    for (size_t len = sizeof(text) - 1; len > 100; len /= 2) {
        memset(text, 'x', len);
        text[len] = 0;
        do snprintf(key, sizeof(key), "k%d", n++);
        while (nvs_set_str(h, key, text) == ESP_OK);
    }
    nvs_close(h);
    s_full = true;
    vTaskDelete(NULL);
}
static esp_err_t fill(const cJSON *args, cJSON *result, void *ctx)
{
    static bool started;  // emulated flash is too slow to do this here
    if (!started) started = xTaskCreate(fill_task, "fill", 4096, NULL, 3, NULL) == pdPASS;
    cJSON_AddBoolToObject(result, "done", s_full);
    return started ? ESP_OK : ESP_ERR_NO_MEM;
}
static const pet_command_t FILL = {.name = "fill", .help = "Fill the settings partition", .handler = fill};

static void flood_task(void *arg)
{
    char topic[64];
    pet_topic(topic, sizeof(topic), "flood");
    for (;;) {
        pet_mqtt_publish(topic, "x", 1, 0, false);
        vTaskDelay(1);
    }
}
static esp_err_t flood(const cJSON *args, cJSON *result, void *ctx)
{
    for (int i = 0; i < 2; i++) xTaskCreate(flood_task, "flood", 3072, NULL, 5 + i, NULL);
    return ESP_OK;
}
static const pet_command_t FLOOD = {.name = "flood", .help = "Publish constantly", .handler = flood};

static void app_task(void *arg)
{
    pet_health_t h = (pet_health_t)(intptr_t)arg;
    if (strstr(esp_app_get_description()->version, "slow")) vTaskDelay(pdMS_TO_TICKS(6000));
    pet_health_set_timeout(h, 3000);
    for (;;) {
        if (!s_stop) pet_health_feed(h);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static esp_err_t get_hello(httpd_req_t *req) { return httpd_resp_sendstr(req, "hello"); }

// The tests make an update large by changing this.
static const volatile char BALLAST[128 * 1024] = "ballast:";

static void app_start(void)
{
    (void)BALLAST[0];
    static const httpd_uri_t route = {.uri = "/hello", .method = HTTP_GET, .handler = get_hello};
    ESP_ERROR_CHECK(httpd_register_uri_handler(pet_http_server(), &route));
    const char *version = esp_app_get_description()->version;
    if (strstr(version, "panic") || pet_get_bool("crash_at_start")) abort();
    if (strstr(version, "hang")) s_stop = true;
    if (strstr(version, "mute")) {
        pet_health_set_timeout(pet_health_register("never fed"), 3600000);  // which is not feeding
        return;
    }
    if (strstr(version, "stuck")) {
        for (;;) vTaskDelay(1000);  // never returns
    }
    if (strstr(version, "slow")) pet_health_feed(pet_health_register("once"));  // and never again
    pet_health_t h = pet_health_register("app");
    xTaskCreate(app_task, "app", 3072, (void *)(intptr_t)h, 5, NULL);
}

void app_main(void)
{
    pet_register_setting(&LEVEL);
    pet_register_setting(&LABEL);
    pet_register_setting(&BIG);
    pet_register_command(&FILL);
    pet_register_command(&FLOOD);
    pet_register_setting(&CRASH_AT_START);
    pet_register_command(&ECHO);
    pet_register_command(&CRASH);
    pet_register_command(&HANG);
    pet_register_command(&BLOCK);
    pet_register_command(&TRACE);
    pet_register_command(&LOG_ALL);
    ESP_ERROR_CHECK(pet_start(app_start));
    ESP_ERROR_CHECK(esp_event_handler_register(PET_EVENT, PET_EVENT_RESTARTING, on_restarting, NULL));
}
