#ifndef KFSW_SERVICES_AUTHORITY_H
#define KFSW_SERVICES_AUTHORITY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Policy classes for irreversible effects. */
enum kfsw_authority_class {
	KFSW_AUTHORITY_NONE = 0,
	KFSW_AUTHORITY_TABLE = 3,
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
 * Check the compiled class allowlist. Returns -EACCES on refusal and records
 * a counter, warning log and (when enabled) command authority event.
 * command_id is zero for operations outside the command registry.
 * No runtime policy mutation is provided. Authentication is a separate check
 * at the transport endpoint; this function checks mission authority only.
 */
int kfsw_authority_check(enum kfsw_authority_class action, uint16_t command_id,
			 const struct kfsw_command_source *source);

/** Refusals since boot, modulo 2^32, including non-registry operations. */
uint32_t kfsw_authority_refusals(void);

#ifdef __cplusplus
}
#endif

/** Count a PIN refusal in the shared authorization counter. */
void kfsw_authority_count_refusal(void);

#endif
