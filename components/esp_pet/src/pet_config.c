#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "pet_priv.h"

static const char *TAG = "pet_config";
#define NAMESPACE "pet_cfg"
#define MAX_TEXT 255

static void mqtt_changed(const char *key) { pet_mqtt_reconfigure(); }
static void name_changed(const char *key)
{
    pet_net_refresh_name();
    pet_ha_refresh();
}

#if CONFIG_PET_TRACE_TASKS
static void trace_changed(const char *key) { pet_trace_configure(); }
#endif
#if CONFIG_PET_LOG
static void log_changed(const char *key) { pet_log_configure(); }
#define TEXT_(x) #x
#define TEXT(x) TEXT_(x)
#endif

static const pet_setting_t BUILTIN[] = {
    {.key = "name", .type = PET_STRING, .help = "Friendly name", .def = "", .max = 63, .on_change = name_changed},
    {.key = "mqtt_host", .type = PET_STRING, .help = "MQTT broker (empty: MQTT off)", .def = CONFIG_PET_MQTT_HOST, .max = 127, .on_change = mqtt_changed},
    {.key = "mqtt_port", .type = PET_INT, .help = "MQTT port (0: 1883, or 8883 with TLS)", .def = "0", .min = 0, .max = 65535, .on_change = mqtt_changed},
    {.key = "mqtt_tls", .type = PET_BOOL, .help = "Use TLS, checked against public CAs", .def = "false", .on_change = mqtt_changed},
    {.key = "mqtt_user", .type = PET_STRING, .help = "MQTT user name", .def = "", .max = 127, .on_change = mqtt_changed},
    {.key = "mqtt_pass", .type = PET_STRING, .help = "MQTT password", .def = "", .max = 127, .secret = true, .on_change = mqtt_changed},
    {.key = "ha_prefix", .type = PET_STRING, .help = "Home Assistant discovery prefix (empty: off)", .def = "homeassistant", .max = 63, .on_change = mqtt_changed},
#if CONFIG_PET_LOG
    {.key = "log_tags", .type = PET_STRING, .help = "What is logged, as in *=info,wifi=debug (none, error, warn, info, debug, verbose). Debug lines must be compiled in", .def = "", .max = MAX_TEXT, .on_change = log_changed},
    {.key = "log_esp", .type = PET_INT, .help = "Log lines to keep for espet log (0: none, 1: errors, 2: warnings, 3: info, 4: debug, 5: all)", .def = TEXT(CONFIG_PET_LOG_ESP_LEVEL), .min = 0, .max = 5, .on_change = log_changed},
    {.key = "log_console", .type = PET_INT, .help = "Log lines to show on the console (0: none ... 5: all)", .def = TEXT(CONFIG_PET_LOG_CONSOLE_LEVEL), .min = 0, .max = 5, .on_change = log_changed},
#endif
#if CONFIG_PET_TRACE_TASKS
    {.key = "trace_tasks", .type = PET_BOOL, .help = "Record task switches in traces", .def = "true", .on_change = trace_changed},
#endif
};
#define N_BUILTIN (sizeof(BUILTIN) / sizeof(BUILTIN[0]))

static struct {
    const pet_setting_t *def;
    char *value;  // NULL: default
    bool app;
} s_items[N_BUILTIN + CONFIG_PET_MAX_SETTINGS];
_Static_assert(N_BUILTIN + CONFIG_PET_MAX_SETTINGS <= 64, "save() has a bit for each");
static int s_count;
static bool s_loaded;
static SemaphoreHandle_t s_lock;

static void lock(void)
{
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}
static void unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

static int find(const char *key)
{
    for (int i = 0; i < s_count; i++) {
        if (!strcmp(s_items[i].def->key, key)) return i;
    }
    return -1;
}

const char *pet_type_name(pet_type_t t)
{
    static const char *const names[] = {"bool", "int", "float", "string"};
    return names[t];
}

// Checks `text` and rewrites it in canonical form. Returns NULL or a reason.
static const char *normalize(const pet_setting_t *d, const char *text, char out[MAX_TEXT + 1])
{
    char *end;
    double num;
    switch (d->type) {
        case PET_BOOL:
            if (!strcmp(text, "true") || !strcmp(text, "1")) strcpy(out, "true");
            else if (!strcmp(text, "false") || !strcmp(text, "0")) strcpy(out, "false");
            else return "expected true or false";
            return NULL;
        case PET_INT: {
            errno = 0;
            long long v = strtoll(text, &end, 10);
            if (end == text || *end || errno) return "expected a whole number";
            num = (double)v;
            snprintf(out, MAX_TEXT + 1, "%lld", v);
            break;
        }
        case PET_FLOAT:
            num = strtod(text, &end);
            if (end == text || *end || !isfinite(num)) return "expected a number";
            snprintf(out, MAX_TEXT + 1, "%.9g", num);
            break;
        default: {
            size_t max = d->max > 0 && d->max < MAX_TEXT ? (size_t)d->max : MAX_TEXT;
            if (strlen(text) > max) return "too long";
            strcpy(out, text);
            return NULL;
        }
    }
    if ((d->min != 0 || d->max != 0) && (num < d->min || num > d->max)) return "out of range";
    return NULL;
}

static esp_err_t add(const pet_setting_t *d, bool app)
{
    if (!d || !d->key || d->key[0] == '_' || strlen(d->key) > 15 || !d->def) return ESP_ERR_INVALID_ARG;
    if (find(d->key) >= 0) return ESP_ERR_INVALID_STATE;
    if (s_count >= (int)(sizeof(s_items) / sizeof(s_items[0]))) return ESP_ERR_NO_MEM;
    s_items[s_count].def = d;
    s_items[s_count].app = app;
    s_count++;
    return ESP_OK;
}

static void add_builtin(void)
{
    if (s_count) return;
    for (size_t i = 0; i < N_BUILTIN; i++) add(&BUILTIN[i], false);
}

esp_err_t pet_register_setting(const pet_setting_t *setting)
{
    if (s_loaded) return ESP_ERR_INVALID_STATE;
    add_builtin();
    esp_err_t err = add(setting, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot register setting '%s': %s",
                 setting && setting->key ? setting->key : "?", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t open_nvs(bool app, nvs_open_mode_t mode, nvs_handle_t *h)
{
    return nvs_open_from_partition(app ? PET_APP_NVS : NVS_DEFAULT_PART_NAME, NAMESPACE, mode, h);
}

esp_err_t pet_config_load(void)
{
    add_builtin();
    s_lock = xSemaphoreCreateMutex();
    s_loaded = true;
    for (int app = 0; app < 2; app++) {
        nvs_handle_t h;
        if (open_nvs(app, NVS_READONLY, &h) != ESP_OK) continue;  // nothing saved yet
        for (int i = 0; i < s_count; i++) {
            if (s_items[i].app != app) continue;
            char raw[MAX_TEXT + 1], clean[MAX_TEXT + 1];
            size_t len = sizeof(raw);
            if (nvs_get_str(h, s_items[i].def->key, raw, &len) != ESP_OK) continue;
            // An older image may have saved something this one does not accept.
            const char *why = normalize(s_items[i].def, raw, clean);
            if (why) ESP_LOGW(TAG, "ignoring saved %s: %s", s_items[i].def->key, why);
            else s_items[i].value = strdup(clean);
        }
        nvs_close(h);
    }
    return ESP_OK;
}

esp_err_t pet_get_string(const char *key, char *buf, size_t len)
{
    if (!len) return ESP_ERR_INVALID_SIZE;
    buf[0] = 0;
    lock();
    int i = find(key);
    size_t need = 0;
    if (i >= 0) need = strlcpy(buf, s_items[i].value ? s_items[i].value : s_items[i].def->def, len);
    unlock();
    if (i < 0) {
        ESP_LOGE(TAG, "unknown setting '%s'", key);
        return ESP_ERR_NOT_FOUND;
    }
    return need >= len ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

int64_t pet_get_int(const char *key)
{
    char b[32];
    pet_get_string(key, b, sizeof(b));
    return strtoll(b, NULL, 10);
}

double pet_get_float(const char *key)
{
    char b[32];
    pet_get_string(key, b, sizeof(b));
    return strtod(b, NULL);
}

bool pet_get_bool(const char *key)
{
    char b[8];
    pet_get_string(key, b, sizeof(b));
    return !strcmp(b, "true") || !strcmp(b, "1");
}

// Turns a JSON value into text. Returns NULL or a reason.
static const char *json_text(const cJSON *v, char out[MAX_TEXT + 1])
{
    if (cJSON_IsBool(v)) strcpy(out, cJSON_IsTrue(v) ? "true" : "false");
    else if (cJSON_IsNumber(v)) {
        double n = v->valuedouble;
        // Whole numbers in full: "1e+15" would not read back as one.
        snprintf(out, MAX_TEXT + 1, fabs(n) < 9.2e18 && n == floor(n) ? "%.0f" : "%.15g", n);
    }
    else if (cJSON_IsString(v)) {
        if (strlcpy(out, v->valuestring, MAX_TEXT + 1) > MAX_TEXT) return "too long";
    } else return "unsupported type";
    return NULL;
}

// Puts back what is in RAM, after a failure halfway through.
static void restore(nvs_handle_t h, int i)
{
    const char *key = s_items[i].def->key;
    esp_err_t err = s_items[i].value ? nvs_set_str(h, key, s_items[i].value) : nvs_erase_key(h, key);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "cannot restore %s: %s", key, esp_err_to_name(err));
    }
}

// Saves next[i] for each bit in `given`; NULL resets. NVS writes at once and has
// no undo, so on failure the saved values are put back by hand.
static esp_err_t save(uint64_t given, char **next, uint64_t *changed)
{
    nvs_handle_t h[2] = {0};
    esp_err_t res = ESP_OK;
    uint64_t written = 0;
    for (int i = 0; i < s_count && res == ESP_OK; i++) {
        if (!(given & (1ULL << i))) continue;
        const pet_setting_t *d = s_items[i].def;
        const char *old = s_items[i].value;
        bool same = !strcmp(old ? old : d->def, next[i] ? next[i] : d->def);
        if (same && (next[i] || !old)) continue;
        bool app = s_items[i].app;
        if (!h[app]) res = open_nvs(app, NVS_READWRITE, &h[app]);
        if (res != ESP_OK) break;
        written |= 1ULL << i;
        if (!same) *changed |= 1ULL << i;
        res = next[i] ? nvs_set_str(h[app], d->key, next[i]) : nvs_erase_key(h[app], d->key);
        if (!next[i] && res == ESP_ERR_NVS_NOT_FOUND) res = ESP_OK;
    }
    for (int i = 0; i < s_count; i++) {
        if (!(written & (1ULL << i))) continue;
        if (res != ESP_OK) {
            restore(h[s_items[i].app], i);
        } else {
            free(s_items[i].value);
            s_items[i].value = next[i];
            next[i] = NULL;
        }
    }
    if (res != ESP_OK) *changed = 0;
    for (int a = 0; a < 2; a++) {
        if (!h[a]) continue;
        nvs_commit(h[a]);
        nvs_close(h[a]);
    }
    return res;
}

esp_err_t pet_config_patch(const cJSON *patch, char *err, size_t err_len)
{
    if (!cJSON_IsObject(patch)) {
        snprintf(err, err_len, "expected a JSON object");
        return ESP_ERR_INVALID_ARG;
    }
    char **next = calloc(s_count, sizeof(*next));
    if (!next) {
        snprintf(err, err_len, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    // Check and allocate everything first, so that little can fail later.
    char text[MAX_TEXT + 1], clean[MAX_TEXT + 1];
    uint64_t given = 0, changed = 0;
    esp_err_t res = ESP_OK;
    const cJSON *v;
    cJSON_ArrayForEach(v, patch) {
        if (v->string[0] == '_') continue;  // belongs to the request, e.g. _id
        int i = find(v->string);
        const char *why = i < 0 ? "unknown setting" : NULL;
        if (!why && !cJSON_IsNull(v)) {
            why = json_text(v, text);
            if (!why) why = normalize(s_items[i].def, text, clean);
        }
        if (why) {
            snprintf(err, err_len, "%s: %s", v->string, why);
            res = i < 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_ARG;
            break;
        }
        free(next[i]);  // the key may be there twice, and the last one counts
        next[i] = cJSON_IsNull(v) ? NULL : strdup(clean);
        if (!cJSON_IsNull(v) && !next[i]) {
            snprintf(err, err_len, "out of memory");
            res = ESP_ERR_NO_MEM;
            break;
        }
        given |= 1ULL << i;
    }
    if (res == ESP_OK) {
        lock();
        res = save(given, next, &changed);
        unlock();
        if (res != ESP_OK) snprintf(err, err_len, "cannot save: %s", esp_err_to_name(res));
    }
    for (int i = 0; i < s_count; i++) free(next[i]);
    free(next);

    for (int i = 0; i < s_count; i++) {
        if (!(changed & (1ULL << i))) continue;
        const pet_setting_t *d = s_items[i].def;
        if (d->on_change) d->on_change(d->key);
        pet_post(PET_EVENT_SETTING_CHANGED, d->key, strlen(d->key) + 1);
    }
    return res;
}

esp_err_t pet_set(const char *key, const char *value)
{
    char err[64];
    cJSON *o = cJSON_CreateObject();
    if (!o) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(o, key, value);
    esp_err_t res = pet_config_patch(o, err, sizeof(err));
    if (res != ESP_OK) ESP_LOGE(TAG, "%s", err);
    cJSON_Delete(o);
    return res;
}

static cJSON *as_json(const pet_setting_t *d, const char *text)
{
    switch (d->type) {
        case PET_BOOL: return cJSON_CreateBool(!strcmp(text, "true") || !strcmp(text, "1"));
        case PET_INT:
        case PET_FLOAT: return cJSON_CreateNumber(strtod(text, NULL));
        default: return cJSON_CreateString(text);
    }
}

void pet_config_values(cJSON *out)
{
    cJSON *sec[2] = {cJSON_AddObjectToObject(out, "framework"), cJSON_AddObjectToObject(out, "app")};
    cJSON *secrets = cJSON_AddObjectToObject(out, "secrets");
    lock();
    for (int i = 0; i < s_count; i++) {
        const pet_setting_t *d = s_items[i].def;
        const char *text = s_items[i].value ? s_items[i].value : d->def;
        if (d->secret) cJSON_AddBoolToObject(secrets, d->key, text[0] != 0);  // set or not
        else cJSON_AddItemToObject(sec[s_items[i].app], d->key, as_json(d, text));
    }
    unlock();
}

void pet_config_schema(cJSON *out)
{
    for (int i = 0; i < s_count; i++) {
        const pet_setting_t *d = s_items[i].def;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", d->key);
        cJSON_AddStringToObject(o, "type", pet_type_name(d->type));
        cJSON_AddStringToObject(o, "help", d->help ? d->help : "");
        cJSON_AddStringToObject(o, "group", s_items[i].app ? "app" : "framework");
        if (d->secret) cJSON_AddBoolToObject(o, "secret", true);
        else cJSON_AddItemToObject(o, "default", as_json(d, d->def));
        if (d->min != 0 || d->max != 0) {
            if (d->type != PET_STRING) cJSON_AddNumberToObject(o, "min", d->min);
            cJSON_AddNumberToObject(o, "max", d->max);
        }
        cJSON_AddItemToArray(out, o);
    }
}
