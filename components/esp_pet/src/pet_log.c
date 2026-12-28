// Keeps the last log lines, to be read over the network or from a core dump.
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "pet_priv.h"
#include "policy/text_ring.h"

#define SIZE CONFIG_PET_LOG_SIZE
_Static_assert(!(SIZE & (SIZE - 1)), "CONFIG_PET_LOG_SIZE must be a power of two");

// The host finds it in core dumps by this name.
COREDUMP_DRAM_ATTR union {
    text_ring_t ring;
    char room[sizeof(text_ring_t) + SIZE];
} pet_log_text;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_console;
static atomic_int s_level = CONFIG_PET_LOG_ESP_LEVEL;

static void put(const char *text, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    text_ring_put(&pet_log_text.ring, SIZE, text, len);
    portEXIT_CRITICAL(&s_lock);
}

// Runs on the task that logs, and never logs or waits itself.
static void capture(const char *format, va_list args)
{
    int level = log_line_level(format);
#if CONFIG_LOG_VERSION == 2
    // A line comes in three calls: this one, the message, and the line end. The
    // task has locked the console meanwhile.
    static atomic_int current = ESP_LOG_INFO;
    bool whole = false;
    if (!strncmp(format, "%s%c ", 5)) {
        va_list peek;
        va_copy(peek, args);
        va_arg(peek, const char *);
        char start[] = {(char)va_arg(peek, int), ' ', '(', 0};
        va_end(peek);
        current = log_line_level(start);
    }
    level = current;
#else
    bool whole = true;
    if (!level) level = ESP_LOG_INFO;  // esp_log_write() with text of its own
#endif
    bool keep = level <= s_level, trace = false;
#if CONFIG_PET_TRACE
    trace = level <= pet_trace_text_level();
#endif
    if (!keep && !trace) return;
    char line[CONFIG_PET_LOG_ESP_LINE + 1];
    int n = vsnprintf(line, sizeof(line), format, args);
    if (n <= 0) return;
    size_t len = log_strip_color(line);
    if (n >= (int)sizeof(line) && whole && len) line[len - 1] = '\n';
    if (keep) put(line, len);
#if CONFIG_PET_TRACE
    if (trace) pet_trace_text(line, len);
#endif
}

static int hook(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    int n = s_console(format, args);
    if (!xPortInIsrContext()) capture(format, copy);
    va_end(copy);
    return n;
}

void pet_log_init(void)
{
    if (!s_console) s_console = esp_log_set_vprintf(hook);  // pet_start() may be tried again
}

void pet_log_configure(void) { s_level = (int)pet_get_int("log_esp"); }

size_t pet_log_size(void) { return SIZE; }

size_t pet_log_read(uint32_t *pos, char *out, uint32_t *lost)
{
    return text_ring_read(&pet_log_text.ring, SIZE, pos, out, lost);
}
