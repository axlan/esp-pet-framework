#include "esp_log.h"
#include "esp_pet.h"

static void app_start(void) { ESP_LOGI("app", "running"); }

void app_main(void)
{
    pet_config_t cfg = PET_DEFAULTS("pet-pio", NULL);
    cfg.app_start = app_start;
    ESP_ERROR_CHECK(pet_start(&cfg));
}
