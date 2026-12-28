// Packs a log line as the address of its format string and its raw arguments. The
// host has the format string in the ELF file, and does the formatting.
//
// Layout: address of the format string (4 bytes), then the arguments in order, also
// those for `*`. Integers, pointers and characters: 4 bytes, or 8 for ll and j.
// Floating point: 8 bytes. Strings: one byte, then
//   0 to 253   as many bytes of text
//   LOG_CUT    text up to the end, where the room ended
//   LOG_FLASH  the address of a constant (4 bytes)
// Arguments that did not fit are missing at the end.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

enum { LOG_CUT = 254, LOG_FLASH = 255 };

// `flash` to `flash_end` are the constants that the ELF file has. Returns the size
// used of `out`, or 0 if the line cannot be packed: the format string lies
// elsewhere, or has something rare such as %n, %Lf, %ls or %1$d.
size_t log_args_pack(uint8_t *out, size_t room, const char *flash, const char *flash_end,
                     const char *format, va_list args);

// 1 (error) to 5 (verbose), from the start of an ESP-IDF log line or its format
// string. 0 if it does not look like one.
int log_line_level(const char *line);
