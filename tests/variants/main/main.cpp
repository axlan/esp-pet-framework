// Uses the parts of esp_pet that can be left out. An app does not have to change for that.
#include "esp_check.h"
#include "esp_pet.h"
#include "esp_pet_trace.h"

static void on_message(const char *topic, const char *data, size_t len, void *ctx) {}

static void app_start(void)
{
    char topic[64];
    PET_TRACE_EVENT("started");
    PET_TRACE_VALUE("level", (int)pet_get_int("level"));
    ESP_ERROR_CHECK(pet_mqtt_publish(pet_topic(topic, sizeof(topic), "x"), "1", 1, 0, false) == ESP_ERR_NOT_SUPPORTED ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(pet_mqtt_connected() ? ESP_FAIL : ESP_OK);
}

extern "C" void app_main(void)
{
    // ESP-IDF 6 makes it an error in C++ to leave out a field.
    static const pet_setting_t level = {.key = "level", .type = PET_INT, .help = "Level", .def = "1",
                                        .min = 0, .max = 0, .secret = false, .on_change = nullptr};
    ESP_ERROR_CHECK(pet_register_setting(&level));
    ESP_ERROR_CHECK(pet_mqtt_subscribe("x/#", 0, on_message, nullptr) == ESP_ERR_NOT_SUPPORTED ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(pet_ha_add_entity("x", "{}") == ESP_ERR_NOT_SUPPORTED ? ESP_OK : ESP_FAIL);
    pet_config_t cfg = PET_DEFAULTS("pet-minimal", nullptr);
    cfg.app_start = app_start;
    ESP_ERROR_CHECK(pet_start(&cfg));
}
