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
	uint16_t threads;
	uint16_t unmeasured;
	uint16_t over_alert;
};

static K_MUTEX_DEFINE(resmon_lock);
static struct kfsw_resmon_status resmon_state = {
	.alert_percent = CONFIG_KFSW_RESMON_ALERT_PERCENT,
};
/* Threads at the alert level in the last sweep. A stack's high-water mark never
 * falls, so a plain flag would hide every thread after the first.
 */
static uint16_t threads_over_alert;

static void resmon_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(resmon_work, resmon_work_handler);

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
		sweep->over_alert++;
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
	char name[KFSW_RESMON_NAME_SIZE];
	bool crossed = false;

	k_mutex_lock(&resmon_lock, K_FOREVER);
	sweep.alert_percent = resmon_state.alert_percent;
	k_mutex_unlock(&resmon_lock);

	k_thread_foreach_unlocked(visit_thread, &sweep);

	if (sweep.threads == 0U) {
		return -ENODATA;
	}

	copy_thread_name(name, sweep.thread);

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

	/* A threshold changed during the sweep is judged by the next one. */
	if (sweep.alert_percent == resmon_state.alert_percent) {
		crossed = sweep.over_alert > threads_over_alert;
		threads_over_alert = sweep.over_alert;
		if (crossed && (resmon_state.alerts < UINT32_MAX)) {
			resmon_state.alerts++;
		}
	}
	k_mutex_unlock(&resmon_lock);

	if (crossed) {
		kfsw_log_write_evidence(KFSW_LOG_MODULE, 2U, KFSW_LOG_FAULT,
					"Resource monitor: %s is at %u%% of its stack, %u bytes "
					"left; %u threads over "
					"%u%%",
					name, sweep.used_percent, sweep.unused_bytes,
					sweep.over_alert, sweep.alert_percent);
#if CONFIG_KFSW_EVENT
		{
			uint8_t payload[5];

			payload[0] = (uint8_t)MIN(sweep.used_percent, 100U);
			sys_put_be32(sweep.unused_bytes, &payload[1]);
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

	k_mutex_lock(&resmon_lock, K_FOREVER);
	resmon_state.alert_percent = percent;
	/* A new threshold decides its own crossing on the next sweep. */
	threads_over_alert = 0U;
	k_mutex_unlock(&resmon_lock);
	return 0;
}
