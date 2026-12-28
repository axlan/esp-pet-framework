#include "pet_record.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "pet_priv.h"

#define NAME_WORDS (PET_RECORD_NAME / 4)
_Static_assert(configMAX_TASK_NAME_LEN == PET_RECORD_NAME, "the host expects this length");

extern void *volatile pxCurrentTCBs[];  // xTaskGetCurrentTaskHandle() may be in flash

// This and the next are called with the lock held, and from the scheduler.
static void IRAM_ATTR put(pet_recorder_t *r, int kind, unsigned task, const void *payload, uint32_t len)
{
    trace_ring_put(&r->records->ring, r->size, kind << 5 | task, esp_timer_get_time(), payload, len);
}

// A small number for a task. The memory of a deleted task is soon used for
// another one, which then has the same handle. So the name must match as well.
static unsigned IRAM_ATTR task_number(pet_recorder_t *r, void *task)
{
    const uint32_t *name = (const uint32_t *)((StaticTask_t *)task)->ucDummy7;
    unsigned i = 0;
    while (i < PET_RECORD_TASKS && r->handles[i] && r->handles[i] != task) i++;
    if (i == PET_RECORD_TASKS) {
        i = r->next;
        r->next = (r->next + 1) % PET_RECORD_TASKS;
    }
    uint32_t *known = r->records->tasks[i];
    bool same = true;
    for (int w = 0; w < NAME_WORDS; w++) same &= known[w] == name[w];
    if (same && r->handles[i] == task) return i;
    if (r->handles[i]) put(r, PET_RENAME, i, known, PET_RECORD_NAME);  // whose records came before this one
    r->handles[i] = task;
    for (int w = 0; w < NAME_WORDS; w++) known[w] = name[w];
    return i;
}

void IRAM_ATTR pet_record(pet_recorder_t *r, int kind, const void *payload, uint32_t len)
{
    portENTER_CRITICAL_SAFE(&r->lock);
    unsigned task = xPortInIsrContext() ? PET_RECORD_TASKS : task_number(r, pxCurrentTCBs[xPortGetCoreID()]);
    put(r, kind, task, payload, len);
    portEXIT_CRITICAL_SAFE(&r->lock);
}

void IRAM_ATTR pet_record_switch(pet_recorder_t *r, void *task)
{
    portENTER_CRITICAL_ISR(&r->lock);
    put(r, PET_SWITCH + xPortGetCoreID(), task_number(r, task), NULL, 0);
    portEXIT_CRITICAL_ISR(&r->lock);
}

size_t pet_record_read(pet_recorder_t *r, bool more, uint32_t from, pet_record_part_t *out, size_t room)
{
    trace_ring_t *ring = &r->records->ring;
    portENTER_CRITICAL(&r->lock);
    uint32_t head = ring->head, tail = ring->tail;
    memcpy(out->tasks, r->records->tasks, sizeof(out->tasks));
    portEXIT_CRITICAL(&r->lock);
    if (!more || head - from > head - tail) from = tail;
    uint32_t len = head - from < room ? head - from : room;
    trace_ring_copy(ring, r->size, from, out->records, len);

    // Writers go on meanwhile, and may have dropped what was copied first.
    portENTER_CRITICAL(&r->lock);
    tail = ring->tail;
    out->tail_time = ring->tail_time;
    portEXIT_CRITICAL(&r->lock);
    uint32_t gone = (int32_t)(tail - from) > 0 ? tail - from : 0;
    if (gone) {
        from = tail;
        len = gone < len ? len - gone : 0;
        memmove(out->records, out->records + gone, len);
    }
    memcpy(out->magic, "PTR2", 4);
    out->boot_id = pet_boot_id();
    memcpy(out->build, esp_app_get_description()->app_elf_sha256, sizeof(out->build));
    out->from = from;
    out->head = head;
    return sizeof(*out) + len;
}
