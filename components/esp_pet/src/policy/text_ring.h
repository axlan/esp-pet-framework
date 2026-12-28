// The last lines of a text log, in RAM. Writers take turns, which is up to the
// caller. Reading needs no lock, and may be overtaken by a writer meanwhile.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    // Bytes written since the start, modulo 2^32. `begun` moves before the text
    // is copied and `done` after, so what lies between them is not text yet.
    // The host reads this from core dumps: begun, done, then the text.
    uint32_t begun, done;
    char text[];
} text_ring_t;

// `size` is the room for text, and a power of two.
void text_ring_put(text_ring_t *r, size_t size, const char *text, size_t len);

// Copies what was written after *pos, at most `size` bytes, and moves *pos past
// it. Text that is gone already is skipped up to the next whole line, and
// counted in *lost.
size_t text_ring_read(const text_ring_t *r, size_t size, uint32_t *pos, char *out, uint32_t *lost);

// 1 (error) to 5 (verbose), from the start of an ESP-IDF log line or its format
// string. 0 if it does not look like one.
int log_line_level(const char *line);

// Removes terminal color codes. Returns the new length.
size_t log_strip_color(char *line);
