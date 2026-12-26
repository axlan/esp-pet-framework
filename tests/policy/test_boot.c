#include "boot_policy.h"
#include "check.h"
#include <string.h>

static const boot_cfg_t CFG = {.crashes_to_safe = 3, .safe_crashes_to_rollback = 3};
static const verify_cfg_t V = {.confirm_after_ms = 60000, .give_up_after_ms = 300000};
#define START(r, reset) boot_policy_start(&(r), 7, reset, true, &CFG)

static boot_record_t noise(void)
{
    boot_record_t r;
    memset(&r, 0xA5, sizeof(r));
    return r;
}

static void crash_loop_escalates(void)
{
    boot_record_t r = noise();
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);  // noise is not a crash count
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_ROLLBACK);
}

static void no_other_image_stays_in_safe_mode(void)
{
    boot_record_t r = noise();
    boot_policy_start(&r, 7, BOOT_RESET_POWER, false, &CFG);
    for (int i = 0; i < 300; i++) {
        boot_mode_t m = boot_policy_start(&r, 7, BOOT_RESET_CRASH, false, &CFG);
        CHECK(m == (i < 2 ? BOOT_NORMAL : BOOT_SAFE));
    }
}

static void healthy_run_clears_count(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 20; i++) {
        CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
        CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
        boot_policy_healthy(&r);
    }
}

static void healthy_safe_mode_does_not_forgive_app(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 3; i++) START(r, BOOT_RESET_CRASH);
    boot_policy_healthy(&r);
    CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_SAFE);
}

static void brownout_and_restarts_do_not_count(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 10; i++) {
        CHECK(START(r, BOOT_RESET_OTHER) == BOOT_NORMAL);
        CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_NORMAL);
    }
}

static void health_restart_counts(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 3; i++) {
        boot_policy_health_restart(&r);
        CHECK(START(r, BOOT_RESET_REQUESTED) == (i < 2 ? BOOT_NORMAL : BOOT_SAFE));
    }
}

static void app_retry_returns_to_safe_after_one_crash(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 3; i++) START(r, BOOT_RESET_CRASH);
    boot_policy_retry_app(&r, &CFG, false);
    CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
}

static void requested_safe_mode_is_one_shot(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    boot_policy_request_safe(&r);
    CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_SAFE);
    CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_NORMAL);
}

static void new_image_and_power_cycle_start_clean(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 3; i++) START(r, BOOT_RESET_CRASH);
    CHECK(boot_policy_start(&r, 8, BOOT_RESET_CRASH, true, &CFG) == BOOT_NORMAL);
    for (int i = 0; i < 3; i++) boot_policy_start(&r, 8, BOOT_RESET_CRASH, true, &CFG);
    CHECK(boot_policy_start(&r, 8, BOOT_RESET_POWER, true, &CFG) == BOOT_NORMAL);
}

static void image_verification(void)
{
    uint32_t t0 = UINT32_MAX - 100000;  // straddles clock wraparound
    verify_policy_t v;
    verify_policy_init(&v, t0);
    CHECK(verify_policy_step(&v, false, t0 + 10000, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, true, t0 + 20000, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, true, t0 + 79000, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, false, t0 + 79500, &V) == VERIFY_WAIT);  // blip restarts
    CHECK(verify_policy_step(&v, true, t0 + 81000, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, true, t0 + 140999, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, true, t0 + 141000, &V) == VERIFY_CONFIRM);

    verify_policy_init(&v, t0);
    CHECK(verify_policy_step(&v, false, t0 + 299999, &V) == VERIFY_WAIT);
    CHECK(verify_policy_step(&v, false, t0 + 300000, &V) == VERIFY_ROLLBACK);
}

static void erasing_the_cause_starts_clean(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 4; i++) START(r, BOOT_RESET_CRASH);
    boot_policy_forget(&r);
    CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_NORMAL);
    CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
}

static void automatic_retries_back_off(void)
{
    boot_record_t r = noise();
    START(r, BOOT_RESET_POWER);
    for (int i = 0; i < 3; i++) START(r, BOOT_RESET_CRASH);
    const uint32_t want[] = {600, 2400, 9600, 38400, 86400, 86400};
    for (int i = 0; i < 6; i++) {
        CHECK(boot_policy_retry_wait_s(&r, 600) == want[i]);
        boot_policy_healthy(&r);  // safe mode running well says nothing about the app
        boot_policy_retry_app(&r, &CFG, true);
        CHECK(START(r, BOOT_RESET_REQUESTED) == BOOT_NORMAL);
        CHECK(START(r, BOOT_RESET_CRASH) == BOOT_SAFE);
    }
    for (int i = 0; i < 300; i++) boot_policy_retry_app(&r, &CFG, true);
    CHECK(boot_policy_retry_wait_s(&r, 600) == 86400);
    CHECK(boot_policy_retry_wait_s(&r, 100000) == 100000);  // a longer setting wins

    boot_policy_healthy(&r);  // now in normal mode
    CHECK(boot_policy_retry_wait_s(&r, 600) == 600);
    boot_policy_retry_app(&r, &CFG, true);
    boot_policy_retry_app(&r, &CFG, false);  // someone asked, perhaps after a fix
    CHECK(boot_policy_retry_wait_s(&r, 600) == 600);
}

int main(void)
{
    RUN(crash_loop_escalates);
    RUN(no_other_image_stays_in_safe_mode);
    RUN(healthy_run_clears_count);
    RUN(healthy_safe_mode_does_not_forgive_app);
    RUN(brownout_and_restarts_do_not_count);
    RUN(health_restart_counts);
    RUN(app_retry_returns_to_safe_after_one_crash);
    RUN(erasing_the_cause_starts_clean);
    RUN(requested_safe_mode_is_one_shot);
    RUN(new_image_and_power_cycle_start_clean);
    RUN(image_verification);
    RUN(automatic_retries_back_off);
    return 0;
}
