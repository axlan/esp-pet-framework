#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_md5.h"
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
    // Only for an update of changed sectors. See write_changed().
    uint8_t *map, *sector, *first;
    size_t count, map_len, next, fill, erased;
};

#define SECTOR PET_OTA_SECTOR
#ifdef CONFIG_PET_OTA_CHANGED
#define CHANGED 1
#else
#define CHANGED 0  // the compiler then drops all that is only for changed sectors
#endif

static atomic_flag s_busy_flag = ATOMIC_FLAG_INIT;
static volatile bool s_busy;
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

static struct {
    char version[33], url[256], sha[65];
} s_release;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

bool pet_ota_busy(void) { return s_busy; }
int pet_ota_percent(void) { return s_percent; }

static void set_percent(int p)
{
    if (p == s_percent) return;
    bool report = p < 0 || p / 10 != s_percent / 10;
    s_percent = p;
    if (report) pet_ha_publish_update();
}

static void release(pet_ota_writer_t *w)
{
    if (w) {
        free(w->map);
        free(w->sector);
        free(w->first);
    }
    free(w);
    s_busy = false;
    atomic_flag_clear(&s_busy_flag);
}

esp_err_t pet_ota_open(pet_ota_writer_t **out, size_t size, bool changed, bool force, char *err, size_t err_len)
{
    *out = NULL;
    if (changed && !CHANGED) {
        snprintf(err, err_len, "this firmware only takes whole images");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (pet_image_pending()) {
        snprintf(err, err_len, "the running firmware is not confirmed yet, try again in a minute");
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_flag_test_and_set(&s_busy_flag)) {
        snprintf(err, err_len, "another update is running");
        return ESP_ERR_INVALID_STATE;
    }
    s_busy = true;
    pet_ota_writer_t *w = calloc(1, sizeof(*w));
    if (!w) {
        release(NULL);
        return ESP_ERR_NO_MEM;
    }
    w->part = esp_ota_get_next_update_partition(NULL);
    w->size = size;
    w->force = force;
    if (!w->part || size < HEAD_SIZE || size > w->part->size) {
        snprintf(err, err_len, "image is %u bytes, the slot holds %u", (unsigned)size,
                 w->part ? (unsigned)w->part->size : 0);
        release(w);
        return ESP_ERR_INVALID_ARG;
    }
    if (changed) {
        w->count = (size + SECTOR - 1) / SECTOR;
        w->map = malloc(2 * w->count);
        w->sector = malloc(SECTOR);
        w->first = malloc(SECTOR);
        if (!w->map || !w->sector || !w->first) {
            release(w);
            return ESP_ERR_NO_MEM;
        }
    }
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

// ---------------------------------------------------------- changed sectors
//
// App and framework are linked so that a change of the app leaves most sectors of
// the image as they were (see app_last.cmake). The sender asks for the hashes of
// both slots, and sends two bytes per sector of the new image, then the sectors
// that are in neither slot.

// Where a sector is: already in place, or in the upload. Any other number is the
// sector of the running slot to copy. That may be another one, as a larger app
// moves what is behind it.
enum { KEEP = 0xfffe, DATA = 0xffff };

static unsigned source(const pet_ota_writer_t *w, size_t n) { return w->map[2 * n] | w->map[2 * n + 1] << 8; }

size_t pet_ota_sectors(void)
{
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    return p ? p->size / SECTOR : 0;
}

size_t pet_ota_sector_hash(int slot, size_t n, uint8_t *buf, uint8_t hash[PET_OTA_HASH])
{
    const esp_partition_t *p = slot ? esp_ota_get_next_update_partition(NULL) : esp_ota_get_running_partition();
    if (!p || n >= p->size / SECTOR || esp_partition_read(p, n * SECTOR, buf, SECTOR) != ESP_OK) return 0;
    md5_context_t c;
    uint8_t md5[ESP_ROM_MD5_DIGEST_LEN];
    esp_rom_md5_init(&c);
    esp_rom_md5_update(&c, buf, SECTOR);
    esp_rom_md5_final(md5, &c);
    memcpy(hash, md5, PET_OTA_HASH);  // finds changes; the image has a better hash of its own
    return PET_OTA_HASH;
}

static esp_err_t put_sector(pet_ota_writer_t *w, char *err, size_t err_len)
{
    size_t at = w->next * SECTOR;
    unsigned from = source(w, w->next);
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_err_t res = ESP_OK;
    if (from < KEEP) {
        if (from >= running->size / SECTOR) {
            snprintf(err, err_len, "bad list of sectors");
            return ESP_ERR_INVALID_ARG;
        }
        res = esp_partition_read(running, from * SECTOR, w->sector, SECTOR);
    }
    if (from == KEEP && at == 0) res = esp_partition_read(w->part, 0, w->sector, SECTOR);
    if (res == ESP_OK && at == 0) {
        memcpy(w->head, w->sector, HEAD_SIZE);
        res = check_head(w, err, err_len);
        // This erases the first sector, which is written last. Until then the slot
        // holds no image to roll back to, and does not look as if it did.
        if (res == ESP_OK) res = begin(w, SECTOR, err, err_len);
        if (res != ESP_OK) return res;
        uint8_t *other = w->first;
        w->first = w->sector;
        w->sector = other;
    } else if (res == ESP_OK && from != KEEP) {
        if (w->next >= w->erased) {
            // All that follows up to the end of the 64 KB block, in one go. The flash
            // erases a whole block several times faster than its 16 sectors.
            w->erased = w->next + 1;
            while (w->erased < w->count && w->erased % 16 && source(w, w->erased) != KEEP) w->erased++;
            res = esp_partition_erase_range(w->part, at, (w->erased - w->next) * SECTOR);
        }
        if (res == ESP_OK) res = esp_ota_write_with_offset(w->handle, w->sector, SECTOR, at);
    }
    if (res != ESP_OK) {
        snprintf(err, err_len, "flash write: %s", esp_err_to_name(res));
        return res;
    }
    w->next++;
    w->fill = 0;
    w->written = at + SECTOR < w->size ? at + SECTOR : w->size;
    set_percent((int)(w->written * 100 / w->size));
    return ESP_OK;
}

static esp_err_t write_changed(pet_ota_writer_t *w, const uint8_t *p, size_t len, char *err, size_t err_len)
{
    size_t n = 2 * w->count - w->map_len < len ? 2 * w->count - w->map_len : len;
    memcpy(w->map + w->map_len, p, n);
    w->map_len += n;
    p += n;
    len -= n;
    if (w->map_len < 2 * w->count) return ESP_OK;
    while (w->next < w->count) {
        if (source(w, w->next) == DATA) {
            size_t n = SECTOR - w->fill < len ? SECTOR - w->fill : len;
            memcpy(w->sector + w->fill, p, n);
            w->fill += n;
            p += n;
            len -= n;
            if (w->fill < SECTOR) return ESP_OK;
        }
        esp_err_t res = put_sector(w, err, err_len);
        pet_http_busy();  // copying a whole slot takes a while
        if (res != ESP_OK) return res;
    }
    if (!len) return ESP_OK;
    snprintf(err, err_len, "more data than announced");
    return ESP_ERR_INVALID_ARG;
}

esp_err_t pet_ota_write(pet_ota_writer_t *w, const void *data, size_t len, char *err, size_t err_len)
{
    if (CHANGED && w->map) return write_changed(w, data, len, err, err_len);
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
        res = begin(w, OTA_WITH_SEQUENTIAL_WRITES, err, err_len);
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

void pet_ota_abort(pet_ota_writer_t *w)
{
    if (!w) return;
    if (w->began) {
        esp_ota_abort(w->handle);
        pet_post(PET_EVENT_OTA_FAILED, NULL, 0);
    }
    release(w);
    set_percent(-1);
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
    if (CHANGED && w->map) {
        esp_err_t res = esp_ota_write_with_offset(w->handle, w->first, SECTOR, 0);
        if (res != ESP_OK) {
            snprintf(err, err_len, "flash write: %s", esp_err_to_name(res));
            pet_ota_abort(w);
            return res;
        }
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
        pet_post(PET_EVENT_OTA_FAILED, NULL, 0);
    } else if (!pet_is_online()) {
        pet_note_offline_ota();
    }
    release(w);
    set_percent(-1);
    return res;
}

// ---------------------------------------------------------------------- pull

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
    if (res != ESP_OK || status != 200 || size <= 0) {
        snprintf(err, err_len, "download: %s, HTTP %d", esp_err_to_name(res), status);
        res = ESP_FAIL;
    } else {
        res = pet_ota_open(&w, (size_t)size, false, false, err, err_len);
    }
    if (res == ESP_OK && !(buf = malloc(4096))) res = ESP_ERR_NO_MEM;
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
    else pet_ota_abort(w);
    esp_http_client_cleanup(h);
    return res;
}

static atomic_flag s_pulling = ATOMIC_FLAG_INIT;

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
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "cmd", "update");
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", err);
        pet_mqtt_publish_json("resp", o, false);
        cJSON_Delete(o);
    }
    atomic_flag_clear(&s_pulling);
    vTaskDelete(NULL);
}

esp_err_t pet_ota_pull(const char *url, const char *sha, char *err, size_t err_len)
{
    if (pet_image_pending() || pet_ota_busy() || atomic_flag_test_and_set(&s_pulling)) {
        snprintf(err, err_len, "busy, or the running firmware is not confirmed yet");
        return ESP_ERR_INVALID_STATE;
    }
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
    atomic_flag_clear(&s_pulling);
    return res;
}

void pet_ota_set_release(const char *json, size_t len)
{
    cJSON *o = pet_parse_json(json, len);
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
    pet_ha_publish_update();
}

void pet_ota_get_release(char *version, size_t vlen, char *url, size_t ulen, char *sha, size_t slen)
{
    portENTER_CRITICAL(&s_lock);
    if (version) strlcpy(version, s_release.version, vlen);
    if (url) strlcpy(url, s_release.url, ulen);
    if (sha) strlcpy(sha, s_release.sha, slen);
    portEXIT_CRITICAL(&s_lock);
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
    cJSON_AddBoolToObject(out, "can_rollback", pet_ota_can_rollback());
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t desc;
    if (other && other != run && esp_ota_get_partition_description(other, &desc) == ESP_OK) {
        char v[33];
        strlcpy(v, desc.version, sizeof(v));
        cJSON_AddStringToObject(out, "other_version", v);
    }
}
