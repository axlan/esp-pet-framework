#include "dns_answer.h"

#include <string.h>

size_t dns_answer(uint8_t *buf, size_t len, size_t cap, uint32_t ip)
{
    // Only a standard query with one question. Answering a reply could loop.
    if (len < 12 || len > cap || (buf[2] & 0xF8) || buf[4] || buf[5] != 1) return 0;
    size_t p = 12;
    while (p < len && buf[p]) {
        if (buf[p] & 0xC0) return 0;  // compressed, which a question never is
        p += buf[p] + 1;
    }
    p += 5;  // end of the name, type, class
    if (p > len) return 0;
    int has_address = !buf[p - 4] && buf[p - 3] == 1 && !buf[p - 2] && buf[p - 1] == 1;
    if (has_address && p + 16 > cap) return 0;

    // A reply without error. Whatever followed the question is dropped.
    const uint8_t head[] = {0x81, 0x80, 0, 1, 0, has_address, 0, 0, 0, 0};
    memcpy(buf + 2, head, sizeof(head));
    if (!has_address) return p;
    // The name in the question, type A, class IN, 60 s, 4 bytes
    const uint8_t record[] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
    memcpy(buf + p, record, sizeof(record));
    memcpy(buf + p + sizeof(record), &ip, 4);
    return p + 16;
}
