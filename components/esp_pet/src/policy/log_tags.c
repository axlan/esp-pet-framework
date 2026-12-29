#include "log_tags.h"

#include <string.h>

int log_tags_next(const char **text, char tag[LOG_TAG_ROOM])
{
    static const char *const LEVELS[] = {"none", "error", "warn", "info", "debug", "verbose"};
    const char *s = *text + strspn(*text, ", ");
    if (!*s) return LOG_TAGS_END;
    const char *end = s + strcspn(s, ",");
    *text = end;
    while (end[-1] == ' ') end--;
    size_t len = end - s;
    const char *eq = memchr(s, '=', len);
    size_t name = eq ? (size_t)(eq - s) : len;
    size_t fits = name < LOG_TAG_ROOM ? name : LOG_TAG_ROOM - 1;
    memcpy(tag, s, fits);
    tag[fits] = 0;
    if (!eq || !name || fits < name) return LOG_TAGS_WRONG;
    size_t rest = end - eq - 1;
    for (int i = 0; i < 6; i++) {
        if (strlen(LEVELS[i]) == rest && !memcmp(LEVELS[i], eq + 1, rest)) return i;
    }
    return LOG_TAGS_WRONG;
}

int log_tags_find(const char *text, const char *tag)
{
    char one[LOG_TAG_ROOM];
    int level, found = LOG_TAGS_END;
    while ((level = log_tags_next(&text, one)) != LOG_TAGS_END) {
        if (level >= 0 && !strcmp(one, tag)) found = level;
    }
    return found;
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
