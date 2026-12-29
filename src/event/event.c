#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <kfsw/services/event.h>
#include <kfsw/services/event_ids.h>
#include <kfsw/services/health.h>
#if CONFIG_KFSW_JOURNAL
#include <kfsw/services/journal.h>
#endif

enum kfsw_event_retention kfsw_event_retention(uint16_t source, uint16_t id)
{
	if (source == KFSW_EVENT_SOURCE_BOOT) {
		if (id == KFSW_EVENT_BOOT_READY) {
			return KFSW_EVENT_RESET;
		}
		if (id == KFSW_EVENT_BOOT_LASTWORDS) {
			return KFSW_EVENT_LASTWORDS;
		}
	}
	if ((source == KFSW_EVENT_SOURCE_GNDWDT && id == KFSW_EVENT_GNDWDT_EXPIRED) ||
	    (source == KFSW_EVENT_SOURCE_RESMON && id == KFSW_EVENT_RESMON_LOW_STACK) ||
	    (source == KFSW_EVENT_SOURCE_SCRUB && id == KFSW_EVENT_SCRUB_MISMATCH) ||
	    (source == KFSW_EVENT_SOURCE_LIMITS && id == KFSW_EVENT_LIMITS_FIRED) ||
	    (source == KFSW_EVENT_SOURCE_HEALTH && id == KFSW_EVENT_HEALTH_FAULT) ||
	    (source == KFSW_EVENT_SOURCE_TABLE &&
	     (id == KFSW_EVENT_TABLE_REJECTED || id == KFSW_EVENT_TABLE_REVERTED))) {
		return KFSW_EVENT_FAULT;
	}
	return KFSW_EVENT_ROUTINE;
}

/* Fixed ring of records. A spinlock allows recording from any context. */

static struct kfsw_event_record
	ring[CONFIG_KFSW_EVENT_RING_DEPTH + 2 + CONFIG_KFSW_EVENT_EVIDENCE_DEPTH];
static struct k_spinlock ring_lock;

static uint32_t next_sequence;
static uint32_t recorded_count;
static uint32_t rejected_count;
static uint32_t overwritten_count;
static uint32_t protected_overwritten_count;
static uint16_t held_count;
static void increment(uint32_t *value)
{
	if (*value != UINT32_MAX) {
		(*value)++;
	}
}

static bool source_is_known(enum kfsw_event_source source)
{
	switch (source) {
	case KFSW_EVENT_SOURCE_BOOT:
	case KFSW_EVENT_SOURCE_COMMAND:
	case KFSW_EVENT_SOURCE_FTP:
	case KFSW_EVENT_SOURCE_APP:
	case KFSW_EVENT_SOURCE_FBO:
	case KFSW_EVENT_SOURCE_GNDWDT:
	case KFSW_EVENT_SOURCE_RESMON:
	case KFSW_EVENT_SOURCE_TABLE:
	case KFSW_EVENT_SOURCE_SCRUB:
	case KFSW_EVENT_SOURCE_FWU:
	case KFSW_EVENT_SOURCE_LIMITS:
	case KFSW_EVENT_SOURCE_HEALTH:
		return true;
	default:
		return false;
	}
}

void kfsw_event_emit(enum kfsw_event_source source, uint16_t id, enum kfsw_event_severity severity,
		     const void *payload, size_t payload_size)
{
	struct kfsw_event_record *slot;
#if CONFIG_KFSW_JOURNAL
	struct kfsw_event_record copy;
#endif
	k_spinlock_key_t key;
	uint16_t write_index;

	if (!source_is_known(source) || (severity < KFSW_EVENT_INFO) ||
	    (severity > KFSW_EVENT_CRITICAL) || (payload_size > KFSW_EVENT_MAX_PAYLOAD_SIZE) ||
	    ((payload_size != 0U) && (payload == NULL))) {
		key = k_spin_lock(&ring_lock);
		increment(&rejected_count);
		k_spin_unlock(&ring_lock, key);
		return;
	}

	key = k_spin_lock(&ring_lock);

	enum kfsw_event_retention kind = kfsw_event_retention(source, id);
	size_t limit = kind == KFSW_EVENT_ROUTINE ? CONFIG_KFSW_EVENT_RING_DEPTH
		       : kind == KFSW_EVENT_FAULT ? CONFIG_KFSW_EVENT_EVIDENCE_DEPTH
						  : 1U;
	size_t count = 0;
	size_t victim = 0;
	for (size_t i = 0; i < held_count; i++) {
		if (kfsw_event_retention(ring[i].source, ring[i].id) == kind) {
			if (count == 0U) {
				victim = i;
			}
			count++;
		}
	}
	if (count >= limit) {
		memmove(&ring[victim], &ring[victim + 1U],
			(held_count - victim - 1U) * sizeof(ring[0]));
		held_count--;
		if (kind == KFSW_EVENT_ROUTINE) {
			increment(&overwritten_count);
		} else {
			increment(&protected_overwritten_count);
		}
	}
	write_index = held_count++;

	slot = &ring[write_index];
	slot->monotonic_us = (uint64_t)k_ticks_to_us_floor64(k_uptime_ticks());
	slot->sequence = next_sequence;
	slot->source = (uint16_t)source;
	slot->id = id;
	slot->severity = (uint8_t)severity;
	slot->payload_size = (uint8_t)payload_size;
	if (payload_size != 0U) {
		memcpy(slot->payload, payload, payload_size);
	}
	memset(&slot->payload[payload_size], 0, sizeof(slot->payload) - payload_size);

	next_sequence++;
	increment(&recorded_count);
#if CONFIG_KFSW_JOURNAL
	copy = *slot;
#endif
	k_spin_unlock(&ring_lock, key);
#if CONFIG_KFSW_JOURNAL
	kfsw_journal_submit(&copy);
#endif
}

void kfsw_event_visit(kfsw_event_visitor_t visitor, void *context)
{
	struct kfsw_event_record copy;
	uint32_t next = 0U;
	size_t index = 0U;

	if (visitor == NULL) {
		return;
	}
	for (size_t visited = 0U; visited < ARRAY_SIZE(ring); visited++) {
		k_spinlock_key_t key = k_spin_lock(&ring_lock);

		/* A new event drops an old one, which moves the rest down. Step back
		 * to the first record not visited yet.
		 */
		index = MIN(index, (size_t)held_count);
		while ((visited > 0U) && (index > 0U) &&
		       ((int32_t)(ring[index - 1U].sequence - next) >= 0)) {
			index--;
		}
		if (index >= held_count) {
			k_spin_unlock(&ring_lock, key);
			return;
		}
		copy = ring[index++];
		next = copy.sequence + 1U;
		k_spin_unlock(&ring_lock, key);
		if (!visitor(&copy, context)) {
			return;
		}
	}
}

int kfsw_event_get(uint16_t age, struct kfsw_event_record *record)
{
	k_spinlock_key_t key;
	int result = 0;

	if (record == NULL) {
		return -EINVAL;
	}
	key = k_spin_lock(&ring_lock);
	if (age >= held_count) {
		result = -ENOENT;
	} else {
		/* Age 0 is the newest, which sits at the end of the ring. */
		*record = ring[held_count - 1U - age];
	}
	k_spin_unlock(&ring_lock, key);
	return result;
}

int kfsw_event_get_stats(struct kfsw_event_stats *stats)
{
	k_spinlock_key_t key;

	if (stats == NULL) {
		return -EINVAL;
	}
	key = k_spin_lock(&ring_lock);
	stats->recorded = recorded_count;
	stats->rejected = rejected_count;
	stats->overwritten = overwritten_count;
	stats->protected_overwritten = protected_overwritten_count;
	stats->held = held_count;
	stats->capacity = (uint16_t)ARRAY_SIZE(ring);
	k_spin_unlock(&ring_lock, key);
	return 0;
}

void kfsw_event_clear(void)
{
	k_spinlock_key_t key = k_spin_lock(&ring_lock);

	held_count = 0U;
	k_spin_unlock(&ring_lock, key);
}

const char *kfsw_event_severity_name(enum kfsw_event_severity severity)
{
	switch (severity) {
	case KFSW_EVENT_INFO:
		return "info";
	case KFSW_EVENT_WARNING:
		return "warning";
	case KFSW_EVENT_ERROR:
		return "error";
	case KFSW_EVENT_CRITICAL:
		return "critical";
	default:
		return "unknown";
	}
}

const char *kfsw_event_source_name(enum kfsw_event_source source)
{
	switch (source) {
	case KFSW_EVENT_SOURCE_BOOT:
		return "boot";
	case KFSW_EVENT_SOURCE_COMMAND:
		return "command";
	case KFSW_EVENT_SOURCE_FTP:
		return "ftp";
	case KFSW_EVENT_SOURCE_APP:
		return "app";
	case KFSW_EVENT_SOURCE_FBO:
		return "fbo";
	case KFSW_EVENT_SOURCE_GNDWDT:
		return "gndwdt";
	case KFSW_EVENT_SOURCE_RESMON:
		return "resmon";
	case KFSW_EVENT_SOURCE_TABLE:
		return "table";
	case KFSW_EVENT_SOURCE_SCRUB:
		return "scrub";
	case KFSW_EVENT_SOURCE_FWU:
		return "fwu";
	case KFSW_EVENT_SOURCE_LIMITS:
		return "limits";
	case KFSW_EVENT_SOURCE_HEALTH:
		return "health";
	default:
		return "unknown";
	}
}
