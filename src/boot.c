#include <errno.h>
#include <stdint.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/init.h>

#include <kfsw/platform/hardware.h>
#include <kfsw/platform/reset.h>
#include <kfsw/platform/time.h>
#include <kfsw/services/boot.h>
#if CONFIG_KFSW_BOOT_STORE
#include <kfsw/services/boot_budget.h>
#endif
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_BOOT
#include <kfsw/services/log.h>
#if CONFIG_KFSW_EVENT
#include <kfsw/services/event.h>
#endif

/* Read once at boot: reading the reset cause clears it. */
static uint32_t boot_reset_cause;
#if CONFIG_KFSW_LASTWORDS
static struct kfsw_lastwords boot_lastwords;
#endif
static int boot_reset_rc = -EAGAIN;
/* Read once and shared by the boot marker, the shell and the board table. */
static char boot_hardware_id[KFSW_HARDWARE_ID_TEXT_SIZE];

static int capture_reset(void)
{
#if CONFIG_KFSW_LASTWORDS
	(void)kfsw_lastwords_take(&boot_lastwords);
#endif
#if CONFIG_HWINFO
	boot_reset_rc = kfsw_platform_get_reset_cause(&boot_reset_cause);
#else
	boot_reset_rc = -ENOTSUP;
#endif
	return 0;
}

SYS_INIT(capture_reset, POST_KERNEL, 51);

const char *kfsw_boot_get_hardware_id(void)
{
	return boot_hardware_id;
}

uint32_t kfsw_boot_get_reset_cause(void)
{
	return boot_reset_cause;
}

const char *kfsw_boot_get_image_version(void)
{
	return KFSW_IMAGE_VERSION;
}

const char *kfsw_boot_get_revisions(void)
{
	return KFSW_BUILD_REVISIONS;
}

void kfsw_boot_service_start(void)
{
	uint32_t reset_cause = boot_reset_cause;
	int reset_rc = boot_reset_rc;

	if (kfsw_platform_get_hardware_id(boot_hardware_id, sizeof(boot_hardware_id)) != 0) {
		boot_hardware_id[0] = '\0';
	}

	if (reset_rc != 0) {
		kfsw_log_warning("Reset cause unavailable: %d", reset_rc);
	}

	/* CI and HIL tests parse these markers. The raw mask is kept because several
	 * causes can be latched at once.
	 */
	kfsw_log_write_evidence(KFSW_LOG_MODULE_BOOT, 1U, KFSW_LOG_RESET,
				"@BOOT sw=%s board=%s image=%s unit=%s reset=0x%08x reset_rc=%d "
				"reset_cause=%s",
				KFSW_IMAGE_VERSION, CONFIG_BOARD_TARGET,
				IS_ENABLED(CONFIG_KFSW_GOLDEN_IMAGE) ? "golden" : "application",
				(boot_hardware_id[0] != '\0') ? boot_hardware_id : "unknown",
				(unsigned int)reset_cause, reset_rc,
				kfsw_platform_reset_cause_name(reset_cause));

#if CONFIG_KFSW_BOOT_STORE
	uint8_t left, maximum;
	struct kfsw_boot_entry entry;

	kfsw_boot_budget_get(&left, &maximum);
	kfsw_boot_budget_get_entry(&entry);
	kfsw_log_info("Boot budget: left=%u max=%u reason=%u entries=%u", left, maximum,
		      entry.reason, entry.entries);
#endif

	if (kfsw_platform_reset_cause_is_watchdog(reset_cause)) {
		kfsw_log_warning("Previous run was ended by the watchdog");
	}

	kfsw_log_info("Boot checks complete at %llu us",
		      (unsigned long long)kfsw_time_monotonic_us());

#if CONFIG_KFSW_EVENT
	/* Record the reset cause as an event too. */
	{
		uint8_t payload[5];

		sys_put_be32(reset_cause, &payload[0]);
		payload[4] = (reset_rc == 0) ? 0U : 1U;
		/* A watchdog reset is logged as a warning. */
		kfsw_event_emit(
			KFSW_EVENT_SOURCE_BOOT, KFSW_EVENT_BOOT_READY,
			((reset_rc != 0) || kfsw_platform_reset_cause_is_watchdog(reset_cause))
				? KFSW_EVENT_WARNING
				: KFSW_EVENT_INFO,
			payload, sizeof(payload));
	}
#endif

#if CONFIG_KFSW_LASTWORDS
	if (boot_lastwords.reason != KFSW_LASTWORDS_NONE) {
		kfsw_log_write_evidence(KFSW_LOG_MODULE_BOOT, 2U, KFSW_LOG_LASTWORDS,
					"Previous run said: %s (detail %u) after %u ms",
					kfsw_lastwords_reason_name(boot_lastwords.reason),
					boot_lastwords.detail, boot_lastwords.uptime_ms);
#if CONFIG_KFSW_EVENT
		{
			uint8_t payload[13];

			payload[0] = (uint8_t)boot_lastwords.reason;
			sys_put_be32(boot_lastwords.detail, &payload[1]);
			sys_put_be32(boot_lastwords.uptime_ms, &payload[5]);
			sys_put_be32(boot_lastwords.boot_count, &payload[9]);
			/* A note from the previous run is logged as a warning. */
			kfsw_event_emit(KFSW_EVENT_SOURCE_BOOT, KFSW_EVENT_BOOT_LASTWORDS,
					KFSW_EVENT_WARNING, payload, sizeof(payload));
		}
#endif
	}
#endif

	kfsw_log_marker("@SOURCE %s", KFSW_SOURCE_REVISION);
	kfsw_log_marker("@READY uptime_ms=%lld", (long long)kfsw_time_monotonic_ms());
}

#if CONFIG_KFSW_LASTWORDS
const struct kfsw_lastwords *kfsw_boot_get_lastwords(void)
{
	return &boot_lastwords;
}
#endif
