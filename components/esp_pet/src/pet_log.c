// Records log lines: without formatting them, see policy/log_args.h, or as finished
// text with CONFIG_PET_LOG_DEFERRED=n. The host tells the two apart by the address
// at the start of a record, which is 0 before text.
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pet_priv.h"
#include "pet_record.h"
#include "policy/log_args.h"
#include "policy/log_tags.h"

static const char *TAG = "pet_log";

PET_RECORDER(s_recorder, pet_log_records, CONFIG_PET_LOG_SIZE);
static vprintf_like_t s_console;
static SemaphoreHandle_t s_keep_lock, s_tag_lock;
static atomic_int s_level = CONFIG_PET_LOG_ESP_LEVEL, s_console_level = CONFIG_PET_LOG_CONSOLE_LEVEL;

#if CONFIG_PET_LOG_DEFERRED
extern const char _rodata_start, _rodata_end;  // the constants of this firmware, from ESP-IDF's linker script

// 0 if the line has something that the host could not finish.
static size_t defer(uint8_t *out, size_t room, const char *format, va_list args)
{
    return log_args_pack(out, room, &_rodata_start, &_rodata_end, format, args);
}
#else
static size_t defer(uint8_t *out, size_t room, const char *format, va_list args) { return 0; }
#endif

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
    if (!s_keep_lock || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return;
    // Shared buffer instead of putting TRACE_MAX_PAYLOAD on every logging task's stack.
    static uint8_t line[TRACE_MAX_PAYLOAD];
    xSemaphoreTake(s_keep_lock, portMAX_DELAY);
    va_list copy;
    va_copy(copy, args);
    size_t len = defer(line, sizeof(line), format, copy);
    va_end(copy);
    if (!len) {  // finished text, after an address of 0
        memset(line, 0, 4);
        char *text = (char *)line + 4;
        int room = sizeof(line) - 4;
        va_copy(copy, args);
        int n = vsnprintf(text, room, format, copy);
        va_end(copy);
        if (n <= 0) {
            xSemaphoreGive(s_keep_lock);
            return;
        }
        len = 4 + (n < room ? n : room - 1);
#if CONFIG_LOG_VERSION != 2
        if (n >= room) line[len - 1] = '\n';  // else the host waits for the rest
#endif
    }
    pet_record(&s_recorder, PET_LOG_LINE, line, len);
    xSemaphoreGive(s_keep_lock);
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
    if (s_console) return;  // pet_start() may be tried again
    s_keep_lock = xSemaphoreCreateMutex();
    s_tag_lock = xSemaphoreCreateMutex();
    s_console = esp_log_set_vprintf(hook);
}

// Sets the levels of the tags in the setting, and only those, as the app may have set
// others. Tags that are no longer in it return to the default.
static void set_tags(void)
{
    static char applied[256], wanted[256];
    if (s_tag_lock) xSemaphoreTake(s_tag_lock, portMAX_DELAY);
    char tag[LOG_TAG_ROOM];
    pet_get_string("log_tags", wanted, sizeof(wanted));
    if (strcmp(wanted, applied)) {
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
    if (s_tag_lock) xSemaphoreGive(s_tag_lock);
}

static void configure(void)
{
    set_tags();
    s_level = (int)pet_get_int("log_esp");
    s_console_level = (int)pet_get_int("log_console");
}

size_t pet_log_read(bool more, uint32_t from, pet_record_part_t *out, size_t room)
{
    return pet_record_read(&s_recorder, more, from, out, room);
}

static void changed(const char *key) { configure(); }

#define TEXT_(x) #x
#define TEXT(x) TEXT_(x)
static const pet_setting_t SETTINGS[] = {
    {.key = "log_tags", .type = PET_STRING, .help = "What is logged, as in *=info,wifi=debug (none, error, warn, info, debug, verbose). Debug lines must be compiled in", .def = "", .on_change = changed},
    {.key = "log_esp", .type = PET_INT, .help = "Log lines to keep for espet log (0: none, 1: errors, 2: warnings, 3: info, 4: debug, 5: all)", .def = TEXT(CONFIG_PET_LOG_ESP_LEVEL), .min = 0, .max = 5, .on_change = changed},
    {.key = "log_console", .type = PET_INT, .help = "Log lines to show on the console (0: none ... 5: all)", .def = TEXT(CONFIG_PET_LOG_CONSOLE_LEVEL), .min = 0, .max = 5, .on_change = changed},
};
_Static_assert(sizeof(SETTINGS) / sizeof(SETTINGS[0]) == PET_LOG_SETTINGS, "update PET_LOG_SETTINGS");
const pet_feature_t pet_feature_log = {PET_SETTINGS(SETTINGS), .init = configure};
