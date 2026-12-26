// The setup access point. Used by pet_net.c only, from the supervisor task.
#pragma once

#include "esp_err.h"

esp_err_t pet_setup_init(void);  // before esp_wifi_start()
esp_err_t pet_setup_open(void);
void pet_setup_close(void);
int pet_setup_clients(void);
