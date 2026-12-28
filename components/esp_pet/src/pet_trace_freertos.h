// Included ahead of FreeRTOS's own sources, see CMakeLists.txt. The kernel calls
// this with its lock held. Once that is released, the other core may continue the
// task that was switched out, whose stack this still runs on.
#pragma once
void pet_trace_switched_in(void);
#define traceTASK_SWITCHED_IN() pet_trace_switched_in()
