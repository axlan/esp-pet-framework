#include "trace_ring.h"

#ifdef ESP_PLATFORM
#include "esp_attr.h"  // also called by the scheduler, while flash cannot be read
#else
#define IRAM_ATTR
#endif

void IRAM_ATTR trace_ring_put(trace_ring_t *r, uint32_t size, uint8_t tag, uint64_t now_us,
                              const void *payload, uint32_t len)
{
    uint8_t head[12];
    const uint8_t *from = payload;
    uint32_t mask = size - 1, n = 2;
    if (len > TRACE_MAX_PAYLOAD) len = TRACE_MAX_PAYLOAD;
    uint64_t before = r->head_time, dt = now_us > r->head_time ? now_us - r->head_time : 0;
    r->head_time += dt;
    do {
        head[n++] = (dt & 0x7F) | (dt > 0x7F ? 0x80 : 0);
        dt >>= 7;
    } while (dt);
    head[0] = n + len;
    head[1] = tag;

    while (r->head + n + len - r->tail > size) {
        uint32_t step = r->data[r->tail & mask];
        if (step < 3 || step > r->head - r->tail) {  // something else wrote here. Start over
            r->tail = r->head;
            r->tail_time = before;
            break;
        }
        uint64_t gone = 0;
        uint32_t at = r->tail + 2, shift = 0;
        uint8_t b;
        do {
            b = r->data[at++ & mask];
            gone |= (uint64_t)(b & 0x7F) << shift;
            shift += 7;
        } while (b & 0x80 && shift < 63);
        r->tail_time += gone;
        r->tail += step;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);  // readers must see the new tail first

    uint32_t to = r->head;
    for (uint32_t i = 0; i < n; i++) r->data[to++ & mask] = head[i];
    for (uint32_t i = 0; i < len; i++) r->data[to++ & mask] = from[i];
    __atomic_store_n(&r->head, to, __ATOMIC_RELEASE);
}

void trace_ring_copy(const trace_ring_t *r, uint32_t size, uint32_t from, uint8_t *out, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) out[i] = r->data[(from + i) & (size - 1)];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
