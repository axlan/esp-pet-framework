// Trace points in every kind of C++ function: GCC treats their data differently.
#include "esp_pet_trace.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

inline void in_inline(int v) { PET_TRACE_VALUE("inline", v); }
struct S {
    void method(const float &v) { PET_TRACE_VALUE("method", v); }
};
template <class T> void in_template(T v)
{
    PET_TRACE_SCOPE("template");
    PET_TRACE_VALUE("in template", v);
}

static void short_lived(void *arg)
{
    PET_TRACE_EVENT("short");
    vTaskDelete(nullptr);
}

extern "C" void trace_from_cpp(void)
{
    in_inline(-5);
    S().method(1.5f);
    in_template(true);
    in_template(uint64_t(1) << 40);
    // Each is likely to get the memory of the one before it.
    static const char *const NAMES[] = {"first", "second", "third"};
    for (auto name : NAMES) {
        xTaskCreate(short_lived, name, 2048, nullptr, 10, nullptr);
        vTaskDelay(20);  // for the idle task to free it
    }
}
