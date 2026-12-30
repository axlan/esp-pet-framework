// Levels of log lines, and the setting log_tags: "*=info,wifi=debug".
#pragma once
#include <stddef.h>

#define LOG_TAG_ROOM 32

// Takes the next entry off *text. Returns its level, 0 (none) to 5 (verbose), and the
// tag. LOG_TAGS_END after the last one, and LOG_TAGS_WRONG for one that makes no sense,
// whose start is then in `tag`.
enum { LOG_TAGS_END = -1, LOG_TAGS_WRONG = -2 };
int log_tags_next(const char **text, char tag[LOG_TAG_ROOM]);

// The level that `text` has for this tag, or LOG_TAGS_END. The last entry counts.
int log_tags_find(const char *text, const char *tag);

// 1 (error) to 5 (verbose), from the start of an ESP-IDF log line or its format
// string. 0 if it does not look like one.
int log_line_level(const char *line);
