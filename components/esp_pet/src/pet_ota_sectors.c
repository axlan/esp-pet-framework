// An update that keeps what the other slot already has. It holds an earlier build,
// whose ID the sender got from `info`. If the sender has the image of that build,
// it knows which 4 KB sectors are different, and sends only those: first one bit
// per sector of the new image, lowest first, and then the sectors with a 1.
//
// What the slot really has is not compared, as the check of the whole image at the
// end finds any difference. The sender then sends all of it.
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "pet_priv.h"

#define SECTOR PET_OTA_SECTOR

struct pet_ota_sectors {
    pet_ota_writer_t *out;
    size_t count, map_size, map_len;
    size_t next, fill, erased;  // sectors, bytes of the next one, sectors
    uint8_t first[SECTOR], sector[SECTOR];
    uint8_t map[];
};

pet_ota_sectors_t *pet_ota_sectors_open(pet_ota_writer_t *out, size_t size, const char *base, char *err, size_t err_len)
{
    char other[65];
    if (!pet_ota_other_id(other) || strcasecmp(base, other)) {
        snprintf(err, err_len, "the other slot has another build");
        return NULL;
    }
    size_t count = (size + SECTOR - 1) / SECTOR, map_size = (count + 7) / 8;
    pet_ota_sectors_t *s = calloc(1, sizeof(*s) + map_size);
    if (!s) {
        snprintf(err, err_len, "out of memory");
        return NULL;
    }
    s->out = out;
    s->count = count;
    s->map_size = map_size;
    return s;
}

static bool is_sent(const pet_ota_sectors_t *s, size_t n) { return s->map[n / 8] >> n % 8 & 1; }

static esp_err_t put(pet_ota_sectors_t *s, char *err, size_t err_len)
{
    if (s->next == 0) {
        // The first sector says what the slot holds. It is erased now and written
        // last, so an interrupted update leaves nothing that looks like an image.
        memcpy(s->first, s->sector, SECTOR);
        return pet_ota_begin_changed(s->out, s->first, err, err_len);
    }
    size_t erase = 0;
    if (s->next >= s->erased) {
        // All that follows up to the end of the 64 KB block, in one go. The flash
        // erases a whole block several times faster than its 16 sectors.
        s->erased = s->next + 1;
        while (s->erased < s->count && s->erased % 16 && is_sent(s, s->erased)) s->erased++;
        erase = (s->erased - s->next) * SECTOR;
    }
    return pet_ota_put(s->out, s->next * SECTOR, s->sector, erase, err, err_len);
}

esp_err_t pet_ota_sectors_write(pet_ota_sectors_t *s, const void *data, size_t len, char *err, size_t err_len)
{
    const uint8_t *p = data;
    if (s->map_len < s->map_size) {
        size_t n = s->map_size - s->map_len < len ? s->map_size - s->map_len : len;
        memcpy(s->map + s->map_len, p, n);
        s->map_len += n;
        p += n;
        len -= n;
        if (s->map_len < s->map_size) return ESP_OK;
        if (!is_sent(s, 0)) {
            snprintf(err, err_len, "the first sector is missing");
            return ESP_ERR_INVALID_ARG;
        }
    }
    while (len) {
        while (s->next < s->count && !is_sent(s, s->next)) s->next++;
        if (s->next == s->count) {
            snprintf(err, err_len, "more data than announced");
            return ESP_ERR_INVALID_ARG;
        }
        size_t n = SECTOR - s->fill < len ? SECTOR - s->fill : len;
        memcpy(s->sector + s->fill, p, n);
        s->fill += n;
        p += n;
        len -= n;
        if (s->fill < SECTOR) return ESP_OK;
        esp_err_t res = put(s, err, err_len);
        if (res != ESP_OK) return res;
        s->fill = 0;
        s->next++;
    }
    return ESP_OK;
}

esp_err_t pet_ota_sectors_close(pet_ota_sectors_t *s, bool finish, char *err, size_t err_len)
{
    esp_err_t res = ESP_OK;
    if (finish) {
        while (s->next && s->next < s->count && !is_sent(s, s->next)) s->next++;
        if (s->next < s->count || s->fill) {
            snprintf(err, err_len, "image is incomplete");
            res = ESP_ERR_INVALID_ARG;
        } else {
            res = pet_ota_put(s->out, 0, s->first, 0, err, err_len);
        }
    }
    free(s);
    return res;
}
