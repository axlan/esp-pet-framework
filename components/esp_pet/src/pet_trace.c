// Trace points, task switches and log lines in one buffer. It is read over HTTP
// or from a core dump, and espet makes sense of it.
#include "sdkconfig.h"
#if CONFIG_PET_TRACE_TASKS
#include "pet_trace_freertos.h"  // before FreeRTOS.h
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_pet_trace.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pet_priv.h"
#include "policy/trace_ring.h"

#define SIZE CONFIG_PET_TRACE_SIZE
_Static_assert(!(SIZE & (SIZE - 1)), "CONFIG_PET_TRACE_SIZE must be a power of two");

enum { VALUE, BEGIN, END, TEXT, RENAME, SWITCH };  // SWITCH + core

// The host finds these in core dumps by name.
COREDUMP_DRAM_ATTR union {
    trace_ring_t ring;
    char room[sizeof(trace_ring_t) + SIZE];
} pet_trace_buffer;
#define TASKS 31
#define IN_INTERRUPT TASKS
#define NAME_WORDS (configMAX_TASK_NAME_LEN / 4)
_Static_assert(configMAX_TASK_NAME_LEN == PET_TRACE_NAME, "the host expects this length");
COREDUMP_DRAM_ATTR uint32_t pet_trace_tasks[TASKS][NAME_WORDS];

static void *s_handles[TASKS];
static unsigned s_next;  // the slot to give up when all are taken
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_text_level = CONFIG_PET_TRACE_ESP_LEVEL;

extern void *volatile pxCurrentTCBs[];  // xTaskGetCurrentTaskHandle() may be in flash

// The rest is called with the lock held, and from the scheduler.
static void IRAM_ATTR put(int kind, unsigned task, const void *payload, uint32_t len)
{
    trace_ring_put(&pet_trace_buffer.ring, SIZE, kind << 5 | task, esp_timer_get_time(), payload, len);
}

// A small number for a task. The memory of a deleted task is soon used for
// another one, which then has the same handle. So the name must match as well.
static unsigned IRAM_ATTR task_number(void *task)
{
    const uint32_t *name = (const uint32_t *)((StaticTask_t *)task)->ucDummy7;
    unsigned i = 0;
    while (i < TASKS && s_handles[i] && s_handles[i] != task) i++;
    if (i == TASKS) {
        i = s_next;
        s_next = (s_next + 1) % TASKS;
    }
    uint32_t *known = pet_trace_tasks[i];
    bool same = true;
    for (int w = 0; w < NAME_WORDS; w++) same &= known[w] == name[w];
    if (same && s_handles[i] == task) return i;
    if (s_handles[i]) put(RENAME, i, known, PET_TRACE_NAME);  // whose records came before this one
    s_handles[i] = task;
    for (int w = 0; w < NAME_WORDS; w++) known[w] = name[w];
    return i;
}

static void IRAM_ATTR record(int kind, uint16_t id, const void *value, uint32_t len)
{
    uint8_t payload[2 + 8] = {id, id >> 8};
    for (uint32_t i = 0; i < len; i++) payload[2 + i] = ((const uint8_t *)value)[i];
    portENTER_CRITICAL_SAFE(&s_lock);
    unsigned task = xPortInIsrContext() ? IN_INTERRUPT : task_number(pxCurrentTCBs[xPortGetCoreID()]);
    put(kind, task, payload, 2 + len);
    portEXIT_CRITICAL_SAFE(&s_lock);
}

void IRAM_ATTR pet_trace_event_(uint16_t id, const void *value, uint32_t len) { record(VALUE, id, value, len); }

pet_trace_scope_t IRAM_ATTR pet_trace_begin_(uint16_t id)
{
    record(BEGIN, id, NULL, 0);
    return (pet_trace_scope_t){id};
}

void IRAM_ATTR pet_trace_end_(pet_trace_scope_t *scope) { record(END, scope->id, NULL, 0); }

int pet_trace_text_level(void) { return s_text_level; }

void pet_trace_text(const char *text, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    put(TEXT, task_number(pxCurrentTCBs[xPortGetCoreID()]), text, len);
    portEXIT_CRITICAL(&s_lock);
}

#if CONFIG_PET_TRACE_TASKS
static volatile bool s_switches = true;

// Called by the kernel, with interrupts off. See pet_trace_freertos.h.
void IRAM_ATTR pet_trace_switched_in(void)
{
    static DRAM_ATTR void *running[portNUM_PROCESSORS];
    int core = xPortGetCoreID();
    void *task = s_switches ? pxCurrentTCBs[core] : NULL;
    if (task == running[core]) return;
    running[core] = task;
    if (!task) return;
    portENTER_CRITICAL_ISR(&s_lock);
    put(SWITCH + core, task_number(task), NULL, 0);
    portEXIT_CRITICAL_ISR(&s_lock);
}
#endif

void pet_trace_configure(void)
{
    s_text_level = (int)pet_get_int("trace_esp");
#if CONFIG_PET_TRACE_TASKS
    s_switches = pet_get_bool("trace_tasks");
#endif
}

size_t pet_trace_read(bool more, uint32_t from, pet_trace_part_t *out, size_t room)
{
    trace_ring_t *r = &pet_trace_buffer.ring;
    portENTER_CRITICAL(&s_lock);
    uint32_t head = r->head, tail = r->tail;
    memcpy(out->tasks, pet_trace_tasks, sizeof(out->tasks));
    portEXIT_CRITICAL(&s_lock);
    if (!more || head - from > head - tail) from = tail;
    uint32_t len = head - from < room ? head - from : room;
    trace_ring_copy(r, SIZE, from, out->records, len);

    // Writers go on meanwhile, and may have dropped what was copied first.
    portENTER_CRITICAL(&s_lock);
    tail = r->tail;
    out->tail_time = r->tail_time;
    portEXIT_CRITICAL(&s_lock);
    uint32_t gone = (int32_t)(tail - from) > 0 ? tail - from : 0;
    if (gone) {
        from = tail;
        len = gone < len ? len - gone : 0;
        memmove(out->records, out->records + gone, len);
    }
    memcpy(out->magic, "PTR1", 4);
    out->boot_id = pet_boot_id();
    out->from = from;
    out->head = head;
    return sizeof(*out) + len;
}
