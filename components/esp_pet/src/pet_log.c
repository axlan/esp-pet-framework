// Records log lines without formatting them. See policy/log_args.h.
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "pet_priv.h"
#include "pet_record.h"
#include "policy/log_args.h"
#include "policy/log_tags.h"

static const char *TAG = "pet_log";

PET_RECORDER(s_recorder, pet_log_records, CONFIG_PET_LOG_SIZE);
static vprintf_like_t s_console;
static atomic_int s_level = CONFIG_PET_LOG_ESP_LEVEL, s_console_level = CONFIG_PET_LOG_CONSOLE_LEVEL;

extern const char _rodata_start, _rodata_end;  // the constants of this firmware, from ESP-IDF's linker script

static int level_of(const char *format, va_list args)
{
#if CONFIG_LOG_VERSION == 2
    // A line comes in three calls: this one, the message, and the line end. The
    // task has locked the console meanwhile.
    static atomic_int current = ESP_LOG_INFO;
    if (!strncmp(format, "%s%c ", 5)) {
        va_list peek;
        va_copy(peek, args);
        va_arg(peek, const char *);
        char start[] = {(char)va_arg(peek, int), ' ', '(', 0};
        va_end(peek);
        current = log_line_level(start);
    }
    return current;
#else
    int level = log_line_level(format);
    return level ? level : ESP_LOG_INFO;  // esp_log_write() with text of its own
#endif
}

static void keep(const char *format, va_list args)
{
    uint8_t line[TRACE_MAX_PAYLOAD];
    va_list copy;
    va_copy(copy, args);
    size_t len = log_args_pack(line, sizeof(line), &_rodata_start, &_rodata_end, format, copy);
    va_end(copy);
    if (!len) {  // finished text, after an address of 0
        memset(line, 0, 4);
        char *text = (char *)line + 4;
        int room = sizeof(line) - 4;
        va_copy(copy, args);
        int n = vsnprintf(text, room, format, copy);
        va_end(copy);
        if (n <= 0) return;
        len = 4 + (n < room ? n : room - 1);
#if CONFIG_LOG_VERSION != 2
        if (n >= room) line[len - 1] = '\n';  // else the host waits for the rest
#endif
    }
    pet_record(&s_recorder, PET_LOG_LINE, line, len);
}

// Runs on the task that logs, and never logs itself.
static int hook(const char *format, va_list args)
{
    if (!xPortInIsrContext()) {
        int level = level_of(format, args);
        if (level <= s_level) keep(format, args);  // first, as the console may have to wait
        if (level > s_console_level) return 0;
    }
    return s_console(format, args);
}

void pet_log_init(void)
{
    if (!s_console) s_console = esp_log_set_vprintf(hook);  // pet_start() may be tried again
}

// Sets the levels of the tags in the setting, and only those, as the app may have set
// others. Tags that are no longer in it return to the default.
static void set_tags(void)
{
    static char applied[256];
    char wanted[sizeof(applied)], tag[LOG_TAG_ROOM];
    pet_get_string("log_tags", wanted, sizeof(wanted));
    if (!strcmp(wanted, applied)) return;
    int all = log_tags_find(wanted, "*"), level;
    if (all == LOG_TAGS_END && log_tags_find(applied, "*") != LOG_TAGS_END) all = CONFIG_LOG_DEFAULT_LEVEL;
    if (all != LOG_TAGS_END) esp_log_level_set("*", all);  // first, because it clears the others
    for (const char *at = applied; (level = log_tags_next(&at, tag)) != LOG_TAGS_END;) {
        if (level >= 0 && strcmp(tag, "*") && log_tags_find(wanted, tag) == LOG_TAGS_END) {
            esp_log_level_set(tag, esp_log_get_default_level());
        }
    }
    for (const char *at = wanted; (level = log_tags_next(&at, tag)) != LOG_TAGS_END;) {
        if (level == LOG_TAGS_WRONG) {
            ESP_LOGW(TAG, "log_tags: ignoring '%s', which is not tag=none, error, warn, info, debug or verbose", tag);
        } else if (strcmp(tag, "*")) {
            esp_log_level_set(tag, level);
        }
    }
    strcpy(applied, wanted);
}

void pet_log_configure(void)
{
    set_tags();
    s_level = (int)pet_get_int("log_esp");
    s_console_level = (int)pet_get_int("log_console");
}

size_t pet_log_read(bool more, uint32_t from, pet_record_part_t *out, size_t room)
{
    return pet_record_read(&s_recorder, more, from, out, room);
}
