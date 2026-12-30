// esp_pet: WiFi setup and recovery, MQTT, OTA and crash recovery for ESP-IDF.
//
// Register settings, commands, subscriptions and entities first, then call
// pet_start() as early as possible: code that runs before it is not covered by
// safe mode.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_event.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- lifecycle

// Starts everything and then calls app_start on the calling task. Does not
// wait for the network.
//
// Create your tasks in app_start and return: a new image is not confirmed before
// it returns, and is rolled back in the end. Not called in safe mode. May be NULL.
//
// The device's name and version come from the app image: project() in
// CMakeLists.txt, which must be [a-z0-9-] and at most 24 characters, and PROJECT_VER.
esp_err_t pet_start(void (*app_start)(void));

const char *pet_id(void);         // "<project>-<last 3 MAC bytes>"
bool pet_in_safe_mode(void);
bool pet_is_online(void);         // has an IP address

// Restarts after a delay, so that a pending reply can still be sent.
void pet_restart(uint32_t delay_ms);

ESP_EVENT_DECLARE_BASE(PET_EVENT);
typedef enum {
    PET_EVENT_NET_STATE,          // const char *: new state name
    PET_EVENT_MQTT_CONNECTED,
    PET_EVENT_MQTT_DISCONNECTED,
    PET_EVENT_SETTING_CHANGED,    // const char *: key
    PET_EVENT_OTA_STARTED,        // stop timing-critical work: flash writes stall both cores
    PET_EVENT_OTA_FAILED,
    PET_EVENT_RESTARTING,
} pet_event_t;

// ----------------------------------------------------------------- settings

typedef enum { PET_BOOL, PET_INT, PET_FLOAT, PET_STRING } pet_type_t;

// Must stay valid forever: use a static const.
typedef struct {
    const char *key;            // at most 15 characters
    pet_type_t type;
    const char *help;
    const char *def;            // default, as text
    double min, max;            // numbers: ignored when both are 0. Strings: max length
    bool secret;                // never readable over the network
    // Runs on the task that made the change: that of the HTTP server, MQTT or the
    // serial port, or the one that called pet_set(). So return quickly.
    void (*on_change)(const char *key);
} pet_setting_t;

esp_err_t pet_register_setting(const pet_setting_t *setting);  // before pet_start()

// Saved values are only there after pet_start() has begun, so in app_start and later.
// Before that, these return the default and log a warning.

int64_t pet_get_int(const char *key);
bool pet_get_bool(const char *key);
double pet_get_float(const char *key);
// Always terminates buf. Returns ESP_ERR_INVALID_SIZE if the value was cut.
esp_err_t pet_get_string(const char *key, char *buf, size_t len);
esp_err_t pet_set(const char *key, const char *value);  // validates and saves

// ----------------------------------------------------------------- commands

typedef struct {
    const char *name;
    pet_type_t type;
    const char *help;
    bool required;
} pet_arg_t;

// `args` is a validated object: numbers and booleans sent as text have been
// converted. Add reply fields to `result`. Runs on the HTTP,
// MQTT or serial task, so return quickly and leave long work to an app task:
// one that takes 10 s or more can restart the device.
typedef esp_err_t (*pet_command_fn_t)(const cJSON *args, cJSON *result, void *ctx);

// Must stay valid forever: use a static const.
typedef struct {
    const char *name;
    const char *help;
    const pet_arg_t *args;
    size_t arg_count;
    pet_command_fn_t handler;
    void *ctx;
    bool in_safe_mode;          // usable when app_start has not run
    bool any_args;              // the handler checks the arguments itself, and `args` is not used
} pet_command_t;

// A command named "identify", without arguments, should make the device show itself,
// such as by blinking an LED. `espet gui` has a button for it.
esp_err_t pet_register_command(const pet_command_t *command);

// --------------------------------------------------------------------- MQTT

// With CONFIG_PET_MQTT=n these do nothing and return ESP_ERR_NOT_SUPPORTED, and so
// does pet_ha_add_entity() with CONFIG_PET_HA=n.

// Payload is not terminated. Runs on the MQTT task.
typedef void (*pet_mqtt_fn_t)(const char *topic, const char *data, size_t len, void *ctx);

#if CONFIG_PET_MQTT
// Restored on every reconnect. `topic` may use + and #, and is copied.
esp_err_t pet_mqtt_subscribe(const char *topic, int qos, pet_mqtt_fn_t fn, void *ctx);
// ESP_ERR_INVALID_STATE while disconnected; nothing is queued.
esp_err_t pet_mqtt_publish(const char *topic, const void *data, size_t len, int qos, bool retain);
bool pet_mqtt_connected(void);
#else
static inline esp_err_t pet_mqtt_subscribe(const char *topic, int qos, pet_mqtt_fn_t fn, void *ctx)
{
    return ESP_ERR_NOT_SUPPORTED;
}
static inline esp_err_t pet_mqtt_publish(const char *topic, const void *data, size_t len, int qos, bool retain)
{
    return ESP_ERR_NOT_SUPPORTED;
}
static inline bool pet_mqtt_connected(void) { return false; }
#endif
// Writes "pet/<id>/<suffix>" and returns buf.
const char *pet_topic(char *buf, size_t len, const char *suffix);

#if CONFIG_PET_HA
// Adds a Home Assistant entity. `json` is the body of an MQTT discovery
// component, e.g. {"p":"sensor","name":"Lux","stat_t":"{base}/lux"}.
// {base} becomes "pet/<id>". unique_id is filled in. Strings are not copied.
esp_err_t pet_ha_add_entity(const char *object_id, const char *json);
#else
static inline esp_err_t pet_ha_add_entity(const char *object_id, const char *json) { return ESP_ERR_NOT_SUPPORTED; }
#endif

// ------------------------------------------------------------------- health

typedef int pet_health_t;
// A new image is confirmed once every registered check has been fed at least once.
// Register in app_start, not in the task being watched: one registered late can be
// missed. Returns a negative value when out of slots.
pet_health_t pet_health_register(const char *name);
// From now on the check must be fed at least this often, or the device crashes on
// purpose. The core dump then shows what every task was doing. There is no such
// deadline before this call, so make it in the task, once its setup is done. To
// catch a setup that hangs too, first set a longer one in app_start. Each call
// restarts the time, but does not count as feeding. 0 removes the deadline.
void pet_health_set_timeout(pet_health_t check, uint32_t timeout_ms);
void pet_health_feed(pet_health_t check);

// --------------------------------------------------------------------- HTTP

// httpd_handle_t of the shared server. Add routes to it in app_start or later.
// "/" leads to the setup page unless the app takes it. NULL before pet_start(),
// or if the server could not start. It handles one request at a time, and the
// device restarts if a route takes longer than CONFIG_PET_HTTP_STUCK_S.
void *pet_http_server(void);

#ifdef __cplusplus
}
#endif
