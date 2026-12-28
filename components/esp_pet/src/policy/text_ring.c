#include "text_ring.h"

#include <string.h>

void text_ring_put(text_ring_t *r, size_t size, const char *text, size_t len)
{
    if (len > size) return;
    uint32_t at = r->done & (size - 1);
    size_t first = size - at < len ? size - at : len;
    __atomic_store_n(&r->begun, r->done + (uint32_t)len, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);  // before any of the text
    memcpy(r->text + at, text, first);
    memcpy(r->text, text + first, len - first);
    __atomic_store_n(&r->done, r->done + (uint32_t)len, __ATOMIC_RELEASE);
}

size_t text_ring_read(const text_ring_t *r, size_t size, uint32_t *pos, char *out, uint32_t *lost)
{
    uint32_t end = __atomic_load_n(&r->done, __ATOMIC_ACQUIRE), start = *pos;
    if (end - start > size) start = end - size;
    size_t len = end - start, at = start & (size - 1);
    size_t first = size - at < len ? size - at : len;
    memcpy(out, r->text + at, first);
    memcpy(out + first, r->text, len - first);

    // Writers may have replaced the oldest part, before or during the copy.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t begun = __atomic_load_n(&r->begun, __ATOMIC_RELAXED);
    size_t bad = begun - start > size ? begun - start - size : 0;
    if (bad > len) bad = len;
    if (start + (uint32_t)bad != *pos) {
        const char *nl = memchr(out + bad, '\n', len - bad);
        bad = nl ? (size_t)(nl + 1 - out) : len;
    }
    *lost = start + (uint32_t)bad - *pos;
    *pos = end;
    memmove(out, out + bad, len - bad);
    return len - bad;
}

int log_line_level(const char *line)
{
    if (line[0] == '\033') {
        line = strchr(line, 'm');
        if (!line) return 0;
        line++;
    }
    static const char LETTERS[] = "EWIDV";
    const char *l = line[0] ? strchr(LETTERS, line[0]) : NULL;
    return l && line[1] == ' ' && line[2] == '(' ? (int)(l - LETTERS) + 1 : 0;
}

size_t log_strip_color(char *line)
{
    char *out = line;
    for (const char *in = line; *in; in++) {
        if (in[0] == '\033' && in[1] == '[') {
            in += 2 + strspn(in + 2, "0123456789;");
            if (!*in) break;  // cut off inside the code
        } else {
            *out++ = *in;
        }
    }
    *out = 0;
    return out - line;
}
