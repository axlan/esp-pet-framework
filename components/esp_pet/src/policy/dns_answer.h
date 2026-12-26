// DNS replies for the setup network, where every name leads to the device.
#pragma once

#include <stddef.h>
#include <stdint.h>

// The longest question (a 255-byte name) with its header and an answer.
#define DNS_BUF_SIZE (12 + 255 + 4 + 16)

// Turns the query in `buf` into its reply: `ip` (network byte order) for an
// address, and "no such record" for anything else. Returns the length of the
// reply, or 0 for a packet that must not be answered. Trusts nothing in it.
size_t dns_answer(uint8_t *buf, size_t len, size_t cap, uint32_t ip);
