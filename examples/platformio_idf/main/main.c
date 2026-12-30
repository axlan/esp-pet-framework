#include "esp_log.h"
#include "esp_pet.h"

static void app_start(void) { ESP_LOGI("app", "running"); }

void app_main(void)
{
    ESP_ERROR_CHECK(pet_start(app_start));
}
