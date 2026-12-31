#include <errno.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <kfsw/platform/boot_store.h>
#include <kfsw/services/boot_budget.h>
#if CONFIG_KFSW_LASTWORDS && CONFIG_KFSW_GNDWDT
#include <kfsw/services/boot.h>
#include <kfsw/services/gndwdt.h>
#endif
#if CONFIG_KFSW_HEALTH
#include <kfsw/services/health.h>
#endif
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_BOOT
#include <kfsw/services/log.h>

BUILD_ASSERT(CONFIG_KFSW_BOOT_ATTEMPTS_MAX == 3 || CONFIG_KFSW_BOOT_ATTEMPTS_MAX == 5 ||
		     CONFIG_KFSW_BOOT_ATTEMPTS_MAX == 10,
	     "boot attempt limit must be 3, 5 or 10");

static bool recovery_pending;
static bool runtime_started;
static uint8_t attempts_left = UINT8_MAX;
static uint8_t attempts_max = UINT8_MAX;
/* Parameter writes and FWU installation share the same durable record. */
K_MUTEX_DEFINE(budget_lock);

static struct kfsw_boot_entry boot_entry = {
	.last_image = UINT8_MAX,
	.reason = UINT8_MAX,
	.entries = UINT16_MAX,
};

static int load_entry(void)
{
	if (kfsw_boot_store_open() == 0) {
		(void)kfsw_boot_store_read_entry(&boot_entry);
	}
	return 0;
}

SYS_INIT(load_entry, POST_KERNEL, 52);

void kfsw_boot_budget_get_entry(struct kfsw_boot_entry *entry)
{
	*entry = boot_entry;
}

static bool valid_max(uint8_t maximum)
{
	return maximum == 3U || maximum == 5U || maximum == 10U;
}

static int load_budget(void)
{
	int result = kfsw_boot_store_open();
	uint8_t left;
	uint8_t maximum;

	if (result != 0) {
		return result;
	}
	result = kfsw_boot_store_read(&left, &maximum);
	if ((result == 0) && (!valid_max(maximum) || (left > maximum))) {
		result = -EBADMSG;
	}
	if (result == -EBADMSG) {
		/* Refusing a damaged record would switch recovery off for the rest
		   of the mission, and the ground and FWU could not rewrite it. */
		kfsw_log_warning("Boot budget record damaged; restarting from %u",
				 CONFIG_KFSW_BOOT_ATTEMPTS_MAX);
	}
	if ((result == -ENOENT) || (result == -EBADMSG)) {
		left = CONFIG_KFSW_BOOT_ATTEMPTS_MAX;
		maximum = CONFIG_KFSW_BOOT_ATTEMPTS_MAX;
	} else if (result != 0) {
		return result;
	}
	attempts_left = left;
	attempts_max = maximum;
	return 0;
}

static int save_budget(uint8_t left, uint8_t maximum)
{
	int result = kfsw_boot_store_write(left, maximum);

	if (result == 0) {
		attempts_left = left;
		attempts_max = maximum;
	} else {
		/* A failed write can close the store. The next request must reopen
		 * it and read the durable budget before making another decision.
		 */
		attempts_left = UINT8_MAX;
		attempts_max = UINT8_MAX;
	}
	return result;
}

void kfsw_boot_budget_get(uint8_t *left, uint8_t *maximum)
{
	k_mutex_lock(&budget_lock, K_FOREVER);
	if (attempts_max == UINT8_MAX) {
		/* MCUboot owns consumption; this image only reads and refills. */
		(void)load_budget();
	}
	*left = attempts_left;
	*maximum = attempts_max;
	k_mutex_unlock(&budget_lock);
}

int kfsw_boot_budget_set_left(uint8_t left)
{
	int result;

	k_mutex_lock(&budget_lock, K_FOREVER);
	result = attempts_max == UINT8_MAX ? load_budget() : 0;
	if (result == 0 && recovery_pending && left > 0U) {
		result = -EBUSY;
	}
	if (result == 0) {
		result = left <= attempts_max ? save_budget(left, attempts_max) : -ERANGE;
	}
	k_mutex_unlock(&budget_lock);
	return result;
}

int kfsw_boot_budget_set_max(uint8_t maximum)
{
	int result;

	if (!valid_max(maximum)) {
		return -EINVAL;
	}
	k_mutex_lock(&budget_lock, K_FOREVER);
	result = attempts_max == UINT8_MAX ? load_budget() : 0;
	if (result == 0) {
		result = save_budget(MIN(attempts_left, maximum), maximum);
	}
	k_mutex_unlock(&budget_lock);
	return result;
}

int kfsw_boot_budget_refill(void)
{
	int result;

	k_mutex_lock(&budget_lock, K_FOREVER);
	result = attempts_max == UINT8_MAX ? load_budget() : 0;
	if (result == 0) {
		result = recovery_pending ? -EBUSY : save_budget(attempts_max, attempts_max);
	}
	k_mutex_unlock(&budget_lock);
	return result;
}

/* The ground watchdog ended the last run and nobody has fed it in this one. */
static bool ground_still_silent(void)
{
#if CONFIG_KFSW_LASTWORDS && CONFIG_KFSW_GNDWDT
	struct kfsw_gndwdt_status status;

	return kfsw_boot_get_lastwords()->reason == KFSW_LASTWORDS_GNDWDT &&
	       kfsw_gndwdt_get_status(&status) == 0 && status.running && status.enabled &&
	       status.contacts == 0U;
#else
	return false;
#endif
}

int kfsw_boot_budget_mark_stable(void)
{
	int result;

	if (ground_still_silent()) {
		return -EAGAIN;
	}
	k_mutex_lock(&budget_lock, K_FOREVER);
	result = attempts_max == UINT8_MAX ? load_budget() : 0;
	if (result == 0 && recovery_pending) {
		result = -EBUSY;
	}
	if (result == 0 && attempts_left < attempts_max) {
		result = save_budget(attempts_max, attempts_max);
	}
	k_mutex_unlock(&budget_lock);
	return result;
}

int kfsw_boot_budget_request_recovery(struct k_work_delayable *reboot_work, uint32_t delay_ms)
{
	int result;

	if (reboot_work == NULL || delay_ms == 0U) {
		return -EINVAL;
	}
	k_mutex_lock(&budget_lock, K_FOREVER);
	result = attempts_max == UINT8_MAX ? load_budget() : 0;
	if (result == 0 && !recovery_pending) {
		result = save_budget(0U, attempts_max);
		if (result == 0) {
			recovery_pending = true;
		}
	}
	if (result == 0) {
		result = k_work_schedule(reboot_work, K_MSEC(delay_ms));
		if (result >= 0) {
			result = 0;
		}
	}
	k_mutex_unlock(&budget_lock);
	return result;
}

#if CONFIG_KFSW_BOOT_BUDGET
#if CONFIG_KFSW_BOOT_BUDGET_STABLE_S > 0
static void stable_check(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(stable_work, stable_check);
#if CONFIG_KFSW_HEALTH
static uint32_t faults_seen;
#endif

/* Supervision that never started, is faulted now, or faulted at any time in
   the window leaves the run unproven until a whole window passes cleanly. */
static bool window_was_healthy(void)
{
#if CONFIG_KFSW_HEALTH
	struct kfsw_health_status status = {0};
	bool healthy = kfsw_health_get_status(&status) == 0 && status.state == KFSW_HEALTH_OK &&
		       status.faults == faults_seen;

	faults_seen = status.faults;
	return healthy;
#else
	return true;
#endif
}

static void stable_check(struct k_work *work)
{
	uint8_t left;
	uint8_t maximum;
	int result = -EAGAIN;

	ARG_UNUSED(work);
	if (window_was_healthy()) {
		result = kfsw_boot_budget_mark_stable();
	}
	if (result == -EBUSY) {
		return;
	}
	if (result != 0) {
		if (result != -EAGAIN) {
			kfsw_log_warning("Boot budget not refilled after a stable run: %d", result);
		}
		(void)k_work_schedule(&stable_work, K_SECONDS(CONFIG_KFSW_BOOT_BUDGET_STABLE_S));
		return;
	}
	kfsw_boot_budget_get(&left, &maximum);
	kfsw_log_info("Stable for %d s; boot budget left=%u max=%u",
		      CONFIG_KFSW_BOOT_BUDGET_STABLE_S, left, maximum);
}
#endif

#endif

int kfsw_boot_budget_runtime_start(void)
{
	int result = 0;

	k_mutex_lock(&budget_lock, K_FOREVER);
	if (runtime_started) {
		k_mutex_unlock(&budget_lock);
		return -EALREADY;
	}
#if CONFIG_KFSW_BOOT_BUDGET && CONFIG_KFSW_BOOT_BUDGET_STABLE_S > 0
#if CONFIG_KFSW_HEALTH
	struct kfsw_health_status status;

	result = kfsw_health_get_status(&status);
	if (result == 0) {
		faults_seen = status.faults;
	}
#endif
	if (result == 0) {
		result = k_work_schedule(&stable_work, K_SECONDS(CONFIG_KFSW_BOOT_BUDGET_STABLE_S));
	}
#endif
	if (result >= 0) {
		runtime_started = true;
		result = 0;
	}
	k_mutex_unlock(&budget_lock);
	return result;
}
