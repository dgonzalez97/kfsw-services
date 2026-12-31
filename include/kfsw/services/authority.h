#ifndef KFSW_SERVICES_AUTHORITY_H
#define KFSW_SERVICES_AUTHORITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup kfsw_services_authority K-FSW command authority
 * @ingroup kfsw_services
 * @{
 */

/** Digits in a node PIN. */
#define KFSW_AUTHORITY_PIN_SIZE 4U

/** Kinds of protected action, for the refusal record. All follow the same rule. */
enum kfsw_authority_class {
	KFSW_AUTHORITY_IRREVERSIBLE = 0,
	KFSW_AUTHORITY_REBOOT,
	KFSW_AUTHORITY_ACTIVATION,
	KFSW_AUTHORITY_TABLE,
};

/** Provenance supplied by the local ingress adapter, never by request payload. */
struct kfsw_command_source {
	uint16_t node;      /**< CSP source address; not an authenticated identity. */
	bool authenticated; /**< Packet HMAC verified; GCM link protection does not set this. */
	bool via_csp;       /**< Received through CSP. */
	bool shell;         /**< Direct debug-shell call, distinct from procedures and CSP LOOP. */
	const char *interface; /**< Actual incoming CSP interface name; NULL if unknown. */
};

/**
 * Accept only a person at the debug shell of this node, for local actions that
 * take no PIN. Other nodes, procedures and capture shells are refused.
 * A refusal returns -EACCES and is recorded in a counter, a warning log and,
 * when enabled, a command authority event. command_id is zero for operations
 * outside the command registry.
 */
int kfsw_authority_check_shell(enum kfsw_authority_class action, uint16_t command_id,
			       const struct kfsw_command_source *source);

/**
 * Check the PIN of this node, CONFIG_KFSW_NODE_PIN. It decides every
 * protected action that another node asks for; the node number does not.
 * Any node on any CSP link may pass, and so may the debug shell. Local
 * procedures and unknown sources are refused even with the right PIN.
 * A refusal returns -EACCES and is recorded like kfsw_authority_check_shell() does;
 * the quoted digits are never logged. @p pin need not be terminated.
 */
int kfsw_authority_check_pin(enum kfsw_authority_class action, uint16_t command_id,
			     const struct kfsw_command_source *source, const char *pin,
			     size_t pin_size);

/**
 * CMP clock-write adapter for kfsw_csp_set_clock_authorizer(). A CMP clock
 * request cannot carry a PIN, so this records a refusal and returns false. The
 * application command clock_set takes the PIN instead.
 */
bool kfsw_authority_clock_write(uint16_t node, const char *interface, bool authenticated);

/** Refusals since boot, modulo 2^32, including non-registry operations. */
uint32_t kfsw_authority_refusals(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
