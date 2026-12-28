// Records with exact times and the task they come from, in a ring in RAM. It is read
// over HTTP or from a core dump, and espet makes sense of it.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "policy/trace_ring.h"

enum { PET_VALUE, PET_BEGIN, PET_END, PET_LOG_LINE, PET_RENAME, PET_SWITCH };  // PET_SWITCH + core

#define PET_RECORD_TASKS 31  // this number itself stands for interrupts
#define PET_RECORD_NAME 16

// The host finds this in core dumps, by the name of the variable. See trace.py.
typedef struct {
    uint32_t tasks[PET_RECORD_TASKS][PET_RECORD_NAME / 4];  // names, which may only be read as words
    trace_ring_t ring;
} pet_records_t;

typedef struct {
    pet_records_t *records;
    uint32_t size;  // of the ring
    portMUX_TYPE lock;
    unsigned next;  // the task number to give up when all are taken
    void *handles[PET_RECORD_TASKS];
} pet_recorder_t;

// Defines `recorder`, whose core dump variable is `name`.
#define PET_RECORDER(recorder, name, bytes)                                             \
    _Static_assert(!((bytes) & ((bytes) - 1)), #bytes " must be a power of two");       \
    COREDUMP_DRAM_ATTR union {                                                          \
        pet_records_t records;                                                          \
        char room[sizeof(pet_records_t) + (bytes)];                                     \
    } name;                                                                             \
    static pet_recorder_t recorder = {&name.records, bytes, portMUX_INITIALIZER_UNLOCKED, 0, {0}}

// From any task or interrupt, also while flash cannot be read.
void pet_record(pet_recorder_t *r, int kind, const void *payload, uint32_t len);
// Only from the scheduler, with interrupts off.
void pet_record_switch(pet_recorder_t *r, void *task);

typedef struct {
    char magic[4];
    uint32_t boot_id;
    uint32_t from, head;  // position of the first record, and of the next one written
    uint64_t tail_time;   // the time `from` counts from, if records were missed
    uint8_t build[8];     // the start of the ELF file's hash
    char tasks[PET_RECORD_TASKS][PET_RECORD_NAME];
    uint8_t records[];
} pet_record_part_t;      // the host reads this, see trace.py
// Records from `from` on if there are `more` to an earlier part, or else from the
// oldest. Returns the size used of *out, which has `room` for records.
size_t pet_record_read(pet_recorder_t *r, bool more, uint32_t from, pet_record_part_t *out, size_t room);
