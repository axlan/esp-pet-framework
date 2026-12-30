#include "freertos/FreeRTOS.h"
#include "pet_priv.h"

static struct {
    const char *name;
    uint32_t timeout, last;  // no deadline while timeout is 0
    bool fed;
} s_checks[CONFIG_PET_MAX_HEALTH_CHECKS + 1];  // one is for the HTTP server
static int s_count;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

pet_health_t pet_health_register(const char *name)
{
    pet_health_t h = -1;
    portENTER_CRITICAL(&s_lock);
    if (s_count < (int)(sizeof(s_checks) / sizeof(s_checks[0]))) {
        h = s_count;
        s_checks[h].name = name;
        s_checks[h].timeout = 0;
        s_checks[h].fed = false;
        s_count++;
    }
    portEXIT_CRITICAL(&s_lock);
    return h;
}

void pet_health_set_timeout(pet_health_t h, uint32_t timeout_ms)
{
    if (h < 0 || h >= s_count) return;
    portENTER_CRITICAL(&s_lock);
    s_checks[h].timeout = timeout_ms;
    s_checks[h].last = pet_now_ms();
    portEXIT_CRITICAL(&s_lock);
}

void pet_health_feed(pet_health_t h)
{
    if (h < 0 || h >= s_count) return;
    portENTER_CRITICAL(&s_lock);
    s_checks[h].last = pet_now_ms();
    s_checks[h].fed = true;
    portEXIT_CRITICAL(&s_lock);
}

bool pet_health_ok(const char **late)
{
    bool ok = true;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) {
        if (s_checks[i].timeout && pet_now_ms() - s_checks[i].last > s_checks[i].timeout) {
            *late = s_checks[i].name;
            ok = false;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

bool pet_health_all_fed(void)
{
    bool ok = true;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) ok &= s_checks[i].fed;
    portEXIT_CRITICAL(&s_lock);
    return ok;
}
