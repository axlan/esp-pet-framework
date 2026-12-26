#include "boot_policy.h"

#include <stddef.h>
#include <string.h>

#define BOOT_MAGIC 0x50455431u  // "PET1"

static uint32_t checksum(const boot_record_t *r)
{
    const uint8_t *b = (const uint8_t *)r;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(boot_record_t, check); i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

static void seal(boot_record_t *r) { r->check = checksum(r); }

static void bump(uint8_t *v)
{
    if (*v < UINT8_MAX) (*v)++;
}

boot_mode_t boot_policy_start(boot_record_t *r, uint32_t image_id, boot_reset_t reset,
                              bool can_rollback, const boot_cfg_t *cfg)
{
    bool valid = r->magic == BOOT_MAGIC && r->check == checksum(r);
    // Another image's crashes say nothing about this one.
    if (!valid || r->image_id != image_id || reset == BOOT_RESET_POWER) {
        memset(r, 0, sizeof(*r));
        r->magic = BOOT_MAGIC;
        r->image_id = image_id;
        r->mode = BOOT_NORMAL;
        seal(r);
        return BOOT_NORMAL;
    }

    if (reset == BOOT_RESET_CRASH || r->health_restart) {
        bump(r->mode == BOOT_SAFE ? &r->safe_crashes : &r->crashes);
    }
    r->health_restart = 0;

    boot_mode_t mode = BOOT_NORMAL;
    if (r->safe_crashes >= cfg->safe_crashes_to_rollback && can_rollback) {
        mode = BOOT_ROLLBACK;
        r->crashes = r->safe_crashes = 0;
    } else if (r->want_safe || r->crashes >= cfg->crashes_to_safe) {
        mode = BOOT_SAFE;
    }
    r->want_safe = 0;
    r->mode = mode;
    seal(r);
    return mode;
}

void boot_policy_healthy(boot_record_t *r)
{
    if (r->mode == BOOT_NORMAL) r->crashes = r->retries = 0;
    r->safe_crashes = 0;
    seal(r);
}

void boot_policy_health_restart(boot_record_t *r)
{
    r->health_restart = 1;
    seal(r);
}

void boot_policy_request_safe(boot_record_t *r)
{
    r->want_safe = 1;
    seal(r);
}

void boot_policy_retry_app(boot_record_t *r, const boot_cfg_t *cfg, bool automatic)
{
    if (automatic) bump(&r->retries);
    else r->retries = 0;
    // One more crash is enough to come straight back to safe mode.
    r->crashes = cfg->crashes_to_safe ? cfg->crashes_to_safe - 1 : 0;
    r->safe_crashes = 0;
    r->want_safe = 0;
    r->mode = BOOT_NORMAL;
    seal(r);
}

uint32_t boot_policy_retry_wait_s(const boot_record_t *r, uint32_t first_s)
{
    const uint32_t day = 24 * 60 * 60;
    uint32_t wait = first_s;
    for (int i = 0; i < r->retries && wait < day; i++) wait = wait > day / 4 ? day : wait * 4;
    return wait;
}

void boot_policy_forget(boot_record_t *r)
{
    r->crashes = r->safe_crashes = r->want_safe = r->retries = 0;
    r->mode = BOOT_NORMAL;
    seal(r);
}

void verify_policy_init(verify_policy_t *v, uint32_t now)
{
    memset(v, 0, sizeof(*v));
    v->started = now;
}

verify_result_t verify_policy_step(verify_policy_t *v, bool ok, uint32_t now,
                                   const verify_cfg_t *cfg)
{
    if (ok && !v->ok) v->ok_since = now;
    v->ok = ok;
    if (ok && now - v->ok_since >= cfg->confirm_after_ms) return VERIFY_CONFIRM;
    if (now - v->started >= cfg->give_up_after_ms) return VERIFY_ROLLBACK;
    return VERIFY_WAIT;
}
