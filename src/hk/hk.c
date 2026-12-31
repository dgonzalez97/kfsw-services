#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <kfsw/platform/time.h>

#if CONFIG_KFSW_CSP
#include <csp/csp_iflist.h>
#include <kfsw/comms/csp.h>
#endif
#include <kfsw/services/hk.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_HK
#include <kfsw/services/log.h>
#include <kfsw/services/parameter.h>

#include "hk_internal.h"

static struct kfsw_hk_report reports[CONFIG_KFSW_HK_REPORTS];
static struct kfsw_hk_stats stats;
static uint64_t collected_order;
static bool initialized;
static bool enabled = true;
static bool restoring;
static uint64_t config_revision;
#if CONFIG_KFSW_HK_PERSISTENCE
static bool save_blocked;
static bool restore_pending;
static uint64_t pending_revision;
#endif
static K_MUTEX_DEFINE(config_lock);
/* A definition reads remote nodes while it holds config_lock. The command server
 * may wait here, and health watches it.
 */
#define CONFIG_WAIT K_SECONDS(20)
static K_MUTEX_DEFINE(init_lock);

K_MUTEX_DEFINE(hk_lock);
static K_MUTEX_DEFINE(collection_lock);
static K_MUTEX_DEFINE(storage_lock);
static uint64_t generations[CONFIG_KFSW_HK_REPORTS];
static uint64_t schedule_revisions[CONFIG_KFSW_HK_REPORTS];

void kfsw_hk_storage_lock(void)
{
	k_mutex_lock(&storage_lock, K_FOREVER);
}

void kfsw_hk_storage_unlock(void)
{
	k_mutex_unlock(&storage_lock);
}

void kfsw_hk_lock(void)
{
	k_mutex_lock(&hk_lock, K_FOREVER);
}

void kfsw_hk_unlock(void)
{
	k_mutex_unlock(&hk_lock);
}

void kfsw_hk_count_overwritten(void)
{
	stats.overwritten++;
}

struct kfsw_hk_report *kfsw_hk_report_at(uint8_t report)
{
	if (report >= ARRAY_SIZE(reports)) {
		return NULL;
	}
	return &reports[report];
}

/*
 * Wire width of a value, from its declaration, so every sample of a report has
 * the same layout. Shorter strings are padded.
 */
size_t kfsw_hk_entry_width(enum kfsw_param_type type, uint16_t array_size)
{
	switch (type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_I8:
	case KFSW_PARAM_X8:
		return 1U;
	case KFSW_PARAM_U16:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_X16:
		return 2U;
	case KFSW_PARAM_U32:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_X32:
	case KFSW_PARAM_FLOAT:
		return 4U;
	case KFSW_PARAM_U64:
	case KFSW_PARAM_I64:
	case KFSW_PARAM_X64:
	case KFSW_PARAM_DOUBLE:
		return 8U;
	case KFSW_PARAM_STRING:
	case KFSW_PARAM_DATA:
		return array_size;
	default:
		return 0U;
	}
}

/* Big-endian, like every other K-FSW protocol. */
void kfsw_hk_write_value(uint8_t *out, size_t width, const struct kfsw_param_value *value)
{
	memset(out, 0, width);

	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_I8:
	case KFSW_PARAM_X8:
		out[0] = value->scalar.u8;
		break;
	case KFSW_PARAM_U16:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_X16:
		sys_put_be16(value->scalar.u16, out);
		break;
	case KFSW_PARAM_U32:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_X32:
		sys_put_be32(value->scalar.u32, out);
		break;
	case KFSW_PARAM_FLOAT: {
		uint32_t raw;

		memcpy(&raw, &value->scalar.f32, sizeof(raw));
		sys_put_be32(raw, out);
		break;
	}
	case KFSW_PARAM_U64:
	case KFSW_PARAM_I64:
	case KFSW_PARAM_X64:
		sys_put_be64(value->scalar.u64, out);
		break;
	case KFSW_PARAM_DOUBLE: {
		uint64_t raw;

		memcpy(&raw, &value->scalar.f64, sizeof(raw));
		sys_put_be64(raw, out);
		break;
	}
	case KFSW_PARAM_STRING:
	case KFSW_PARAM_DATA:
		memcpy(out, value->bytes, MIN(width, value->size));
		break;
	default:
		break;
	}
}

/* Resolve every entry from a table while its descriptors are available.
 * A later table can evict it, even for the same node.
 */
struct width_search {
	const struct kfsw_hk_entry *entries;
	uint16_t *widths;
	size_t count;
	bool found;
};

static bool match_width(const struct kfsw_param_info *info, void *context)
{
	struct width_search *search = context;

	for (size_t i = 0U; i < search->count; i++) {
		const struct kfsw_hk_entry *entry = &search->entries[i];

		if (entry->node == search->entries[0].node && entry->param_id == info->id) {
			search->widths[i] =
				(uint16_t)kfsw_hk_entry_width(info->type, info->array_size);
			if (i == 0U) {
				search->found = true;
			}
		}
	}
	return true;
}

static int entry_declared_width(const struct kfsw_hk_entry *entry, size_t count,
				const uint16_t *remote_width, uint16_t *widths, int64_t deadline)
{
	struct width_search search = {.entries = entry, .count = count, .widths = widths};
	int result;

	if (widths[0] != 0U) {
		return 0;
	}
	if (entry->node == KFSW_HK_NODE_LOCAL) {
		result = kfsw_param_visit(match_width, &search);
	} else {
#if CONFIG_KFSW_PARAM_CSP
		if (entry->node >= KFSW_CSP_BROADCAST_ADDRESS || (entry->param_id >> 8) == 0U) {
			return -EINVAL;
		}
		if (remote_width != NULL) {
			widths[0] = *remote_width;
			return *remote_width != 0U ? 0 : -EAGAIN;
		}
		result = kfsw_param_remote_visit_table_until(entry->node,
							     (uint8_t)(entry->param_id >> 8),
							     match_width, &search, deadline);
#else
		ARG_UNUSED(remote_width);
		ARG_UNUSED(deadline);
		return -ENOTSUP;
#endif
	}
	if (result != 0) {
		return result;
	}
	if (!search.found) {
		return -ENOENT;
	}
	return widths[0] == 0U ? -ENOTSUP : 0;
}

int64_t kfsw_hk_definition_deadline(void)
{
#if CONFIG_KFSW_PARAM_CSP
	return (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS;
#else
	return 0;
#endif
}

int kfsw_hk_prepare_definition(uint8_t report, const struct kfsw_hk_entry *entries, size_t count,
			       const uint16_t *remote_widths, struct kfsw_hk_definition *definition,
			       int64_t deadline)
{
	size_t payload = 0U;
	int result;

	if (report >= CONFIG_KFSW_HK_REPORTS || entries == NULL || definition == NULL ||
	    count == 0U || count > CONFIG_KFSW_HK_ENTRIES) {
		return -EINVAL;
	}
	memset(definition->widths, 0, count * sizeof(definition->widths[0]));
	for (size_t index = 0U; index < count; index++) {
		result = entry_declared_width(&entries[index], count - index,
					      remote_widths != NULL ? &remote_widths[index] : NULL,
					      &definition->widths[index], deadline);
		if (result == -EAGAIN) {
			return result;
		}
		if (result != 0) {
			kfsw_log_warning("HK: report %u entry %u (node %u id 0x%04x): %d", report,
					 (unsigned int)index, entries[index].node,
					 entries[index].param_id, result);
			return result;
		}
		definition->offsets[index] = (uint16_t)(KFSW_HK_HEADER_SIZE + payload);
		payload += definition->widths[index];
	}

	if ((payload + KFSW_HK_HEADER_SIZE) > CONFIG_KFSW_HK_SAMPLE_BYTES) {
		kfsw_log_warning("HK: report %u needs %u bytes, one sample holds %u", report,
				 (unsigned int)(payload + KFSW_HK_HEADER_SIZE),
				 (unsigned int)CONFIG_KFSW_HK_SAMPLE_BYTES);
		return -EMSGSIZE;
	}

	memcpy(definition->entries, entries, count * sizeof(entries[0]));
	definition->retrieval_class = KFSW_HK_CLASS_DEFAULT;
	definition->entry_count = count;
	definition->payload_bytes = payload;
	return 0;
}

static int clear_impl(uint8_t report);

/* An entry may name this node by its address; it is read locally all the same. */
static void name_local_entries(const struct kfsw_hk_entry *entries, size_t count,
			       struct kfsw_hk_entry *named)
{
	for (size_t index = 0U; index < count; index++) {
		named[index] = entries[index];
#if CONFIG_KFSW_CSP
		if (csp_iflist_get_by_addr(named[index].node) != NULL) {
			named[index].node = KFSW_HK_NODE_LOCAL;
		}
#endif
	}
}

static int define_impl(uint8_t report, const struct kfsw_hk_entry *requested, size_t count,
		       uint8_t retrieval_class)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);
	struct kfsw_hk_entry entries[CONFIG_KFSW_HK_ENTRIES];
	struct kfsw_hk_definition definition;
	int result;

	if (retrieval_class > KFSW_HK_CLASS_MAX) {
		return -ERANGE;
	}
	if (target == NULL || requested == NULL) {
		return -EINVAL;
	}
	if (count == 0U) {
		return clear_impl(report);
	}
	if (count > CONFIG_KFSW_HK_ENTRIES) {
		return -E2BIG;
	}
	name_local_entries(requested, count, entries);
	result = kfsw_hk_prepare_definition(report, entries, count, NULL, &definition,
					    kfsw_hk_definition_deadline());
	if (result != 0) {
		return result;
	}

	kfsw_hk_storage_lock();
	kfsw_hk_lock();
	generations[report]++;
	schedule_revisions[report]++;
	memcpy(target->entries, entries, count * sizeof(entries[0]));
	memcpy(target->widths, definition.widths, count * sizeof(definition.widths[0]));
	memcpy(target->offsets, definition.offsets, count * sizeof(definition.offsets[0]));
	target->retrieval_class = retrieval_class;
	target->entry_count = (uint8_t)count;
	target->payload_bytes = definition.payload_bytes;
	target->defined = true;
	target->next_uptime_ms = (int64_t)kfsw_time_monotonic_ms() + target->period_ms;
	/* A new definition discards the old samples. */
	target->held = 0U;
	target->next_slot = 0U;
	stats.reports = 0U;
	for (size_t index = 0U; index < ARRAY_SIZE(reports); index++) {
		if (reports[index].defined) {
			stats.reports++;
		}
	}
	kfsw_hk_unlock();

#if CONFIG_KFSW_HK_STORE
	/* Same for the store: the old file no longer matches the layout. */
	kfsw_hk_store_forget(report);
#endif
	kfsw_hk_storage_unlock();
	kfsw_hk_wake();
	kfsw_log_info("HK: report %u defined, %u entries, %u bytes", report, (unsigned int)count,
		      (unsigned int)definition.payload_bytes);

	return 0;
}

static int clear_impl(uint8_t report)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);

	if (target == NULL) {
		return -EINVAL;
	}
	kfsw_hk_storage_lock();
#if CONFIG_KFSW_HK_STORE
	kfsw_hk_store_forget(report);
#endif

	kfsw_hk_lock();
	generations[report]++;
	schedule_revisions[report]++;
	memset(target, 0, sizeof(*target));
	stats.reports = 0U;
	for (size_t index = 0U; index < ARRAY_SIZE(reports); index++) {
		if (reports[index].defined) {
			stats.reports++;
		}
	}
	kfsw_hk_unlock();
	kfsw_hk_storage_unlock();
	kfsw_hk_wake();

	return 0;
}

int kfsw_hk_get_definition(uint8_t report, struct kfsw_hk_entry *entries, size_t *count)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);
	int result = 0;

	if ((target == NULL) || (entries == NULL) || (count == NULL)) {
		return -EINVAL;
	}

	kfsw_hk_lock();
	if (!target->defined) {
		result = -ENOENT;
	} else if (*count < target->entry_count) {
		result = -ENOSPC;
	} else {
		memcpy(entries, target->entries, target->entry_count * sizeof(entries[0]));
		*count = target->entry_count;
	}
	kfsw_hk_unlock();
	return result;
}

void kfsw_hk_set_enabled(bool value)
{
	bool changed;

	kfsw_hk_lock();
	changed = (enabled != value);
	enabled = value;
	if (changed) {
		for (size_t index = 0; index < ARRAY_SIZE(reports); index++) {
			schedule_revisions[index]++;
		}
	}
	kfsw_hk_unlock();

	/* Log only on a change. */
	if (changed) {
		kfsw_hk_wake();
		kfsw_log_info("HK: periodic collection %s", value ? "enabled" : "disabled");
	}
}

bool kfsw_hk_enabled(void)
{
	bool value;

	kfsw_hk_lock();
	value = enabled;
	kfsw_hk_unlock();
	return value;
}

/*
 * Whether the wall clock is set. False without CSP.
 */
bool kfsw_hk_clock_valid(void)
{
#if CONFIG_KFSW_CSP
	struct kfsw_csp_clock clock = {0};

	kfsw_csp_clock_get(&clock);
	return kfsw_csp_clock_is_set(&clock);
#else
	return false;
#endif
}

/*
 * One collection. The timestamp is taken at the start. An entry that can't be
 * read is zero-filled and flagged.
 */
int kfsw_hk_collect_report(const struct kfsw_hk_definition *entry, struct kfsw_hk_sample *sample,
			   uint32_t *failures)
{
	uint8_t flags = 0U;
#if CONFIG_KFSW_PARAM_CSP
	int64_t remote_deadline =
		(int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_HK_REMOTE_BUDGET_MS;
#endif

	if ((entry == NULL) || (sample == NULL)) {
		return -EINVAL;
	}

	memset(sample, 0, sizeof(*sample));

	/* Zero means the clock is not set; flag it. */
	sample->seconds = 0U;
	if (kfsw_hk_clock_valid()) {
#if CONFIG_KFSW_CSP
		struct kfsw_csp_clock clock = {0};

		kfsw_csp_clock_get(&clock);
		sample->seconds = (uint32_t)clock.seconds;
#endif
	} else {
		flags |= KFSW_HK_FLAG_CLOCK_UNSET;
	}
	sample->entry_count = entry->entry_count;
	sample->length = (uint16_t)(KFSW_HK_HEADER_SIZE + entry->payload_bytes);

	/* Local entries first, straight into their slots. */
	for (size_t index = 0U; index < entry->entry_count; index++) {
		const struct kfsw_hk_entry *definition = &entry->entries[index];
		struct kfsw_param_value value;

		if (definition->node != KFSW_HK_NODE_LOCAL) {
			continue;
		}
		if (kfsw_param_get_by_id(definition->param_id, &value) == 0) {
			kfsw_hk_write_value(&sample->data[entry->offsets[index]],
					    entry->widths[index], &value);
		} else {
			flags |= KFSW_HK_FLAG_INCOMPLETE;
			(*failures)++;
		}
	}

#if CONFIG_KFSW_PARAM_CSP
	/* Finish each table before the next list can evict its descriptors. */
	for (size_t index = 0U; index < entry->entry_count; index++) {
		const struct kfsw_hk_entry *source = &entry->entries[index];
		bool seen = false;

		if (source->node == KFSW_HK_NODE_LOCAL) {
			continue;
		}
		for (size_t earlier = 0U; earlier < index; earlier++) {
			if (kfsw_hk_same_table(&entry->entries[earlier], source)) {
				seen = true;
				break;
			}
		}
		if (seen) {
			continue;
		}
		if (kfsw_hk_collect_remote(entry, source, sample, failures, remote_deadline) != 0) {
			flags |= KFSW_HK_FLAG_INCOMPLETE;
		}
	}
#else
	for (size_t index = 0U; index < entry->entry_count; index++) {
		if (entry->entries[index].node != KFSW_HK_NODE_LOCAL) {
			flags |= KFSW_HK_FLAG_INCOMPLETE;
			(*failures)++;
		}
	}
#endif

	sample->flags = flags;
	sample->sequence = entry->sequence;

	sample->data[0] = KFSW_HK_PROTOCOL_VERSION;
	sys_put_be16(sample->sequence, &sample->data[2]);
	sys_put_be32(sample->seconds, &sample->data[4]);
	sample->data[8] = sample->entry_count;
	sample->data[9] = sample->flags;
	return 0;
}

int kfsw_hk_collect(uint8_t report)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);
	static struct kfsw_hk_sample scratch;
	static struct kfsw_hk_definition definition;
	uint64_t generation;
	uint32_t failures = 0U;
	uint16_t next_sequence;
	int result;

	if (target == NULL) {
		return -EINVAL;
	}
	if (!kfsw_hk_is_ready()) {
		return -EACCES;
	}
	k_mutex_lock(&collection_lock, K_FOREVER);
	kfsw_hk_lock();
	if (!target->defined) {
		kfsw_hk_unlock();
		k_mutex_unlock(&collection_lock);
		return -ENOENT;
	}
	memcpy(definition.entries, target->entries, sizeof(definition.entries));
	memcpy(definition.widths, target->widths, sizeof(definition.widths));
	memcpy(definition.offsets, target->offsets, sizeof(definition.offsets));
	definition.retrieval_class = target->retrieval_class;
	definition.entry_count = target->entry_count;
	definition.payload_bytes = target->payload_bytes;
	definition.sequence = target->sequence;
	generation = generations[report];
	kfsw_hk_unlock();

	result = kfsw_hk_collect_report(&definition, &scratch, &failures);
	kfsw_hk_storage_lock();
	kfsw_hk_lock();
	if (!target->defined || (generation != generations[report])) {
		result = -EAGAIN;
	}
	if (result != 0) {
		stats.failures++;
		kfsw_hk_unlock();
		kfsw_hk_storage_unlock();
		k_mutex_unlock(&collection_lock);
		return result;
	}
	scratch.data[1] = report;
	if (target->held == ARRAY_SIZE(target->ring)) {
		kfsw_hk_count_overwritten();
	} else {
		target->held++;
	}
	target->collected_order[target->next_slot] = ++collected_order;
	target->ring[target->next_slot] = scratch;
	target->next_slot = (uint16_t)((target->next_slot + 1U) % ARRAY_SIZE(target->ring));
	target->sequence++;
	next_sequence = target->sequence;
	stats.collections++;
	stats.entries_failed += failures;
	stats.last_seconds = scratch.seconds;
	kfsw_hk_unlock();
#if CONFIG_KFSW_HK_STORE
	/* Collection writes the ring; storage blocks definition changes. */
	if (kfsw_hk_store_interval(report) != 0U) {
		int stored = kfsw_hk_store_flush(report, next_sequence);

		if (stored != 0) {
			kfsw_log_warning("HK: report %u could not be stored (%d)", report, stored);
		}
	}
#else
	ARG_UNUSED(next_sequence);
#endif
	kfsw_hk_storage_unlock();
	k_mutex_unlock(&collection_lock);
	return 0;
}

#if CONFIG_KFSW_HK_STORE
static int set_store_impl(uint8_t report, uint32_t interval_ms)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);
	uint32_t period;
	uint16_t record_size;
	int result;

	if (target == NULL) {
		return -EINVAL;
	}
	kfsw_hk_storage_lock();
	kfsw_hk_lock();
	if (!target->defined) {
		kfsw_hk_unlock();
		kfsw_hk_storage_unlock();
		return -ENOENT;
	}
	period = target->period_ms;
	record_size = (uint16_t)(KFSW_HK_HEADER_SIZE + target->payload_bytes);
	kfsw_hk_unlock();

	/* Stopping keeps the file; kfsw_hk_store_clear() deletes it. */
	result = kfsw_hk_store_configure(report, interval_ms, period, record_size);
	kfsw_hk_storage_unlock();
	return result;
}

static int clear_store_impl(uint8_t report)
{
	if (report >= CONFIG_KFSW_HK_REPORTS) {
		return -EINVAL;
	}
	kfsw_hk_storage_lock();
	kfsw_hk_store_forget(report);
	kfsw_hk_storage_unlock();
	return 0;
}

int kfsw_hk_get_store(uint8_t report, uint32_t *interval_ms)
{
	if ((report >= CONFIG_KFSW_HK_REPORTS) || (interval_ms == NULL)) {
		return -EINVAL;
	}
	kfsw_hk_storage_lock();
	*interval_ms = kfsw_hk_store_interval(report);
	kfsw_hk_storage_unlock();
	return 0;
}
#endif

int kfsw_hk_get(uint8_t report, uint16_t age, struct kfsw_hk_sample *sample)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);
	int result = 0;

	if ((target == NULL) || (sample == NULL)) {
		return -EINVAL;
	}

	kfsw_hk_lock();
	if (age >= target->held) {
		result = -ENOENT;
	} else {
		/* The newest sample is one slot before next_slot; age counts backwards.
		 */
		uint16_t slot =
			(uint16_t)((target->next_slot + ARRAY_SIZE(target->ring) - 1U - age) %
				   ARRAY_SIZE(target->ring));

		*sample = target->ring[slot];
	}
	kfsw_hk_unlock();
	return result;
}

int kfsw_hk_depth(uint8_t report, uint16_t *depth)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);

	if ((target == NULL) || (depth == NULL)) {
		return -EINVAL;
	}
	kfsw_hk_lock();
	*depth = target->held;
	kfsw_hk_unlock();
	return 0;
}

static int set_period_impl(uint8_t report, uint32_t period_ms)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);

	if (target == NULL) {
		return -EINVAL;
	}
	if ((period_ms != 0U) && (period_ms < CONFIG_KFSW_HK_PERIOD_FLOOR_MS)) {
		return -ERANGE;
	}

	/* The storage lock also covers the batch size a collection reads. */
	kfsw_hk_storage_lock();
	kfsw_hk_lock();
	if (!target->defined) {
		kfsw_hk_unlock();
		kfsw_hk_storage_unlock();
		return -ENOENT;
	}
	schedule_revisions[report]++;
	target->period_ms = period_ms;
	target->next_uptime_ms =
		(period_ms == 0U) ? 0 : ((int64_t)kfsw_time_monotonic_ms() + (int64_t)period_ms);
	kfsw_hk_unlock();
#if CONFIG_KFSW_HK_STORE
	kfsw_hk_store_set_period(report, period_ms);
#endif
	kfsw_hk_storage_unlock();
	kfsw_hk_wake();

	return 0;
}

int kfsw_hk_get_period(uint8_t report, uint32_t *period_ms)
{
	struct kfsw_hk_report *target = kfsw_hk_report_at(report);

	if ((target == NULL) || (period_ms == NULL)) {
		return -EINVAL;
	}
	kfsw_hk_lock();
	*period_ms = target->period_ms;
	kfsw_hk_unlock();
	return 0;
}

int kfsw_hk_get_stats(struct kfsw_hk_stats *out)
{
	if (out == NULL) {
		return -EINVAL;
	}
	kfsw_hk_lock();
	*out = stats;
	kfsw_hk_unlock();
	/* Read outside the lock; it only reads the clock. */
	out->clock_valid = kfsw_hk_clock_valid();
	out->enabled = kfsw_hk_enabled();
#if CONFIG_KFSW_HK_BEACON
	kfsw_hk_beacon_stats(&out->beacons_sent, &out->beacons_skipped);
#endif
	return 0;
}

int kfsw_hk_init(void)
{
	k_mutex_lock(&init_lock, K_FOREVER);
	if (!initialized) {
#if CONFIG_KFSW_HK_PERSISTENCE
		/* A rejected snapshot leaves diagnostics available with default settings. */
		(void)kfsw_hk_persist_load();
#endif
		kfsw_hk_lock();
		initialized = true;
		kfsw_hk_unlock();
	}
	k_mutex_unlock(&init_lock);
	return 0;
}

int64_t kfsw_hk_next_due(int64_t due, uint32_t period, int64_t now)
{
	/* Advance strictly past completion, without a catch-up burst. */
	return due + ((now - due) / period + 1) * period;
}

bool kfsw_hk_schedule_take(uint8_t index, int64_t now, struct kfsw_hk_due *due)
{
	struct kfsw_hk_report *report = kfsw_hk_report_at(index);
	bool ready = false;

	kfsw_hk_lock();
	if (initialized && !restoring && enabled && report != NULL && report->defined &&
	    report->period_ms != 0U && now >= report->next_uptime_ms) {
		*due = (struct kfsw_hk_due){schedule_revisions[index], report->next_uptime_ms,
					    report->period_ms};
		stats.scheduled_attempts++;
		ready = true;
	}
	kfsw_hk_unlock();
	return ready;
}

void kfsw_hk_schedule_finish(uint8_t index, const struct kfsw_hk_due *due, int64_t now)
{
	struct kfsw_hk_report *report = kfsw_hk_report_at(index);
	uint64_t missed = (uint64_t)(MAX(now, due->uptime_ms) - due->uptime_ms) / due->period_ms;

	kfsw_hk_lock();
	stats.missed_slots += (uint32_t)MIN(missed, UINT32_MAX - stats.missed_slots);
	if (enabled && report != NULL && report->defined && report->period_ms != 0U &&
	    schedule_revisions[index] == due->revision) {
		report->next_uptime_ms =
			kfsw_hk_next_due(due->uptime_ms, due->period_ms, MAX(now, due->uptime_ms));
	}
	kfsw_hk_unlock();
}

int64_t kfsw_hk_schedule_wait(int64_t now)
{
	int64_t wait = 200;

	kfsw_hk_lock();
	for (size_t index = 0; index < ARRAY_SIZE(reports); index++) {
		struct kfsw_hk_report *report = &reports[index];

		if (report->defined && report->period_ms != 0U) {
			wait = MIN(wait, MAX(0, report->next_uptime_ms - now));
		}
#if CONFIG_KFSW_HK_BEACON
		wait = MIN(wait, kfsw_hk_beacon_wait((uint8_t)index, now));
#endif
	}
	kfsw_hk_unlock();
	return wait;
}

bool kfsw_hk_is_ready(void)
{
	bool ready;

	kfsw_hk_lock();
	ready = initialized && !restoring;
	kfsw_hk_unlock();
	return ready;
}

int kfsw_hk_config_begin(void)
{
	if (!kfsw_hk_is_ready()) {
		return -EACCES;
	}
	if (k_mutex_lock(&config_lock, CONFIG_WAIT) != 0) {
		return -EBUSY;
	}
	if (!kfsw_hk_is_ready()) {
		k_mutex_unlock(&config_lock);
		return -EACCES;
	}
	return 0;
}

int kfsw_hk_config_end(int result)
{
	if (result == 0) {
		kfsw_hk_lock();
		config_revision++;
		stats.settings_dirty = IS_ENABLED(CONFIG_KFSW_HK_PERSISTENCE);
		kfsw_hk_unlock();
	}
	k_mutex_unlock(&config_lock);
#if CONFIG_KFSW_HK_PERSISTENCE
	if (result == 0) {
		result = kfsw_hk_persist_save();
		if (result != 0) {
			return KFSW_HK_APPLIED_UNSAVED;
		}
	}
#endif
	return result;
}

int kfsw_hk_define(uint8_t report, const struct kfsw_hk_entry *entries, size_t count)
{
	return kfsw_hk_define_class(report, entries, count, KFSW_HK_CLASS_DEFAULT);
}

int kfsw_hk_define_class(uint8_t report, const struct kfsw_hk_entry *entries, size_t count,
			 uint8_t retrieval_class)
{
	int result = kfsw_hk_config_begin();

	return result != 0
		       ? result
		       : kfsw_hk_config_end(define_impl(report, entries, count, retrieval_class));
}

int kfsw_hk_clear(uint8_t report)
{
	int result = kfsw_hk_config_begin();

	return result != 0 ? result : kfsw_hk_config_end(clear_impl(report));
}

int kfsw_hk_set_period(uint8_t report, uint32_t period_ms)
{
	int result = kfsw_hk_config_begin();

	return result != 0 ? result : kfsw_hk_config_end(set_period_impl(report, period_ms));
}

#if CONFIG_KFSW_HK_STORE
int kfsw_hk_set_store(uint8_t report, uint32_t interval_ms)
{
	int result = kfsw_hk_config_begin();

	return result != 0 ? result : kfsw_hk_config_end(set_store_impl(report, interval_ms));
}

int kfsw_hk_clear_store(uint8_t report)
{
	int result = kfsw_hk_config_begin();

	return result != 0 ? result : kfsw_hk_config_end(clear_store_impl(report));
}
#endif

#if CONFIG_KFSW_HK_PERSISTENCE
/* The caller holds the HK state lock. The file mutex is taken first. */
uint64_t kfsw_hk_config_revision(void)
{
	return config_revision;
}

bool kfsw_hk_save_blocked(void)
{
	return save_blocked;
}

void kfsw_hk_save_result(uint64_t revision, int result)
{
	kfsw_hk_lock();
	stats.last_save_error = result;
	if (result == 0 && config_revision == revision) {
		stats.settings_dirty = false;
	}
	kfsw_hk_unlock();
}

int kfsw_hk_save(void)
{
	if (!kfsw_hk_is_ready()) {
		return -EACCES;
	}
	kfsw_hk_lock();
	save_blocked = false;
	/* The operator replaces the file, so there is nothing left to finish. */
	restore_pending = false;
	kfsw_hk_unlock();
	return kfsw_hk_persist_save();
}

void kfsw_hk_restore_begin(void)
{
	k_mutex_lock(&config_lock, K_FOREVER);
	kfsw_hk_lock();
	restoring = true;
	kfsw_hk_unlock();
}

bool kfsw_hk_restore_pending(void)
{
	bool pending;

	kfsw_hk_lock();
	pending = restore_pending && config_revision == pending_revision;
	kfsw_hk_unlock();
	return pending;
}

/* -EAGAIN keeps the file for the HK thread; -ECANCELED leaves the state alone.
 * With lost_reports the rest was restored and the file holds more than that.
 */
void kfsw_hk_restore_end(int result, bool lost_reports)
{
	kfsw_hk_lock();
	restore_pending = result == -EAGAIN;
	pending_revision = config_revision;
	if (result != -ECANCELED) {
		stats.last_load_error = result == -ENOENT ? 0 : result;
		save_blocked = result != 0 && result != -ENOENT;
		stats.settings_dirty = save_blocked;
	}
	if (result == 0) {
		config_revision++;
		stats.settings_dirty = lost_reports;
		stats.last_load_error = lost_reports ? -ESTALE : 0;
	}
	restoring = false;
	kfsw_hk_unlock();
	k_mutex_unlock(&config_lock);
	kfsw_hk_wake();
}

/* The snapshot is already checked. The caller holds the config lock. */
void kfsw_hk_restore_report(uint8_t index, const struct kfsw_hk_definition *definition,
			    uint32_t period_ms)
{
	struct kfsw_hk_report *report = &reports[index];

	kfsw_hk_lock();
	generations[index]++;
	schedule_revisions[index]++;
	memset(report, 0, sizeof(*report));
	if (definition != NULL) {
		memcpy(report->entries, definition->entries, sizeof(report->entries));
		memcpy(report->widths, definition->widths, sizeof(report->widths));
		memcpy(report->offsets, definition->offsets, sizeof(report->offsets));
		report->retrieval_class = definition->retrieval_class;
		report->entry_count = definition->entry_count;
		report->payload_bytes = definition->payload_bytes;
		report->defined = true;
		report->period_ms = period_ms;
		report->next_uptime_ms = (int64_t)kfsw_time_monotonic_ms() + period_ms;
#if CONFIG_KFSW_HK_STORE
		report->sequence = kfsw_hk_store_restore_sequence(index);
#endif
	}
	stats.reports = 0;
	for (size_t i = 0; i < ARRAY_SIZE(reports); i++) {
		stats.reports += reports[i].defined;
	}
	kfsw_hk_unlock();
}
#endif
