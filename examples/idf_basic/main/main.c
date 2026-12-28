// The smallest useful esp_pet app: a counter with a setting, a command, a
// Home Assistant sensor and a health check. The `crash` and `hang` commands
// exist to exercise recovery.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_pet.h"
#include "esp_pet_trace.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "basic";
static atomic_int s_count;
static atomic_bool s_hang;

static const pet_setting_t PERIOD = {
    .key = "period_ms", .type = PET_INT, .help = "Counting period in ms", .def = "1000", .min = 10, .max = 5000,
};
static const pet_setting_t CRASH_AT_START = {
    .key = "crash_at_start", .type = PET_BOOL, .help = "Crash when the app starts", .def = "false",
};

static esp_err_t set_count(const cJSON *args, cJSON *result, void *ctx)
{
    s_count = cJSON_GetObjectItem(args, "value")->valueint;
    cJSON_AddNumberToObject(result, "count", s_count);
    return ESP_OK;
}
static const pet_arg_t SET_COUNT_ARGS[] = {{"value", PET_INT, "New count", true}};
static const pet_command_t SET_COUNT = {
    .name = "set-count", .help = "Set the counter", .args = SET_COUNT_ARGS, .arg_count = 1, .handler = set_count,
};

static esp_err_t crash(const cJSON *args, cJSON *result, void *ctx) { abort(); }
static const pet_command_t CRASH = {.name = "crash", .help = "Crash now", .handler = crash};

static esp_err_t hang(const cJSON *args, cJSON *result, void *ctx)
{
    s_hang = true;
    return ESP_OK;
}
static const pet_command_t HANG = {.name = "hang", .help = "Stop the app loop", .handler = hang};

static void count_task(void *arg)
{
    pet_health_t health = (pet_health_t)(intptr_t)arg;
    char topic[64], text[16];
    pet_topic(topic, sizeof(topic), "count");
    while (!s_hang) {
        int n = snprintf(text, sizeof(text), "%d", (int)++s_count);
        PET_TRACE_VALUE("count", (int)s_count);
        {
            PET_TRACE_SCOPE("publish");
            pet_mqtt_publish(topic, text, n, 0, false);  // fails while offline, which is fine
        }
        pet_health_feed(health);
        vTaskDelay(pdMS_TO_TICKS(pet_get_int("period_ms")));
    }
    vTaskSuspend(NULL);
}

static void app_start(void)
{
    if (pet_get_bool("crash_at_start")) abort();
    ESP_LOGI(TAG, "app running");
    pet_health_t health = pet_health_register("counter", 15000);
    xTaskCreate(count_task, "count", 4096, (void *)(intptr_t)health, 5, NULL);
}

void app_main(void)
{
    pet_register_setting(&PERIOD);
    pet_register_setting(&CRASH_AT_START);
    pet_register_command(&SET_COUNT);
    pet_register_command(&CRASH);
    pet_register_command(&HANG);
    pet_ha_add_entity("count", "{\"p\":\"sensor\",\"name\":\"Count\",\"stat_t\":\"{base}/count\","
                               "\"avty_t\":\"{base}/status\"}");
    pet_config_t cfg = PET_DEFAULTS("pet-basic", NULL);
    cfg.app_start = app_start;
    ESP_ERROR_CHECK(pet_start(&cfg));
}
