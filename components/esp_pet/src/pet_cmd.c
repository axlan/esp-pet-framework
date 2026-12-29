#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "pet_priv.h"
#include "policy/json_depth.h"

static const char *TAG = "pet_cmd";
#define N_BUILTIN_MAX 24  // the framework has 19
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

static esp_err_t add(const pet_command_t *c)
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

void pet_cmd_init(void)
{
    if (s_count) return;
    const pet_feature_t *f;
    for (size_t n = 0; (f = pet_feature(n)); n++) {
        for (size_t i = 0; i < f->command_count; i++) ESP_ERROR_CHECK(add(&f->commands[i]));
    }
}

esp_err_t pet_register_command(const pet_command_t *c)
{
    pet_cmd_init();  // so that the framework's names are taken
    return add(c);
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
    for (cJSON *v = c->any_args ? NULL : args->child; v; v = v->next) {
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

static void commands_schema(cJSON *out)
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

void pet_schema(cJSON *out)
{
    pet_config_schema(cJSON_AddArrayToObject(out, "settings"));
    commands_schema(cJSON_AddArrayToObject(out, "commands"));
}

// ------------------------------------------------------------------- feature

PET_HANDLER(cmd_schema)
{
    pet_schema(result);
    return ESP_OK;
}

static const pet_command_t COMMANDS[] = {
    PET_CMD("schema", "Describe every setting and command", cmd_schema),
};
const pet_feature_t pet_feature_cmd = {PET_COMMANDS(COMMANDS)};
