// Records values, events and durations with exact times, in RAM. `espet trace`
// shows them next to the tasks that ran, also those before a crash. Works in C
// and C++, on any task and in interrupts. Needs CONFIG_PET_TRACE=y, and compiles
// to nothing without it.
//
//   PET_TRACE_VALUE("temperature", celsius);   // any number or bool
//   PET_TRACE_EVENT("button");
//   PET_TRACE_SCOPE("i2c read");               // from here to the end of the block
//
// Names must be string literals. They are kept in the ELF file only.
#pragma once
#include <stdint.h>

#include "sdkconfig.h"

#if CONFIG_PET_TRACE

#ifdef __cplusplus
#include <type_traits>
extern "C" {
#endif

typedef struct { uint16_t id; } pet_trace_scope_t;
void pet_trace_event_(uint16_t id, const void *value, uint32_t len);
pet_trace_scope_t pet_trace_begin_(uint16_t id);
void pet_trace_end_(pet_trace_scope_t *scope);

#ifdef __cplusplus
}
// The letters are those of Python's struct module.
template <class T> struct pet_trace_type_ {
    static_assert(std::is_arithmetic<T>::value, "PET_TRACE_VALUE needs a number or a bool");
    static constexpr char value = std::is_same<T, bool>::value ? '?'
        : std::is_floating_point<T>::value ? (sizeof(T) == 4 ? 'f' : 'd')
        : std::is_signed<T>::value ? (sizeof(T) == 1 ? 'b' : sizeof(T) == 2 ? 'h' : sizeof(T) == 4 ? 'i' : 'q')
                                   : (sizeof(T) == 1 ? 'B' : sizeof(T) == 2 ? 'H' : sizeof(T) == 4 ? 'I' : 'Q');
};
#define PET_TRACE_COPY_(v) typename std::decay<decltype(v)>::type copy_ = (v)
#define PET_TRACE_TYPE_ pet_trace_type_<decltype(copy_)>::value
#else
#define PET_TRACE_COPY_(v) __typeof__(v) copy_ = (v)
#define PET_TRACE_TYPE_ _Generic(copy_, _Bool: '?', char: 'B', signed char: 'b', unsigned char: 'B', \
    short: 'h', unsigned short: 'H', int: 'i', unsigned: 'I', long: 'i', unsigned long: 'I',         \
    long long: 'q', unsigned long long: 'Q', float: 'f', double: 'd')
#endif

#define PET_TRACE_STR2_(x) #x
#define PET_TRACE_STR_(x) PET_TRACE_STR2_(x)
#define PET_TRACE_CAT2_(a, b) a##b
#define PET_TRACE_CAT_(a, b) PET_TRACE_CAT2_(a, b)

// A section of its own for each, because GCC does not let normal and inline
// functions share one.
#define PET_TRACE_ID_(name, type)                                                               \
    __extension__({                                                                             \
        static const struct {                                                                   \
            uint16_t line;                                                                      \
            char kind, text[sizeof(__FILE_NAME__ "\0" name)];                                   \
        } site_ __attribute__((used, aligned(4),                                                \
                               section(".pet_trace_meta." PET_TRACE_STR_(__COUNTER__)))) =      \
            {__LINE__, type, __FILE_NAME__ "\0" name};                                          \
        (uint16_t)((uintptr_t)&site_ >> 2);                                                     \
    })

#define PET_TRACE_VALUE(name, v)                                                      \
    do {                                                                              \
        PET_TRACE_COPY_(v);                                                           \
        pet_trace_event_(PET_TRACE_ID_(name, PET_TRACE_TYPE_), (const void *)&copy_, sizeof(copy_)); \
    } while (0)
#define PET_TRACE_EVENT(name) pet_trace_event_(PET_TRACE_ID_(name, 0), 0, 0)
#define PET_TRACE_SCOPE(name)                                                       \
    pet_trace_scope_t __attribute__((cleanup(pet_trace_end_), unused))              \
        PET_TRACE_CAT_(pet_trace_scope_, __COUNTER__) = pet_trace_begin_(PET_TRACE_ID_(name, 0))

#else
#define PET_TRACE_VALUE(name, v) ((void)sizeof(v))
#define PET_TRACE_EVENT(name) ((void)0)
#define PET_TRACE_SCOPE(name) ((void)0)
#endif
