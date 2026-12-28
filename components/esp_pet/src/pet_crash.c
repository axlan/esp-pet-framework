#include <stdlib.h>
#include <string.h>

#include "esp_core_dump.h"
#include "esp_log.h"
#include "pet_priv.h"

static volatile bool s_saved;

void pet_crash_init(void)
{
    size_t addr, size;  // IDF has already verified the dump during startup
    s_saved = esp_core_dump_image_get(&addr, &size) == ESP_OK;
}

bool pet_crash_saved(void) { return s_saved; }

static void add_hex(cJSON *out, const char *name, uint32_t value)
{
    char text[11];
    snprintf(text, sizeof(text), "0x%08x", (unsigned)value);
    if (name) cJSON_AddStringToObject(out, name, text);
    else cJSON_AddItemToArray(out, cJSON_CreateString(text));
}

esp_err_t pet_crash_json(cJSON *out)
{
    if (!s_saved) return ESP_ERR_NOT_FOUND;
    esp_core_dump_summary_t *c = malloc(sizeof(*c));  // 1 KB or more on RISC-V
    if (!c) return ESP_ERR_NO_MEM;
    esp_err_t err = esp_core_dump_get_summary(c);
    if (err == ESP_OK) {
        char reason[128];
        // The start of the crashed build's ID. An update may have replaced it since.
        cJSON_AddStringToObject(out, "build_id", (const char *)c->app_elf_sha256);
        cJSON_AddStringToObject(out, "task", c->exc_task);
        if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK) {
            cJSON_AddStringToObject(out, "reason", reason);
        }
        add_hex(out, "pc", c->exc_pc);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        cJSON_AddNumberToObject(out, "cause", c->ex_info.exc_cause);
        add_hex(out, "address", c->ex_info.exc_vaddr);
        cJSON *bt = cJSON_AddArrayToObject(out, "backtrace");
        size_t max = sizeof(c->exc_bt_info.bt) / sizeof(c->exc_bt_info.bt[0]);
        for (size_t i = 0; i < c->exc_bt_info.depth && i < max; i++) add_hex(bt, NULL, c->exc_bt_info.bt[i]);
        if (c->exc_bt_info.corrupted) cJSON_AddBoolToObject(out, "corrupted", true);
#else
        // RISC-V cannot walk its stack without the ELF file. The dump has the rest.
        cJSON_AddNumberToObject(out, "cause", c->ex_info.mcause);
        add_hex(out, "address", c->ex_info.mtval);
        cJSON *bt = cJSON_AddArrayToObject(out, "backtrace");
        add_hex(bt, NULL, c->exc_pc);
        add_hex(bt, NULL, c->ex_info.ra);
#endif
    }
    free(c);
    return err;
}

void pet_crash_publish(void)
{
    char topic[80];
    cJSON *o = cJSON_CreateObject();
    // An empty message removes the retained one, also when the crash was erased
    // while the broker was away.
    if (pet_crash_json(o) == ESP_OK) pet_mqtt_publish_json("crash", o, true);
    else pet_mqtt_publish(pet_topic(topic, sizeof(topic), "crash"), "", 0, 1, true);
    cJSON_Delete(o);
}

esp_err_t pet_crash_clear(void)
{
    esp_err_t err = esp_core_dump_image_erase();
    if (err != ESP_OK) return err;
    s_saved = false;
    pet_crash_publish();
    return ESP_OK;
}
