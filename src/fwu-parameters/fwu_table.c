#include <stdint.h>

#include <zephyr/sys/util.h>

#include <kfsw/services/fwu.h>
#include <kfsw/services/parameter.h>
#if CONFIG_KFSW_FWU_LITE_CSP
#include <errno.h>

#include <kfsw/services/fwu_lite.h>
#endif

/* Read-only, so an unverified image can't be marked ready from the ground. */
static uint32_t fwu_total_size;
static uint32_t fwu_received;
static uint32_t fwu_expected_crc32;
static uint32_t fwu_actual_crc32;
static uint32_t fwu_started;
static uint32_t fwu_completed;
static uint32_t fwu_failed;
static uint32_t fwu_budget_refill_failed;
static uint8_t fwu_state;
static uint8_t fwu_swap_scheduled;
static uint8_t fwu_target_bound;

static void sample_status(void)
{
	struct kfsw_fwu_status status;

	/* The caller holds the parameter lock, which every other parameter user
	 * needs. During an erase or an image check the last values stand.
	 */
	if (kfsw_fwu_try_get_status(&status) != 0) {
		return;
	}
	fwu_total_size = status.total_size;
	fwu_received = status.received;
	fwu_expected_crc32 = status.expected_crc32;
	fwu_actual_crc32 = status.actual_crc32;
	fwu_started = status.started;
	fwu_completed = status.completed;
	fwu_failed = status.failed;
	fwu_budget_refill_failed = status.budget_refill_failed;
	fwu_state = status.state;
	fwu_swap_scheduled = status.swap_scheduled ? 1U : 0U;
	fwu_target_bound = status.target_bound ? 1U : 0U;
}

#define FWU_SAMPLE(field, type)                                                                    \
	static void sample_##field(void *value)                                                    \
	{                                                                                          \
		sample_status();                                                                   \
		*(type *)value = fwu_##field;                                                      \
	}

FWU_SAMPLE(total_size, uint32_t)
FWU_SAMPLE(received, uint32_t)
FWU_SAMPLE(expected_crc32, uint32_t)
FWU_SAMPLE(actual_crc32, uint32_t)
FWU_SAMPLE(started, uint32_t)
FWU_SAMPLE(completed, uint32_t)
FWU_SAMPLE(failed, uint32_t)
FWU_SAMPLE(budget_refill_failed, uint32_t)
FWU_SAMPLE(state, uint8_t)
FWU_SAMPLE(swap_scheduled, uint8_t)
FWU_SAMPLE(target_bound, uint8_t)

#if CONFIG_KFSW_FWU_LITE_CSP
static uint32_t fwu_lite_timeout_ms = CONFIG_KFSW_FWU_LITE_TIMEOUT_MS;
static uint8_t fwu_lite_retries = CONFIG_KFSW_FWU_LITE_BLOCK_RETRIES;
static uint16_t fwu_lite_block_size = CONFIG_KFSW_FWU_LITE_BLOCK_SIZE;

static void sample_lite_timeout(void *value)
{
	*(uint32_t *)value = kfsw_fwu_lite_get_timeout_ms();
}

static void sample_lite_retries(void *value)
{
	*(uint8_t *)value = kfsw_fwu_lite_get_retries();
}

static int validate_lite_timeout(const union kfsw_param_scalar *value)
{
	return kfsw_fwu_lite_check_timeout_ms(value->u32);
}

static void apply_lite_timeout(const union kfsw_param_scalar *value)
{
	(void)kfsw_fwu_lite_set_timeout_ms(value->u32);
}

static int validate_lite_retries(const union kfsw_param_scalar *value)
{
	return (value->u8 == 0U) ? -EINVAL : 0;
}

static void apply_lite_retries(const union kfsw_param_scalar *value)
{
	(void)kfsw_fwu_lite_set_retries(value->u8);
}
#endif

#if CONFIG_KFSW_GOLDEN_UPDATE
static struct kfsw_golden_update_status golden;
#define GOLDEN_SAMPLE(field, type)                                                                 \
	static void sample_golden_##field(void *value)                                             \
	{                                                                                          \
		kfsw_golden_update_get_status(&golden);                                            \
		*(type *)value = golden.field;                                                     \
	}
GOLDEN_SAMPLE(attempts, uint32_t)
GOLDEN_SAMPLE(completed, uint32_t)
GOLDEN_SAMPLE(failed, uint32_t)
GOLDEN_SAMPLE(result, int32_t)
GOLDEN_SAMPLE(state, uint8_t)
#endif

static const struct kfsw_param_definition fwu_param_definitions[] = {
	{
		.offset = 0x00U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_total_size",
		.unit = "B",
		.description = "Image size the sender declared",
		.value = &fwu_total_size,
		.sample = sample_total_size,
	},
	{
		.offset = 0x04U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_received",
		.unit = "B",
		.description = "Bytes accepted so far",
		.value = &fwu_received,
		.sample = sample_received,
	},
	{
		.offset = 0x08U,
		.type = KFSW_PARAM_X32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_expected_crc",
		.description = "CRC32 the sender declared; IEEE, not the CSP variant",
		.value = &fwu_expected_crc32,
		.sample = sample_expected_crc32,
	},
	{
		.offset = 0x0cU,
		.type = KFSW_PARAM_X32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_actual_crc",
		.description = "CRC32 accumulated over what was accepted",
		.value = &fwu_actual_crc32,
		.sample = sample_actual_crc32,
	},
	{
		.offset = 0x10U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_started",
		.description = "Transfers begun since boot",
		.value = &fwu_started,
		.sample = sample_started,
	},
	{
		.offset = 0x14U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_completed",
		.description = "Transfers that reached ready since boot",
		.value = &fwu_completed,
		.sample = sample_completed,
	},
	{
		.offset = 0x18U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_failed",
		.description = "Transfers that failed or were aborted since boot",
		.value = &fwu_failed,
		.sample = sample_failed,
	},
	{
		.offset = 0x1cU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_state",
		.description = "idle, receiving, ready or failed",
		.value = &fwu_state,
		.sample = sample_state,
	},
	{
		.offset = 0x1dU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_swap_scheduled",
		.description = "Whether the bootloader accepted the image",
		.value = &fwu_swap_scheduled,
		.sample = sample_swap_scheduled,
	},
	{
		.offset = 0x1eU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_target_bound",
		.description = "Whether a target partition was bound at build time",
		.value = &fwu_target_bound,
		.sample = sample_target_bound,
	},
#if CONFIG_KFSW_FWU_LITE_CSP
	{
		.offset = 0x20U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION,
		.name = "fwu_lite_timeout_ms",
		.unit = "ms",
		.description = "Reply timeout for the next block",
		.value = &fwu_lite_timeout_ms,
		.default_value = {.u32 = CONFIG_KFSW_FWU_LITE_TIMEOUT_MS},
		.validate = validate_lite_timeout,
		.changed = apply_lite_timeout,
		.sample = sample_lite_timeout,
	},
	{
		.offset = 0x24U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION,
		.name = "fwu_lite_retries",
		.description = "Times a block is repeated before the transfer is abandoned",
		.value = &fwu_lite_retries,
		.default_value = {.u8 = CONFIG_KFSW_FWU_LITE_BLOCK_RETRIES},
		.validate = validate_lite_retries,
		.changed = apply_lite_retries,
		.sample = sample_lite_retries,
	},
	{
		.offset = 0x26U,
		.type = KFSW_PARAM_U16,
		/* Compile-time: it sizes the message buffers. */
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_lite_block_size",
		.unit = "B",
		.description = "Image bytes per block; fixed at build time",
		.value = &fwu_lite_block_size,
		.default_value = {.u16 = CONFIG_KFSW_FWU_LITE_BLOCK_SIZE},
	},
#endif
#if CONFIG_KFSW_GOLDEN_UPDATE
	{
		.offset = 0x28U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "golden_update_attempts",
		.description = "Golden replacement requests since boot",
		.value = &golden.attempts,
		.sample = sample_golden_attempts,
	},
	{
		.offset = 0x2cU,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "golden_update_completed",
		.description = "Golden replacements completed since boot",
		.value = &golden.completed,
		.sample = sample_golden_completed,
	},
	{
		.offset = 0x30U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "golden_update_failed",
		.description = "Golden replacements failed or refused since boot",
		.value = &golden.failed,
		.sample = sample_golden_failed,
	},
	{
		.offset = 0x34U,
		.type = KFSW_PARAM_I32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "golden_update_result",
		.description = "Last Golden replacement result; negative errno",
		.value = &golden.result,
		.sample = sample_golden_result,
	},
	{
		.offset = 0x38U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "golden_update_state",
		.description = "Golden: 0 idle, 1 accepted, 2 completed, 3 failed",
		.value = &golden.state,
		.sample = sample_golden_state,
	},
#endif
	{
		.offset = 0x3cU,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "fwu_budget_refill_failed",
		.description = "Boot budget refills that failed after install",
		.value = &fwu_budget_refill_failed,
		.sample = sample_budget_refill_failed,
	},
};

KFSW_PARAM_TABLE_FITS_THE_LINK(fwu_param_definitions);

const struct kfsw_param_definition_set kfsw_fwu_param_definitions = {
	.table = KFSW_FWU_PARAM_TABLE_ID,
	.name = KFSW_FWU_PARAM_TABLE_NAME,
	.description = "Firmware update state and checks",
	.definitions = fwu_param_definitions,
	.count = ARRAY_SIZE(fwu_param_definitions),
};
