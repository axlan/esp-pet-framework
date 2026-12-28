#include "log_args.h"

#include <stdbool.h>
#include <string.h>

typedef struct {
    uint8_t *at, *end;
    bool full;  // nothing more is added, or the host would take it for an earlier argument
} out_t;

static void add(out_t *o, const void *data, size_t len)
{
    if (o->full || (size_t)(o->end - o->at) < len) {
        o->full = true;
        return;
    }
    memcpy(o->at, data, len);
    o->at += len;
}

static void add32(out_t *o, uint32_t v) { add(o, &v, 4); }

static void add_text(out_t *o, const char *s, size_t len)
{
    size_t room = o->end - o->at;
    if (o->full || !room) {
        o->full = true;
        return;
    }
    size_t fits = len < room - 1 ? len : room - 1;
    if (fits >= LOG_CUT) fits = LOG_CUT - 1;
    o->full = fits < len;
    *o->at++ = o->full ? LOG_CUT : fits;
    memcpy(o->at, s, fits);
    o->at += fits;
}

size_t log_args_pack(uint8_t *out, size_t room, const char *flash, const char *flash_end,
                     const char *format, va_list args)
{
    if (format < flash || format >= flash_end) return 0;
    out_t o = {out, out + room, false};
    add32(&o, (uintptr_t)format);
    for (const char *f = format; (f = strchr(f, '%')); f++) {
        if (*++f == '%') continue;
        f += strspn(f, "-+ #0");
        int precision = -1;
        if (*f == '*') {
            add32(&o, va_arg(args, int));
            f++;
        }
        f += strspn(f, "0123456789");
        if (*f == '.') {
            f++;
            precision = 0;
            if (*f == '*') {
                precision = va_arg(args, int);
                add32(&o, precision);
                f++;
            }
            for (; *f >= '0' && *f <= '9'; f++) {
                if (precision < 1000) precision = precision * 10 + *f - '0';
            }
        }
        char size = 0;  // H stands for hh, and q for ll
        if (*f && strchr("hljzt", *f)) {
            size = *f++;
            if (*f == size && (size == 'h' || size == 'l')) {
                size = size == 'h' ? 'H' : 'q';
                f++;
            }
        }
        switch (*f) {
        case 'c':
            if (size) return 0;
            // fall through
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
            if (size == 'q' || size == 'j') {
                uint64_t v = size == 'q' ? va_arg(args, unsigned long long) : va_arg(args, uintmax_t);
                add(&o, &v, 8);
            } else if (size == 'l') {
                add32(&o, va_arg(args, unsigned long));
            } else if (size == 'z') {
                add32(&o, va_arg(args, size_t));
            } else if (size == 't') {
                add32(&o, va_arg(args, ptrdiff_t));
            } else {
                add32(&o, va_arg(args, unsigned));
            }
            break;
        case 'p':
            if (size) return 0;
            add32(&o, (uintptr_t)va_arg(args, void *));
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
            if (size && size != 'l') return 0;
            double v = va_arg(args, double);
            add(&o, &v, 8);
            break;
        }
        case 's': {
            if (size) return 0;
            const char *s = va_arg(args, const char *);
            if (!s) s = "(null)";
            if (s >= flash && s < flash_end) {
                uint8_t packed[5] = {LOG_FLASH};
                uint32_t address = (uintptr_t)s;
                memcpy(packed + 1, &address, 4);
                add(&o, packed, 5);
            } else {
                // Without an end if there is a precision, and never read further than needed.
                size_t most = precision >= 0 ? (size_t)precision : LOG_CUT;
                add_text(&o, s, strnlen(s, most < LOG_CUT ? most : LOG_CUT));
            }
            break;
        }
        default:
            return 0;  // also at the end of the string
        }
    }
    return o.at - out;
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
