// Commands about the device as a whole.
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pet_priv.h"

PET_HANDLER(cmd_reboot)
{
    pet_restart_app(500);
    return ESP_OK;
}

PET_HANDLER(cmd_safe_mode)
{
    pet_restart_safe(500);
    return ESP_OK;
}

PET_HANDLER(cmd_clear_app) { return pet_clear_app(); }
PET_HANDLER(cmd_factory_reset) { return pet_factory_reset(); }

PET_HANDLER(cmd_identify)
{
    if (!pet_cfg()->on_identify) return ESP_ERR_NOT_SUPPORTED;
    pet_cfg()->on_identify();
    return ESP_OK;
}

PET_HANDLER(cmd_info)
{
    pet_info_json(result);
    return ESP_OK;
}

PET_HANDLER(cmd_schema)
{
    pet_schema(result);
    return ESP_OK;
}

PET_HANDLER(cmd_tasks)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *t = calloc(n, sizeof(*t));
    if (!t) return ESP_ERR_NO_MEM;
    configRUN_TIME_COUNTER_TYPE total = 0;
    n = uxTaskGetSystemState(t, n, &total);
    cJSON *list = cJSON_AddArrayToObject(result, "tasks");
    for (UBaseType_t i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", t[i].pcTaskName);
        cJSON_AddNumberToObject(o, "priority", t[i].uxCurrentPriority);
        cJSON_AddNumberToObject(o, "stack_free", t[i].usStackHighWaterMark);
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        // Microseconds since boot. The host samples twice to get a rate.
        cJSON_AddNumberToObject(o, "runtime", t[i].ulRunTimeCounter);
#endif
        cJSON_AddItemToArray(list, o);
    }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    cJSON_AddNumberToObject(result, "total", total);
#endif
    free(t);
    return ESP_OK;
#else
    cJSON_AddStringToObject(result, "error", "build with CONFIG_FREERTOS_USE_TRACE_FACILITY=y");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static const pet_command_t COMMANDS[] = {
    PET_CMD("reboot", "Restart, leaving safe mode", cmd_reboot),
    PET_CMD("safe-mode", "Restart without the app", cmd_safe_mode),
    PET_CMD("clear-app", "Erase app settings, keep WiFi and MQTT, and restart", cmd_clear_app),
    PET_CMD("factory-reset", "Erase everything and restart", cmd_factory_reset),
    PET_CMD("identify", "Make the device show itself", cmd_identify),
    PET_CMD("info", "Show the device's status", cmd_info),
    PET_CMD("schema", "Describe every setting and command", cmd_schema),
    PET_CMD("tasks", "Task list with stack and CPU use", cmd_tasks),
};
const pet_feature_t pet_feature_core = {PET_COMMANDS(COMMANDS)};
