#ifndef KFSW_SERVICES_BOOT_BUDGET_H
#define KFSW_SERVICES_BOOT_BUDGET_H

/**
 * @defgroup kfsw_services_boot_budget Early boot budget
 * @ingroup kfsw_services
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

/** Read the early flash budget; UINT8_MAX means unavailable. */
void kfsw_boot_budget_get(uint8_t *left, uint8_t *maximum);
/** Validate and persist the ground's remaining-attempt write. */
int kfsw_boot_budget_set_left(uint8_t left);
/** Set the live limit (3, 5 or 10), clamping the count without refilling it. */
int kfsw_boot_budget_set_max(uint8_t maximum);
/** Refill after FWU has installed an image. Returns a store error on failure. */
int kfsw_boot_budget_refill(void);
/** Refill after a stable run. Writes only when an attempt has been spent. */
int kfsw_boot_budget_mark_stable(void);
/** Consume one early startup. Commanded must already be backed by reset evidence. */
int kfsw_boot_budget_start(bool commanded);
/** Whether the last startup found the budget already empty and owes Golden. */
bool kfsw_boot_budget_spent(void);
/** Whether the reset mask and CRC-validated retained note justify an exemption. */
bool kfsw_boot_budget_commanded(uint32_t cause, bool valid_commanded_note);

/** Check installation eligibility: 0, -EALREADY if pending, or a store error. */
int kfsw_boot_budget_golden_check(void);
/** Atomically check and durably claim eligibility before installation erases. */
int kfsw_boot_budget_golden_claim(void);
/** Clear pending only after successful confirmation by the running Golden. */
int kfsw_boot_budget_golden_acknowledge(void);
/** Cached guard: 0 eligible, 1 pending, 255 unavailable; no I/O or waiting. */
uint8_t kfsw_boot_budget_golden_blocked(void);

/** @} */

#endif
