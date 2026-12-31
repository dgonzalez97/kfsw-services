#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <kfsw/services/resmon.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_RESMON
#include <kfsw/services/log.h>
#if CONFIG_KFSW_EVENT
#include <kfsw/services/event.h>
#endif

/* Allow low alert thresholds for native tests, which use host stacks.
 */
#define KFSW_RESMON_PERCENT_MIN 1U

/* Threads remembered at the alert level, one bit each in a sweep. */
#define ALERTED_MAX 32U

/* What one walk of the thread list found. */
struct sweep {
	/* The busiest thread, by percentage used. */
	const struct k_thread *thread;
	uint32_t used_percent;
	uint32_t unused_bytes;
	uint32_t stack_bytes;
	/* The thread with the least room left, which is rarely the same one. */
	const struct k_thread *tightest;
	uint32_t tightest_unused_bytes;
	uint32_t tightest_stack_bytes;
	uint32_t alert_percent;
	/* The busiest thread at the alert level that has not been reported. */
	const struct k_thread *crossed;
	uint32_t crossed_percent;
	uint32_t crossed_unused_bytes;
	/* Entries of alerted[] seen at the alert level again. */
	uint32_t still_alerted;
	uint16_t threads;
	uint16_t unmeasured;
	uint16_t over_alert;
};

static K_MUTEX_DEFINE(resmon_lock);
static struct kfsw_resmon_status resmon_state = {
	.alert_percent = CONFIG_KFSW_RESMON_ALERT_PERCENT,
};
/* One sweep at a time. Taken before resmon_lock; guards alerted[]. */
static K_MUTEX_DEFINE(sweep_lock);
/* Threads reported at the alert level and still there. A stack's high-water mark never
 * falls, so a plain flag would hide every thread after the first, and a count
 * could not tell which one is new.
 */
static const struct k_thread *alerted[ALERTED_MAX];

static void resmon_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(resmon_work, resmon_work_handler);

static void note_alert(struct sweep *sweep, const struct k_thread *thread, uint32_t used_percent,
		       uint32_t unused_bytes)
{
	sweep->over_alert++;
	for (size_t index = 0U; index < ALERTED_MAX; index++) {
		if (alerted[index] == thread) {
			sweep->still_alerted |= BIT(index);
			return;
		}
	}
	if ((sweep->crossed == NULL) || (used_percent > sweep->crossed_percent)) {
		sweep->crossed = thread;
		sweep->crossed_percent = used_percent;
		sweep->crossed_unused_bytes = unused_bytes;
	}
}

static void visit_thread(const struct k_thread *thread, void *user_data)
{
	struct sweep *sweep = user_data;
	size_t stack_bytes = thread->stack_info.size;
	size_t unused = 0U;
	uint32_t used_percent;

	/* A stack that cannot be read is counted as unmeasured rather than
	 * dropped, so a margin is never published for part of the system as if
	 * it were all of it. A stack too small to hold a call frame is the same
	 * case wearing a number: nothing runs in a few dozen bytes, so the
	 * figure describes whoever reported it and not the thread.
	 */
	if ((stack_bytes < (size_t)CONFIG_KFSW_RESMON_MIN_STACK_BYTES) ||
	    (k_thread_stack_space_get(thread, &unused) != 0)) {
		sweep->unmeasured++;
		return;
	}

	used_percent = (uint32_t)(((stack_bytes - MIN(unused, stack_bytes)) * 100U) / stack_bytes);

	if ((sweep->threads == 0U) || (used_percent > sweep->used_percent)) {
		sweep->used_percent = used_percent;
		sweep->unused_bytes = (uint32_t)MIN(unused, (size_t)UINT32_MAX);
		sweep->stack_bytes = (uint32_t)MIN(stack_bytes, (size_t)UINT32_MAX);
		sweep->thread = thread;
	}
	if ((sweep->threads == 0U) || (unused < sweep->tightest_unused_bytes)) {
		sweep->tightest_unused_bytes = (uint32_t)MIN(unused, (size_t)UINT32_MAX);
		sweep->tightest_stack_bytes = (uint32_t)MIN(stack_bytes, (size_t)UINT32_MAX);
		sweep->tightest = thread;
	}
	if (used_percent >= sweep->alert_percent) {
		note_alert(sweep, thread, used_percent, (uint32_t)MIN(unused, (size_t)UINT32_MAX));
	}
	sweep->threads++;
}

static void copy_thread_name(char *destination, const struct k_thread *thread)
{
	const char *name = NULL;

	if (thread != NULL) {
		name = k_thread_name_get((k_tid_t)thread);
	}
	if ((name == NULL) || (name[0] == '\0')) {
		name = "unnamed";
	}

	(void)strncpy(destination, name, KFSW_RESMON_NAME_SIZE - 1U);
	destination[KFSW_RESMON_NAME_SIZE - 1U] = '\0';
}

int kfsw_resmon_sample(void)
{
	struct sweep sweep = {0};
	size_t slot = ALERTED_MAX;
	char name[KFSW_RESMON_NAME_SIZE];
	char crossed_name[KFSW_RESMON_NAME_SIZE];
	bool crossed;

	k_mutex_lock(&sweep_lock, K_FOREVER);
	k_mutex_lock(&resmon_lock, K_FOREVER);
	sweep.alert_percent = resmon_state.alert_percent;
	k_mutex_unlock(&resmon_lock);

	k_thread_foreach_unlocked(visit_thread, &sweep);

	for (size_t index = 0U; index < ALERTED_MAX; index++) {
		if ((sweep.still_alerted & BIT(index)) == 0U) {
			alerted[index] = NULL;
			slot = MIN(slot, index);
		}
	}
	/* One event names one thread. Any other new one is still unknown here, so
	 * the next sweep reports it.
	 */
	if (slot == ALERTED_MAX) {
		/* Not remembered, so reporting it would repeat every sweep. */
		sweep.crossed = NULL;
	} else if (sweep.crossed != NULL) {
		alerted[slot] = sweep.crossed;
	}
	if (sweep.threads == 0U) {
		k_mutex_unlock(&sweep_lock);
		return -ENODATA;
	}

	copy_thread_name(name, sweep.thread);
	copy_thread_name(crossed_name, sweep.crossed);
	crossed = (sweep.crossed != NULL);

	k_mutex_lock(&resmon_lock, K_FOREVER);
	if (resmon_state.sweeps < UINT32_MAX) {
		resmon_state.sweeps++;
	}
	resmon_state.threads = sweep.threads;
	resmon_state.unmeasured = sweep.unmeasured;
	resmon_state.last_used_percent = sweep.used_percent;

	if ((resmon_state.sweeps == 1U) ||
	    (sweep.tightest_unused_bytes < resmon_state.tightest_unused_bytes)) {
		resmon_state.tightest_unused_bytes = sweep.tightest_unused_bytes;
		resmon_state.tightest_stack_bytes = sweep.tightest_stack_bytes;
		copy_thread_name(resmon_state.tightest_thread, sweep.tightest);
	}

	if (sweep.used_percent >= resmon_state.worst_used_percent) {
		resmon_state.worst_used_percent = sweep.used_percent;
		resmon_state.worst_unused_bytes = sweep.unused_bytes;
		resmon_state.worst_stack_bytes = sweep.stack_bytes;
		(void)strncpy(resmon_state.worst_thread, name, KFSW_RESMON_NAME_SIZE - 1U);
		resmon_state.worst_thread[KFSW_RESMON_NAME_SIZE - 1U] = '\0';
	}

	if (crossed && (resmon_state.alerts < UINT32_MAX)) {
		resmon_state.alerts++;
	}
	k_mutex_unlock(&resmon_lock);
	k_mutex_unlock(&sweep_lock);

	if (crossed) {
		kfsw_log_write_evidence(KFSW_LOG_MODULE, 2U, KFSW_LOG_FAULT,
					"Resource monitor: %s is at %u%% of its stack, %u bytes "
					"left; %u threads over "
					"%u%%",
					crossed_name, sweep.crossed_percent,
					sweep.crossed_unused_bytes, sweep.over_alert,
					sweep.alert_percent);
#if CONFIG_KFSW_EVENT
		{
			uint8_t payload[5];

			payload[0] = (uint8_t)MIN(sweep.crossed_percent, 100U);
			sys_put_be32(sweep.crossed_unused_bytes, &payload[1]);
			kfsw_event_emit(KFSW_EVENT_SOURCE_RESMON, KFSW_EVENT_RESMON_LOW_STACK,
					KFSW_EVENT_WARNING, payload, sizeof(payload));
		}
#endif
	}

	return (int)sweep.threads;
}

static void resmon_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)kfsw_resmon_sample();

	k_mutex_lock(&resmon_lock, K_FOREVER);
	if (resmon_state.running) {
		(void)k_work_reschedule(&resmon_work, K_MSEC(CONFIG_KFSW_RESMON_PERIOD_MS));
	}
	k_mutex_unlock(&resmon_lock);
}

int kfsw_resmon_start(void)
{
	k_mutex_lock(&resmon_lock, K_FOREVER);
	if (resmon_state.running) {
		k_mutex_unlock(&resmon_lock);
		return -EALREADY;
	}
	resmon_state.running = true;
	k_mutex_unlock(&resmon_lock);

	/* Sweep once now, so the numbers are readable without waiting a period. */
	(void)kfsw_resmon_sample();
	(void)k_work_reschedule(&resmon_work, K_MSEC(CONFIG_KFSW_RESMON_PERIOD_MS));
	kfsw_log_info("Resource monitor started, every %u ms, alert at %u%%",
		      CONFIG_KFSW_RESMON_PERIOD_MS, resmon_state.alert_percent);
	return 0;
}

int kfsw_resmon_stop(void)
{
	k_mutex_lock(&resmon_lock, K_FOREVER);
	if (!resmon_state.running) {
		k_mutex_unlock(&resmon_lock);
		return -EALREADY;
	}
	resmon_state.running = false;
	k_mutex_unlock(&resmon_lock);

	(void)k_work_cancel_delayable(&resmon_work);
	return 0;
}

int kfsw_resmon_get_status(struct kfsw_resmon_status *status)
{
	if (status == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&resmon_lock, K_FOREVER);
	*status = resmon_state;
	k_mutex_unlock(&resmon_lock);
	return 0;
}

int kfsw_resmon_set_alert_percent(uint32_t percent)
{
	if ((percent < KFSW_RESMON_PERCENT_MIN) || (percent > 100U)) {
		return -ERANGE;
	}

	k_mutex_lock(&sweep_lock, K_FOREVER);
	k_mutex_lock(&resmon_lock, K_FOREVER);
	resmon_state.alert_percent = percent;
	k_mutex_unlock(&resmon_lock);
	/* A new threshold decides its own crossing on the next sweep. */
	memset(alerted, 0, sizeof(alerted));
	k_mutex_unlock(&sweep_lock);
	return 0;
}
