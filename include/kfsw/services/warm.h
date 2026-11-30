#ifndef KFSW_SERVICES_WARM_H
#define KFSW_SERVICES_WARM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @defgroup kfsw_warm Warm redundancy
 * @brief Cooperative role policy with caller-supplied time and physical inputs.
 * @{
 */
#define KFSW_WARM_WIRE_SIZE 40U
#define KFSW_WARM_VERSION 1U

enum kfsw_warm_core { KFSW_WARM_A, KFSW_WARM_B };
enum kfsw_warm_role {
	KFSW_WARM_BOOT,
	KFSW_WARM_ACTIVE,
	KFSW_WARM_STANDBY,
	KFSW_WARM_QUIESCING,
	KFSW_WARM_SAFE,
};
enum kfsw_warm_phase {
	KFSW_WARM_IDLE,
	KFSW_WARM_REQUEST,
	KFSW_WARM_RELEASE,
	KFSW_WARM_GRANT,
	KFSW_WARM_COMPLETE,
};
enum kfsw_warm_reason {
	KFSW_WARM_NO_FAULT,
	KFSW_WARM_TIMEOUT,
	KFSW_WARM_SESSION_CHANGED,
	KFSW_WARM_SELECTION_LOST,
	KFSW_WARM_LOCAL_UNHEALTHY,
	KFSW_WARM_PEER_UNSAFE,
	KFSW_WARM_HANDOFF_TIMEOUT,
	KFSW_WARM_CLOCK_REVERSED,
	KFSW_WARM_GENERATION_EXHAUSTED,
	KFSW_WARM_RELEASE_LOST,
};

/** Physical inputs must describe completed actions, never requested actions. */
struct kfsw_warm_inputs {
	enum kfsw_warm_core selected;
	bool healthy;
	bool released;     /**< Shared clients drained, SPI/CS inactive, low clocks entered. */
	bool recovered;    /**< Storage recovery completed while selected and granted. */
	uint32_t progress; /**< Advances only after supervised local work completes. */
};

/** Wire snapshot. Both sessions bind every handoff to the current pair. */
struct kfsw_warm_message {
	uint64_t session;
	uint64_t peer_session;
	uint32_t sequence;
	uint32_t generation;
	uint32_t progress;
	enum kfsw_warm_core core;
	enum kfsw_warm_core selected;
	enum kfsw_warm_core target;
	enum kfsw_warm_role role;
	enum kfsw_warm_phase phase;
	bool healthy;
	bool released;
};

/** Caller-owned policy. One caller serializes all access. Safe is latched. */
struct kfsw_warm {
	struct kfsw_warm_message local;
	struct kfsw_warm_message peer;
	struct kfsw_warm_inputs inputs;
	enum kfsw_warm_reason reason;
	uint64_t now_ms;
	uint64_t progress_ms;
	uint64_t handoff_ms;
	uint32_t timeout_ms;
	uint32_t handoff_timeout_ms;
	bool paired;
	bool seen_peer;
	bool select_requested; /**< Only B may ask the platform to change selection. */
};

/** Initialize in safe boot. Session must be nonzero and unique across reboots.
 * The caller supplies session provisioning; there is no shared-memory counter.
 * Returns -EINVAL for invalid identity, session, or zero deadlines.
 */
int kfsw_warm_init(struct kfsw_warm *state, enum kfsw_warm_core core, uint64_t session,
		   uint64_t now_ms, uint32_t timeout_ms, uint32_t handoff_timeout_ms);
/** Validate and consume a fresh peer snapshot. Returns -EINVAL for malformed
 * input, -ESTALE for stale sequence/session echo, -ECONNRESET on peer reboot.
 * A changed established session latches safe; reinitialization needs a new session.
 */
int kfsw_warm_receive(struct kfsw_warm *state, const struct kfsw_warm_message *message,
		      uint64_t now_ms);
/** Evaluate deadlines and inputs. No GPIO, memory, clock or watchdog side effects.
 * Once safe, neither delayed grants nor returning traffic can reactivate a core.
 */
void kfsw_warm_step(struct kfsw_warm *state, uint64_t now_ms,
		    const struct kfsw_warm_inputs *inputs);
/** Request transfer to the other core. Only B serializes generations, whether
 * active or standby. Returns -EPERM for A, -EACCES unless both cores are ready.
 */
int kfsw_warm_request(struct kfsw_warm *state);
/** Copy a snapshot for transmission and advance its serial sequence. */
void kfsw_warm_message(struct kfsw_warm *state, struct kfsw_warm_message *message);
/** Encode versioned fixed-width big-endian fields into exactly 40 bytes. */
void kfsw_warm_encode(const struct kfsw_warm_message *message, uint8_t *wire);
/** Reject unknown versions, lengths, enum values, flags and reserved bytes. */
int kfsw_warm_decode(const uint8_t *wire, size_t length, struct kfsw_warm_message *message);

enum kfsw_warm_kick { KFSW_WARM_WAIT, KFSW_WARM_KICK, KFSW_WARM_EXPIRED, KFSW_WARM_UNHEALTHY };
/** Window schedule anchored to the last actual edge, including the initial edge.
 * Expiry latches. It never schedules a catch-up pulse.
 */
struct kfsw_warm_window {
	uint64_t last_ms;
	uint32_t minimum_ms;
	uint32_t maximum_ms;
	uint32_t period_ms;
	bool expired;
};
/** Validate minimum <= period < maximum and a nonzero period. */
int kfsw_warm_window_init(struct kfsw_warm_window *window, uint64_t last_edge_ms,
			  uint32_t minimum_ms, uint32_t maximum_ms, uint32_t period_ms);
/** Check at every wake, including early traffic wakes. Peer failure does not
 * affect local health. No pulse is emitted by this function.
 */
enum kfsw_warm_kick kfsw_warm_window_check(struct kfsw_warm_window *window, uint64_t now_ms,
					   bool healthy);
/** Record an actual successful edge. Reject early/late edges and latched expiry. */
int kfsw_warm_window_fed(struct kfsw_warm_window *window, uint64_t now_ms);
/** @} */
#endif
