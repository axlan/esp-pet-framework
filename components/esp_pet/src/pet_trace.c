// Trace points and task switches in one buffer.
#include "sdkconfig.h"
#if CONFIG_PET_TRACE_TASKS
#include "pet_trace_freertos.h"  // before FreeRTOS.h
#endif
#include "esp_attr.h"
#include "esp_pet_trace.h"
#include "freertos/FreeRTOS.h"
#include "pet_priv.h"
#include "pet_record.h"

PET_RECORDER(s_recorder, pet_trace_records, CONFIG_PET_TRACE_SIZE);

static void IRAM_ATTR record(int kind, uint16_t id, const void *value, uint32_t len)
{
    uint8_t payload[2 + 8] = {id, id >> 8};
    for (uint32_t i = 0; i < len; i++) payload[2 + i] = ((const uint8_t *)value)[i];
    pet_record(&s_recorder, kind, payload, 2 + len);
}

void IRAM_ATTR pet_trace_event_(uint16_t id, const void *value, uint32_t len) { record(PET_VALUE, id, value, len); }

pet_trace_scope_t IRAM_ATTR pet_trace_begin_(uint16_t id)
{
    record(PET_BEGIN, id, NULL, 0);
    return (pet_trace_scope_t){id};
}

void IRAM_ATTR pet_trace_end_(pet_trace_scope_t *scope) { record(PET_END, scope->id, NULL, 0); }

#if CONFIG_PET_TRACE_TASKS
static volatile bool s_switches = true;
extern void *volatile pxCurrentTCBs[];

// Called by the kernel, with interrupts off. See pet_trace_freertos.h.
void IRAM_ATTR pet_trace_switched_in(void)
{
    static DRAM_ATTR void *running[portNUM_PROCESSORS];
    int core = xPortGetCoreID();
    void *task = s_switches ? pxCurrentTCBs[core] : NULL;
    if (task == running[core]) return;
    running[core] = task;
    if (task) pet_record_switch(&s_recorder, task);
}
#endif

size_t pet_trace_read(bool more, uint32_t from, pet_record_part_t *out, size_t room)
{
    return pet_record_read(&s_recorder, more, from, out, room);
}

#if CONFIG_PET_TRACE_TASKS
static void configure(void) { s_switches = pet_get_bool("trace_tasks"); }
static void changed(const char *key) { configure(); }

static const pet_setting_t SETTINGS[] = {
    {.key = "trace_tasks", .type = PET_BOOL, .help = "Record task switches in traces", .def = "true", .on_change = changed},
};
_Static_assert(sizeof(SETTINGS) / sizeof(SETTINGS[0]) == PET_TRACE_SETTINGS, "update PET_TRACE_SETTINGS");
const pet_feature_t pet_feature_trace = {PET_SETTINGS(SETTINGS), .init = configure};
#endif
