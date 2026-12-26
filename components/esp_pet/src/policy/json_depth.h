// Guards cJSON, which recurses once per nesting level and would overflow a
// task stack on a hostile or broken message. Pure C, host-tested.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// False if arrays and objects nest deeper than `max`. Does not validate.
bool json_depth_ok(const char *text, size_t len, int max);

#ifdef __cplusplus
}
#endif
