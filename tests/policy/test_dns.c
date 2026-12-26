#include "check.h"
#include "dns_answer.h"
#include <string.h>

#define QUERY(type) "\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00" "\x07" "connect\x02" "io\x00\x00" type "\x00\x01"
static const uint8_t IP[] = {192, 168, 4, 1};

// The packet gets an allocation of exactly `cap`, so that the sanitizer sees
// any access beyond it.
static size_t ask(const void *q, size_t len, size_t cap, uint8_t *reply)
{
    uint32_t ip;
    memcpy(&ip, IP, 4);
    uint8_t *b = calloc(1, cap);
    memcpy(b, q, len);
    size_t n = dns_answer(b, len, cap, ip);
    CHECK(n <= cap);
    if (reply) memcpy(reply, b, n);
    free(b);
    return n;
}

static void answers_with_the_address(void)
{
    const char q[] = QUERY("\x01");
    uint8_t r[DNS_BUF_SIZE];
    size_t len = sizeof(q) - 1, n = ask(q, len, DNS_BUF_SIZE, r);
    CHECK(n == len + 16);
    CHECK(!memcmp(r, "\x12\x34\x81\x80\x00\x01\x00\x01\x00\x00\x00\x00", 12));
    CHECK(!memcmp(r + 12, q + 12, len - 12) && !memcmp(r + n - 4, IP, 4));
    // Extra records, as in EDNS, are dropped.
    char more[sizeof(q) + 11] = {0};
    memcpy(more, q, len);
    more[11] = 1;
    CHECK(ask(more, sizeof(more), DNS_BUF_SIZE, r) == n && r[11] == 0);
}

static void other_types_get_an_empty_answer(void)
{
    const char q[] = QUERY("\x1c");  // IPv6
    uint8_t r[DNS_BUF_SIZE];
    CHECK(ask(q, sizeof(q) - 1, DNS_BUF_SIZE, r) == sizeof(q) - 1 && r[7] == 0);
}

static void ignores_what_it_should_not_answer(void)
{
    char q[] = QUERY("\x01");
    size_t len = sizeof(q) - 1;
    for (size_t n = 0; n < len; n++) CHECK(!ask(q, n, n ? n : 1, NULL));  // cut short
    CHECK(!ask(q, len, len + 15, NULL));                                  // no room
    q[2] = (char)0x81;
    CHECK(!ask(q, len, DNS_BUF_SIZE, NULL));  // a reply
    q[2] = 1, q[5] = 2;
    CHECK(!ask(q, len, DNS_BUF_SIZE, NULL));  // two questions
    q[5] = 1, q[12] = (char)0xC0;
    CHECK(!ask(q, len, DNS_BUF_SIZE, NULL));  // compressed
}

static void survives_noise(void)
{
    srand(1);
    for (int i = 0; i < 300000; i++) {
        uint8_t b[64];
        size_t len = rand() % sizeof(b);
        for (size_t j = 0; j < len; j++) b[j] = rand() % 4 ? rand() % 8 : rand();
        if (len > 5) b[2] &= 7, b[4] = 0, b[5] = 1;
        ask(b, len, sizeof(b), NULL);
    }
}

int main(void)
{
    RUN(answers_with_the_address);
    RUN(other_types_get_an_empty_answer);
    RUN(ignores_what_it_should_not_answer);
    RUN(survives_noise);
    return 0;
}
