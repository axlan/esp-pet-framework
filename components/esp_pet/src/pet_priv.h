#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_pet.h"

#define PET_API_VERSION 1
#define PET_APP_NVS "app_nvs"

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
bool pet_erased(void);                    // by either, and about to restart
bool pet_image_pending(void);
void pet_note_offline_ota(void);         // image arrived without WiFi

// crash
void pet_crash_init(void);
bool pet_crash_saved(void);
esp_err_t pet_crash_json(cJSON *out);    // ESP_ERR_NOT_FOUND if there is none
void pet_crash_publish(void);            // or removes it from the broker
esp_err_t pet_crash_clear(void);

// log
void pet_log_init(void);
void pet_log_configure(void);            // apply the setting
size_t pet_log_size(void);
// Text written after *pos, up to pet_log_size(). See text_ring_read().
size_t pet_log_read(uint32_t *pos, char *out, uint32_t *lost);

// trace
#define PET_TRACE_NAME 16
typedef struct {
    char magic[4];
    uint32_t boot_id;
    uint32_t from, head;                 // position of the first record, and of the next one written
    uint64_t tail_time;                  // the time `from` counts from, if records were missed
    char tasks[31][PET_TRACE_NAME];
    uint8_t records[];
} pet_trace_part_t;                      // the host reads this, see trace.py
// Records from `from` on if there are `more` to an earlier part, or else from the
// oldest. Returns the size used of *out, which has `room` for records.
size_t pet_trace_read(bool more, uint32_t from, pet_trace_part_t *out, size_t room);
void pet_trace_configure(void);          // apply the settings
int pet_trace_text_level(void);
void pet_trace_text(const char *text, size_t len);

// net
esp_err_t pet_net_start(void);
void pet_net_tick(void);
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
void pet_net_refresh_name(void);
// If `socket` belongs to someone on the setup network: the address of the page.
bool pet_net_setup_url(int socket, char *url, size_t len);

// http
esp_err_t pet_http_start(void);
void pet_http_tick(uint32_t now);        // checks that the server still answers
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
// Converts text arguments to their declared types in place.
esp_err_t pet_cmd_run(const char *name, cJSON *args, cJSON *result, char *err, size_t err_len);
// Runs a command given as text. Returns the reply: cmd, ok, and result or error,
// with the request's _id if it has one. `args`: JSON, or empty for none.
cJSON *pet_cmd_reply(const char *name, const char *args, size_t len);
// For anything that came over the network. NULL if invalid or nested too deeply.
cJSON *pet_parse_json(const char *text, size_t len);
void pet_cmd_schema(cJSON *out);
void pet_cmd_register_builtin(void);
const char *pet_type_name(pet_type_t t);

// mqtt
void pet_mqtt_init(void);
void pet_mqtt_tick(void);
void pet_mqtt_reconfigure(void);
bool pet_mqtt_configured(void);
// Until the next disconnect. The caller runs again on every connect.
void pet_mqtt_subscribe_now(const char *topic, int qos);
esp_err_t pet_mqtt_publish_json(const char *suffix, const cJSON *json, bool retain);
void pet_mqtt_shutdown(void);            // announce offline before a restart

// serial
esp_err_t pet_serial_start(void);

// home assistant
void pet_ha_on_connected(void);
void pet_ha_on_message(const char *topic, const char *data, size_t len);
void pet_ha_publish_update(void);
void pet_ha_refresh(void);

// ota
typedef struct pet_ota_writer pet_ota_writer_t;
#define PET_OTA_SECTOR 4096
#define PET_OTA_HASH 8
// These two only with CONFIG_PET_OTA_CHANGED.
size_t pet_ota_sectors(void);  // that fit in a slot
// Hash of a sector of the running slot (0) or the other one (1). `buf` holds a sector.
// Returns the length, 0 past the end of the slot.
size_t pet_ota_sector_hash(int slot, size_t n, uint8_t *buf, uint8_t hash[PET_OTA_HASH]);
// `size` is that of the image. `changed`: only its changed sectors follow.
esp_err_t pet_ota_open(pet_ota_writer_t **out, size_t size, bool changed, bool force, char *err, size_t err_len);
esp_err_t pet_ota_write(pet_ota_writer_t *w, const void *data, size_t len, char *err, size_t err_len);
// expected_sha: 64 hex digits of the hash appended to the image, or NULL.
esp_err_t pet_ota_finish(pet_ota_writer_t *w, const char *expected_sha, char *err, size_t err_len);
void pet_ota_abort(pet_ota_writer_t *w);
void pet_ota_init(void);
bool pet_ota_can_rollback(void);       // quick
bool pet_ota_rollback_verified(void);  // slow, checks the whole image
void pet_ota_rollback(void);           // returns only if it failed
bool pet_ota_busy(void);
int pet_ota_percent(void);               // -1 when idle
esp_err_t pet_ota_pull(const char *url, const char *sha, char *err, size_t err_len);
void pet_ota_set_release(const char *json, size_t len);
void pet_ota_get_release(char *version, size_t vlen, char *url, size_t ulen, char *sha, size_t slen);
void pet_ota_info(cJSON *out);

// health
bool pet_health_ok(const char **late);   // false: `late` missed its deadline
bool pet_health_all_fed(void);           // every check has been fed at least once
