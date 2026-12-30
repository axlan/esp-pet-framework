#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pet_priv.h"

static const char *TAG = "pet_ota";

#define DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))
#define HEAD_SIZE (DESC_OFFSET + sizeof(esp_app_desc_t))

struct pet_ota_writer {
    esp_ota_handle_t handle;
    const esp_partition_t *part;
    size_t size, written, head_len;
    bool force, began;
    uint8_t head[HEAD_SIZE];
};

static atomic_bool s_busy;  // from the start of a download or upload to its end
static volatile int s_percent = -1;

// IDF maps the image it verifies through one global, so two checks at once make
// both fail. Everything that verifies an image holds this lock.
static SemaphoreHandle_t s_verify;

void pet_ota_init(void) { s_verify = xSemaphoreCreateMutex(); }

// Cheap enough for every status report: the full check hashes the whole slot.
// pet_ota_rollback() does that check before it changes anything.
bool pet_ota_can_rollback(void)
{
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t st;
    esp_app_desc_t desc;
    return other && other != esp_ota_get_running_partition() &&
           esp_ota_get_state_partition(other, &st) == ESP_OK &&
           (st == ESP_OTA_IMG_VALID || st == ESP_OTA_IMG_UNDEFINED) &&
           esp_ota_get_partition_description(other, &desc) == ESP_OK;
}

bool pet_ota_rollback_verified(void)
{
    xSemaphoreTake(s_verify, portMAX_DELAY);
    bool ok = esp_ota_check_rollback_is_possible();
    xSemaphoreGive(s_verify);
    return ok;
}

void pet_ota_rollback(void)
{
    xSemaphoreTake(s_verify, portMAX_DELAY);
    esp_ota_mark_app_invalid_rollback_and_reboot();
    xSemaphoreGive(s_verify);
}

bool pet_ota_busy(void) { return s_busy; }
int pet_ota_percent(void) { return s_percent; }

static void set_percent(int p)
{
    if (p == s_percent) return;
    bool report = p < 0 || p / 10 != s_percent / 10;
    s_percent = p;
    if (report) pet_signal(PET_SIGNAL_OTA, NULL);
}

bool pet_ota_claim(char *err, size_t err_len)
{
    if (pet_image_pending()) {
        snprintf(err, err_len, "the running firmware is not confirmed yet, try again in a minute");
        return false;
    }
    if (atomic_exchange(&s_busy, true)) {
        snprintf(err, err_len, "another update is running");
        return false;
    }
    return true;
}

void pet_ota_release(void) { s_busy = false; }

static void end(pet_ota_writer_t *w)
{
    free(w);
    set_percent(-1);
    pet_ota_release();
}

esp_err_t pet_ota_open(pet_ota_writer_t **out, size_t size, bool force, char *err, size_t err_len)
{
    *out = NULL;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || size < HEAD_SIZE || size > part->size) {
        snprintf(err, err_len, "image is %u bytes, the slot holds %u", (unsigned)size, part ? (unsigned)part->size : 0);
        return ESP_ERR_INVALID_ARG;
    }
    pet_ota_writer_t *w = calloc(1, sizeof(*w));
    if (!w) {
        snprintf(err, err_len, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    w->part = part;
    w->size = size;
    w->force = force;
    *out = w;
    return ESP_OK;
}

static esp_err_t check_head(pet_ota_writer_t *w, char *err, size_t err_len)
{
    esp_image_header_t img;
    esp_app_desc_t desc;
    memcpy(&img, w->head, sizeof(img));
    memcpy(&desc, w->head + DESC_OFFSET, sizeof(desc));
    if (img.magic != ESP_IMAGE_HEADER_MAGIC || desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        snprintf(err, err_len, "not an ESP application image");
        return ESP_ERR_INVALID_ARG;
    }
    if (img.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        snprintf(err, err_len, "image is for a different chip");
        return ESP_ERR_INVALID_ARG;
    }
    const char *mine = esp_app_get_description()->project_name;
    if (!w->force && strncmp(desc.project_name, mine, sizeof(desc.project_name))) {
        snprintf(err, err_len, "image is for project %.31s, not %.31s", desc.project_name, mine);
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGI(TAG, "installing %.32s to %s", desc.version, w->part->label);
    return ESP_OK;
}

static esp_err_t begin(pet_ota_writer_t *w, size_t erase, char *err, size_t err_len)
{
    esp_err_t res = esp_ota_begin(w->part, erase, &w->handle);
    if (res != ESP_OK) {
        snprintf(err, err_len, "begin: %s", esp_err_to_name(res));
        return res;
    }
    w->began = true;
    pet_post(PET_EVENT_OTA_STARTED, NULL, 0);
    return ESP_OK;
}

static esp_err_t flash_write(pet_ota_writer_t *w, const void *data, size_t len, char *err, size_t err_len)
{
    esp_err_t res = esp_ota_write(w->handle, data, len);
    if (res != ESP_OK) snprintf(err, err_len, "flash write: %s", esp_err_to_name(res));
    w->written += len;
    set_percent((int)(w->written * 100 / w->size));
    return res;
}

esp_err_t pet_ota_write(pet_ota_writer_t *w, const void *data, size_t len, char *err, size_t err_len)
{
    const uint8_t *p = data;
    if (!w->began) {
        size_t n = HEAD_SIZE - w->head_len;
        if (n > len) n = len;
        memcpy(w->head + w->head_len, p, n);
        w->head_len += n;
        p += n;
        len -= n;
        if (w->head_len < HEAD_SIZE) return ESP_OK;
        // Nothing is erased until the image looks right for this device.
        esp_err_t res = check_head(w, err, err_len);
        if (res != ESP_OK) return res;
        // Erases all that the image needs at once: whole 64 KB blocks take much less
        // time than their sectors.
        res = begin(w, w->size, err, err_len);
        if (res != ESP_OK) return res;
        res = flash_write(w, w->head, HEAD_SIZE, err, err_len);
        if (res != ESP_OK) return res;
    }
    if (len > w->size - w->written) {
        snprintf(err, err_len, "more data than announced");
        return ESP_ERR_INVALID_ARG;
    }
    return len ? flash_write(w, p, len, err, err_len) : ESP_OK;
}

#if CONFIG_PET_OTA_SECTORS
esp_err_t pet_ota_begin_changed(pet_ota_writer_t *w, const uint8_t *head, char *err, size_t err_len)
{
    memcpy(w->head, head, HEAD_SIZE);
    esp_err_t res = check_head(w, err, err_len);
    return res == ESP_OK ? begin(w, PET_OTA_SECTOR, err, err_len) : res;
}

esp_err_t pet_ota_put(pet_ota_writer_t *w, size_t at, const uint8_t *sector, size_t erase, char *err, size_t err_len)
{
    esp_err_t res = erase ? esp_partition_erase_range(w->part, at, erase) : ESP_OK;
    if (res == ESP_OK) res = esp_ota_write_with_offset(w->handle, sector, PET_OTA_SECTOR, at);
    if (res != ESP_OK) snprintf(err, err_len, "flash write: %s", esp_err_to_name(res));
    w->written = at ? at : w->size;  // the first one comes last
    set_percent((int)(w->written * 100 / w->size));
    return res;
}
#endif

void pet_ota_abort(pet_ota_writer_t *w)
{
    if (!w) return;
    if (w->began) {
        esp_ota_abort(w->handle);
        // Leave no valid app descriptor over a partial or damaged slot.
        esp_partition_erase_range(w->part, 0, PET_OTA_SECTOR);
        pet_post(PET_EVENT_OTA_FAILED, NULL, 0);
    }
    end(w);
}

static void to_hex(const uint8_t *in, char out[65])
{
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", in[i]);
}

esp_err_t pet_ota_finish(pet_ota_writer_t *w, const char *expected_sha, char *err, size_t err_len)
{
    if (!w->began || w->written != w->size) {
        snprintf(err, err_len, "image is incomplete");
        pet_ota_abort(w);
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_verify, portMAX_DELAY);
    esp_err_t res = esp_ota_end(w->handle);  // checks the image against its own hash
    w->began = false;                        // the handle is gone either way
    if (res != ESP_OK) snprintf(err, err_len, "image is damaged: %s", esp_err_to_name(res));
    if (res == ESP_OK && expected_sha) {
        uint8_t sha[32];
        char hex[65] = "";
        res = esp_partition_get_sha256(w->part, sha);
        if (res == ESP_OK) to_hex(sha, hex);
        if (strcasecmp(hex, expected_sha)) {
            snprintf(err, err_len, "hash does not match");
            res = ESP_ERR_INVALID_ARG;
        }
    }
    if (res == ESP_OK) {
        res = esp_ota_set_boot_partition(w->part);
        if (res != ESP_OK) snprintf(err, err_len, "activate: %s", esp_err_to_name(res));
    }
    xSemaphoreGive(s_verify);
    if (res != ESP_OK) {
        // Leave no valid app descriptor over a slot that failed verification.
        esp_partition_erase_range(w->part, 0, PET_OTA_SECTOR);
        pet_post(PET_EVENT_OTA_FAILED, NULL, 0);
    } else if (!pet_is_online()) {
        pet_note_offline_ota();
    }
    end(w);
    return res;
}

bool pet_ota_other_id(char out[65])
{
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t desc;
    if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK) return false;
    to_hex(desc.app_elf_sha256, out);
    return true;
}

void pet_ota_info(cJSON *out)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    char hex[65];
    to_hex(esp_app_get_description()->app_elf_sha256, hex);
    cJSON_AddStringToObject(out, "slot", run->label);
    cJSON_AddStringToObject(out, "elf_sha256", hex);
    cJSON_AddBoolToObject(out, "confirmed", !pet_image_pending());
    cJSON_AddBoolToObject(out, "busy", pet_ota_busy());
#if CONFIG_PET_OTA_SECTORS
    // Also says that this firmware takes only what is different from that.
    if (!pet_ota_busy() && pet_ota_other_id(hex)) cJSON_AddStringToObject(out, "other_elf_sha256", hex);
#endif
    cJSON_AddBoolToObject(out, "can_rollback", pet_ota_can_rollback());
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t desc;
    if (other && other != run && esp_ota_get_partition_description(other, &desc) == ESP_OK) {
        char v[33];
        strlcpy(v, desc.version, sizeof(v));
        cJSON_AddStringToObject(out, "other_version", v);
    }
}

// ------------------------------------------------------------------- command

static void rollback_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));  // let the reply out
    pet_ota_rollback();
    ESP_LOGE(TAG, "rollback failed");
    vTaskDelete(NULL);
}

PET_HANDLER(cmd_rollback)
{
    if (!pet_ota_rollback_verified()) {
        cJSON_AddStringToObject(result, "error", "no other valid image");
        return ESP_ERR_NOT_FOUND;
    }
    return xTaskCreate(rollback_task, "pet_rollback", 3072, NULL, 5, NULL) == pdPASS ? ESP_OK
                                                                                   : ESP_ERR_NO_MEM;
}

static const pet_command_t COMMANDS[] = {
    PET_CMD("rollback", "Return to the previous firmware", cmd_rollback),
};
const pet_feature_t pet_feature_ota = {PET_COMMANDS(COMMANDS)};
