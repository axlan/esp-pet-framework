#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pet_priv.h"
#include "policy/json_depth.h"

static const char *TAG = "pet_cmd";
#define N_BUILTIN_MAX 20
#define MAX_JSON_DEPTH 10
static const pet_command_t *s_cmds[N_BUILTIN_MAX + CONFIG_PET_MAX_COMMANDS];
static int s_count;

static const pet_command_t *find(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (!strcmp(s_cmds[i]->name, name)) return s_cmds[i];
    }
    return NULL;
}

esp_err_t pet_register_command(const pet_command_t *c)
{
    esp_err_t err = ESP_OK;
    if (!c || !c->name || !c->handler) err = ESP_ERR_INVALID_ARG;
    else if (find(c->name)) err = ESP_ERR_INVALID_STATE;
    else if (s_count >= (int)(sizeof(s_cmds) / sizeof(s_cmds[0]))) err = ESP_ERR_NO_MEM;
    else s_cmds[s_count++] = c;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot register command '%s': %s", c && c->name ? c->name : "?",
                 esp_err_to_name(err));
    }
    return err;
}

cJSON *pet_parse_json(const char *text, size_t len)
{
    return json_depth_ok(text, len, MAX_JSON_DEPTH) ? cJSON_ParseWithLength(text, len) : NULL;
}

static bool type_ok(const cJSON *v, pet_type_t t)
{
    switch (t) {
        case PET_BOOL: return cJSON_IsBool(v);
        case PET_INT: return cJSON_IsNumber(v) && v->valuedouble == floor(v->valuedouble);
        case PET_FLOAT: return cJSON_IsNumber(v);
        default: return cJSON_IsString(v);
    }
}

// The value of `text` as type `t`, or NULL if it is not one.
static cJSON *from_text(const char *text, pet_type_t t)
{
    char *end;
    errno = 0;
    if (t == PET_BOOL) {
        static const char *const on[] = {"true", "1", "on"}, *const off[] = {"false", "0", "off"};
        for (int i = 0; i < 3; i++) {
            if (!strcasecmp(text, on[i])) return cJSON_CreateTrue();
            if (!strcasecmp(text, off[i])) return cJSON_CreateFalse();
        }
        return NULL;
    }
    double n = t == PET_INT ? (double)strtoll(text, &end, 10) : strtod(text, &end);
    return end == text || *end || errno || !isfinite(n) ? NULL : cJSON_CreateNumber(n);
}

// Lets a sender without the schema, such as an MQTT tool, send plain text.
// Returns the item now in place of `v`.
static cJSON *coerce(cJSON *args, cJSON *v, pet_type_t t)
{
    if (t == PET_STRING || !cJSON_IsString(v)) return v;
    cJSON *n = from_text(v->valuestring, t);
    if (!n) return v;
    n->string = v->string;  // the key moves to the new item
    v->string = NULL;
    cJSON_ReplaceItemViaPointer(args, v, n);
    return n;
}

static esp_err_t cmd_config_set(const cJSON *args, cJSON *result, void *ctx);

esp_err_t pet_cmd_run(const char *name, cJSON *args, cJSON *result, char *err, size_t err_len)
{
    const pet_command_t *c = find(name);
    if (!c) {
        snprintf(err, err_len, "unknown command");
        return ESP_ERR_NOT_FOUND;
    }
    if (pet_in_safe_mode() && !c->in_safe_mode) {
        snprintf(err, err_len, "not available in safe mode");
        return ESP_ERR_INVALID_STATE;
    }
    // Its arguments are the settings, which it checks itself.
    bool check = c->handler != cmd_config_set;
    for (cJSON *v = check ? args->child : NULL; v; v = v->next) {
        if (!v->string || v->string[0] == '_') continue;  // reserved, e.g. _id
        const pet_arg_t *a = NULL;
        for (size_t i = 0; i < c->arg_count; i++) {
            if (!strcmp(c->args[i].name, v->string)) a = &c->args[i];
        }
        if (a) v = coerce(args, v, a->type);
        if (!a || !type_ok(v, a->type)) {
            if (a) snprintf(err, err_len, "%s: expected %s", v->string, pet_type_name(a->type));
            else snprintf(err, err_len, "%s: unknown argument", v->string);
            return ESP_ERR_INVALID_ARG;
        }
    }
    for (size_t i = 0; i < c->arg_count; i++) {
        if (c->args[i].required && !cJSON_GetObjectItemCaseSensitive(args, c->args[i].name)) {
            snprintf(err, err_len, "%s: required", c->args[i].name);
            return ESP_ERR_INVALID_ARG;
        }
    }
    ESP_LOGI(TAG, "running %s", name);
    err[0] = 0;
    esp_err_t res = c->handler(args, result, c->ctx);
    if (res != ESP_OK) {
        // A handler can explain itself by adding an "error" string.
        const cJSON *e = cJSON_GetObjectItemCaseSensitive(result, "error");
        snprintf(err, err_len, "%s", cJSON_IsString(e) ? e->valuestring : esp_err_to_name(res));
    }
    return res;
}

cJSON *pet_cmd_reply(const char *name, const char *text, size_t len)
{
    cJSON *args = len ? pet_parse_json(text, len) : cJSON_CreateObject();
    cJSON *reply = cJSON_CreateObject(), *result = cJSON_CreateObject();
    char err[96];
    esp_err_t res = ESP_ERR_INVALID_ARG;
    if (cJSON_IsObject(args)) res = pet_cmd_run(name, args, result, err, sizeof(err));
    else snprintf(err, sizeof(err), "expected a JSON object");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(args, "_id");
    if (id) cJSON_AddItemToObject(reply, "_id", cJSON_Duplicate(id, false));
    cJSON_AddStringToObject(reply, "cmd", name);
    cJSON_AddBoolToObject(reply, "ok", res == ESP_OK);
    if (res == ESP_OK) {
        cJSON_AddItemToObject(reply, "result", result);
    } else {
        cJSON_AddStringToObject(reply, "error", err);
        cJSON_Delete(result);
    }
    cJSON_Delete(args);
    return reply;
}

void pet_cmd_schema(cJSON *out)
{
    for (int i = 0; i < s_count; i++) {
        const pet_command_t *c = s_cmds[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", c->name);
        cJSON_AddStringToObject(o, "help", c->help ? c->help : "");
        cJSON *args = cJSON_AddArrayToObject(o, "args");
        for (size_t j = 0; j < c->arg_count; j++) {
            cJSON *a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "name", c->args[j].name);
            cJSON_AddStringToObject(a, "type", pet_type_name(c->args[j].type));
            cJSON_AddStringToObject(a, "help", c->args[j].help ? c->args[j].help : "");
            cJSON_AddBoolToObject(a, "required", c->args[j].required);
            cJSON_AddItemToArray(args, a);
        }
        cJSON_AddItemToArray(out, o);
    }
}

// ------------------------------------------------------------------ built in

static const char *str_arg(const cJSON *args, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, name));
}

#define HANDLER(fn) static esp_err_t fn(const cJSON *args, cJSON *result, void *ctx)

HANDLER(cmd_reboot)
{
    pet_restart_app(500);
    return ESP_OK;
}

HANDLER(cmd_safe_mode)
{
    pet_restart_safe(500);
    return ESP_OK;
}

static void rollback_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));  // let the reply out
    pet_ota_rollback();
    ESP_LOGE(TAG, "rollback failed");
    vTaskDelete(NULL);
}

HANDLER(cmd_rollback)
{
    if (!pet_ota_rollback_verified()) {
        cJSON_AddStringToObject(result, "error", "no other valid image");
        return ESP_ERR_NOT_FOUND;
    }
    return xTaskCreate(rollback_task, "pet_rollback", 3072, NULL, 5, NULL) == pdPASS ? ESP_OK
                                                                                   : ESP_ERR_NO_MEM;
}

HANDLER(cmd_clear_app) { return pet_clear_app(); }
HANDLER(cmd_factory_reset) { return pet_factory_reset(); }

HANDLER(cmd_open_setup)
{
    pet_net_request_setup();
    return ESP_OK;
}

HANDLER(cmd_identify)
{
    if (!pet_cfg()->on_identify) return ESP_ERR_NOT_SUPPORTED;
    pet_cfg()->on_identify();
    return ESP_OK;
}

HANDLER(cmd_info)
{
    pet_info_json(result);
    return ESP_OK;
}

HANDLER(cmd_config_get)
{
    pet_config_values(result);
    return ESP_OK;
}

HANDLER(cmd_config_set)
{
    char err[96];
    esp_err_t res = pet_config_patch(args, err, sizeof(err));
    if (res != ESP_OK) cJSON_AddStringToObject(result, "error", err);
    else pet_config_values(result);
    return res;
}

HANDLER(cmd_wifi_list)
{
    pet_net_list(cJSON_AddArrayToObject(result, "networks"));
    return ESP_OK;
}

HANDLER(cmd_wifi_scan) { return pet_net_scan(cJSON_AddArrayToObject(result, "networks")); }

HANDLER(cmd_wifi_add)
{
    const char *ssid = str_arg(args, "ssid"), *pass = str_arg(args, "password");
    const cJSON *prio = cJSON_GetObjectItemCaseSensitive(args, "priority");
    if (!ssid[0] || strlen(ssid) > 32 || (pass && strlen(pass) > 63)) return ESP_ERR_INVALID_ARG;
    return pet_net_add(ssid, pass ? pass : "", prio ? prio->valueint : 10);
}

HANDLER(cmd_wifi_forget) { return pet_net_forget(str_arg(args, "ssid")); }

HANDLER(cmd_update)
{
    char err[96] = "", version[33], url[256], sha[65];
    const char *a_url = str_arg(args, "url"), *a_sha = str_arg(args, "sha256");
    if (!a_url) {
        pet_ota_get_release(version, sizeof(version), url, sizeof(url), sha, sizeof(sha));
        if (!url[0]) {
            cJSON_AddStringToObject(result, "error", "no release announced, and no url given");
            return ESP_ERR_NOT_FOUND;
        }
        a_url = url;
        a_sha = sha[0] ? sha : NULL;
    }
    esp_err_t res = pet_ota_pull(a_url, a_sha, err, sizeof(err));
    if (res != ESP_OK && err[0]) cJSON_AddStringToObject(result, "error", err);
    return res;
}

HANDLER(cmd_crash_info)
{
    esp_err_t err = pet_crash_json(result);
    if (err == ESP_ERR_NOT_FOUND) cJSON_AddStringToObject(result, "error", "no crash saved");
    return err;
}

HANDLER(cmd_clear_coredump) { return pet_crash_clear(); }

HANDLER(cmd_tasks)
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

static const pet_arg_t ADD_ARGS[] = {
    {"ssid", PET_STRING, "Network name", true},
    {"password", PET_STRING, "Password (omit for an open network)", false},
    {"priority", PET_INT, "0-255, higher is tried first", false},
};
static const pet_arg_t FORGET_ARGS[] = {{"ssid", PET_STRING, "Network to remove (omit for all)", false}};
static const pet_arg_t UPDATE_ARGS[] = {
    {"url", PET_STRING, "Image URL (omit to install the announced release)", false},
    {"sha256", PET_STRING, "Expected image hash", false},
};

#define CMD(n, h, fn) {.name = n, .help = h, .handler = fn, .in_safe_mode = true}
#define CMDA(n, h, fn, a) \
    {.name = n, .help = h, .handler = fn, .in_safe_mode = true, .args = a, .arg_count = sizeof(a) / sizeof(a[0])}
static const pet_command_t BUILTIN[] = {
    CMD("reboot", "Restart, leaving safe mode", cmd_reboot),
    CMD("safe-mode", "Restart without the app", cmd_safe_mode),
    CMD("rollback", "Return to the previous firmware", cmd_rollback),
    CMD("clear-app", "Erase app settings, keep WiFi and MQTT, and restart", cmd_clear_app),
    CMD("factory-reset", "Erase everything and restart", cmd_factory_reset),
    CMD("open-setup", "Open the setup access point for 10 minutes", cmd_open_setup),
    CMD("identify", "Make the device show itself", cmd_identify),
    CMD("info", "Show the device's status", cmd_info),
    CMD("config-get", "Show settings", cmd_config_get),
    CMD("config-set", "Change settings, given as key=value", cmd_config_set),
    CMD("wifi-list", "List saved networks", cmd_wifi_list),
    CMD("wifi-scan", "Search for networks", cmd_wifi_scan),
    CMDA("wifi-add", "Save a network", cmd_wifi_add, ADD_ARGS),
    CMDA("wifi-forget", "Remove saved networks", cmd_wifi_forget, FORGET_ARGS),
    CMDA("update", "Download and install firmware", cmd_update, UPDATE_ARGS),
    CMD("tasks", "Task list with stack and CPU use", cmd_tasks),
    CMD("crash-info", "Show where the last crash was", cmd_crash_info),
    CMD("clear-coredump", "Erase the saved core dump", cmd_clear_coredump),
};
_Static_assert(sizeof(BUILTIN) / sizeof(BUILTIN[0]) <= N_BUILTIN_MAX, "raise N_BUILTIN_MAX");

void pet_cmd_register_builtin(void)
{
    for (size_t i = 0; i < sizeof(BUILTIN) / sizeof(BUILTIN[0]); i++) pet_register_command(&BUILTIN[i]);
}
