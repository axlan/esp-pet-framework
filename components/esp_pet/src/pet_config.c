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

#define MAX_ITEMS (PET_BUILTIN_SETTINGS + CONFIG_PET_MAX_SETTINGS)

static struct {
    const pet_setting_t *def;
    char *value;  // NULL: default
    union {
        bool b;
        int64_t i;
        double f;
    } num;
    bool app;
} s_items[MAX_ITEMS];
_Static_assert(MAX_ITEMS <= 64, "save() has a bit for each");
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

static void cache_scalar(int i)
{
    const pet_setting_t *d = s_items[i].def;
    const char *text = s_items[i].value ? s_items[i].value : d->def;
    switch (d->type) {
        case PET_BOOL: s_items[i].num.b = !strcmp(text, "true") || !strcmp(text, "1"); break;
        case PET_INT: s_items[i].num.i = strtoll(text, NULL, 10); break;
        case PET_FLOAT: s_items[i].num.f = strtod(text, NULL); break;
        default: break;
    }
}

static esp_err_t add(const pet_setting_t *d, bool app)
{
    if (!d || !d->key || d->key[0] == '_' || strlen(d->key) > 15 || !d->def) return ESP_ERR_INVALID_ARG;
    if (find(d->key) >= 0) return ESP_ERR_INVALID_STATE;
    if (s_count >= (int)(sizeof(s_items) / sizeof(s_items[0]))) return ESP_ERR_NO_MEM;
    s_items[s_count].def = d;
    s_items[s_count].app = app;
    cache_scalar(s_count);
    s_count++;
    return ESP_OK;
}

static void add_builtin(void)
{
    if (s_count) return;
    const pet_feature_t *f;
    for (size_t n = 0; (f = pet_feature(n)); n++) {
        for (size_t i = 0; i < f->setting_count; i++) ESP_ERROR_CHECK(add(&f->settings[i], false));
    }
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
            else if ((s_items[i].value = strdup(clean))) cache_scalar(i);
        }
        nvs_close(h);
    }
    return ESP_OK;
}

static void ensure_ready(const char *key)
{
    if (!s_loaded) {
        ESP_LOGW(TAG, "%s: saved settings are not loaded before pet_start(), so this is the default", key);
        add_builtin();
    }
}

esp_err_t pet_get_string(const char *key, char *buf, size_t len)
{
    if (!len) return ESP_ERR_INVALID_SIZE;
    buf[0] = 0;
    ensure_ready(key);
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
    ensure_ready(key);
    lock();
    int i = find(key);
    int64_t v = 0;
    if (i >= 0) {
        const char *text = s_items[i].value ? s_items[i].value : s_items[i].def->def;
        v = s_items[i].def->type == PET_INT ? s_items[i].num.i : strtoll(text, NULL, 10);
    }
    unlock();
    if (i < 0) ESP_LOGE(TAG, "unknown setting '%s'", key);
    return v;
}

double pet_get_float(const char *key)
{
    ensure_ready(key);
    lock();
    int i = find(key);
    double v = 0;
    if (i >= 0) {
        const char *text = s_items[i].value ? s_items[i].value : s_items[i].def->def;
        v = s_items[i].def->type == PET_FLOAT ? s_items[i].num.f : strtod(text, NULL);
    }
    unlock();
    if (i < 0) ESP_LOGE(TAG, "unknown setting '%s'", key);
    return v;
}

bool pet_get_bool(const char *key)
{
    ensure_ready(key);
    lock();
    int i = find(key);
    bool v = false;
    if (i >= 0) {
        const char *text = s_items[i].value ? s_items[i].value : s_items[i].def->def;
        v = s_items[i].def->type == PET_BOOL ? s_items[i].num.b : (!strcmp(text, "true") || !strcmp(text, "1"));
    }
    unlock();
    if (i < 0) ESP_LOGE(TAG, "unknown setting '%s'", key);
    return v;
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

typedef struct {
    int idx;
    char *val;  // NULL: reset to default
} patch_op_t;

// Saves each op's value; NULL resets. NVS writes at once and has no undo, so on
// failure the saved values are put back by hand.
static esp_err_t save(patch_op_t *ops, int count, uint64_t *changed)
{
    nvs_handle_t h[2] = {0};
    esp_err_t res = ESP_OK;
    uint64_t written = 0;
    for (int k = 0; k < count && res == ESP_OK; k++) {
        int i = ops[k].idx;
        const pet_setting_t *d = s_items[i].def;
        const char *old = s_items[i].value;
        bool same = !strcmp(old ? old : d->def, ops[k].val ? ops[k].val : d->def);
        if (same && (ops[k].val || !old)) continue;
        bool app = s_items[i].app;
        if (!h[app]) res = open_nvs(app, NVS_READWRITE, &h[app]);
        if (res != ESP_OK) break;
        written |= 1ULL << i;
        if (!same) *changed |= 1ULL << i;
        res = ops[k].val ? nvs_set_str(h[app], d->key, ops[k].val) : nvs_erase_key(h[app], d->key);
        if (!ops[k].val && res == ESP_ERR_NVS_NOT_FOUND) res = ESP_OK;
    }
    for (int k = 0; k < count; k++) {
        int i = ops[k].idx;
        if (!(written & (1ULL << i))) continue;
        if (res != ESP_OK) {
            restore(h[s_items[i].app], i);
        } else {
            free(s_items[i].value);
            s_items[i].value = ops[k].val;
            ops[k].val = NULL;
            cache_scalar(i);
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

static void notify(uint64_t changed)
{
    for (int i = 0; i < s_count; i++) {
        if (!(changed & (1ULL << i))) continue;
        const pet_setting_t *d = s_items[i].def;
        if (d->on_change) d->on_change(d->key);
        pet_post(PET_EVENT_SETTING_CHANGED, d->key, strlen(d->key) + 1);
    }
}

esp_err_t pet_config_patch(const cJSON *patch, char *err, size_t err_len)
{
    if (pet_restarting()) {
        snprintf(err, err_len, "restarting");
        return ESP_ERR_INVALID_STATE;
    }
    if (!cJSON_IsObject(patch)) {
        snprintf(err, err_len, "expected a JSON object");
        return ESP_ERR_INVALID_ARG;
    }
    patch_op_t *ops = calloc(s_count, sizeof(*ops));
    if (!ops) {
        snprintf(err, err_len, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    // Check and allocate everything first, so that little can fail later.
    char text[MAX_TEXT + 1], clean[MAX_TEXT + 1];
    uint64_t changed = 0;
    int count = 0;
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
        char *val = cJSON_IsNull(v) ? NULL : strdup(clean);
        if (!cJSON_IsNull(v) && !val) {
            snprintf(err, err_len, "out of memory");
            res = ESP_ERR_NO_MEM;
            break;
        }
        // The key may be there twice, and the last one counts.
        int slot = -1;
        for (int k = 0; k < count; k++) {
            if (ops[k].idx == i) slot = k;
        }
        if (slot < 0) {
            ops[count++] = (patch_op_t){i, val};
        } else {
            free(ops[slot].val);
            ops[slot].val = val;
        }
    }
    if (res == ESP_OK) {
        lock();
        res = save(ops, count, &changed);
        unlock();
        if (res != ESP_OK) snprintf(err, err_len, "cannot save: %s", esp_err_to_name(res));
    }
    for (int k = 0; k < count; k++) free(ops[k].val);
    free(ops);

    notify(changed);
    return res;
}

esp_err_t pet_set(const char *key, const char *value)
{
    if (pet_restarting()) return ESP_ERR_INVALID_STATE;
    if (!key) return ESP_ERR_INVALID_ARG;
    int i = find(key);
    if (i < 0) {
        ESP_LOGE(TAG, "%s: unknown setting", key);
        return ESP_ERR_NOT_FOUND;
    }
    char clean[MAX_TEXT + 1], *val = NULL;
    if (value) {
        const char *why = normalize(s_items[i].def, value, clean);
        if (why) {
            ESP_LOGE(TAG, "%s: %s", key, why);
            return ESP_ERR_INVALID_ARG;
        }
        val = strdup(clean);
        if (!val) return ESP_ERR_NO_MEM;
    }
    patch_op_t op = {i, val};
    uint64_t changed = 0;
    lock();
    esp_err_t res = save(&op, 1, &changed);
    unlock();
    free(op.val);
    if (res != ESP_OK) ESP_LOGE(TAG, "cannot save %s: %s", key, esp_err_to_name(res));
    else notify(changed);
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

// ------------------------------------------------------------------- feature

static void name_changed(const char *key) { pet_signal(PET_SIGNAL_NAME, NULL); }

PET_HANDLER(cmd_get)
{
    pet_config_values(result);
    return ESP_OK;
}

PET_HANDLER(cmd_set)
{
    char err[96];
    esp_err_t res = pet_config_patch(args, err, sizeof(err));
    if (res != ESP_OK) cJSON_AddStringToObject(result, "error", err);
    else pet_config_values(result);
    return res;
}

static const pet_setting_t SETTINGS[] = {
    {.key = "name", .type = PET_STRING, .help = "Friendly name", .def = "", .max = 63, .on_change = name_changed},
};
_Static_assert(sizeof(SETTINGS) / sizeof(SETTINGS[0]) == PET_CONFIG_SETTINGS, "update PET_CONFIG_SETTINGS");
static const pet_command_t COMMANDS[] = {
    PET_CMD("config-get", "Show settings", cmd_get),
    PET_CMD("config-set", "Change settings, given as key=value", cmd_set, .any_args = true),
};
const pet_feature_t pet_feature_config = {PET_SETTINGS(SETTINGS), PET_COMMANDS(COMMANDS)};
