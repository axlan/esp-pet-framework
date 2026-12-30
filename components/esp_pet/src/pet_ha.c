// Home Assistant MQTT discovery, one message for the whole device.
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "pet_priv.h"

static const char *TAG = "pet_ha";

typedef struct {
    const char *id, *json;
} entity_t;

static const entity_t BUILTIN[] = {
    {"online", "{\"p\":\"binary_sensor\",\"name\":\"Online\",\"dev_cla\":\"connectivity\",\"ent_cat\":\"diagnostic\","
               "\"stat_t\":\"{base}/status\",\"pl_on\":\"online\",\"pl_off\":\"offline\"}"},
    {"rssi", "{\"p\":\"sensor\",\"name\":\"WiFi signal\",\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\","
             "\"stat_cla\":\"measurement\",\"ent_cat\":\"diagnostic\",\"stat_t\":\"{base}/state\","
             "\"val_tpl\":\"{{ value_json.rssi }}\",\"avty_t\":\"{base}/status\"}"},
    {"uptime", "{\"p\":\"sensor\",\"name\":\"Uptime\",\"dev_cla\":\"duration\",\"unit_of_meas\":\"s\","
               "\"ent_cat\":\"diagnostic\",\"stat_t\":\"{base}/state\","
               "\"val_tpl\":\"{{ value_json.uptime_s }}\",\"avty_t\":\"{base}/status\"}"},
    {"safe_mode", "{\"p\":\"binary_sensor\",\"name\":\"Safe mode\",\"dev_cla\":\"problem\",\"ent_cat\":\"diagnostic\","
                  "\"stat_t\":\"{base}/state\",\"val_tpl\":\"{{ 'ON' if value_json.safe_mode else 'OFF' }}\","
                  "\"avty_t\":\"{base}/status\"}"},
    {"restart", "{\"p\":\"button\",\"name\":\"Restart\",\"dev_cla\":\"restart\",\"ent_cat\":\"config\","
                "\"cmd_t\":\"{base}/cmd/reboot\",\"pl_prs\":\"{}\",\"avty_t\":\"{base}/status\"}"},
#if CONFIG_PET_OTA_PULL
    {"firmware", "{\"p\":\"update\",\"name\":\"Firmware\",\"dev_cla\":\"firmware\",\"ent_cat\":\"config\","
                 "\"stat_t\":\"{base}/update\",\"cmd_t\":\"{base}/cmd/update\",\"pl_inst\":\"{}\","
                 "\"avty_t\":\"{base}/status\"}"},
#endif
};

static entity_t s_app[CONFIG_PET_MAX_HA_ENTITIES];
static int s_app_count;  // entries below it never change
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void refresh(void);

esp_err_t pet_ha_add_entity(const char *object_id, const char *json)
{
    if (!object_id || !*object_id || strpbrk(object_id, "\"\\") || !json) return ESP_ERR_INVALID_ARG;
    cJSON *check = cJSON_Parse(json);
    bool valid = cJSON_IsObject(check);
    cJSON_Delete(check);
    if (!valid) {
        ESP_LOGE(TAG, "entity '%s' is not a JSON object", object_id);
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_lock);
    bool fits = s_app_count < CONFIG_PET_MAX_HA_ENTITIES;
    if (fits) s_app[s_app_count++] = (entity_t){object_id, json};
    portEXIT_CRITICAL(&s_lock);
    if (!fits) return ESP_ERR_NO_MEM;
    refresh();
    return ESP_OK;
}

typedef struct {
    char *data;
    size_t len, cap;
    bool oom;
} buf_t;

static void buf_put(buf_t *b, const char *s, size_t n)
{
    if (b->oom || !n) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 2048;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = realloc(b->data, cap);
        if (!p) {
            b->oom = true;
            return;
        }
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void buf_puts(buf_t *b, const char *s) { buf_put(b, s, strlen(s)); }

static void buf_add_entities(buf_t *b, bool *first, const char *base, size_t base_len, const entity_t *e, int count)
{
    for (int i = 0; i < count; i++) {
        const char *open = strchr(e[i].json, '{');
        const char *close = strrchr(e[i].json, '}');
        if (!open || !close || close <= open) continue;
        if (!*first) buf_put(b, ",", 1);
        *first = false;
        buf_put(b, "\"", 1);
        buf_puts(b, e[i].id);
        buf_put(b, "\":", 2);
        // Copy entity body up to closing '}', expanding {base} inline.
        for (const char *p = open; p < close;) {
            if (close - p >= 6 && !memcmp(p, "{base}", 6)) {
                buf_put(b, base, base_len);
                p += 6;
            } else {
                const char *hit = strstr(p, "{base}");
                const char *end = hit && hit < close ? hit : close;
                buf_put(b, p, (size_t)(end - p));
                p = end;
            }
        }
        // Check if the object already has fields before inserting uniq_id.
        const char *prev = close - 1;
        while (prev > open && isspace((unsigned char)*prev)) prev--;
        if (*prev != '{') buf_put(b, ",", 1);
        buf_puts(b, "\"uniq_id\":\"");
        buf_puts(b, pet_id());
        buf_put(b, "-", 1);
        buf_puts(b, e[i].id);
        buf_put(b, "\"}", 2);
    }
}

static void publish_discovery(void)
{
    char prefix[64], name[64], topic[128], base[56];
    pet_get_string("ha_prefix", prefix, sizeof(prefix));
    if (!prefix[0]) return;
    pet_get_string("name", name, sizeof(name));

    cJSON *root = cJSON_CreateObject();
    cJSON *dev = cJSON_AddObjectToObject(root, "dev");
    cJSON_AddStringToObject(dev, "ids", pet_id());
    cJSON_AddStringToObject(dev, "name", name[0] ? name : pet_id());
    cJSON_AddStringToObject(dev, "mdl", pet_cfg()->project);
    cJSON_AddStringToObject(dev, "sw", pet_version());
    cJSON_AddStringToObject(dev, "hw", CONFIG_IDF_TARGET);
    cJSON *origin = cJSON_AddObjectToObject(root, "o");
    cJSON_AddStringToObject(origin, "name", "esp_pet");
    char *head = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!head) return;

    size_t head_len = strlen(head);
    buf_t b = {0};
    if (head_len) buf_put(&b, head, head_len - 1);  // drop trailing '}'
    free(head);
    buf_puts(&b, ",\"cmps\":{");

    size_t base_len = (size_t)snprintf(base, sizeof(base), "pet/%s", pet_id());
    bool first = true;
    buf_add_entities(&b, &first, base, base_len, BUILTIN, sizeof(BUILTIN) / sizeof(BUILTIN[0]));
    portENTER_CRITICAL(&s_lock);
    int count = s_app_count;
    portEXIT_CRITICAL(&s_lock);
    buf_add_entities(&b, &first, base, base_len, s_app, count);
    buf_put(&b, "}}", 2);

    if (b.oom) {
        ESP_LOGE(TAG, "out of memory building discovery");
    } else {
        snprintf(topic, sizeof(topic), "%s/device/%s/config", prefix, pet_id());
        esp_err_t err = pet_mqtt_publish(topic, b.data, b.len, 1, true);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "discovery (%u bytes) failed: %s", (unsigned)b.len, esp_err_to_name(err));
        }
    }
    free(b.data);
}

static void publish_update(void)
{
#if CONFIG_PET_OTA_PULL
    if (!pet_mqtt_connected()) return;
    char version[33];
    pet_pull_version(version, sizeof(version));
    int percent = pet_ota_percent();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "installed_version", pet_version());
    // Without a release the two match, which Home Assistant shows as up to date.
    cJSON_AddStringToObject(o, "latest_version", version[0] ? version : pet_version());
    cJSON_AddBoolToObject(o, "in_progress", percent >= 0);
    if (percent >= 0) cJSON_AddNumberToObject(o, "update_percentage", percent);
    else cJSON_AddNullToObject(o, "update_percentage");
    pet_mqtt_publish_json("update", o, true);
    cJSON_Delete(o);
#endif
}

static void refresh(void)
{
    if (!pet_mqtt_connected()) return;
    publish_discovery();
    publish_update();
}

// Where Home Assistant announces that it has started. False if discovery is off.
static bool birth_topic(char *buf, size_t len)
{
    char prefix[64];
    pet_get_string("ha_prefix", prefix, sizeof(prefix));
    snprintf(buf, len, "%s/status", prefix);
    return prefix[0] != 0;
}

static void on_message(const pet_message_t *m)
{
    char birth[80];
    if (m->len == 6 && !memcmp(m->data, "online", 6) && birth_topic(birth, sizeof(birth)) &&
        !strcmp(m->topic, birth)) {
        refresh();
    }
}

static void on_connected(void)
{
    // Not a lasting subscription, because the prefix is a setting.
    char birth[80];
    if (birth_topic(birth, sizeof(birth))) pet_mqtt_subscribe_now(birth, 0);
    refresh();
}

static void on_signal(pet_signal_t signal, const void *data)
{
    if (signal == PET_SIGNAL_MQTT_UP) on_connected();
    if (signal == PET_SIGNAL_MQTT_MESSAGE) on_message(data);
    if (signal == PET_SIGNAL_NAME) refresh();
    if (signal == PET_SIGNAL_OTA) publish_update();
}

// Applied by connecting again, which also moves the subscription.
static void prefix_changed(const char *key) { pet_mqtt_reconfigure(); }

static const pet_setting_t SETTINGS[] = {
    {.key = "ha_prefix", .type = PET_STRING, .help = "Home Assistant discovery prefix (empty: off)", .def = "homeassistant", .max = 63, .on_change = prefix_changed},
};
_Static_assert(sizeof(SETTINGS) / sizeof(SETTINGS[0]) == PET_HA_SETTINGS, "update PET_HA_SETTINGS");
const pet_feature_t pet_feature_ha = {PET_SETTINGS(SETTINGS), .on_signal = on_signal};
