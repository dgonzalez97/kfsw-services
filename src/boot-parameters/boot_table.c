#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <kfsw/services/boot.h>
#if CONFIG_KFSW_BOOT_STORE
#include <kfsw/services/boot_budget.h>
#endif
#include <kfsw/services/parameter.h>

#if CONFIG_BOOTLOADER_MCUBOOT && CONFIG_MCUBOOT_IMG_MANAGER
#include <zephyr/dfu/mcuboot.h>
#endif

#define KFSW_BOOT_IMAGE_SIZE 40U
/* Seven repositories, each a label, eight hex digits and a dirty mark. */
#define KFSW_BOOT_REVISIONS_SIZE KFSW_PARAM_STRING_MAX

BUILD_ASSERT(sizeof(KFSW_BUILD_REVISIONS) <= KFSW_BOOT_REVISIONS_SIZE,
	     "the revisions of every repository must fit the parameter");

static char boot_image[KFSW_BOOT_IMAGE_SIZE];
static char boot_revisions[KFSW_BOOT_REVISIONS_SIZE];
#if CONFIG_KFSW_LASTWORDS
/* Retained reset note. All zero means no valid note was found. */
static uint8_t boot_last_reason;
static uint32_t boot_last_detail;
static uint32_t boot_last_uptime_ms;

static void sample_last_reason(void *value)
{
	*(uint8_t *)value = (uint8_t)kfsw_boot_get_lastwords()->reason;
}

static void sample_last_detail(void *value)
{
	*(uint32_t *)value = kfsw_boot_get_lastwords()->detail;
}

static void sample_last_uptime_ms(void *value)
{
	*(uint32_t *)value = kfsw_boot_get_lastwords()->uptime_ms;
}
#endif
static uint32_t boot_count;
static uint32_t boot_reset_cause;
static uint8_t boot_confirmed;
#if CONFIG_KFSW_BOOT_STORE
static uint8_t boot_attempts_left;
static uint8_t boot_attempts_max;
static uint8_t boot_golden_reason;
static uint16_t boot_golden_entries;

static void sample_golden_reason(void *value)
{
	struct kfsw_boot_entry entry;

	kfsw_boot_budget_get_entry(&entry);
	*(uint8_t *)value = entry.reason;
}

static void sample_golden_entries(void *value)
{
	struct kfsw_boot_entry entry;

	kfsw_boot_budget_get_entry(&entry);
	*(uint16_t *)value = entry.entries;
}

static void sample_left(void *value)
{
	uint8_t maximum;

	kfsw_boot_budget_get(value, &maximum);
}

static void sample_max(void *value)
{
	uint8_t left;

	kfsw_boot_budget_get(&left, value);
}

static int apply_left(const union kfsw_param_scalar *value)
{
	return kfsw_boot_budget_set_left(value->u8);
}

static int apply_max(const union kfsw_param_scalar *value)
{
	return kfsw_boot_budget_set_max(value->u8);
}
#endif

static void copy_text(void *value, const char *source, size_t capacity)
{
	size_t length = 0U;
	char *text = value;

	while ((length + 1U < capacity) && (source[length] != '\0')) {
		text[length] = source[length];
		length++;
	}
	text[length] = '\0';
}

static void sample_image(void *value)
{
	copy_text(value, kfsw_boot_get_image_version(), KFSW_BOOT_IMAGE_SIZE);
}

static void sample_revisions(void *value)
{
	copy_text(value, kfsw_boot_get_revisions(), KFSW_BOOT_REVISIONS_SIZE);
}

static void sample_reset_cause(void *value)
{
	/* From the boot service; reading the platform register again would clear it. */
	*(uint32_t *)value = kfsw_boot_get_reset_cause();
}

static void sample_confirmed(void *value)
{
#if CONFIG_BOOTLOADER_MCUBOOT && CONFIG_MCUBOOT_IMG_MANAGER && !CONFIG_KFSW_GOLDEN_IMAGE
	*(uint8_t *)value = boot_is_img_confirmed() ? 1U : 0U;
#else
	*(uint8_t *)value = 0U;
#endif
}

/*
 * Writing 1 confirms the running image; writing 0 does nothing. 0 is accepted
 * because it is the default, and the sample callback reads it back as 0.
 */
static int validate_confirmed(const union kfsw_param_scalar *value)
{
	if (value->u8 > 1U) {
		return -EINVAL;
	}
#if CONFIG_BOOTLOADER_MCUBOOT && CONFIG_MCUBOOT_IMG_MANAGER && !CONFIG_KFSW_GOLDEN_IMAGE
	return 0;
#else
	/* Golden must not confirm slot0; a non-MCUboot build has nothing to confirm. */
	return (value->u8 == 0U) ? 0 : -ENOTSUP;
#endif
}

/* Fallible, so a confirmation the bootloader refused fails the write. */
static int apply_confirmed(const union kfsw_param_scalar *value)
{
#if CONFIG_BOOTLOADER_MCUBOOT && CONFIG_MCUBOOT_IMG_MANAGER
	return (value->u8 == 1U) ? kfsw_boot_confirm_image() : 0;
#else
	ARG_UNUSED(value);
	return 0;
#endif
}

static uint32_t boot_attempts;
static uint8_t boot_revert_reason;
static uint8_t boot_trial_valid;
static uint8_t boot_trial_quarantined;

static void sample_attempts(void *value)
{
	struct kfsw_boot_diagnostics diagnostic;

	kfsw_boot_get_diagnostics(&diagnostic);
	*(uint32_t *)value = diagnostic.attempts;
}

static void sample_revert_reason(void *value)
{
	struct kfsw_boot_diagnostics diagnostic;

	kfsw_boot_get_diagnostics(&diagnostic);
	*(uint8_t *)value = diagnostic.revert_reason;
}

static void sample_trial_valid(void *value)
{
	struct kfsw_boot_diagnostics diagnostic;

	kfsw_boot_get_diagnostics(&diagnostic);
	*(uint8_t *)value = diagnostic.valid ? 1U : 0U;
}

static void sample_trial_quarantined(void *value)
{
	struct kfsw_boot_diagnostics diagnostic;

	kfsw_boot_get_diagnostics(&diagnostic);
	*(uint8_t *)value = diagnostic.quarantined;
}

static const struct kfsw_param_definition boot_param_definitions[] = {
#if CONFIG_KFSW_BOOT_STORE
	/* Offset 0x3e is retired (B007 installation guard); never reuse it. */
	{
		.offset = 0x3fU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_golden_reason",
		.description = "PROVISIONAL: 0 primary, 1 budget, 2 invalid, 255 unavailable",
		.value = &boot_golden_reason,
		.sample = sample_golden_reason,
	},
	{
		.offset = 0xb0U,
		.type = KFSW_PARAM_U16,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_golden_entries",
		.description = "PROVISIONAL: Golden entries; 65535 saturated or unavailable",
		.value = &boot_golden_entries,
		.sample = sample_golden_entries,
	},
	{
		.offset = 0x2bU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_PERSISTENT | KFSW_PARAM_FLAG_OWNER_STORE |
			 KFSW_PARAM_FLAG_ACTIVATION,
		.name = "boot_attempts_left",
		.description = "Attempts remaining; ground writes persist in early flash",
		.value = &boot_attempts_left,
		.default_value = {.u8 = CONFIG_KFSW_BOOT_ATTEMPTS_MAX},
		.apply = apply_left,
		.sample = sample_left,
	},
	{
		.offset = 0x3cU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_PERSISTENT | KFSW_PARAM_FLAG_OWNER_STORE |
			 KFSW_PARAM_FLAG_ACTIVATION,
		.name = "boot_attempts_max",
		.description = "Boot attempt limit: 3, 5 or 10; raising never refills",
		.value = &boot_attempts_max,
		.default_value = {.u8 = CONFIG_KFSW_BOOT_ATTEMPTS_MAX},
		.apply = apply_max,
		.sample = sample_max,
	},
#endif
	{
		.offset = 0x2cU,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_attempts",
		.description = "Persisted unconfirmed boots of this image; UINT32_MAX invalid",
		.value = &boot_attempts,
		.sample = sample_attempts,
	},
	{
		.offset = 0x29U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_revert_reason",
		.description = "0 none, 1 missed confirmation, 2 replaced unknown, 255 invalid",
		.value = &boot_revert_reason,
		.sample = sample_revert_reason,
	},
	{
		.offset = 0x2aU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_trial_valid",
		.description = "Trial diagnostics were recovered and saved successfully",
		.value = &boot_trial_valid,
		.sample = sample_trial_valid,
	},
	{
		.offset = 0x3dU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_trial_quarantined",
		.description = "Rejected trial records moved to boot-trial.bad since startup",
		.value = &boot_trial_quarantined,
		.sample = sample_trial_quarantined,
	},
	{
		.offset = 0x00U,
		.type = KFSW_PARAM_STRING,
		.capacity = KFSW_BOOT_IMAGE_SIZE,
		.flags = KFSW_PARAM_FLAG_READ_ONLY | KFSW_PARAM_FLAG_SYSTEM_INFO,
		.name = "boot_image",
		.description = "Version of the running image, from the build",
		.value = boot_image,
		.sample = sample_image,
	},
	{
		.offset = 0x40U,
		.type = KFSW_PARAM_STRING,
		.capacity = KFSW_BOOT_REVISIONS_SIZE,
		.flags = KFSW_PARAM_FLAG_READ_ONLY | KFSW_PARAM_FLAG_SYSTEM_INFO,
		.name = "boot_revisions",
		.description = "Short revision of each repository compiled into this image",
		.value = boot_revisions,
		.sample = sample_revisions,
	},
	{
		.offset = 0x20U,
		.type = KFSW_PARAM_U32,
		/* Read-only and persistent: saved in the snapshot but not writable. */
		.flags = KFSW_PARAM_FLAG_READ_ONLY | KFSW_PARAM_FLAG_PERSISTENT,
		.name = "boot_count",
		.description = "Restarts recorded across the life of the node",
		.value = &boot_count,
		.default_value = {.u32 = 0U},
	},
	{
		.offset = 0x24U,
		.type = KFSW_PARAM_X32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "boot_reset_cause",
		.description = "Cause latched at boot, before the flags were cleared",
		.value = &boot_reset_cause,
		.sample = sample_reset_cause,
	},
#if CONFIG_KFSW_LASTWORDS
	{
		.offset = 0x30U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "last_reason",
		.description = "1 commanded, 2 brownout, 3 fatal, 4 starved, 5 unknown, 6 gndwdt",
		.value = &boot_last_reason,
		.sample = sample_last_reason,
	},
	{
		.offset = 0x34U,
		.type = KFSW_PARAM_X32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "last_detail",
		.description = "Meaningful with the reason: the faulting address for a fatal",
		.value = &boot_last_detail,
		.sample = sample_last_detail,
	},
	{
		.offset = 0x38U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "last_uptime_ms",
		.unit = "ms",
		.description = "How long the previous run had been up when it went away",
		.value = &boot_last_uptime_ms,
		.sample = sample_last_uptime_ms,
	},
#endif
	{
		.offset = 0x28U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_LIVE |
			 KFSW_PARAM_FLAG_ACTIVATION,
		.name = "boot_confirmed",
		.description = "Mark the running image good; can only be set, never cleared",
		.value = &boot_confirmed,
		.default_value = {.u8 = 0U},
		.validate = validate_confirmed,
		.apply = apply_confirmed,
		.sample = sample_confirmed,
	},
};

KFSW_PARAM_TABLE_FITS_THE_LINK(boot_param_definitions);

const struct kfsw_param_definition_set kfsw_boot_param_definitions = {
	.table = KFSW_BOOT_PARAM_TABLE_ID,
	.name = KFSW_BOOT_PARAM_TABLE_NAME,
	.description = "Running image, revisions, restarts",
	.definitions = boot_param_definitions,
	.count = ARRAY_SIZE(boot_param_definitions),
};

void kfsw_boot_count_restart(void)
{
	if (boot_count < UINT32_MAX) {
		boot_count++;
	}
}

uint32_t kfsw_boot_get_count(void)
{
	return boot_count;
}
