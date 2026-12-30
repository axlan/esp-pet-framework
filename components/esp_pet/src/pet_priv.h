#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_pet.h"
#include "pet_record.h"

#define PET_API_VERSION 1
#define PET_APP_NVS "app_nvs"

// features
//
// Each part of the framework describes itself with one of these. FEATURES in
// pet_core.c lists them, and is the only place that knows them all.
typedef enum {
    PET_SIGNAL_NAME,          // the device's friendly name changed
    PET_SIGNAL_OTA,           // progress, another release, or an image was confirmed
    PET_SIGNAL_PULL_FAILED,   // const char *: why
    PET_SIGNAL_CRASH,         // the saved crash was erased
    PET_SIGNAL_MQTT_UP,       // connected
    PET_SIGNAL_MQTT_MESSAGE,  // const pet_message_t *
    PET_SIGNAL_RESTART,       // about to
} pet_signal_t;
typedef struct {
    const char *topic, *data;
    size_t len;
} pet_message_t;
typedef struct {
    const pet_setting_t *settings;
    size_t setting_count;
    const pet_command_t *commands;
    size_t command_count;
    void (*init)(void);             // settings are loaded, and the network is not up yet
    void (*tick)(uint32_t now);     // about once a second, on the supervisor task
    void (*on_signal)(pet_signal_t signal, const void *data);
} pet_feature_t;

// Exact compile-time builtin setting counts, checked by _Static_assert in each module.
#define PET_CONFIG_SETTINGS 1
#if CONFIG_PET_MQTT
#define PET_MQTT_SETTINGS 5
#else
#define PET_MQTT_SETTINGS 0
#endif
#if CONFIG_PET_HA
#define PET_HA_SETTINGS 1
#else
#define PET_HA_SETTINGS 0
#endif
#if CONFIG_PET_LOG
#define PET_LOG_SETTINGS 3
#else
#define PET_LOG_SETTINGS 0
#endif
#if CONFIG_PET_TRACE_TASKS
#define PET_TRACE_SETTINGS 1
#else
#define PET_TRACE_SETTINGS 0
#endif
#define PET_BUILTIN_SETTINGS \
    (PET_CONFIG_SETTINGS + PET_MQTT_SETTINGS + PET_HA_SETTINGS + PET_LOG_SETTINGS + PET_TRACE_SETTINGS)

const pet_feature_t *pet_feature(size_t n);  // NULL after the last one
// Tells every feature, at once and on this task. Unlike PET_EVENT, which is for the
// app, nothing gets lost and no small stack of another task has to do the work.
void pet_signal(pet_signal_t signal, const void *data);

#define PET_SETTINGS(a) .settings = a, .setting_count = sizeof(a) / sizeof((a)[0])
#define PET_COMMANDS(a) .commands = a, .command_count = sizeof(a) / sizeof((a)[0])
#define PET_ARGS(a) .args = a, .arg_count = sizeof(a) / sizeof((a)[0])
#define PET_HANDLER(fn) static esp_err_t fn(const cJSON *args, cJSON *result, void *ctx)
// The framework's own commands all work in safe mode.
#define PET_CMD(n, h, fn, ...) {.name = n, .help = h, .handler = fn, .in_safe_mode = true, ##__VA_ARGS__}

static inline const char *pet_str_arg(const cJSON *args, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, name));
}

// core
const pet_config_t *pet_cfg(void);
const char *pet_version(void);
uint32_t pet_now_ms(void);               // wraps after 49 days
uint32_t pet_uptime_s(void);
uint32_t pet_boot_id(void);              // differs on every boot
void pet_wake(void);                     // run the supervisor now
void pet_post(pet_event_t id, const void *data, size_t len);
void pet_info_json(cJSON *out);
void pet_restart_safe(uint32_t delay_ms);
void pet_restart_app(uint32_t delay_ms);  // leaves safe mode
esp_err_t pet_clear_app(void);
esp_err_t pet_factory_reset(void);
bool pet_erasing(void);                  // settings are erased at the coming restart, so do not take new ones
bool pet_image_pending(void);
void pet_note_offline_ota(void);         // image arrived without WiFi

// crash
void pet_crash_init(void);
bool pet_crash_saved(void);
esp_err_t pet_crash_json(cJSON *out);    // ESP_ERR_NOT_FOUND if there is none

// log
void pet_log_init(void);
size_t pet_log_read(bool more, uint32_t from, pet_record_part_t *out, size_t room);    // see pet_record_read()

// trace
size_t pet_trace_read(bool more, uint32_t from, pet_record_part_t *out, size_t room);

// net: pet_net.c, or pet_net_qemu.c in its place
#define PET_NET_COMMANDS 5
extern const pet_command_t pet_net_commands[PET_NET_COMMANDS];
esp_err_t pet_net_start(void);
const char *pet_net_state(void);
void pet_net_request_setup(void);
bool pet_net_setup_open(void);
int pet_net_setup_clients(void);
esp_err_t pet_net_add(const char *ssid, const char *password, int priority);
esp_err_t pet_net_forget(const char *ssid);   // NULL: all
void pet_net_list(cJSON *array);
esp_err_t pet_net_scan(cJSON *array);         // takes a few seconds
void pet_net_info(cJSON *out);
int pet_net_rssi(void);
// If `socket` belongs to someone on the setup network: the address of the page.
bool pet_net_setup_url(int socket, char *url, size_t len);

// http
esp_err_t pet_http_start(void);
void pet_http_busy(void);                // for the server's task, during long work
extern const char pet_page_start[] asm("_binary_index_html_start");
extern const char pet_page_end[] asm("_binary_index_html_end");

// config
esp_err_t pet_config_load(void);
void pet_config_values(cJSON *out);
void pet_config_schema(cJSON *out);
// All-or-nothing. On failure, err explains why.
esp_err_t pet_config_patch(const cJSON *patch, char *err, size_t err_len);

// commands
// Runs a command with parsed JSON args. Returns the {ok, result|error} reply and
// sets *status (if non-NULL) to the underlying esp_err_t.
cJSON *pet_cmd_call(const char *name, cJSON *args, esp_err_t *status);
// Runs a command given as text. Returns the reply: cmd, ok, and result or error,
// with the request's _id if it has one. `args`: JSON, or empty for none.
cJSON *pet_cmd_reply(const char *name, const char *args, size_t len);
void pet_schema(cJSON *out);             // settings and commands
const char *pet_type_name(pet_type_t t);

// mqtt
#if CONFIG_PET_MQTT
bool pet_mqtt_configured(void);
#else
static inline bool pet_mqtt_configured(void) { return false; }
#endif
void pet_mqtt_reconfigure(void);
// Until the next disconnect. The caller runs again on every connect.
void pet_mqtt_subscribe_now(const char *topic, int qos);
esp_err_t pet_mqtt_publish_json(const char *suffix, const cJSON *json, bool retain);

// serial
esp_err_t pet_serial_start(void);

// ota
//
// An update: pet_ota_claim(), pet_ota_open(), pet_ota_write() until all of the image
// is there, pet_ota_finish(). Only one can run at a time.
typedef struct pet_ota_writer pet_ota_writer_t;
bool pet_ota_claim(char *err, size_t err_len);
void pet_ota_release(void);            // after a claim, if pet_ota_open() did not succeed
esp_err_t pet_ota_open(pet_ota_writer_t **out, size_t size, bool force, char *err, size_t err_len);
esp_err_t pet_ota_write(pet_ota_writer_t *w, const void *data, size_t len, char *err, size_t err_len);
// expected_sha: 64 hex digits of the hash appended to the image, or NULL. This and
// pet_ota_abort() also release the claim.
esp_err_t pet_ota_finish(pet_ota_writer_t *w, const char *expected_sha, char *err, size_t err_len);
void pet_ota_abort(pet_ota_writer_t *w);
void pet_ota_init(void);
bool pet_ota_can_rollback(void);       // quick
bool pet_ota_rollback_verified(void);  // slow, checks the whole image
void pet_ota_rollback(void);           // returns only if it failed
bool pet_ota_busy(void);
int pet_ota_percent(void);             // -1 when idle
void pet_ota_info(cJSON *out);

// ota: only the sectors that are not in the other slot yet. `out` is the writer for
// the image, which this does not close.
#define PET_OTA_SECTOR 4096
typedef struct pet_ota_sectors pet_ota_sectors_t;
pet_ota_sectors_t *pet_ota_sectors_open(pet_ota_writer_t *out, size_t size, const char *base, char *err, size_t err_len);
esp_err_t pet_ota_sectors_write(pet_ota_sectors_t *s, const void *data, size_t len, char *err, size_t err_len);
esp_err_t pet_ota_sectors_close(pet_ota_sectors_t *s, bool finish, char *err, size_t err_len);
// What it needs of the writer, in place of pet_ota_write(). `head` is the start of the
// image. Erases only the first sector. After the others, the first one is written last.
bool pet_ota_other_id(char out[65]);  // SHA-256 of the ELF file of what is in the other slot
esp_err_t pet_ota_begin_changed(pet_ota_writer_t *w, const uint8_t *head, char *err, size_t err_len);
esp_err_t pet_ota_put(pet_ota_writer_t *w, size_t at, const uint8_t *sector, size_t erase, char *err, size_t err_len);

// ota: downloads
void pet_pull_version(char *out, size_t len);  // of the announced release, or empty

// health
bool pet_health_ok(const char **late);   // false: `late` missed its deadline
bool pet_health_all_fed(void);           // every check has been fed at least once
