#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"
#include "pet_priv.h"
#include "policy/net_policy.h"

static const char *TAG = "pet_mqtt";

#define STATE_PERIOD_MS 30000

typedef struct sub {
    struct sub *next;
    pet_mqtt_fn_t fn;
    void *ctx;
    int qos;
    char topic[];
} sub_t;

static struct {
    esp_mqtt_client_handle_t client;
    SemaphoreHandle_t lock;  // guards `subs`, which only ever grows
    sub_t *subs;
    volatile bool connected, configured, dirty, waiting;
    volatile uint32_t dirty_at;
    uint32_t attempts, wait_from, wait_ms, state_at;
    char status_topic[64];
    char *rx, *rx_topic;     // message being reassembled
    size_t rx_len, rx_total;
} s;

// Host, user and password live as long as the client that points at them.
static char s_host[128], s_user[128], s_pass[128];

// Not while new settings wait to be applied: the link is still to the old broker.
bool pet_mqtt_connected(void) { return s.connected && !s.dirty; }
bool pet_mqtt_configured(void) { return s.configured; }

const char *pet_topic(char *buf, size_t len, const char *suffix)
{
    snprintf(buf, len, "pet/%s/%s", pet_id(), suffix);
    return buf;
}

esp_err_t pet_mqtt_publish(const char *topic, const void *data, size_t len, int qos, bool retain)
{
    if (!s.connected) return ESP_ERR_INVALID_STATE;
    return esp_mqtt_client_publish(s.client, topic, data, (int)len, qos, retain) >= 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t pet_mqtt_publish_json(const char *suffix, const cJSON *json, bool retain)
{
    if (!s.connected) return ESP_ERR_INVALID_STATE;
    char topic[80];
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return ESP_ERR_NO_MEM;
    // A zero length means "use strlen", which is right here.
    esp_err_t err = pet_mqtt_publish(pet_topic(topic, sizeof(topic), suffix), text, 0, 0, retain);
    free(text);
    return err;
}

esp_err_t pet_mqtt_subscribe(const char *topic, int qos, pet_mqtt_fn_t fn, void *ctx)
{
    if (!topic || !fn) return ESP_ERR_INVALID_ARG;
    size_t n = strlen(topic) + 1;
    sub_t *sub = malloc(sizeof(*sub) + n);
    if (!sub) return ESP_ERR_NO_MEM;
    sub->fn = fn;
    sub->ctx = ctx;
    sub->qos = qos;
    memcpy(sub->topic, topic, n);
    if (!s.lock) s.lock = xSemaphoreCreateMutex();
    xSemaphoreTake(s.lock, portMAX_DELAY);
    sub->next = s.subs;
    s.subs = sub;
    xSemaphoreGive(s.lock);
    if (s.connected) esp_mqtt_client_subscribe_single(s.client, sub->topic, qos);
    return ESP_OK;
}

static bool topic_match(const char *f, const char *t)
{
    while (*f) {
        if (*f == '#') return true;
        if (*f == '+') {
            f++;
            while (*t && *t != '/') t++;
        } else if (*f == *t) {
            f++;
            t++;
        } else {
            return !*t && !strcmp(f, "/#");  // a/# also matches a
        }
    }
    return !*t;
}

static void run_command(const char *name, const char *data, size_t len)
{
    cJSON *args = len ? cJSON_ParseWithLength(data, len) : cJSON_CreateObject();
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
    pet_mqtt_publish_json("resp", reply, false);
    cJSON_Delete(reply);
    cJSON_Delete(args);
}

static void dispatch(const char *topic, const char *data, size_t len, bool retained)
{
    char prefix[64];
    pet_topic(prefix, sizeof(prefix), "cmd/");
    if (!strncmp(topic, prefix, strlen(prefix))) {
        // A retained "reboot" would run again on every connection, forever.
        if (retained) ESP_LOGW(TAG, "ignoring retained command %s", topic);
        else run_command(topic + strlen(prefix), data, len);
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    sub_t *sub = s.subs;
    xSemaphoreGive(s.lock);
    // Entries are never removed, so walking without the lock is safe and lets
    // handlers subscribe.
    for (; sub; sub = sub->next) {
        if (topic_match(sub->topic, topic)) sub->fn(topic, data, len, sub->ctx);
    }
}

static void drop_partial(void)
{
    free(s.rx);
    free(s.rx_topic);
    s.rx = s.rx_topic = NULL;
}

// Large messages arrive in pieces, and only the first carries the topic.
static void on_data(const esp_mqtt_event_t *e)
{
    if (e->current_data_offset == 0) {
        drop_partial();
        if (e->total_data_len > CONFIG_PET_MQTT_MAX_MESSAGE) {
            ESP_LOGW(TAG, "dropping a %d-byte message", e->total_data_len);
            return;
        }
        s.rx_topic = strndup(e->topic, e->topic_len);
        s.rx = malloc(e->total_data_len + 1);
        s.rx_total = e->total_data_len;
        s.rx_len = 0;
    }
    if (!s.rx || !s.rx_topic || s.rx_len + e->data_len > s.rx_total) return drop_partial();
    memcpy(s.rx + s.rx_len, e->data, e->data_len);
    s.rx_len += e->data_len;
    if (s.rx_len < s.rx_total) return;
    s.rx[s.rx_len] = 0;
    dispatch(s.rx_topic, s.rx, s.rx_len, e->retain);
    drop_partial();
}

static void publish_state(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", pet_net_state());
    cJSON_AddBoolToObject(o, "safe_mode", pet_in_safe_mode());
    cJSON_AddNumberToObject(o, "rssi", pet_net_rssi());
    cJSON_AddNumberToObject(o, "uptime_s", pet_now_ms() / 1000);
    cJSON_AddNumberToObject(o, "heap_free", esp_get_free_heap_size());
    pet_mqtt_publish_json("state", o, true);
    cJSON_Delete(o);
}

static void on_connected(void)
{
    char topic[80];
    ESP_LOGI(TAG, "connected");
    s.attempts = 0;
    s.waiting = false;
    s.connected = true;
    pet_mqtt_publish(s.status_topic, "online", 6, 1, true);
    esp_mqtt_client_subscribe_single(s.client, pet_topic(topic, sizeof(topic), "cmd/#"), 1);
    xSemaphoreTake(s.lock, portMAX_DELAY);
    sub_t *sub = s.subs;
    xSemaphoreGive(s.lock);
    for (; sub; sub = sub->next) esp_mqtt_client_subscribe_single(s.client, sub->topic, sub->qos);

    cJSON *info = cJSON_CreateObject();
    pet_info_json(info);
    pet_mqtt_publish_json("info", info, true);
    cJSON_Delete(info);
    publish_state();
    pet_ha_on_connected();
    pet_post(PET_EVENT_MQTT_CONNECTED, NULL, 0);
    pet_wake();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_CONNECTED:
            on_connected();
            break;
        case MQTT_EVENT_DISCONNECTED:
            // Also sent for every failed attempt.
            if (s.connected) pet_post(PET_EVENT_MQTT_DISCONNECTED, NULL, 0);
            s.connected = false;
            drop_partial();
            s.wait_ms = net_backoff_ms(s.attempts++, 2000, 120000, esp_random());
            s.wait_from = pet_now_ms();
            s.waiting = true;
            ESP_LOGW(TAG, "disconnected, next attempt in %u ms", (unsigned)s.wait_ms);
            break;
        case MQTT_EVENT_DATA:
            on_data(data);
            break;
        default:
            break;
    }
}

static void on_release(const char *topic, const char *data, size_t len, void *ctx)
{
    pet_ota_set_release(data, len);
}

void pet_mqtt_init(void)
{
    if (!s.lock) s.lock = xSemaphoreCreateMutex();
    char topic[80];
    snprintf(topic, sizeof(topic), "pet/%s/release", pet_cfg()->project);
    pet_mqtt_subscribe(topic, 1, on_release, NULL);
    pet_topic(s.status_topic, sizeof(s.status_topic), "status");
    pet_get_string("mqtt_host", s_host, sizeof(s_host));
    s.configured = s_host[0] != 0;
    s.dirty = true;
}

void pet_mqtt_reconfigure(void)
{
    // Called once per setting, so wait for the last one before reconnecting.
    s.dirty_at = pet_now_ms();
    s.dirty = true;
}

static void rebuild(void)
{
    if (s.client) {
        // Can wait for a connection attempt to time out.
        esp_task_wdt_delete(NULL);
        if (s.connected) pet_mqtt_publish(s.status_topic, "offline", 7, 1, true);
        s.connected = false;
        esp_mqtt_client_destroy(s.client);
        esp_task_wdt_add(NULL);
        s.client = NULL;
    }
    s.waiting = false;
    s.attempts = 0;
    pet_get_string("mqtt_host", s_host, sizeof(s_host));
    pet_get_string("mqtt_user", s_user, sizeof(s_user));
    pet_get_string("mqtt_pass", s_pass, sizeof(s_pass));
    s.configured = s_host[0] != 0;
    if (!s.configured) return;

    bool tls = pet_get_bool("mqtt_tls");
    int port = (int)pet_get_int("mqtt_port");
    esp_mqtt_client_config_t c = {
        .broker.address.hostname = s_host,
        .broker.address.port = port ? port : tls ? 8883 : 1883,
        .broker.address.transport = tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
        .broker.verification.crt_bundle_attach = tls ? esp_crt_bundle_attach : NULL,
        .credentials.client_id = pet_id(),
        .credentials.username = s_user[0] ? s_user : NULL,
        .credentials.authentication.password = s_pass[0] ? s_pass : NULL,
        .session.last_will = {.topic = s.status_topic, .msg = "offline", .qos = 1, .retain = true},
        .session.keepalive = 30,
        .network.disable_auto_reconnect = true,  // pet_mqtt_tick() has the backoff
        .network.timeout_ms = 5000,
        .buffer.size = 2048,
    };
    s.client = esp_mqtt_client_init(&c);
    if (!s.client) {
        ESP_LOGE(TAG, "cannot create client");
        return;
    }
    esp_mqtt_client_register_event(s.client, ESP_EVENT_ANY_ID, on_event, NULL);
    ESP_LOGI(TAG, "connecting to %s:%d%s", s_host, port ? port : tls ? 8883 : 1883, tls ? " (TLS)" : "");
    if (esp_mqtt_client_start(s.client) != ESP_OK) ESP_LOGE(TAG, "cannot start client");
}

void pet_mqtt_tick(void)
{
    if (!pet_is_online()) return;
    uint32_t now = pet_now_ms();
    if (s.dirty) {
        if (now - s.dirty_at < 300) return;
        s.dirty = false;
        rebuild();
        return;
    }
    // Fails harmlessly until the client task has gone idle; tried again next tick.
    if (s.waiting && now - s.wait_from >= s.wait_ms && esp_mqtt_client_reconnect(s.client) == ESP_OK) {
        s.waiting = false;
    }
    if (s.connected && now - s.state_at >= STATE_PERIOD_MS) {
        s.state_at = now;
        publish_state();
    }
}

void pet_mqtt_shutdown(void)
{
    if (s.connected) pet_mqtt_publish(s.status_topic, "offline", 7, 0, true);
}
