#ifndef KFSW_SERVICES_BOOT_BUDGET_H
#define KFSW_SERVICES_BOOT_BUDGET_H

/**
 * @defgroup kfsw_services_boot_budget Early boot budget
 * @ingroup kfsw_services
 * @{
 */

#include <kfsw/platform/boot_choice.h>
#include <stdint.h>
#include <zephyr/kernel.h>

/** Read the early flash budget; UINT8_MAX means unavailable. */
void kfsw_boot_budget_get(uint8_t *left, uint8_t *maximum);
/** Persist remaining attempts. Positive writes during recovery return -EBUSY. */
int kfsw_boot_budget_set_left(uint8_t left);
/** Set limit (3, 5 or 10), clamping without refilling or clearing recovery. */
int kfsw_boot_budget_set_max(uint8_t maximum);
/** Refill after installation. Returns store errors, or -EBUSY during recovery. */
int kfsw_boot_budget_refill(void);
/**
 * Refill a spent budget after a stable run; -EBUSY during recovery. Returns -EAGAIN
 * while the ground watchdog is armed and has had no feed since this start.
 */
int kfsw_boot_budget_mark_stable(void);
/**
 * Persist zero and latch recovery before scheduling reboot. Nonnegative scheduling
 * results succeed without postponing pending work. A scheduling failure retains
 * recovery and permits retry; refills and positive writes return -EBUSY until reset.
 * Returns -EINVAL for NULL work or zero delay, otherwise a store or scheduling error.
 * The caller keeps the initialized work alive until reboot and must not cancel it.
 */
int kfsw_boot_budget_request_recovery(struct k_work_delayable *reboot_work, uint32_t delay_ms);
/**
 * Start the full stability window at readiness, seeding the health fault count.
 * Current health faults defer refill, not scheduling. Failed starts may be
 * retried. Returns health or scheduling errors without starting, or -EALREADY
 * if started. A duplicate call never renews the window. A zero configured
 * window has no timer.
 */
int kfsw_boot_budget_runtime_start(void);
/** Read cached MCUboot evidence; UINT8_MAX/UINT16_MAX mean unavailable. */
void kfsw_boot_budget_get_entry(struct kfsw_boot_entry *entry);

/** @} */

#endif
