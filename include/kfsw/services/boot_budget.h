#ifndef KFSW_SERVICES_BOOT_BUDGET_H
#define KFSW_SERVICES_BOOT_BUDGET_H

/**
 * @defgroup kfsw_services_boot_budget Early boot budget
 * @ingroup kfsw_services
 * @{
 */

#include <kfsw/platform/boot_choice.h>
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
/** Read cached MCUboot evidence; UINT8_MAX/UINT16_MAX mean unavailable. */
void kfsw_boot_budget_get_entry(struct kfsw_boot_entry *entry);

/** @} */

#endif
