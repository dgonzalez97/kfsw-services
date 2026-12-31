#ifndef KFSW_SERVICES_HEALTH_H
#define KFSW_SERVICES_HEALTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup kfsw_services_health Health monitoring
 * @ingroup kfsw_services
 *
 * Components report periodically, and the watchdog is fed only while all of
 * them are within their deadlines. If one stops reporting, the watchdog resets
 * the board. Each component has its own deadline.
 *
 * @{
 */

/** Largest number of components that can be watched. */
#define KFSW_HEALTH_MAX_COMPONENTS CONFIG_KFSW_HEALTH_MAX_COMPONENTS

/** Longest component name kept, including the terminator. */
#define KFSW_HEALTH_NAME_SIZE 16U

/** Event IDs of this service. */
enum kfsw_health_event {
	/** A watched component missed its deadline; the watchdog is withheld. */
	KFSW_EVENT_HEALTH_FAULT = 1,
	/** An interrupt-driven KISS link stopped sending until reboot. The payload is its name. */
	KFSW_EVENT_HEALTH_KISS_TX_STOPPED = 2,
};

/** What health does when an interrupt-driven KISS link stopped sending. */
enum kfsw_health_kiss_tx_action {
	/** Only the event and the telemetry. */
	KFSW_HEALTH_KISS_TX_REPORT = 0,
	/** The `kiss` component stops reporting, so the watchdog resets the node. */
	KFSW_HEALTH_KISS_TX_STOP_FEED = 1,
};

/** One of @ref kfsw_health_kiss_tx_action. Backs `health_kiss_tx_action`. */
extern uint8_t kfsw_health_kiss_tx_action;

/** Current health state. */
enum kfsw_health_state {
	/** Registered components are all reporting within their deadlines. */
	KFSW_HEALTH_OK = 0,
	/** At least one component is overdue; the watchdog is no longer fed. */
	KFSW_HEALTH_FAULTED = 1,
	/** Supervision has not been started. */
	KFSW_HEALTH_STOPPED = 2,
};

/** One watched component. */
struct kfsw_health_component {
	char name[KFSW_HEALTH_NAME_SIZE];
	/** How long this component may go without reporting. */
	uint32_t deadline_ms;
	/** Milliseconds since it last reported. */
	uint32_t since_report_ms;
	/** Reports received since registration; saturates. */
	uint32_t reports;
	/** True when it has missed its deadline. */
	bool overdue;
};

/** Health state and counters. */
struct kfsw_health_status {
	/** One of @ref kfsw_health_state. */
	uint8_t state;
	/** Components currently registered. */
	uint8_t count;
	/** True once the watchdog is being fed by this service. */
	bool feeding;
	/** Deadline faults since boot. */
	uint32_t faults;
	/** Watchdog feeds this service has issued; saturates. */
	uint32_t feeds;
	/** Name of the component that caused the current fault, or empty. */
	char faulted_by[KFSW_HEALTH_NAME_SIZE];
};

/**
 * @brief Register a component to be watched.
 *
 * @param name Short name, truncated to @ref KFSW_HEALTH_NAME_SIZE.
 * @param deadline_ms How long this component may go without reporting. Must be
 *                    long enough to cover its slowest normal cycle.
 * @param[out] handle Identifier to report with.
 *
 * @retval 0 Registered.
 * @retval -EINVAL @p name or @p handle is NULL, @p name is empty, or
 *                 @p deadline_ms is zero.
 * @retval -ENOSPC No room is left in the table.
 * @retval -EEXIST A component of that name is already registered.
 */
int kfsw_health_register(const char *name, uint32_t deadline_ms, uint8_t *handle);

/**
 * @brief Stop watching a component, for example when its service is stopped.
 *
 * @param handle Identifier from @ref kfsw_health_register.
 *
 * @retval 0 No longer watched.
 * @retval -EINVAL The handle is not registered.
 * @retval -EPERM The entry is internal, such as the workqueue heartbeat.
 */
int kfsw_health_unregister(uint8_t handle);

/**
 * @brief Report that a component is still running.
 *
 * @param handle Identifier from @ref kfsw_health_register.
 *
 * @retval 0 Recorded.
 * @retval -EINVAL The handle is not registered.
 * @retval -EPERM The entry is internal, such as the workqueue heartbeat.
 */
int kfsw_health_report(uint8_t handle);

/**
 * @brief Start supervising and take over feeding the watchdog.
 *
 * Every registered component counts as having just reported. After
 * kfsw_health_startup_begin() this ends startup instead: the current stage is
 * checked against its budget and runtime supervision begins (the system
 * workqueue heartbeat keeps its age).
 *
 * @retval 0 Supervision is running.
 * @retval -ETIMEDOUT Startup failed earlier or the last stage expired; latched.
 * @retval -EALREADY It was already running.
 * @retval -ENODEV There is no watchdog to take over.
 * @return A negative errno value from the platform on failure.
 */
int kfsw_health_start(void);

/**
 * @brief Check component deadlines and feed the watchdog if all are met.
 *
 * Called on a timer while supervision runs; public so tests can call it.
 *
 * @retval 0 Everything is within its deadline and the watchdog was fed.
 * @retval -ETIMEDOUT At least one component is overdue; the feed was withheld.
 * @retval -EINVAL Supervision is not running.
 */
int kfsw_health_evaluate(void);

/** Supervision phase; startup failures latch in KFSW_HEALTH_PHASE_FAILED. */
enum kfsw_health_phase {
	/** Supervision not started. */
	KFSW_HEALTH_PHASE_NONE = 0,
	/** Startup stages are timed against their budgets. */
	KFSW_HEALTH_PHASE_STARTUP = 1,
	/** Components are supervised; faults recover before the watchdog expires. */
	KFSW_HEALTH_PHASE_RUNTIME = 2,
	/** A startup failure starved the watchdog; nothing clears it but a reset. */
	KFSW_HEALTH_PHASE_FAILED = 3,
};

/** Why startup failed. */
enum kfsw_health_startup_failure {
	KFSW_HEALTH_STARTUP_OK = 0,
	/** A stage ran past its budget. */
	KFSW_HEALTH_STARTUP_BUDGET = 1,
	/** The supervisor did not take the watchdog over in time. */
	KFSW_HEALTH_STARTUP_TAKEOVER = 2,
	/** No watchdog is bound, so no reset can be guaranteed. */
	KFSW_HEALTH_STARTUP_NO_WATCHDOG = 3,
	/** The required queue heartbeat could not register or schedule. */
	KFSW_HEALTH_STARTUP_HEARTBEAT = 4,
};

/** Startup progress, copied out under the health lock. */
struct kfsw_health_startup_status {
	/** One of @ref kfsw_health_phase. */
	uint8_t phase;
	/** Current (or failed) stage ID; stages only move forward. */
	uint8_t stage_id;
	/** One of @ref kfsw_health_startup_failure. */
	uint8_t failure;
	/** Current (or failed) stage name. */
	char stage[KFSW_HEALTH_NAME_SIZE];
	/** Budget of that stage. */
	uint32_t budget_ms;
	/** Time spent in it so far (frozen at the failure when latched). */
	uint32_t elapsed_ms;
	/** Time from startup begin to runtime, or so far. */
	uint32_t total_ms;
};

/**
 * @brief Take the watchdog over and time the first startup stage.
 *
 * Call right after the watchdog is armed. The supervisor thread takes the
 * watchdog over from the platform keep-alive; this waits for it at most
 * CONFIG_KFSW_HEALTH_TAKEOVER_TIMEOUT_MS. From here on, a stage that runs past
 * its budget latches a startup failure and starves the watchdog; nothing
 * clears that but a reset.
 *
 * @retval 0 Startup supervision runs.
 * @retval -EINVAL Bad name, zero budget.
 * @retval -EALREADY Startup or supervision has already begun.
 * @retval -ETIMEDOUT The takeover was not acknowledged; failure latched.
 * @retval -ENODEV No watchdog; failure latched (no reset can be guaranteed).
 * @retval other The takeover failed; failure latched.
 */
int kfsw_health_startup_begin(uint8_t stage_id, const char *name, uint32_t budget_ms);

/**
 * @brief End the current stage and time the next one.
 *
 * IDs only move forward, so disabled stages may be skipped; a repeated report
 * cannot renew a budget.
 *
 * @retval 0 The next stage is timed.
 * @retval -EINVAL Bad name or zero budget.
 * @retval -EPERM Not in startup, or the ID does not move forward.
 * @retval -ETIMEDOUT The current stage had already expired; failure latched.
 */
int kfsw_health_startup_next(uint8_t stage_id, const char *name, uint32_t budget_ms);

/** @brief Copy the startup progress. */
int kfsw_health_get_startup_status(struct kfsw_health_startup_status *status);

/** @brief Name of a phase, for the shell. */
const char *kfsw_health_phase_name(enum kfsw_health_phase phase);

/** Name the system workqueue heartbeat reports under. */
#define KFSW_HEALTH_QUEUE_COMPONENT "sys_workq"

#if CONFIG_KFSW_HEALTH_TIMING
/** One completed startup stage. */
struct kfsw_health_stage_sample {
	uint8_t stage_id;
	char stage[KFSW_HEALTH_NAME_SIZE];
	uint32_t budget_ms;
	uint32_t duration_ms;
};

/** Supervision timing, for characterising the provisional limits. */
struct kfsw_health_timing {
	/** Completed stage samples kept. */
	uint8_t samples;
	/** Stages completed after the sample store was full. */
	uint32_t overflow;
	/** Startup begin to takeover acknowledged. */
	uint32_t takeover_ms;
	/** Evaluations timed. */
	uint32_t evaluations;
	/** Longest delay past the scheduled evaluation time. */
	uint32_t evaluation_late_max_ms;
	/** Longest evaluation, in microseconds. */
	uint32_t evaluation_max_us;
	/** Longest gap between system workqueue heartbeats. */
	uint32_t queue_gap_max_ms;
};

/** @brief Copy the timing totals. */
int kfsw_health_get_timing(struct kfsw_health_timing *timing);

/** @brief Copy one completed stage sample, oldest first. -ENOENT past the end. */
int kfsw_health_get_stage_sample(uint8_t index, struct kfsw_health_stage_sample *sample);
#endif

/**
 * @brief Read a consistent snapshot of the service.
 *
 * @param[out] status Destination snapshot.
 *
 * @retval 0 The snapshot was written.
 * @retval -EINVAL @p status is NULL.
 */
int kfsw_health_get_status(struct kfsw_health_status *status);

/**
 * @brief Read one component's entry.
 *
 * @param index Position in the table, below the registered count.
 * @param[out] component Destination entry.
 *
 * @retval 0 The entry was written.
 * @retval -EINVAL @p component is NULL.
 * @retval -ENOENT @p index is not registered.
 */
int kfsw_health_get_component(uint8_t index, struct kfsw_health_component *component);

/**
 * @brief Human-readable name for a state.
 *
 * @param state One of @ref kfsw_health_state.
 *
 * @return A stable lowercase name; "unknown" for an unrecognised value.
 */
const char *kfsw_health_state_name(enum kfsw_health_state state);

/** Milliseconds between deadline checks. */
uint32_t kfsw_health_get_interval_ms(void);

/**
 * @brief Whether an interval is safe to use, without applying it.
 *
 * @param interval_ms Milliseconds between checks.
 *
 * @retval 0 Safe, or no watchdog is armed.
 * @retval -EINVAL @p interval_ms is zero.
 * @retval -ERANGE The interval is slower than the watchdog's feed interval.
 */
int kfsw_health_check_interval_ms(uint32_t interval_ms);

/**
 * @brief Change how often deadlines are checked.
 *
 * Refused when the interval is slower than the running watchdog's feed
 * interval.
 *
 * @param interval_ms Milliseconds between checks.
 *
 * @retval 0 Applied from the next cycle.
 * @retval -EINVAL @p interval_ms is zero.
 * @retval -ERANGE The interval would outlast the watchdog.
 */
int kfsw_health_set_interval_ms(uint32_t interval_ms);

/** @} */

#if CONFIG_KFSW_PARAM
/** Parameter table of this service, in the service band. */
#define KFSW_HEALTH_PARAM_TABLE_ID 31U
/** Parameter table name. */
#define KFSW_HEALTH_PARAM_TABLE_NAME "health"

/**
 * What a component slot of the table reads. Ok is zero, as it is for the
 * service state, so a limit above zero means the component is not well.
 */
enum kfsw_health_slot_state {
	/** Registered and within its deadline. */
	KFSW_HEALTH_SLOT_OK = 0,
	/** Registered and past its deadline. */
	KFSW_HEALTH_SLOT_OVERDUE = 1,
	/** No component of the slot's name is registered. */
	KFSW_HEALTH_SLOT_ABSENT = 2,
};

/** Milliseconds since the last report that an absent slot reads. */
#define KFSW_HEALTH_SLOT_SINCE_ABSENT UINT32_MAX

/** Health supervision state and the live check interval. */
extern const struct kfsw_param_definition_set kfsw_health_param_definitions;
#endif

#ifdef __cplusplus
}
#endif

#endif
