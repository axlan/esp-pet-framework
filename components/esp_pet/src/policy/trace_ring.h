// A ring of small records with times. The writer drops the oldest records to make
// room, so that `tail` always points at a whole one and `tail_time` is right.
// Writers take turns, which is up to the caller.
//
// Record: size of the whole record (1 byte), kind << 5 | task (1 byte),
// microseconds since the record before it (LEB128), payload.
//
// The host reads this layout from core dumps. See host/src/espet/trace.py.
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t head;       // bytes written since the start, modulo 2^32
    uint32_t tail;       // the oldest record still there
    uint64_t tail_time;  // the time that record counts from
    uint64_t head_time;  // of the newest record
    uint8_t data[];
} trace_ring_t;

#define TRACE_MAX_PAYLOAD 240

// `size` is the room for records, and a power of two of at least 512.
void trace_ring_put(trace_ring_t *r, uint32_t size, uint8_t tag, uint64_t now_us,
                    const void *payload, uint32_t len);

// Without the caller's lock. Valid from `tail`, as it is afterwards.
void trace_ring_copy(const trace_ring_t *r, uint32_t size, uint32_t from, uint8_t *out, uint32_t len);
