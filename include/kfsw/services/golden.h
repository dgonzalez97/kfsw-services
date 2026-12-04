#ifndef KFSW_SERVICES_GOLDEN_H
#define KFSW_SERVICES_GOLDEN_H

#include <stdbool.h>

/**
 * @defgroup kfsw_services_golden Recovery image
 * @ingroup kfsw_services
 * @{
 */

/** Check image magic only; MCUboot validates bounds and signature before execution. */
bool kfsw_golden_present(void);
/**
 * Set the budget to zero; the caller reboots to enter Golden in place.
 * MCUboot finishes swaps/reverts first; an unconfirmed trial still runs.
 * Returns a negative store error on failure. Ground refill or activation exits
 * Golden; recovery never refills itself.
 */
int kfsw_golden_enter(void);

/**
 * Stable wire ID of golden_enter (formerly golden_install, same number), which
 * calls kfsw_golden_enter(). The composition registers the command, because it
 * checks the reboot PIN. Services command band (B062).
 */
#define KFSW_COMMAND_ID_GOLDEN_ENTER 24U

/** @} */
#endif
