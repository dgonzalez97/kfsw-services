#ifndef KFSW_SERVICES_WARM_CSP_H
#define KFSW_SERVICES_WARM_CSP_H
#include <kfsw/services/warm.h>
/** @addtogroup kfsw_warm
 * @{
 */
/** Adapter counters are attempts/rejections, not proof of peer delivery. */
struct kfsw_warm_peer_info {
	struct kfsw_warm policy;
	uint32_t tx;
	uint32_t rx;
	uint32_t rejected;
	uint32_t no_buffer;
	uint32_t route_errors;
};
/** Start after the router. Requires an exact route to a nonlocal peer on the
 * named KISS interface, with no gateway or other outgoing link. Only unicast
 * heartbeats received on that interface are accepted. The caller supplies the session.
 * Returns -EINVAL, -ENETUNREACH, -EADDRINUSE, or -EALREADY on failure.
 */
int kfsw_warm_peer_start(enum kfsw_warm_core core, uint64_t session, uint16_t peer,
			 const char *interface_name, uint64_t now_ms);
/** Poll at bounded intervals below heartbeat/timeout deadlines. Drains at most
 * four datagrams, samples physical inputs, then sends one due snapshot.
 * Caller time and inputs follow warm.h. A mutex serializes shell access.
 */
void kfsw_warm_peer_poll(uint64_t now_ms, const struct kfsw_warm_inputs *inputs);
/** Request a cooperative transfer through the local B authority. */
int kfsw_warm_peer_request(void);
/** Copy policy and counters. Returns -EACCES before startup, -EINVAL for NULL. */
int kfsw_warm_peer_get_info(struct kfsw_warm_peer_info *info);
/** @} */
#endif
