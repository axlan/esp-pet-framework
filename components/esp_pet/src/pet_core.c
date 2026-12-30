#include <ctype.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "pet_priv.h"
#include "policy/boot_policy.h"

#ifndef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "esp_pet needs CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y. Add sdkconfig.pet.defaults to SDKCONFIG_DEFAULTS."
#endif

static const char *TAG = "pet";
ESP_EVENT_DEFINE_BASE(PET_EVENT);

#define OFFLINE_OTA_MAGIC 0x4F46464Cu

// Survive a reset but not power loss.
static RTC_NOINIT_ATTR boot_record_t s_boot;
static RTC_NOINIT_ATTR uint32_t s_offline_ota;

static const boot_cfg_t BOOT_CFG = {
    .crashes_to_safe = CONFIG_PET_CRASHES_TO_SAFE_MODE,
    .safe_crashes_to_rollback = CONFIG_PET_SAFE_CRASHES_TO_ROLLBACK,
};
static const verify_cfg_t VERIFY_CFG = {
    .confirm_after_ms = CONFIG_PET_CONFIRM_AFTER_S * 1000,
    .give_up_after_ms = CONFIG_PET_CONFIRM_TIMEOUT_S * 1000,
};

static struct {
    pet_config_t cfg;
    char id[40];
    uint32_t boot_id;             // differs on every boot
    bool started;
    volatile bool app_started;    // app_start has returned, or is skipped
    bool safe_mode;
    bool pending_image;
    bool offline_ota;
    bool healthy_done;
    bool http_ok;
    esp_reset_reason_t reset;
    verify_policy_t verify;
    TaskHandle_t task;
    portMUX_TYPE lock;
    bool restart_set, erase_app, erase_default;
    uint32_t restart_from, restart_delay;
} s = {.lock = portMUX_INITIALIZER_UNLOCKED};

extern const pet_feature_t pet_feature_config, pet_feature_mqtt, pet_feature_ha, pet_feature_log, pet_feature_trace,
    pet_feature_core, pet_feature_net, pet_feature_ota, pet_feature_pull, pet_feature_crash, pet_feature_http;
// Settings and commands are listed in this order.
static const pet_feature_t *const FEATURES[] = {
    &pet_feature_config,
#if CONFIG_PET_MQTT
    &pet_feature_mqtt,
#endif
#if CONFIG_PET_HA
    &pet_feature_ha,
#endif
#if CONFIG_PET_LOG
    &pet_feature_log,
#endif
#if CONFIG_PET_TRACE_TASKS
    &pet_feature_trace,
#endif
    &pet_feature_core,
    &pet_feature_net,
    &pet_feature_ota,
#if CONFIG_PET_OTA_PULL
    &pet_feature_pull,
#endif
    &pet_feature_crash,
    &pet_feature_http,
};
#define N_FEATURES (sizeof(FEATURES) / sizeof(FEATURES[0]))

const pet_feature_t *pet_feature(size_t n) { return n < N_FEATURES ? FEATURES[n] : NULL; }

void pet_signal(pet_signal_t signal, const void *data)
{
    for (size_t i = 0; i < N_FEATURES; i++) {
        if (FEATURES[i]->on_signal) FEATURES[i]->on_signal(signal, data);
    }
}

// The Arduino core confirms a new image before setup() runs unless this hook
// says otherwise, which would defeat rollback. Harmless without Arduino.
bool verifyRollbackLater(void);
bool verifyRollbackLater(void) { return true; }

const pet_config_t *pet_cfg(void) { return &s.cfg; }
const char *pet_id(void) { return s.id; }
bool pet_in_safe_mode(void) { return s.safe_mode; }
bool pet_image_pending(void) { return s.pending_image; }
uint32_t pet_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
uint32_t pet_boot_id(void) { return s.boot_id; }
uint32_t pet_uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

const char *pet_version(void)
{
    return s.cfg.version ? s.cfg.version : esp_app_get_description()->version;
}

const char *pet_topic(char *buf, size_t len, const char *suffix)
{
    snprintf(buf, len, "pet/%s/%s", pet_id(), suffix);
    return buf;
}

void pet_wake(void)
{
    if (s.task) xTaskNotifyGive(s.task);
}

void pet_post(pet_event_t id, const void *data, size_t len)
{
    esp_event_post(PET_EVENT, id, data, len, 0);
}

void pet_restart(uint32_t delay_ms)
{
    portENTER_CRITICAL(&s.lock);
    if (!s.restart_set) {
        s.restart_from = pet_now_ms();
        s.restart_delay = delay_ms;
        s.restart_set = true;
    }
    portEXIT_CRITICAL(&s.lock);
    pet_wake();
}

void pet_restart_app(uint32_t delay_ms)
{
    // Someone asked for this, perhaps after fixing a setting, so leave safe mode.
    if (s.safe_mode) boot_policy_retry_app(&s_boot, &BOOT_CFG, false);
    pet_restart(delay_ms);
}

void pet_restart_safe(uint32_t delay_ms)
{
    boot_policy_request_safe(&s_boot);
    pet_restart(delay_ms);
}

void pet_note_offline_ota(void) { s_offline_ota = OFFLINE_OTA_MAGIC; }

bool pet_erasing(void)
{
    portENTER_CRITICAL(&s.lock);
    bool r = s.erase_app || s.erase_default;
    portEXIT_CRITICAL(&s.lock);
    return r;
}

static void erase_partition(const char *name)
{
    nvs_flash_deinit_partition(name);
    ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_erase_partition(name));
}

esp_err_t pet_clear_app(void)
{
    ESP_LOGW(TAG, "erasing app settings");
    portENTER_CRITICAL(&s.lock);
    s.erase_app = true;
    portEXIT_CRITICAL(&s.lock);
    boot_policy_forget(&s_boot);
    pet_restart(500);
    return ESP_OK;
}

esp_err_t pet_factory_reset(void)
{
    ESP_LOGW(TAG, "factory reset");
    portENTER_CRITICAL(&s.lock);
    s.erase_app = true;
    s.erase_default = true;
    portEXIT_CRITICAL(&s.lock);
    boot_policy_forget(&s_boot);
    pet_restart(500);
    return ESP_OK;
}

static boot_reset_t classify(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:
        case ESP_RST_EXT:
        case ESP_RST_UNKNOWN:
            return BOOT_RESET_POWER;
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_CPU_LOCKUP:
            return BOOT_RESET_CRASH;
        case ESP_RST_SW:
        case ESP_RST_USB:
        case ESP_RST_JTAG:
            return BOOT_RESET_REQUESTED;
        default:
            return BOOT_RESET_OTHER;
    }
}

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_EXT: return "reset_pin";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "interrupt_watchdog";
        case ESP_RST_TASK_WDT: return "task_watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_USB: return "usb";
        case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
        default: return "other";
    }
}

static void do_restart(void)
{
    ESP_LOGW(TAG, "restarting");
    pet_post(PET_EVENT_RESTARTING, NULL, 0);
    pet_signal(PET_SIGNAL_RESTART, NULL);
    vTaskDelay(pdMS_TO_TICKS(200));
    portENTER_CRITICAL(&s.lock);
    bool app = s.erase_app, def = s.erase_default;
    portEXIT_CRITICAL(&s.lock);
    if (app) erase_partition(PET_APP_NVS);
    if (def) erase_partition(NVS_DEFAULT_PART_NAME);
    esp_restart();
}

static void check_health(uint32_t now)
{
    const char *late = NULL;
    if (!pet_health_ok(&late)) {
        // A crash rather than a restart, for a core dump that shows what hangs.
        static char why[64];
        snprintf(why, sizeof(why), "health check '%s' missed its deadline", late);
        esp_system_abort(why);
    }

    if (s.pending_image) {
        // An image pushed over the setup AP cannot be asked to have WiFi.
        bool net = pet_is_online() || (s.offline_ota && pet_net_setup_open());
        bool ok = net && s.http_ok && s.app_started && pet_health_all_fed();
        switch (verify_policy_step(&s.verify, ok, now, &VERIFY_CFG)) {
            case VERIFY_CONFIRM:
                if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                    ESP_LOGI(TAG, "new image confirmed");
                    s.pending_image = false;
                    s_offline_ota = 0;
                    pet_signal(PET_SIGNAL_OTA, NULL);
                }
                break;
            case VERIFY_ROLLBACK:
                ESP_LOGE(TAG, "new image did not become healthy, rolling back");
                pet_ota_rollback();
                // Only returns if there is nothing to go back to.
                s.pending_image = false;
                break;
            case VERIFY_WAIT:
                break;
        }
    }

    if (!s.healthy_done && pet_uptime_s() >= CONFIG_PET_HEALTHY_AFTER_S) {
        s.healthy_done = true;
        boot_policy_healthy(&s_boot);
    }

    if (s.safe_mode && !s.restart_set && !pet_ota_busy() && !pet_net_setup_clients() &&
        pet_uptime_s() >= boot_policy_retry_wait_s(&s_boot, CONFIG_PET_SAFE_MODE_RETRY_S)) {
        ESP_LOGW(TAG, "leaving safe mode to try the app again");
        boot_policy_retry_app(&s_boot, &BOOT_CFG, true);
        pet_restart(0);
    }
}

#if CONFIG_PET_BUTTON_GPIO >= 0
static void button_tick(uint32_t now)
{
    static bool down, fired;
    static uint32_t since;
    bool pressed = gpio_get_level(CONFIG_PET_BUTTON_GPIO) == 0;
    if (pressed && !down) {
        since = now;
        fired = false;
    }
    if (pressed && !fired && now - since >= 10000) {
        fired = true;
        pet_factory_reset();
    }
    if (!pressed && down && !fired && now - since >= 3000) pet_net_request_setup();
    down = pressed;
}
#endif

static void pet_task(void *arg)
{
    esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        uint32_t now = pet_now_ms();
        for (size_t i = 0; i < N_FEATURES; i++) {
            if (FEATURES[i]->tick) FEATURES[i]->tick(now);
        }
        check_health(now);
#if CONFIG_PET_BUTTON_GPIO >= 0
        button_tick(now);
#endif
        portENTER_CRITICAL(&s.lock);
        bool due = s.restart_set && pet_now_ms() - s.restart_from >= s.restart_delay;
        bool soon = s.restart_set;
        portEXIT_CRITICAL(&s.lock);
        if (due) do_restart();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(soon ? 100 : 1000));
    }
}

static esp_err_t init_nvs(const char *part)
{
    esp_err_t err = nvs_flash_init_partition(part);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // Unreadable, so there is nothing left to preserve.
        ESP_LOGE(TAG, "NVS partition %s is unusable (%s), erasing", part, esp_err_to_name(err));
        ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_erase_partition(part));
        err = nvs_flash_init_partition(part);
    }
    return err;
}

static bool project_ok(const char *p)
{
    if (!p || !*p || strlen(p) > 24 || *p == '-') return false;
    for (; *p; p++) {
        if (!islower((unsigned char)*p) && !isdigit((unsigned char)*p) && *p != '-') return false;
    }
    return true;
}

static void decide_boot_mode(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    s.pending_image = esp_ota_get_state_partition(running, &st) == ESP_OK &&
                      st == ESP_OTA_IMG_PENDING_VERIFY;
    s.offline_ota = s_offline_ota == OFFLINE_OTA_MAGIC;
    if (!s.pending_image) s_offline_ota = 0;

    uint32_t image_id;
    memcpy(&image_id, esp_app_get_description()->app_elf_sha256, sizeof(image_id));
    s.reset = esp_reset_reason();
    boot_mode_t mode = boot_policy_start(&s_boot, image_id, classify(s.reset),
                                         pet_ota_can_rollback(), &BOOT_CFG);
    if (mode == BOOT_ROLLBACK) {
        ESP_LOGE(TAG, "crashing even in safe mode, going back to the previous image");
        pet_ota_rollback();
        mode = BOOT_SAFE;  // only reached if the rollback failed
    }
    s.safe_mode = mode == BOOT_SAFE;
    if (s.safe_mode) ESP_LOGE(TAG, "SAFE MODE: the app will not be started");
}

esp_err_t pet_start(const pet_config_t *config)
{
    if (s.started) return ESP_ERR_INVALID_STATE;
    if (!config) return ESP_ERR_INVALID_ARG;
#if CONFIG_PET_LOG
    pet_log_init();
#endif
    // Updates are matched by the name in the image, so there can be only one.
    const char *built_as = esp_app_get_description()->project_name;
    if (config->project && strcmp(config->project, built_as)) {
        ESP_LOGE(TAG, "project '%s' must be the name in project() in CMakeLists.txt, which is '%s'",
                 config->project, built_as);
        return ESP_ERR_INVALID_ARG;
    }
    if (!project_ok(built_as)) {
        ESP_LOGE(TAG, "project '%s' must be 1-24 characters from a-z, 0-9 and -", built_as);
        return ESP_ERR_INVALID_ARG;
    }
    s.cfg = *config;
    s.cfg.project = built_as;
    s.boot_id = esp_random();
    pet_crash_init();
    pet_ota_init();
    decide_boot_mode();

    uint8_t mac[6];
    ESP_RETURN_ON_FALSE(esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK, ESP_FAIL, TAG, "no MAC");
    snprintf(s.id, sizeof(s.id), "%s-%02x%02x%02x", s.cfg.project, mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "%s version %s, last reset: %s%s", s.id, pet_version(), reset_name(s.reset),
             s.pending_image ? ", image not confirmed yet" : "");

    ESP_ERROR_CHECK_WITHOUT_ABORT(init_nvs(NVS_DEFAULT_PART_NAME));
    ESP_ERROR_CHECK_WITHOUT_ABORT(init_nvs(PET_APP_NVS));
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    pet_config_load();
    for (size_t i = 0; i < N_FEATURES; i++) {
        if (FEATURES[i]->init) FEATURES[i]->init();
    }

    // From here on a failure is logged but does not stop the app. A new image
    // without a working network or HTTP server is never confirmed.
    err = pet_http_start();
    s.http_ok = err == ESP_OK;
    if (err != ESP_OK) ESP_LOGE(TAG, "HTTP server: %s", esp_err_to_name(err));
    err = pet_net_start();
    if (err != ESP_OK) ESP_LOGE(TAG, "WiFi: %s", esp_err_to_name(err));
#if CONFIG_PET_SERIAL
    pet_serial_start();
#endif
    // This image came through the setup network. Open it again, so that the
    // image can be confirmed and whoever sent it can see the result.
    if (s.offline_ota) pet_net_request_setup();

#if CONFIG_PET_BUTTON_GPIO >= 0
    gpio_config_t io = {.pin_bit_mask = 1ULL << CONFIG_PET_BUTTON_GPIO,
                        .mode = GPIO_MODE_INPUT,
                        .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
#endif

    verify_policy_init(&s.verify, pet_now_ms());
    if (xTaskCreate(pet_task, "esp_pet", CONFIG_PET_TASK_STACK, NULL, CONFIG_PET_TASK_PRIORITY,
                    &s.task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s.started = true;
    if (!s.safe_mode && s.cfg.app_start) s.cfg.app_start();
    s.app_started = true;
    return ESP_OK;
}

void pet_info_json(cJSON *out)
{
    char name[64];
    pet_get_string("name", name, sizeof(name));
    cJSON_AddNumberToObject(out, "api", PET_API_VERSION);
    cJSON_AddStringToObject(out, "id", s.id);
    cJSON_AddStringToObject(out, "name", name[0] ? name : s.id);
    cJSON_AddStringToObject(out, "project", s.cfg.project);
    cJSON_AddStringToObject(out, "version", pet_version());
    // The start of the ELF file's hash, by which the host finds that file.
    const uint8_t *sha = esp_app_get_description()->app_elf_sha256;
    char build_id[17];
    for (int i = 0; i < 8; i++) snprintf(build_id + 2 * i, 3, "%02x", sha[i]);
    cJSON_AddStringToObject(out, "build_id", build_id);
    cJSON_AddStringToObject(out, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(out, "state", pet_net_state());
    cJSON_AddBoolToObject(out, "safe_mode", s.safe_mode);
    cJSON_AddBoolToObject(out, "setup_open", pet_net_setup_open());
    char boot_id[9];
    snprintf(boot_id, sizeof(boot_id), "%08x", (unsigned)s.boot_id);
    cJSON_AddStringToObject(out, "boot_id", boot_id);
    cJSON_AddNumberToObject(out, "uptime_s", pet_uptime_s());
    cJSON_AddStringToObject(out, "reset_reason", reset_name(s.reset));
    cJSON_AddNumberToObject(out, "crashes", s_boot.crashes);
    cJSON_AddBoolToObject(out, "coredump", pet_crash_saved());
    cJSON_AddNumberToObject(out, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(out, "heap_min", esp_get_minimum_free_heap_size());
    pet_net_info(cJSON_AddObjectToObject(out, "wifi"));
#if CONFIG_PET_MQTT
    cJSON *mqtt = cJSON_AddObjectToObject(out, "mqtt");
    cJSON_AddBoolToObject(mqtt, "configured", pet_mqtt_configured());
    cJSON_AddBoolToObject(mqtt, "connected", pet_mqtt_connected());
#endif
    pet_ota_info(cJSON_AddObjectToObject(out, "ota"));
}
