#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "pet_priv.h"
#include "policy/net_policy.h"

static const char *TAG = "pet_mqtt";

#define STATE_PERIOD_MS 30000
#define SETTLE_MS 300      // settings change one by one, so wait for the last
#define REBUILD_RETRY_MS 10000

typedef struct sub {
    struct sub *next;
    pet_mqtt_fn_t fn;
    void *ctx;
    int qos;
    char topic[];
} sub_t;

static struct {
    // `lock` guards everything down to `subs`. It is never held while calling the
    // MQTT library, which has a lock of its own that it holds while calling us.
    portMUX_TYPE lock;
    esp_mqtt_client_handle_t client;
    int users;               // tasks inside a call on `client`, which must outlive them
    volatile bool connected, waiting;
    uint32_t wait_from, wait_ms;
    sub_t *subs;             // only ever grows at the head

    volatile bool configured, dirty;
    volatile uint32_t dirty_at, dirty_wait;
    uint32_t attempts, state_at;
    char status_topic[64];
    char *rx, *rx_topic;     // message being reassembled
    size_t rx_len, rx_total;
} s = {.lock = portMUX_INITIALIZER_UNLOCKED};

// Host, user and password live as long as the client that points at them.
static char s_host[128], s_user[128], s_pass[128];

// Not while new settings wait to be applied: the link is still to the old broker.
bool pet_mqtt_connected(void) { return s.connected && !s.dirty; }
bool pet_mqtt_configured(void) { return s.configured; }

// The connected client, or NULL. It is not destroyed until client_release().
static esp_mqtt_client_handle_t client_acquire(void)
{
    portENTER_CRITICAL(&s.lock);
    esp_mqtt_client_handle_t c = s.connected ? s.client : NULL;
    if (c) s.users++;
    portEXIT_CRITICAL(&s.lock);
    return c;
}

static void client_release(void)
{
    portENTER_CRITICAL(&s.lock);
    s.users--;
    portEXIT_CRITICAL(&s.lock);
}

esp_err_t pet_mqtt_publish(const char *topic, const void *data, size_t len, int qos, bool retain)
{
    esp_mqtt_client_handle_t c = client_acquire();
    if (!c) return ESP_ERR_INVALID_STATE;
    // With a length of zero the library would look for the end of a string.
    int id = esp_mqtt_client_publish(c, topic, len ? data : NULL, (int)len, qos, retain);
    client_release();
    return id >= 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t pet_mqtt_publish_json(const char *suffix, const cJSON *json, bool retain)
{
    if (!s.connected) return ESP_ERR_INVALID_STATE;
    char topic[80];
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return ESP_ERR_NO_MEM;
    esp_err_t err = pet_mqtt_publish(pet_topic(topic, sizeof(topic), suffix), text, strlen(text), 0, retain);
    free(text);
    return err;
}

void pet_mqtt_subscribe_now(const char *topic, int qos)
{
    esp_mqtt_client_handle_t c = client_acquire();
    if (!c) return;
    esp_mqtt_client_subscribe_single(c, topic, qos);
    client_release();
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
    portENTER_CRITICAL(&s.lock);
    sub->next = s.subs;
    s.subs = sub;
    portEXIT_CRITICAL(&s.lock);
    pet_mqtt_subscribe_now(sub->topic, qos);
    return ESP_OK;
}

// Entries are never removed, so the list can be walked without the lock.
static sub_t *first_sub(void)
{
    portENTER_CRITICAL(&s.lock);
    sub_t *sub = s.subs;
    portEXIT_CRITICAL(&s.lock);
    return sub;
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
    cJSON *reply = pet_cmd_reply(name, data, len);
    pet_mqtt_publish_json("resp", reply, false);
    cJSON_Delete(reply);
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
    pet_signal(PET_SIGNAL_MQTT_MESSAGE, &(pet_message_t){topic, data, len});
    for (sub_t *sub = first_sub(); sub; sub = sub->next) {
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
    if (e->data_len) memcpy(s.rx + s.rx_len, e->data, e->data_len);
    s.rx_len += e->data_len;
    if (s.rx_len < s.rx_total) return;
    s.rx[s.rx_len] = 0;
    dispatch(s.rx_topic, s.rx, s.rx_len, e->retain);
    drop_partial();
}

static void publish_crash(void)
{
    char topic[80];
    cJSON *o = cJSON_CreateObject();
    // An empty message removes the retained one, also when the crash was erased
    // while the broker was away.
    if (pet_crash_json(o) == ESP_OK) pet_mqtt_publish_json("crash", o, true);
    else pet_mqtt_publish(pet_topic(topic, sizeof(topic), "crash"), "", 0, 1, true);
    cJSON_Delete(o);
}

static void publish_pull_failed(const char *why)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "cmd", "update");
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", why);
    pet_mqtt_publish_json("resp", o, false);
    cJSON_Delete(o);
}

static void publish_state(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", pet_net_state());
    cJSON_AddBoolToObject(o, "safe_mode", pet_in_safe_mode());
    cJSON_AddNumberToObject(o, "rssi", pet_net_rssi());
    cJSON_AddNumberToObject(o, "uptime_s", pet_uptime_s());
    cJSON_AddNumberToObject(o, "heap_free", esp_get_free_heap_size());
    pet_mqtt_publish_json("state", o, true);
    cJSON_Delete(o);
}

static void on_connected(esp_mqtt_client_handle_t client)
{
    char topic[80];
    portENTER_CRITICAL(&s.lock);
    bool current = client == s.client;
    if (current) {
        s.connected = true;
        s.waiting = false;
    }
    portEXIT_CRITICAL(&s.lock);
    if (!current) return;
    ESP_LOGI(TAG, "connected");
    s.attempts = 0;
    pet_mqtt_publish(s.status_topic, "online", 6, 1, true);
    pet_mqtt_subscribe_now(pet_topic(topic, sizeof(topic), "cmd/#"), 1);
    for (sub_t *sub = first_sub(); sub; sub = sub->next) pet_mqtt_subscribe_now(sub->topic, sub->qos);

    cJSON *info = cJSON_CreateObject();
    pet_info_json(info);
    pet_mqtt_publish_json("info", info, true);
    cJSON_Delete(info);
    publish_state();
    publish_crash();
    pet_signal(PET_SIGNAL_MQTT_UP, NULL);
    pet_post(PET_EVENT_MQTT_CONNECTED, NULL, 0);
    pet_wake();
}

// Also sent for every failed attempt.
static void on_disconnected(esp_mqtt_client_handle_t client)
{
    uint32_t wait = net_backoff_ms(s.attempts, 2000, 120000, esp_random());
    portENTER_CRITICAL(&s.lock);
    bool current = client == s.client;
    bool was_connected = current && s.connected;
    if (current) {
        s.connected = false;
        s.wait_ms = wait;
        s.wait_from = pet_now_ms();
        s.waiting = true;
    }
    portEXIT_CRITICAL(&s.lock);
    if (!current) return;  // being destroyed
    s.attempts++;
    drop_partial();
    if (was_connected) pet_post(PET_EVENT_MQTT_DISCONNECTED, NULL, 0);
    ESP_LOGW(TAG, "disconnected, next attempt in %u ms", (unsigned)wait);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const esp_mqtt_event_t *e = data;
    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_CONNECTED:
            on_connected(e->client);
            break;
        case MQTT_EVENT_DISCONNECTED:
            on_disconnected(e->client);
            break;
        case MQTT_EVENT_DATA:
            on_data(e);
            break;
        default:
            break;
    }
}

static void init(void)
{
    pet_topic(s.status_topic, sizeof(s.status_topic), "status");
    pet_get_string("mqtt_host", s_host, sizeof(s_host));
    s.configured = s_host[0] != 0;
    s.dirty = true;
}

static void rebuild_after(uint32_t ms)
{
    s.dirty_wait = ms;
    s.dirty_at = pet_now_ms();
    s.dirty = true;
}

void pet_mqtt_reconfigure(void) { rebuild_after(SETTLE_MS); }

// False if there is not enough memory for a client.
static bool rebuild(void)
{
    if (s.client) {
        // Can wait for a connection attempt to time out.
        esp_task_wdt_delete(NULL);
        pet_mqtt_publish(s.status_topic, "offline", 7, 1, true);
        portENTER_CRITICAL(&s.lock);
        esp_mqtt_client_handle_t old = s.client;
        bool was_connected = s.connected;
        s.client = NULL;  // from here on nobody can start using it
        s.connected = s.waiting = false;
        portEXIT_CRITICAL(&s.lock);
        for (;;) {
            portENTER_CRITICAL(&s.lock);
            int users = s.users;
            portEXIT_CRITICAL(&s.lock);
            if (!users) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        esp_mqtt_client_destroy(old);  // waits for its task, so for our handlers too
        esp_task_wdt_add(NULL);
        drop_partial();
        if (was_connected) pet_post(PET_EVENT_MQTT_DISCONNECTED, NULL, 0);
    }
    s.attempts = 0;
    pet_get_string("mqtt_host", s_host, sizeof(s_host));
    pet_get_string("mqtt_user", s_user, sizeof(s_user));
    pet_get_string("mqtt_pass", s_pass, sizeof(s_pass));
    s.configured = s_host[0] != 0;
    if (!s.configured) return true;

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
        .network.disable_auto_reconnect = true,  // tick() has the backoff
        .network.timeout_ms = 5000,
        .buffer.size = 2048,
    };
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&c);
    if (!client) {
        ESP_LOGE(TAG, "cannot create client");
        return false;
    }
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_event, NULL);
    portENTER_CRITICAL(&s.lock);
    s.client = client;
    portEXIT_CRITICAL(&s.lock);
    ESP_LOGI(TAG, "connecting to %s:%d%s", s_host, port ? port : tls ? 8883 : 1883, tls ? " (TLS)" : "");
    if (esp_mqtt_client_start(client) == ESP_OK) return true;
    ESP_LOGE(TAG, "cannot start client");
    return false;
}

static void tick(uint32_t now)
{
    if (!pet_is_online()) return;
    if (s.dirty) {
        if (now - s.dirty_at < s.dirty_wait) return;
        s.dirty = false;
        if (!rebuild()) rebuild_after(REBUILD_RETRY_MS);
        return;
    }
    // Cleared before the call: the attempt can fail, and set it again, before
    // the call returns.
    portENTER_CRITICAL(&s.lock);
    bool due = s.waiting && now - s.wait_from >= s.wait_ms;
    if (due) s.waiting = false;
    portEXIT_CRITICAL(&s.lock);
    // Fails harmlessly until the client task has gone idle; tried again next tick.
    if (due && esp_mqtt_client_reconnect(s.client) != ESP_OK) s.waiting = true;
    if (s.connected && now - s.state_at >= STATE_PERIOD_MS) {
        s.state_at = now;
        publish_state();
    }
}

static void on_signal(pet_signal_t signal, const void *data)
{
    if (!s.connected) return;
    if (signal == PET_SIGNAL_CRASH) publish_crash();
    if (signal == PET_SIGNAL_PULL_FAILED) publish_pull_failed(data);
    if (signal == PET_SIGNAL_RESTART) pet_mqtt_publish(s.status_topic, "offline", 7, 0, true);
}

static void changed(const char *key) { pet_mqtt_reconfigure(); }

static const pet_setting_t SETTINGS[] = {
    {.key = "mqtt_host", .type = PET_STRING, .help = "MQTT broker (empty: MQTT off)", .def = CONFIG_PET_MQTT_HOST, .max = 127, .on_change = changed},
    {.key = "mqtt_port", .type = PET_INT, .help = "MQTT port (0: 1883, or 8883 with TLS)", .def = "0", .min = 0, .max = 65535, .on_change = changed},
    {.key = "mqtt_tls", .type = PET_BOOL, .help = "Use TLS, checked against public CAs", .def = "false", .on_change = changed},
    {.key = "mqtt_user", .type = PET_STRING, .help = "MQTT user name", .def = "", .max = 127, .on_change = changed},
    {.key = "mqtt_pass", .type = PET_STRING, .help = "MQTT password", .def = "", .max = 127, .secret = true, .on_change = changed},
};
_Static_assert(sizeof(SETTINGS) / sizeof(SETTINGS[0]) == PET_MQTT_SETTINGS, "update PET_MQTT_SETTINGS");
const pet_feature_t pet_feature_mqtt = {PET_SETTINGS(SETTINGS), .init = init, .tick = tick, .on_signal = on_signal};
