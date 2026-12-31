#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <kfsw/platform/time.h>
#include <kfsw/platform/watchdog.h>
#if CONFIG_KFSW_LASTWORDS
#include <kfsw/platform/lastwords.h>
#endif
#include <kfsw/services/health.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_HEALTH
#include <kfsw/services/log.h>
#if CONFIG_KFSW_EVENT
#include <kfsw/services/event.h>
#endif

struct health_entry {
	char name[KFSW_HEALTH_NAME_SIZE];
	uint32_t deadline_ms;
	uint64_t last_report_ms;
	uint32_t reports;
	bool used;
	/* Warned already, so the warning is logged once per crossing. */
	bool warned;
	/* Registered by this service; callers cannot report or remove it. */
	bool internal;
};

/* Set at runtime because it depends on the watchdog timeout. */
static uint32_t health_interval_ms = CONFIG_KFSW_HEALTH_INTERVAL_MS;
uint8_t kfsw_health_kiss_tx_action = KFSW_HEALTH_KISS_TX_REPORT;

static K_MUTEX_DEFINE(health_lock);
static struct health_entry health_entries[KFSW_HEALTH_MAX_COMPONENTS];
static struct kfsw_health_status health_state = {
	.state = KFSW_HEALTH_STOPPED,
};

/*
 * Supervision runs in its own preemptible thread, not on the system
 * workqueue: a handler that blocks or spins there cannot stop the check that
 * diagnoses it. The thread is created on first use.
 */
BUILD_ASSERT(CONFIG_KFSW_HEALTH_SUPERVISOR_PRIORITY <= K_LOWEST_APPLICATION_THREAD_PRIO,
	     "KFSW_HEALTH_SUPERVISOR_PRIORITY must be an application priority");
BUILD_ASSERT(CONFIG_KFSW_HEALTH_SUPERVISOR_PRIORITY >= 0, "the supervisor must be preemptible");
#if CONFIG_KFSW_HEALTH_QUEUE_HEARTBEAT
BUILD_ASSERT(CONFIG_SYSTEM_WORKQUEUE_PRIORITY > CONFIG_KFSW_HEALTH_SUPERVISOR_PRIORITY,
	     "the system workqueue must run preemptibly below the health supervisor, or a "
	     "busy work item starves the supervisor that would diagnose it");
#endif

static K_THREAD_STACK_DEFINE(health_stack, CONFIG_KFSW_HEALTH_SUPERVISOR_STACK_SIZE);
static struct k_thread health_thread;
static bool health_thread_started;
static K_SEM_DEFINE(health_wake, 0, 1);
static K_SEM_DEFINE(health_ack, 0, 1);
/* One evaluation at a time; a second caller gets -EBUSY instead of waiting. */
static atomic_t health_evaluating;

enum health_phase_internal {
	PHASE_NONE = KFSW_HEALTH_PHASE_NONE,
	PHASE_STARTUP = KFSW_HEALTH_PHASE_STARTUP,
	PHASE_RUNTIME = KFSW_HEALTH_PHASE_RUNTIME,
	PHASE_FAILED = KFSW_HEALTH_PHASE_FAILED,
};

/* Startup record; protected by health_lock. */
static struct {
	uint8_t phase;
	uint8_t stage_id;
	uint8_t failure;
	char stage[KFSW_HEALTH_NAME_SIZE];
	uint32_t budget_ms;
	uint64_t stage_start_ms;
	uint64_t startup_start_ms;
	uint32_t frozen_elapsed_ms;
	uint32_t frozen_total_ms;
	bool takeover_pending;
	int takeover_result;
} startup;

#if CONFIG_KFSW_HEALTH_QUEUE_HEARTBEAT
static int queue_handle = -1;
static void queue_beat_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(queue_beat, queue_beat_handler);
#endif

#if CONFIG_KFSW_HEALTH_TIMING
static struct kfsw_health_timing timing;
static struct kfsw_health_stage_sample stage_samples[CONFIG_KFSW_HEALTH_TIMING_SAMPLES];
#endif

static void copy_name(char *destination, const char *source)
{
	(void)strncpy(destination, source, KFSW_HEALTH_NAME_SIZE - 1U);
	destination[KFSW_HEALTH_NAME_SIZE - 1U] = '\0';
}

static bool valid_name(const char *name)
{
	if ((name == NULL) || (name[0] == '\0')) {
		return false;
	}
	for (size_t index = 0U; index < KFSW_HEALTH_NAME_SIZE; index++) {
		if (name[index] == '\0') {
			return true;
		}
	}
	return false;
}

/* Caller holds health_lock. */
static struct health_entry *find_by_name(const char *name)
{
	for (uint8_t index = 0U; index < KFSW_HEALTH_MAX_COMPONENTS; index++) {
		if (health_entries[index].used &&
		    (strncmp(health_entries[index].name, name, KFSW_HEALTH_NAME_SIZE) == 0)) {
			return &health_entries[index];
		}
	}
	return NULL;
}

static int register_entry(const char *name, uint32_t deadline_ms, uint8_t *handle, bool internal)
{
	if ((name == NULL) || (handle == NULL) || (name[0] == '\0') || (deadline_ms == 0U)) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);

	if (find_by_name(name) != NULL) {
		k_mutex_unlock(&health_lock);
		return -EEXIST;
	}

	for (uint8_t index = 0U; index < KFSW_HEALTH_MAX_COMPONENTS; index++) {
		struct health_entry *entry = &health_entries[index];

		if (entry->used) {
			continue;
		}

		(void)strncpy(entry->name, name, KFSW_HEALTH_NAME_SIZE - 1U);
		entry->name[KFSW_HEALTH_NAME_SIZE - 1U] = '\0';
		entry->deadline_ms = deadline_ms;
		entry->last_report_ms = kfsw_time_monotonic_ms();
		entry->reports = 0U;
		entry->used = true;
		entry->warned = false;
		entry->internal = internal;

		health_state.count++;
		*handle = index;

		k_mutex_unlock(&health_lock);
		kfsw_log_info("Health watching %s, deadline %u ms", entry->name, deadline_ms);
		return 0;
	}

	k_mutex_unlock(&health_lock);
	return -ENOSPC;
}

int kfsw_health_register(const char *name, uint32_t deadline_ms, uint8_t *handle)
{
	return register_entry(name, deadline_ms, handle, false);
}

int kfsw_health_unregister(uint8_t handle)
{
	if (handle >= KFSW_HEALTH_MAX_COMPONENTS) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);

	if (!health_entries[handle].used) {
		k_mutex_unlock(&health_lock);
		return -EINVAL;
	}
	if (health_entries[handle].internal) {
		k_mutex_unlock(&health_lock);
		return -EPERM;
	}

	/* If this component caused the fault, clear it. */
	if (strncmp(health_state.faulted_by, health_entries[handle].name, KFSW_HEALTH_NAME_SIZE) ==
	    0) {
		health_state.faulted_by[0] = '\0';
	}

	health_entries[handle].used = false;
	health_entries[handle].name[0] = '\0';
	health_state.count--;

	k_mutex_unlock(&health_lock);
	kfsw_log_info("Health stopped watching handle %u", handle);
	return 0;
}

int kfsw_health_report(uint8_t handle)
{
	if (handle >= KFSW_HEALTH_MAX_COMPONENTS) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);

	if (!health_entries[handle].used) {
		k_mutex_unlock(&health_lock);
		return -EINVAL;
	}
	/* Only the heartbeat's own execution counts as queue progress. */
	if (health_entries[handle].internal) {
		k_mutex_unlock(&health_lock);
		return -EPERM;
	}

	health_entries[handle].last_report_ms = kfsw_time_monotonic_ms();
	if (health_entries[handle].reports < UINT32_MAX) {
		health_entries[handle].reports++;
	}

	k_mutex_unlock(&health_lock);
	return 0;
}

/* Caller holds health_lock. */
static uint32_t stage_elapsed_locked(uint64_t now)
{
	return (uint32_t)(now - startup.stage_start_ms);
}

/*
 * Latch a startup failure. Caller holds health_lock. The watchdog is starved
 * here, under the same lock as every feed decision, so no evaluation already
 * in progress can feed after it: the platform refuses feeds once starved, and
 * nothing in this service ever leaves PHASE_FAILED.
 */
static void latch_failure_locked(uint8_t failure, uint64_t now)
{
	startup.frozen_elapsed_ms = stage_elapsed_locked(now);
	startup.frozen_total_ms = (uint32_t)(now - startup.startup_start_ms);
	startup.failure = failure;
	startup.phase = PHASE_FAILED;
	health_state.state = KFSW_HEALTH_FAULTED;
	health_state.feeding = false;
	copy_name(health_state.faulted_by, startup.stage);
	if (health_state.faults < UINT32_MAX) {
		health_state.faults++;
	}
	(void)kfsw_platform_watchdog_stop_feeding();
}

/* Outside the lock: log, last words and event for a latched failure. */
static void publish_failure(const char *stage, uint8_t failure, uint32_t elapsed, uint64_t now)
{
	kfsw_log_error("Health: startup failed in %s (%u after %u ms); the watchdog is starved",
		       stage, failure, elapsed);
#if CONFIG_KFSW_LASTWORDS
	kfsw_lastwords_write(KFSW_LASTWORDS_STARVED, elapsed, (uint32_t)now, failure);
#else
	ARG_UNUSED(now);
#endif
#if CONFIG_KFSW_EVENT
	kfsw_event_emit(KFSW_EVENT_SOURCE_HEALTH, KFSW_EVENT_HEALTH_FAULT, KFSW_EVENT_CRITICAL,
			(const uint8_t *)stage, (uint8_t)strlen(stage));
#endif
}

/* Caller holds health_lock. Feed and record the outcome; never after a latch. */
static int feed_locked(void)
{
	int result;

	if (startup.phase == PHASE_FAILED) {
		health_state.feeding = false;
		return -ETIMEDOUT;
	}
	result = kfsw_platform_watchdog_feed();
	if (result == 0) {
		if (health_state.feeds < UINT32_MAX) {
			health_state.feeds++;
		}
		health_state.feeding = true;
	} else {
		/* A failed feed must not leave an earlier "feeding: yes" showing. */
		health_state.feeding = false;
	}
	return result;
}

/* Caller holds health_lock. The first overdue entry; the queue heartbeat first. */
static struct health_entry *find_overdue_locked(uint64_t now, bool queue_only, uint32_t *elapsed)
{
#if CONFIG_KFSW_HEALTH_QUEUE_HEARTBEAT
	if (queue_handle >= 0) {
		struct health_entry *entry = &health_entries[queue_handle];

		*elapsed = (uint32_t)(now - entry->last_report_ms);
		if (entry->used && (*elapsed > entry->deadline_ms)) {
			return entry;
		}
	}
#endif
	if (queue_only) {
		return NULL;
	}
	for (uint8_t index = 0U; index < KFSW_HEALTH_MAX_COMPONENTS; index++) {
		struct health_entry *entry = &health_entries[index];

		if (!entry->used || entry->internal) {
			continue;
		}
		*elapsed = (uint32_t)(now - entry->last_report_ms);
		if (*elapsed > entry->deadline_ms) {
			return entry;
		}

		/* Warn once when a component is well into its deadline. */
		if ((*elapsed > ((entry->deadline_ms * 3U) / 4U)) && !entry->warned) {
			entry->warned = true;
			kfsw_log_warning("Health: %s is %u ms into a %u ms deadline", entry->name,
					 *elapsed, entry->deadline_ms);
		} else if (*elapsed <= (entry->deadline_ms / 2U)) {
			entry->warned = false;
		}
	}
	return NULL;
}

static int evaluate_once(void)
{
	struct health_entry *overdue;
	char faulted_by[KFSW_HEALTH_NAME_SIZE];
	uint64_t now;
	uint32_t elapsed = 0U;
	bool was_ok;
	int result;

	k_mutex_lock(&health_lock, K_FOREVER);

	if (startup.phase == PHASE_NONE) {
		k_mutex_unlock(&health_lock);
		return -EINVAL;
	}
	if (startup.phase == PHASE_FAILED) {
		health_state.feeding = false;
		k_mutex_unlock(&health_lock);
		return -ETIMEDOUT;
	}

	now = kfsw_time_monotonic_ms();
	was_ok = (health_state.state == KFSW_HEALTH_OK);

	if ((startup.phase == PHASE_STARTUP) && (stage_elapsed_locked(now) > startup.budget_ms)) {
		char stage[KFSW_HEALTH_NAME_SIZE];

		latch_failure_locked(KFSW_HEALTH_STARTUP_BUDGET, now);
		memcpy(stage, startup.stage, sizeof(stage));
		elapsed = startup.frozen_elapsed_ms;
		k_mutex_unlock(&health_lock);
		publish_failure(stage, KFSW_HEALTH_STARTUP_BUDGET, elapsed, now);
		return -ETIMEDOUT;
	}

	/* During startup only the queue is watched; components get their first
	 * allowance when runtime begins. */
	overdue = find_overdue_locked(now, startup.phase == PHASE_STARTUP, &elapsed);

	if (overdue == NULL) {
		if (!was_ok) {
			kfsw_log_info("Health: every component is reporting again");
#if CONFIG_KFSW_LASTWORDS
			/* Fault cleared: withdraw our note. */
			(void)kfsw_lastwords_withdraw(KFSW_LASTWORDS_STARVED);
#endif
		}
		health_state.state = KFSW_HEALTH_OK;
		health_state.faulted_by[0] = '\0';
		/* Fed under the lock, so a latch cannot slip in between the decision
		 * and the feed. */
		result = feed_locked();
		k_mutex_unlock(&health_lock);
		if (result != 0) {
			kfsw_log_warning("Health: the watchdog feed failed: %d", result);
		}
		return result;
	}

	health_state.state = KFSW_HEALTH_FAULTED;
	health_state.feeding = false;
	copy_name(health_state.faulted_by, overdue->name);
	memcpy(faulted_by, health_state.faulted_by, sizeof(faulted_by));
	if (was_ok) {
		health_state.faults++;
	}
	k_mutex_unlock(&health_lock);

	/* Logged once per fault. */
	if (was_ok) {
		kfsw_log_error("Health: %s is overdue; the watchdog will no longer be fed",
			       faulted_by);
#if CONFIG_KFSW_LASTWORDS
		/* Write the note now; the detail is how long the component was silent. */
		kfsw_lastwords_write(KFSW_LASTWORDS_STARVED, elapsed, (uint32_t)now, 0U);
#endif
#if CONFIG_KFSW_EVENT
		kfsw_event_emit(KFSW_EVENT_SOURCE_HEALTH, KFSW_EVENT_HEALTH_FAULT,
				KFSW_EVENT_CRITICAL, (const uint8_t *)faulted_by,
				(uint8_t)strlen(faulted_by));
#endif
	}

	/* Stop feeding but don't starve, so a component that recovers before the
	 * timeout avoids the reset.
	 */
	return -ETIMEDOUT;
}

int kfsw_health_evaluate(void)
{
	int result;
#if CONFIG_KFSW_HEALTH_TIMING
	uint32_t started = k_cycle_get_32();
#endif

	if (!atomic_cas(&health_evaluating, 0, 1)) {
		return -EBUSY;
	}
	result = evaluate_once();
#if CONFIG_KFSW_HEALTH_TIMING
	uint32_t micros = (uint32_t)k_cyc_to_us_floor64(k_cycle_get_32() - started);

	k_mutex_lock(&health_lock, K_FOREVER);
	timing.evaluations++;
	timing.evaluation_max_us = MAX(timing.evaluation_max_us, micros);
	k_mutex_unlock(&health_lock);
#endif
	atomic_clear(&health_evaluating);
	return result;
}

#if CONFIG_KFSW_HEALTH_QUEUE_HEARTBEAT
/* Runs on the system workqueue: its execution is the queue's progress. */
static void queue_beat_handler(struct k_work *work)
{
	uint64_t now = kfsw_time_monotonic_ms();

	ARG_UNUSED(work);

	k_mutex_lock(&health_lock, K_FOREVER);
	if (queue_handle >= 0) {
#if CONFIG_KFSW_HEALTH_TIMING
		uint32_t gap = (uint32_t)(now - health_entries[queue_handle].last_report_ms);

		timing.queue_gap_max_ms = MAX(timing.queue_gap_max_ms, gap);
#endif
		health_entries[queue_handle].last_report_ms = now;
		if (health_entries[queue_handle].reports < UINT32_MAX) {
			health_entries[queue_handle].reports++;
		}
		(void)k_work_schedule(&queue_beat, K_MSEC(CONFIG_KFSW_HEALTH_QUEUE_PERIOD_MS));
	}
	k_mutex_unlock(&health_lock);
}

/* Caller holds health_lock. A running handler sees removal before rescheduling. */
static void queue_heartbeat_remove(void)
{
	if (queue_handle >= 0) {
		health_entries[queue_handle].used = false;
		health_entries[queue_handle].name[0] = '\0';
		health_state.count--;
		queue_handle = -1;
		(void)k_work_cancel_delayable(&queue_beat);
	}
}

static int queue_heartbeat_start(void)
{
	uint8_t handle;
	int result;

	if (queue_handle >= 0) {
		return 0;
	}
	/* Zephyr k_work_schedule() also returns zero for cancelling work. */
	if ((k_work_busy_get(&queue_beat.work) & K_WORK_CANCELING) != 0U) {
		return -EBUSY;
	}
	result = register_entry(KFSW_HEALTH_QUEUE_COMPONENT, CONFIG_KFSW_HEALTH_QUEUE_DEADLINE_MS,
				&handle, true);
	if (result != 0) {
		return result;
	}
	queue_handle = handle;
	result = k_work_schedule(&queue_beat, K_NO_WAIT);
	if (result < 0) {
		queue_heartbeat_remove();
		return result;
	}
	return 0;
}
#else
static void queue_heartbeat_remove(void)
{
}

static int queue_heartbeat_start(void)
{
	return 0;
}
#endif

static void supervisor(void *unused1, void *unused2, void *unused3)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	ARG_UNUSED(unused3);

	for (;;) {
		uint32_t interval;
		bool takeover;
#if CONFIG_KFSW_HEALTH_TIMING
		int64_t due;
#endif

		k_mutex_lock(&health_lock, K_FOREVER);
		takeover = startup.takeover_pending;
		k_mutex_unlock(&health_lock);

		if (takeover) {
			/* Released here, in a preemptible thread off the system
			 * workqueue, as the platform requires. */
			int result = kfsw_platform_watchdog_release();

			k_mutex_lock(&health_lock, K_FOREVER);
			startup.takeover_pending = false;
			startup.takeover_result = result;
			k_mutex_unlock(&health_lock);
			if (result == 0) {
				(void)kfsw_health_evaluate();
			}
			k_sem_give(&health_ack);
		} else {
			(void)kfsw_health_evaluate();
		}

		k_mutex_lock(&health_lock, K_FOREVER);
		interval = health_interval_ms;
		k_mutex_unlock(&health_lock);
#if CONFIG_KFSW_HEALTH_TIMING
		due = (int64_t)kfsw_time_monotonic_ms() + interval;
#endif
		/* Woken early for a takeover or a new interval. */
		(void)k_sem_take(&health_wake, K_MSEC(interval));
#if CONFIG_KFSW_HEALTH_TIMING
		int64_t late = (int64_t)kfsw_time_monotonic_ms() - due;

		if (late > 0) {
			k_mutex_lock(&health_lock, K_FOREVER);
			timing.evaluation_late_max_ms =
				MAX(timing.evaluation_late_max_ms, (uint32_t)late);
			k_mutex_unlock(&health_lock);
		}
#endif
	}
}

/* Caller holds health_lock. */
static void supervisor_start_locked(void)
{
	if (health_thread_started) {
		k_sem_give(&health_wake);
		return;
	}
	health_thread_started = true;
	(void)k_thread_create(&health_thread, health_stack, K_THREAD_STACK_SIZEOF(health_stack),
			      supervisor, NULL, NULL, NULL,
			      K_PRIO_PREEMPT(CONFIG_KFSW_HEALTH_SUPERVISOR_PRIORITY), 0, K_NO_WAIT);
	(void)k_thread_name_set(&health_thread, "health");
}

int kfsw_health_startup_begin(uint8_t stage_id, const char *name, uint32_t budget_ms)
{
	uint64_t now;
	int result;
	uint8_t failure = KFSW_HEALTH_STARTUP_OK;

	if (!valid_name(name) || (budget_ms == 0U)) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);
	if (startup.phase != PHASE_NONE) {
		k_mutex_unlock(&health_lock);
		return -EALREADY;
	}
	result = kfsw_health_check_interval_ms(health_interval_ms);
	if (result != 0) {
		k_mutex_unlock(&health_lock);
		return result;
	}
	now = kfsw_time_monotonic_ms();
	startup.phase = PHASE_STARTUP;
	startup.stage_id = stage_id;
	copy_name(startup.stage, name);
	startup.budget_ms = budget_ms;
	startup.stage_start_ms = now;
	startup.startup_start_ms = now;
	result = queue_heartbeat_start();
	if (result != 0) {
		latch_failure_locked(KFSW_HEALTH_STARTUP_HEARTBEAT, now);
		k_mutex_unlock(&health_lock);
		publish_failure(name, KFSW_HEALTH_STARTUP_HEARTBEAT, 0U, now);
		return result;
	}
	startup.takeover_pending = true;
	startup.takeover_result = -EINPROGRESS;
	health_state.state = KFSW_HEALTH_OK;
	k_sem_reset(&health_ack);
	supervisor_start_locked();
	k_mutex_unlock(&health_lock);

	/* Bounded: the supervisor acknowledges once it holds the watchdog. */
	if (k_sem_take(&health_ack, K_MSEC(CONFIG_KFSW_HEALTH_TAKEOVER_TIMEOUT_MS)) != 0) {
		result = -ETIMEDOUT;
	} else {
		k_mutex_lock(&health_lock, K_FOREVER);
		result = startup.takeover_result;
		k_mutex_unlock(&health_lock);
	}

	k_mutex_lock(&health_lock, K_FOREVER);
	now = kfsw_time_monotonic_ms();
	/* The supervisor's first evaluation may already have latched the first
	 * stage's budget (the budget includes the takeover wait): never report
	 * success over a latched failure. */
	if ((result == 0) && (startup.phase == PHASE_FAILED)) {
		k_mutex_unlock(&health_lock);
		return -ETIMEDOUT;
	}
#if CONFIG_KFSW_HEALTH_TIMING
	timing.takeover_ms = (uint32_t)(now - startup.startup_start_ms);
#endif
	if ((result != 0) && (startup.phase != PHASE_FAILED)) {
		/* A missing watchdog cannot guarantee a reset, so it is a failure too. */
		failure = (result == -ENODEV) ? KFSW_HEALTH_STARTUP_NO_WATCHDOG
					      : KFSW_HEALTH_STARTUP_TAKEOVER;
		/* A late acknowledgement must not hand the watchdog over after this. */
		startup.takeover_pending = false;
		latch_failure_locked(failure, now);
		queue_heartbeat_remove();
	}
	k_mutex_unlock(&health_lock);

	if (failure != KFSW_HEALTH_STARTUP_OK) {
		publish_failure(name, failure, 0U, now);
		return result;
	}
	if (result != 0) {
		return result;
	}
	kfsw_log_info("Health: startup supervised from stage %u %s (%u ms)", stage_id, name,
		      budget_ms);
	return 0;
}

#if CONFIG_KFSW_HEALTH_TIMING
/* Caller holds health_lock. Keep the stage that just completed. */
static void record_stage_locked(uint32_t duration)
{
	if (timing.samples >= ARRAY_SIZE(stage_samples)) {
		timing.overflow++;
		return;
	}
	struct kfsw_health_stage_sample *sample = &stage_samples[timing.samples++];

	sample->stage_id = startup.stage_id;
	copy_name(sample->stage, startup.stage);
	sample->budget_ms = startup.budget_ms;
	sample->duration_ms = duration;
}
#else
#define record_stage_locked(duration) ARG_UNUSED(duration)
#endif

/* Caller holds health_lock. Ends the current stage; latches if it expired. */
static int end_stage_locked(uint64_t now, bool *latched)
{
	uint32_t elapsed;

	*latched = false;
	if (startup.phase == PHASE_FAILED) {
		return -ETIMEDOUT;
	}
	if (startup.phase != PHASE_STARTUP) {
		return -EPERM;
	}
	elapsed = stage_elapsed_locked(now);
	if (elapsed > startup.budget_ms) {
		latch_failure_locked(KFSW_HEALTH_STARTUP_BUDGET, now);
		*latched = true;
		return -ETIMEDOUT;
	}
	record_stage_locked(elapsed);
	return 0;
}

int kfsw_health_startup_next(uint8_t stage_id, const char *name, uint32_t budget_ms)
{
	char stage[KFSW_HEALTH_NAME_SIZE];
	uint64_t now;
	uint32_t elapsed;
	bool latched;
	int result;

	if (!valid_name(name) || (budget_ms == 0U)) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);
	now = kfsw_time_monotonic_ms();
	if ((startup.phase == PHASE_STARTUP) && (stage_id <= startup.stage_id)) {
		/* Checked before the stage ends, so a repeat cannot renew a budget. */
		k_mutex_unlock(&health_lock);
		return -EPERM;
	}
	result = end_stage_locked(now, &latched);
	if (result == 0) {
		startup.stage_id = stage_id;
		copy_name(startup.stage, name);
		startup.budget_ms = budget_ms;
		startup.stage_start_ms = now;
	}
	memcpy(stage, startup.stage, sizeof(stage));
	elapsed = startup.frozen_elapsed_ms;
	k_mutex_unlock(&health_lock);

	if (latched) {
		publish_failure(stage, KFSW_HEALTH_STARTUP_BUDGET, elapsed, now);
	}
	return result;
}

int kfsw_health_get_startup_status(struct kfsw_health_startup_status *status)
{
	uint64_t now;

	if (status == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&health_lock, K_FOREVER);
	now = kfsw_time_monotonic_ms();
	memset(status, 0, sizeof(*status));
	status->phase = startup.phase;
	status->stage_id = startup.stage_id;
	status->failure = startup.failure;
	memcpy(status->stage, startup.stage, sizeof(status->stage));
	status->budget_ms = startup.budget_ms;
	if (startup.phase == PHASE_STARTUP) {
		status->elapsed_ms = stage_elapsed_locked(now);
		status->total_ms = (uint32_t)(now - startup.startup_start_ms);
	} else {
		status->elapsed_ms = startup.frozen_elapsed_ms;
		status->total_ms = startup.frozen_total_ms;
	}
	k_mutex_unlock(&health_lock);
	return 0;
}

const char *kfsw_health_phase_name(enum kfsw_health_phase phase)
{
	switch (phase) {
	case KFSW_HEALTH_PHASE_NONE:
		return "none";
	case KFSW_HEALTH_PHASE_STARTUP:
		return "startup";
	case KFSW_HEALTH_PHASE_RUNTIME:
		return "runtime";
	case KFSW_HEALTH_PHASE_FAILED:
		return "failed";
	default:
		return "unknown";
	}
}

#if CONFIG_KFSW_HEALTH_TIMING
int kfsw_health_get_timing(struct kfsw_health_timing *out)
{
	if (out == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&health_lock, K_FOREVER);
	*out = timing;
	k_mutex_unlock(&health_lock);
	return 0;
}

int kfsw_health_get_stage_sample(uint8_t index, struct kfsw_health_stage_sample *sample)
{
	int result = 0;

	if (sample == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&health_lock, K_FOREVER);
	if (index >= timing.samples) {
		result = -ENOENT;
	} else {
		*sample = stage_samples[index];
	}
	k_mutex_unlock(&health_lock);
	return result;
}
#endif

/* Caller holds health_lock. Runtime begins: every ordinary component counts
 * as having just reported, once; the queue heartbeat keeps its age. */
static void enter_runtime_locked(uint64_t now)
{
	for (uint8_t index = 0U; index < KFSW_HEALTH_MAX_COMPONENTS; index++) {
		if (health_entries[index].used && !health_entries[index].internal) {
			health_entries[index].last_report_ms = now;
		}
	}
	startup.frozen_total_ms = (uint32_t)(now - startup.startup_start_ms);
	startup.phase = PHASE_RUNTIME;
	health_state.state = KFSW_HEALTH_OK;
	supervisor_start_locked();
}

int kfsw_health_start(void)
{
	char stage[KFSW_HEALTH_NAME_SIZE];
	uint64_t now;
	uint32_t elapsed;
	bool latched = false;
	int result;

	k_mutex_lock(&health_lock, K_FOREVER);
	now = kfsw_time_monotonic_ms();

	if (startup.phase == PHASE_STARTUP) {
		/* The last stage ends here, against its budget like the others. */
		result = end_stage_locked(now, &latched);
		if (result == 0) {
			enter_runtime_locked(now);
			kfsw_log_info("Health: startup took %u ms; supervising %u component(s) "
				      "every %u ms",
				      startup.frozen_total_ms, health_state.count,
				      health_interval_ms);
		}
		memcpy(stage, startup.stage, sizeof(stage));
		elapsed = startup.frozen_elapsed_ms;
		k_mutex_unlock(&health_lock);
		if (latched) {
			publish_failure(stage, KFSW_HEALTH_STARTUP_BUDGET, elapsed, now);
		}
		return result;
	}
	if (startup.phase == PHASE_FAILED) {
		/* Nothing after a latched startup failure may resume feeding. */
		k_mutex_unlock(&health_lock);
		return -ETIMEDOUT;
	}
	if (startup.phase != PHASE_NONE) {
		k_mutex_unlock(&health_lock);
		return -EALREADY;
	}

	/* Started without startup stages: take the watchdog over directly. */
	result = kfsw_health_check_interval_ms(health_interval_ms);
	if (result != 0) {
		k_mutex_unlock(&health_lock);
		return result;
	}
	result = queue_heartbeat_start();
	if (result != 0) {
		k_mutex_unlock(&health_lock);
		return result;
	}
	result = kfsw_platform_watchdog_release();
	if (result != 0) {
		queue_heartbeat_remove();
		k_mutex_unlock(&health_lock);
		kfsw_log_error("Health could not take over the watchdog: %d", result);
		return result;
	}
	startup.startup_start_ms = now;
	startup.stage_start_ms = now;
	enter_runtime_locked(now);
	kfsw_log_info("Health supervising %u component(s) every %u ms", health_state.count,
		      health_interval_ms);
	k_mutex_unlock(&health_lock);
	kfsw_log_debug("Health took the watchdog over from the platform keep-alive");
	return 0;
}

int kfsw_health_get_status(struct kfsw_health_status *status)
{
	if (status == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&health_lock, K_FOREVER);
	*status = health_state;
	k_mutex_unlock(&health_lock);

	return 0;
}

int kfsw_health_get_component(uint8_t index, struct kfsw_health_component *component)
{
	uint64_t now;

	if (component == NULL) {
		return -EINVAL;
	}
	if (index >= KFSW_HEALTH_MAX_COMPONENTS) {
		return -ENOENT;
	}

	k_mutex_lock(&health_lock, K_FOREVER);

	if (!health_entries[index].used) {
		k_mutex_unlock(&health_lock);
		return -ENOENT;
	}

	now = kfsw_time_monotonic_ms();
	(void)strncpy(component->name, health_entries[index].name, KFSW_HEALTH_NAME_SIZE);
	component->name[KFSW_HEALTH_NAME_SIZE - 1U] = '\0';
	component->deadline_ms = health_entries[index].deadline_ms;
	component->since_report_ms = (uint32_t)(now - health_entries[index].last_report_ms);
	component->reports = health_entries[index].reports;
	component->overdue = component->since_report_ms > component->deadline_ms;

	k_mutex_unlock(&health_lock);
	return 0;
}

uint32_t kfsw_health_get_interval_ms(void)
{
	uint32_t interval;

	k_mutex_lock(&health_lock, K_FOREVER);
	interval = health_interval_ms;
	k_mutex_unlock(&health_lock);
	return interval;
}

int kfsw_health_check_interval_ms(uint32_t interval_ms)
{
	struct kfsw_platform_watchdog_info watchdog;
	uint32_t timeout = kfsw_platform_watchdog_configured_timeout_ms();
	uint32_t feed_interval;

	if (interval_ms == 0U) {
		return -EINVAL;
	}

	if ((kfsw_platform_watchdog_get_info(&watchdog) == 0) && (watchdog.timeout_ms != 0U)) {
		timeout = watchdog.timeout_ms;
	}
	if (timeout == 0U) {
		return 0;
	}

	feed_interval = kfsw_platform_watchdog_feed_interval_ms(timeout);
	if (interval_ms > feed_interval) {
		kfsw_log_warning("Health: a %u ms check is slower than the %u ms feed interval",
				 interval_ms, feed_interval);
		return -ERANGE;
	}
	return 0;
}

int kfsw_health_set_interval_ms(uint32_t interval_ms)
{
	int result;

	k_mutex_lock(&health_lock, K_FOREVER);
	result = kfsw_health_check_interval_ms(interval_ms);
	if (result != 0) {
		k_mutex_unlock(&health_lock);
		return result;
	}

	health_interval_ms = interval_ms;
	k_mutex_unlock(&health_lock);
	/* The supervisor picks the new interval up on its next wait. */
	k_sem_give(&health_wake);

	kfsw_log_info("Health: checking every %u ms", interval_ms);
	return 0;
}

const char *kfsw_health_state_name(enum kfsw_health_state state)
{
	switch (state) {
	case KFSW_HEALTH_OK:
		return "ok";
	case KFSW_HEALTH_FAULTED:
		return "faulted";
	case KFSW_HEALTH_STOPPED:
		return "stopped";
	default:
		return "unknown";
	}
}
