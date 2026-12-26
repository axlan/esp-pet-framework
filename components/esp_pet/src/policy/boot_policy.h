// Boot, crash-loop and new-image policy. Pure C, host-tested.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BOOT_RESET_POWER,      // power-on or reset pin: start with a clean slate
    BOOT_RESET_CRASH,      // panic, watchdog, or a missed health deadline
    BOOT_RESET_REQUESTED,  // deliberate restart
    BOOT_RESET_OTHER,      // brownout, deep sleep: neither counts nor clears
} boot_reset_t;

typedef enum { BOOT_NORMAL, BOOT_SAFE, BOOT_ROLLBACK } boot_mode_t;

typedef struct {
    uint8_t crashes_to_safe;
    uint8_t safe_crashes_to_rollback;
} boot_cfg_t;

// Lives in RTC memory that survives resets but not power loss. The checksum
// tells a real record from power-on noise.
typedef struct {
    uint32_t magic;
    uint32_t image_id;
    uint8_t crashes;
    uint8_t safe_crashes;
    uint8_t mode;             // boot_mode_t chosen for the current boot
    uint8_t want_safe;        // enter safe mode on the next boot
    uint8_t health_restart;   // the coming software reset counts as a crash
    uint8_t retries;          // automatic exits from safe mode that did not help
    uint8_t reserved[2];
    uint32_t check;
} boot_record_t;

boot_mode_t boot_policy_start(boot_record_t *r, uint32_t image_id, boot_reset_t reset,
                              bool can_rollback, const boot_cfg_t *cfg);
void boot_policy_healthy(boot_record_t *r);          // ran long enough
void boot_policy_health_restart(boot_record_t *r);   // about to restart, app hung
void boot_policy_request_safe(boot_record_t *r);     // about to restart into safe mode
// Leave safe mode. `automatic`: nobody asked, so wait longer before the next one.
void boot_policy_retry_app(boot_record_t *r, const boot_cfg_t *cfg, bool automatic);
// How long to stay in safe mode: 4 times longer after each failed automatic
// retry, up to a day.
uint32_t boot_policy_retry_wait_s(const boot_record_t *r, uint32_t first_s);
void boot_policy_forget(boot_record_t *r);           // the likely cause was erased

typedef struct {
    uint32_t confirm_after_ms;
    uint32_t give_up_after_ms;
} verify_cfg_t;

typedef struct {
    bool ok;
    uint32_t ok_since;
    uint32_t started;
} verify_policy_t;

typedef enum { VERIFY_WAIT, VERIFY_CONFIRM, VERIFY_ROLLBACK } verify_result_t;

void verify_policy_init(verify_policy_t *v, uint32_t now);
// `ok`: network, HTTP server and all health checks are good right now.
verify_result_t verify_policy_step(verify_policy_t *v, bool ok, uint32_t now,
                                   const verify_cfg_t *cfg);

#ifdef __cplusplus
}
#endif
