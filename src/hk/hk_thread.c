#include <errno.h>
#include <zephyr/kernel.h>
#include <kfsw/platform/time.h>
#include <kfsw/services/hk.h>
#include <kfsw/services/parameter.h>
#include "hk_internal.h"

#define HK_RESTORE_RETRY_MS 60000

static K_MUTEX_DEFINE(start_lock);
static K_SEM_DEFINE(schedule_wake, 0, 1);
static bool running;

void kfsw_hk_wake(void)
{
	k_sem_give(&schedule_wake);
}

#if CONFIG_KFSW_HK_PERSISTENCE && CONFIG_KFSW_PARAM_CSP
static bool ignore_parameter(const struct kfsw_param_info *info, void *context)
{
	ARG_UNUSED(info);
	ARG_UNUSED(context);
	return false;
}

/*
 * Prime the first scheduled table with the longer descriptor budget. A
 * collection shares a shorter deadline across all of its nodes and tables.
 */
static void read_remote_list(void)
{
	struct kfsw_hk_entry source = {.node = KFSW_HK_NODE_LOCAL};

	kfsw_hk_lock();
	for (uint8_t index = 0; index < CONFIG_KFSW_HK_REPORTS; index++) {
		const struct kfsw_hk_report *report = kfsw_hk_report_at(index);

		for (uint8_t entry = 0;
		     report->defined && report->period_ms != 0U && entry < report->entry_count &&
		     source.node == KFSW_HK_NODE_LOCAL;
		     entry++) {
			source = report->entries[entry];
		}
	}
	kfsw_hk_unlock();
	if (source.node != KFSW_HK_NODE_LOCAL) {
		(void)kfsw_param_remote_visit_table_until(
			source.node, (uint8_t)(source.param_id >> 8), ignore_parameter, NULL,
			kfsw_hk_definition_deadline());
	}
}
#endif

static void hk_collector(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
#if CONFIG_KFSW_HK_PERSISTENCE && CONFIG_KFSW_PARAM_CSP
	int64_t next_restore = 0;

	read_remote_list();
#endif
	for (;;) {
#if CONFIG_KFSW_HK_PERSISTENCE && CONFIG_KFSW_PARAM_CSP
		if (kfsw_hk_restore_pending() &&
		    (int64_t)kfsw_time_monotonic_ms() >= next_restore) {
			kfsw_hk_persist_resolve();
			next_restore = (int64_t)kfsw_time_monotonic_ms() + HK_RESTORE_RETRY_MS;
		}
#endif
		for (uint8_t index = 0; index < CONFIG_KFSW_HK_REPORTS; index++) {
			struct kfsw_hk_due due;

			if (!kfsw_hk_enabled() || !kfsw_hk_clock_valid()) {
				break;
			}
			if (kfsw_hk_schedule_take(index, (int64_t)kfsw_time_monotonic_ms(), &due)) {
				(void)kfsw_hk_collect(index);
				kfsw_hk_schedule_finish(index, &due,
							(int64_t)kfsw_time_monotonic_ms());
			}
#if CONFIG_KFSW_HK_BEACON
			if (kfsw_hk_enabled() && kfsw_hk_clock_valid()) {
				kfsw_hk_beacon_tick(index, (int64_t)kfsw_time_monotonic_ms());
			}
#endif
		}
		/* Clock changes have no wake hook yet. Poll at most every 200 ms. */
		int64_t wait = (kfsw_hk_enabled() && kfsw_hk_clock_valid())
				       ? kfsw_hk_schedule_wait((int64_t)kfsw_time_monotonic_ms())
				       : 200;

		(void)k_sem_take(&schedule_wake, K_MSEC(wait));
	}
}

BUILD_ASSERT(IN_RANGE(CONFIG_KFSW_HK_PRIORITY, K_HIGHEST_APPLICATION_THREAD_PRIO,
		      K_LOWEST_APPLICATION_THREAD_PRIO),
	     "KFSW_HK_PRIORITY must be an application priority");
K_THREAD_DEFINE(kfsw_hk_thread, CONFIG_KFSW_HK_STACK_SIZE, hk_collector, NULL, NULL, NULL,
		CONFIG_KFSW_HK_PRIORITY, 0, SYS_FOREVER_MS);

int kfsw_hk_start(void)
{
	if (!kfsw_hk_is_ready()) {
		return -EACCES;
	}
	k_mutex_lock(&start_lock, K_FOREVER);
	if (!running) {
		running = true;
		k_thread_start(kfsw_hk_thread);
	}
	k_mutex_unlock(&start_lock);
	return 0;
}
