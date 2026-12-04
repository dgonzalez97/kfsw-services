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

/** @} */
#endif
