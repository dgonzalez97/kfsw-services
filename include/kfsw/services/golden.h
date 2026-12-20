#ifndef KFSW_SERVICES_GOLDEN_H
#define KFSW_SERVICES_GOLDEN_H

#include <stdbool.h>
#include <zephyr/kernel.h>

/**
 * @defgroup kfsw_services_golden Recovery image
 * @ingroup kfsw_services
 * @{
 */

/** Check image magic only; MCUboot validates bounds and signature before execution. */
bool kfsw_golden_present(void);
/**
 * Request recovery and schedule the caller's initialized reboot work atomically.
 * See kfsw_boot_budget_request_recovery() for lifetime and failure contracts.
 * MCUboot finishes swaps/reverts first; an unconfirmed trial still runs.
 */
int kfsw_golden_enter(struct k_work_delayable *reboot_work, uint32_t delay_ms);

/**
 * Stable wire ID of golden_enter (formerly golden_install, same number), which
 * calls kfsw_golden_enter(). The composition registers the command, because it
 * checks the reboot PIN. Services command band (B062).
 */
#define KFSW_COMMAND_ID_GOLDEN_ENTER 24U

/** @} */
#endif
