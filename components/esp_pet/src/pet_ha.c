// Home Assistant MQTT discovery, one message for the whole device.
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
    if (!object_id || !json) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    bool fits = s_app_count < CONFIG_PET_MAX_HA_ENTITIES;
    if (fits) s_app[s_app_count++] = (entity_t){object_id, json};
    portEXIT_CRITICAL(&s_lock);
    if (!fits) return ESP_ERR_NO_MEM;
    refresh();
    return ESP_OK;
}

// Replaces every {base}. The caller frees the result.
static char *expand(const char *in)
{
    char base[56];
    int n = snprintf(base, sizeof(base), "pet/%s", pet_id());
    size_t count = 0;
    for (const char *p = in; (p = strstr(p, "{base}")); p += 6) count++;
    char *out = malloc(strlen(in) + count * n + 1), *w = out;
    if (!out) return NULL;
    while (*in) {
        if (!strncmp(in, "{base}", 6)) {
            memcpy(w, base, n);
            w += n;
            in += 6;
        } else {
            *w++ = *in++;
        }
    }
    *w = 0;
    return out;
}

static void add_entities(cJSON *cmps, const entity_t *e, int count)
{
    for (int i = 0; i < count; i++) {
        char *text = expand(e[i].json);
        cJSON *o = cJSON_Parse(text);
        free(text);
        if (!o) {
            ESP_LOGE(TAG, "entity '%s' is not valid JSON", e[i].id);
            continue;
        }
        char uid[80];
        snprintf(uid, sizeof(uid), "%s-%s", pet_id(), e[i].id);
        cJSON_AddStringToObject(o, "uniq_id", uid);
        cJSON_AddItemToObject(cmps, e[i].id, o);
    }
}

static void publish_discovery(void)
{
    char prefix[64], name[64], topic[128];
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
    cJSON *cmps = cJSON_AddObjectToObject(root, "cmps");
    add_entities(cmps, BUILTIN, sizeof(BUILTIN) / sizeof(BUILTIN[0]));
    portENTER_CRITICAL(&s_lock);
    int count = s_app_count;
    portEXIT_CRITICAL(&s_lock);
    add_entities(cmps, s_app, count);

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return;
    snprintf(topic, sizeof(topic), "%s/device/%s/config", prefix, pet_id());
    pet_mqtt_publish(topic, text, strlen(text), 1, true);
    free(text);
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
const pet_feature_t pet_feature_ha = {PET_SETTINGS(SETTINGS), .on_signal = on_signal};
