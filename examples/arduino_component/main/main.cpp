// Arduino code on top of esp_pet. Use the Arduino APIs for pins, displays and
// sensors, but leave WiFi, mDNS and OTA to esp_pet.
#include <Arduino.h>
#include <esp_pet.h>

static const pet_setting_t BLINK_MS = {
    .key = "blink_ms", .type = PET_INT, .help = "Blink period in ms", .def = "500", .min = 50, .max = 5000,
    .secret = false, .on_change = nullptr,
};
static const int LED_PIN = 2;

static void setup_app() { pinMode(LED_PIN, OUTPUT); }

static void loop_app()
{
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    delay(pet_get_int("blink_ms"));
}

static void arduino_task(void *arg)
{
    pet_health_t health = (pet_health_t)(intptr_t)arg;
    setup_app();
    for (;;) {
        loop_app();
        pet_health_feed(health);
    }
}

// Not called in safe mode, so a crash in Arduino code cannot lock you out.
static void app_start()
{
    initArduino();
    pet_health_t health = pet_health_register("loop", 30000);
    xTaskCreatePinnedToCore(arduino_task, "arduino", 8192, (void *)(intptr_t)health, 1, nullptr, CONFIG_ARDUINO_RUNNING_CORE);
}

extern "C" void app_main()
{
    pet_register_setting(&BLINK_MS);
    pet_config_t cfg = PET_DEFAULTS("pet-arduino", nullptr);
    cfg.app_start = app_start;
    ESP_ERROR_CHECK(pet_start(&cfg));
}
