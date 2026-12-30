// Downloads and installs firmware, when told to. A release announced over MQTT
// says from where.
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pet_priv.h"

static const char *TAG = "pet_ota";

typedef struct {
    char url[256], sha[65];
} pull_t;

static esp_err_t pull(const pull_t *p, char *err, size_t err_len)
{
    esp_http_client_config_t c = {
        .url = p->url,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) {
        pet_ota_release();
        snprintf(err, err_len, "bad url");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t res = ESP_FAIL;
    int64_t size = 0;
    int status = 0;
    for (int hop = 0; hop < 5; hop++) {
        res = esp_http_client_open(h, 0);
        if (res != ESP_OK) break;
        size = esp_http_client_fetch_headers(h);
        status = esp_http_client_get_status_code(h);
        if (status < 300 || status >= 400) break;
        esp_http_client_flush_response(h, NULL);
        res = esp_http_client_set_redirection(h);
        esp_http_client_close(h);
        if (res != ESP_OK) break;
    }
    pet_ota_writer_t *w = NULL;
    char *buf = NULL;
    if (res != ESP_OK) {
        snprintf(err, err_len, "download: %s", esp_err_to_name(res));
    } else if (status != 200) {
        snprintf(err, err_len, "download: HTTP %d", status);
        res = ESP_FAIL;
    } else if (size <= 0) {
        snprintf(err, err_len, "download: the server does not say how large the image is (Content-Length)");
        res = ESP_FAIL;
    } else {
        res = pet_ota_open(&w, (size_t)size, false, err, err_len);
    }
    if (res == ESP_OK && !(buf = malloc(4096))) {
        snprintf(err, err_len, "out of memory");
        res = ESP_ERR_NO_MEM;
    }
    size_t left = (size_t)size;
    while (res == ESP_OK && left) {
        int n = esp_http_client_read(h, buf, left < 4096 ? left : 4096);
        if (n <= 0) {
            snprintf(err, err_len, "download interrupted");
            res = ESP_FAIL;
            break;
        }
        left -= n;
        res = pet_ota_write(w, buf, n, err, err_len);
    }
    free(buf);
    if (res == ESP_OK) res = pet_ota_finish(w, p->sha[0] ? p->sha : NULL, err, err_len);
    else if (w) pet_ota_abort(w);
    else pet_ota_release();
    esp_http_client_cleanup(h);
    return res;
}

static void pull_task(void *arg)
{
    pull_t *p = arg;
    char err[96] = "";
    ESP_LOGI(TAG, "downloading %s", p->url);
    esp_err_t res = pull(p, err, sizeof(err));
    free(p);
    if (res == ESP_OK) {
        pet_restart(500);
    } else {
        ESP_LOGE(TAG, "update failed: %s", err);
        pet_signal(PET_SIGNAL_PULL_FAILED, err);
    }
    vTaskDelete(NULL);
}

static esp_err_t start(const char *url, const char *sha, char *err, size_t err_len)
{
    if (!pet_ota_claim(err, err_len)) return ESP_ERR_INVALID_STATE;
    esp_err_t res = ESP_ERR_NO_MEM;
    pull_t *p = calloc(1, sizeof(*p));
    if (p) {
        if (strlcpy(p->url, url, sizeof(p->url)) >= sizeof(p->url) ||
            (sha && strlcpy(p->sha, sha, sizeof(p->sha)) != 64)) {
            snprintf(err, err_len, "url too long, or sha256 is not 64 hex digits");
            res = ESP_ERR_INVALID_ARG;
        } else if (xTaskCreate(pull_task, "pet_pull", 8192, p, 4, NULL) == pdPASS) {
            return ESP_OK;
        }
        free(p);
    }
    pet_ota_release();
    return res;
}

// ------------------------------------------------------------------- release

static struct {
    char version[33], url[256], sha[65];
} s_release;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void on_release(const char *topic, const char *json, size_t len, void *ctx)
{
    cJSON *o = cJSON_ParseWithLength(json, len);
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "version"));
    const char *u = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "url"));
    const char *h = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "sha256"));
    if (len && (!v || !u)) ESP_LOGW(TAG, "ignoring malformed release message");
    portENTER_CRITICAL(&s_lock);
    memset(&s_release, 0, sizeof(s_release));
    if (v && u) {
        strlcpy(s_release.version, v, sizeof(s_release.version));
        strlcpy(s_release.url, u, sizeof(s_release.url));
        if (h) strlcpy(s_release.sha, h, sizeof(s_release.sha));
    }
    portEXIT_CRITICAL(&s_lock);
    cJSON_Delete(o);
    pet_signal(PET_SIGNAL_OTA, NULL);
}

void pet_pull_version(char *out, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(out, s_release.version, len);
    portEXIT_CRITICAL(&s_lock);
}

PET_HANDLER(cmd_update)
{
    char err[96] = "", url[sizeof(s_release.url)], sha[sizeof(s_release.sha)];
    const char *a_url = pet_str_arg(args, "url"), *a_sha = pet_str_arg(args, "sha256");
    if (!a_url) {
        portENTER_CRITICAL(&s_lock);
        strcpy(url, s_release.url);
        strcpy(sha, s_release.sha);
        portEXIT_CRITICAL(&s_lock);
        if (!url[0]) {
            cJSON_AddStringToObject(result, "error", "no release announced, and no url given");
            return ESP_ERR_NOT_FOUND;
        }
        a_url = url;
        a_sha = sha[0] ? sha : NULL;
    }
    esp_err_t res = start(a_url, a_sha, err, sizeof(err));
    if (res != ESP_OK && err[0]) cJSON_AddStringToObject(result, "error", err);
    return res;
}

static void init(void)
{
    char topic[80];
    snprintf(topic, sizeof(topic), "pet/%s/release", pet_cfg()->project);
    pet_mqtt_subscribe(topic, 1, on_release, NULL);
}

static const pet_arg_t ARGS[] = {
    {"url", PET_STRING, "Image URL (omit to install the announced release)", false},
    {"sha256", PET_STRING, "Expected image hash", false},
};
static const pet_command_t COMMANDS[] = {
    PET_CMD("update", "Download and install firmware", cmd_update, PET_ARGS(ARGS)),
};
const pet_feature_t pet_feature_pull = {PET_COMMANDS(COMMANDS), .init = init};
